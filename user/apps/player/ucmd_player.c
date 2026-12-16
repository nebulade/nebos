/* player: basic audio player for the canvas UI.
 *
 * Opens WAV/MP3 files (whole file in the libc heap, decoded by
 * user/lib/audio/afile.c) and plays them through the kernel PCM device
 * (SYS_AUDIO_*): play/pause, stop, a seek slider and a volume slider.  It
 * auto-plays a path given as argument, and the Files app opens .mp3/.wav
 * entries with it.
 *
 * The ring is kept fed from the main loop: each pass asks SYS_AUDIO_INFO how
 * much is queued and decodes only when there is room, so the UI keeps
 * redrawing while audio plays.  A seek flushes the kernel ring and restarts
 * the decoder at the target (afile's frame index keeps that cheap). */

#include "ucmd_lib.h"
#include "afile.h"
#include "ngui.h"

#include <stdlib.h>
#include <string.h>

#define PLAYER_W 560
#define PLAYER_H 300

#define ID_OPEN      101
#define ID_PLAY      102
#define ID_STOP      103
#define ID_SEEK      104
#define ID_VOL       105
#define ID_SEEK_BACK 106
#define ID_SEEK_FWD  107

#define FILE_MAX (64u * 1024u * 1024u)
#define CHUNK    AFILE_MAX_FRAME  /* frames decoded per feed */
#define RMAX     (AFILE_MAX_FRAME * 6)   /* 8 kHz -> 48 kHz upsample */

static struct ngui ui;
static struct ngui_slider seek_slider, vol_slider;
static struct ngui_file_dialog fd;

static unsigned char *file_data;
static unsigned int file_len;
static struct afile af;
static int have_file;

/* A file opened from the UI or argv is read in chunks from the main loop so
 * the window paints immediately and shows progress while disk I/O runs. */
#define LOAD_CHUNK 65536u
static int loading;
static int load_fd = -1;
static unsigned int load_done, load_size, load_pct;

static char path[256];
static char title[300];

static int playing;
static int out_rate;
static int out_open;
static unsigned int pos;       /* frames handed to the device */
static unsigned int seek_pending;  /* target seconds, ~0 = none */
static int seek_set;
static unsigned int seek_ms;

static int volume = 80;
static int volume_ok;
static int dev_ok;

static char status[96];
static int status_err;
static unsigned int status_until;

static short obuf[AFILE_MAX_FRAME * 2];  /* decoded frames for one feed */
static short rbuf[RMAX * 2];   /* resampled stereo output for one feed */
static unsigned int rs_acc, rs_step;
static short rs_pl, rs_pr;
static int rs_have;
static unsigned int rs_src;

static unsigned int total_sec(void)
{
	return have_file && af.rate ? af.total_frames / af.rate : 0;
}

static unsigned int played_frames(void)
{
	struct sys_audio_info info;
	unsigned int queued = 0;

	if (!out_open)
		return pos;
	if (u_syscall2(SYS_AUDIO_CTL, SYS_AUDIO_INFO, (int)&info) > 0)
		queued = info.queued;
	queued /= 4;   /* stereo 16-bit frames */
	return pos > queued ? pos - queued : 0;
}

static void set_status(const char *msg, int err)
{
	unsigned int i;

	for (i = 0; i + 1 < sizeof(status) && msg[i]; i++)
		status[i] = msg[i];
	status[i] = '\0';
	status_err = err;
	status_until = u_ticks_ms() + 6000;
}

static void put_num(char *b, unsigned int v)
{
	char t[12];
	int n = 0;

	if (!v) {
		t[n++] = '0';
	} else {
		while (v) {
			t[n++] = (char)('0' + v % 10);
			v /= 10;
		}
	}
	while (n)
		*b++ = t[--n];
	*b = '\0';
}

static void put_time(char *b, unsigned int secs)
{
	unsigned int m = secs / 60, s = secs % 60;

	if (m >= 10)
		*b++ = (char)('0' + (m / 10) % 10);
	*b++ = (char)('0' + m % 10);
	*b++ = ':';
	*b++ = (char)('0' + (s / 10) % 10);
	*b++ = (char)('0' + s % 10);
	*b = '\0';
}

static void close_stream(void)
{
	if (out_open) {
		u_syscall3(SYS_AUDIO_CTL, SYS_AUDIO_STOP, 0, 0);
		u_syscall3(SYS_AUDIO_CTL, SYS_AUDIO_CLOSE, 0, 0);
	}
	out_open = 0;
	out_rate = 0;
}

static int open_device(unsigned int rate)
{
	int got;

	if (out_open)
		return 0;
	got = u_syscall3(SYS_AUDIO_CTL, SYS_AUDIO_OPEN, (int)rate, 0);
	if (got < 0) {
		out_open = 0;
		return -1;
	}
	out_open = 1;
	out_rate = got;
	rs_acc = 0;
	rs_have = 0;
	rs_src = rate;
	rs_step = (unsigned int)(((unsigned long long)rate << 16) /
				 (unsigned int)got);
	if (volume_ok)
		u_syscall3(SYS_AUDIO_CTL, SYS_AUDIO_VOLUME, volume, 0);
	return 0;
}

static void unload_current(void)
{
	if (loading) {
		if (load_fd >= 0)
			u_close(load_fd);
		load_fd = -1;
		loading = 0;
	}
	if (have_file) {
		close_stream();
		afile_close(&af);
		have_file = 0;
	}
	if (file_data) {
		free(file_data);
		file_data = 0;
	}
	file_len = 0;
}

/* Begin loading `p`; returns 1 when the chunked read was started (or the
 * file was rejected, with the reason in the status line).  The first frame
 * is drawn by the main loop before load_step() does any disk I/O. */
static int open_path(const char *p)
{
	struct sys_stat st;
	unsigned char *buf;
	int fd;
	unsigned int i;

	unload_current();
	if (u_stat(p, &st) != 0) {
		char msg[96];
		unsigned int n = 0;

		strcpy(msg, "Not found: ");
		n = (unsigned int)strlen(msg);
		i = 0;
		while (n + 1 < sizeof(msg) && p[i])
			msg[n++] = p[i++];
		msg[n] = '\0';
		set_status(msg, 1);
		ngui_invalidate(&ui);
		return 0;
	}
	if (st.is_dir) {
		set_status("That is a directory", 1);
		ngui_invalidate(&ui);
		return 0;
	}
	if (st.size > FILE_MAX) {
		set_status("File too large (64 MB)", 1);
		ngui_invalidate(&ui);
		return 0;
	}
	if (!st.size) {
		set_status("Empty file", 1);
		ngui_invalidate(&ui);
		return 0;
	}
	buf = (unsigned char *)malloc(st.size);
	if (!buf) {
		set_status("Out of memory", 1);
		ngui_invalidate(&ui);
		return 0;
	}
	fd = u_open(p, SYS_O_RDONLY);
	if (fd < 0) {
		free(buf);
		set_status("Cannot open that file", 1);
		ngui_invalidate(&ui);
		return 0;
	}
	for (i = 0; i + 1 < sizeof(path) && p[i]; i++)
		path[i] = p[i];
	path[i] = '\0';
	for (i = 0; i + 1 < sizeof(title) && p[i]; i++)
		title[i] = p[i];
	title[i] = '\0';
	file_data = buf;
	file_len = st.size;
	load_size = st.size;
	load_done = 0;
	load_pct = 0;
	load_fd = fd;
	loading = 1;
	pos = 0;
	playing = 0;
	seek_set = 0;
	set_status("Loading 0%", 0);
	ngui_invalidate(&ui);
	return 1;
}

static void finish_load(void)
{
	u_close(load_fd);
	load_fd = -1;
	loading = 0;
	if (afile_open(&af, file_data, file_len) != 0) {
		free(file_data);
		file_data = 0;
		file_len = 0;
		set_status("Not a supported audio file (WAV or MP3)", 1);
		ngui_invalidate(&ui);
		return;
	}
	have_file = 1;
	pos = 0;
	playing = 0;
	seek_set = 0;
	if (open_device(af.rate) != 0) {
		set_status("No audio output device", 1);
		ngui_invalidate(&ui);
		return;
	}
	playing = 1;
	set_status("Playing", 0);
	ngui_invalidate(&ui);
}

static void load_step(void)
{
	unsigned int n = load_size - load_done;
	int r;

	if (n > LOAD_CHUNK)
		n = LOAD_CHUNK;
	r = u_read(load_fd, file_data + load_done, n);
	if (r <= 0) {
		u_close(load_fd);
		load_fd = -1;
		loading = 0;
		free(file_data);
		file_data = 0;
		file_len = 0;
		set_status("Read failed", 1);
		ngui_invalidate(&ui);
		return;
	}
	load_done += (unsigned int)r;
	if (load_done >= load_size) {
		finish_load();
		return;
	}
	{
		unsigned int pct = (unsigned int)(((unsigned long long)load_done * 100u) /
						  load_size);

		if (pct >= load_pct + 10) {
			char msg[32];
			unsigned int i = 0;

			strcpy(msg, "Loading ");
			put_num(msg + 8, pct);
			i = (unsigned int)strlen(msg);
			msg[i++] = '%';
			msg[i] = '\0';
			load_pct = pct;
			set_status(msg, 0);
			ngui_invalidate(&ui);
		}
	}
}

static void do_seek(unsigned int sec)
{
	if (!have_file)
		return;
	if (sec > total_sec())
		sec = total_sec();
	u_syscall3(SYS_AUDIO_CTL, SYS_AUDIO_STOP, 0, 0);
	afile_seek(&af, sec * af.rate);
	pos = sec * af.rate;
	seek_set = 0;
	ngui_invalidate(&ui);
}

static void do_seek(unsigned int sec);

static void seek_rel(int delta)
{
	unsigned int at = have_file && af.rate ?
			  played_frames() / af.rate : 0;
	int t = (int)at + delta;

	do_seek(t < 0 ? 0 : (unsigned int)t);
}

static void toggle_play(void)
{
	if (!have_file)
		return;
	if (playing) {
		unsigned int at = played_frames();

		u_syscall3(SYS_AUDIO_CTL, SYS_AUDIO_STOP, 0, 0);
		pos = at;
		afile_seek(&af, pos);
		playing = 0;
		set_status("Paused", 0);
	} else {
		if (pos >= af.total_frames) {
			pos = 0;
			afile_seek(&af, 0);
		}
		playing = 1;
		set_status("Playing", 0);
	}
	ngui_invalidate(&ui);
}

static void stop_play(void)
{
	if (!have_file)
		return;
	u_syscall3(SYS_AUDIO_CTL, SYS_AUDIO_STOP, 0, 0);
	afile_seek(&af, 0);
	pos = 0;
	playing = 0;
	set_status("Stopped", 0);
	ngui_invalidate(&ui);
}

/* Queue one decoded chunk.  SYS_AUDIO_WRITE blocks while the 128 KB ring
 * is full, just like the CLI player, so the ring stays topped up and the
 * write itself paces the loop to real time.  A previous non-blocking
 * version only fed when 8 KB was free; with one 4608-byte MP3 frame per
 * 10 ms pass the ring slowly drained and underflowed every few seconds
 * on the Pentium 1. */
static void feed(void)
{
	unsigned int n, i;
	int got;
	unsigned int outn;

	if (!playing || !have_file || !out_open)
		return;
	got = afile_read(&af, obuf, CHUNK);
	if (got <= 0) {
		playing = 0;
		pos = af.total_frames;
		set_status("End of file", 0);
		ngui_invalidate(&ui);
		return;
	}
	if (af.rate != rs_src) {
		/* An MP3 frame changed the rate: reopen. */
		close_stream();
		if (open_device(af.rate) != 0) {
			playing = 0;
			set_status("Audio device lost", 1);
			return;
		}
	}
	n = (unsigned int)got;
	if (af.rate == (unsigned int)out_rate) {
		for (i = 0; i < n; i++) {
			obuf[i * 2] = obuf[i * af.channels];
			obuf[i * 2 + 1] = af.channels > 1
				? obuf[i * af.channels + 1]
				: obuf[i * af.channels];
		}
		if (u_syscall2(SYS_AUDIO_WRITE, (int)obuf,
			       (int)(n * 4)) < 0) {
			playing = 0;
			set_status("Audio write failed", 1);
			return;
		}
		outn = n;
	} else {
		/* Linear resample to the device rate; read from obuf and
		 * write rbuf, the two must not alias. */
		unsigned int o = 0;

		if (!rs_have) {
			rs_pl = obuf[0];
			rs_pr = af.channels > 1 ? obuf[1] : obuf[0];
			rs_have = 1;
			rbuf[0] = rs_pl;
			rbuf[1] = rs_pr;
			o = 1;
		}
		for (i = 0; i < n && o < RMAX; i++) {
			short l = obuf[i * af.channels];
			short r = af.channels > 1
				? obuf[i * af.channels + 1] : l;

			while (rs_acc < 65536 && o < RMAX) {
				unsigned int f = rs_acc;
				long long dl = (long long)l - rs_pl;
				long long dr = (long long)r - rs_pr;

				rbuf[o * 2] = (short)(rs_pl +
					(int)((dl * f) >> 16));
				rbuf[o * 2 + 1] = (short)(rs_pr +
					(int)((dr * f) >> 16));
				o++;
				rs_acc += rs_step;
			}
			rs_acc -= 65536;
			rs_pl = l;
			rs_pr = r;
		}
		outn = o;
		if (u_syscall2(SYS_AUDIO_WRITE, (int)rbuf,
			       (int)(outn * 4)) < 0) {
			playing = 0;
			set_status("Audio write failed", 1);
			return;
		}
	}
	(void)outn;
	pos += n;
}

/* ---- drawing ---- */

static void draw(void)
{
	struct ngui_rect r;
	char buf[64], t[16], t2[16];
	int w = ui.w, h = ui.h;
	int x = 16, y = 14;
	unsigned int at = have_file ? played_frames() / af.rate : 0;
	unsigned int total = total_sec();

	ngui_fill_rect(&ui, (struct ngui_rect){ 0, 0, w, h }, ui.theme.bg);

	ngui_text_px(&ui, x, y, "Audio player", 12, ui.theme.text_dim, 13, 1,
		     0, 0);
	y += 20;
	ngui_text_ellipsis_utf8(&ui, (struct ngui_rect){ x, y, w - 32, 22 },
				x, y, (have_file || loading) ? title : "No file open",
				ui.theme.text);
	y += 28;

	r = (struct ngui_rect){ x, y, 90, 28 };
	if (ngui_button(&ui, ID_OPEN, r, "Open..."))
		ngui_file_dialog_open(&fd, NGUI_FILE_OPEN,
				      have_file ? path : "/data", "", 0x4000);
	r.x += 98;
	r.w = 36;
	if (ngui_icon_button(&ui, ID_SEEK_BACK, r, NGUI_ICON_CHEVRON_LEFT))
		seek_rel(-5);
	r.x += 42;
	r.w = 46;
	if (ngui_icon_button(&ui, ID_PLAY, r,
			     playing ? NGUI_ICON_PAUSE : NGUI_ICON_PLAY))
		toggle_play();
	r.x += 52;
	r.w = 36;
	if (ngui_icon_button(&ui, ID_SEEK_FWD, r, NGUI_ICON_CHEVRON_RIGHT))
		seek_rel(5);
	r.x += 42;
	r.w = 36;
	if (ngui_icon_button(&ui, ID_STOP, r, NGUI_ICON_MEDIA_STOP))
		stop_play();
	y += 40;

	put_time(t, at);
	put_time(t2, total);
	strcpy(buf, t);
	strcat(buf, " / ");
	strcat(buf, t2);
	ngui_text_px(&ui, x, y, buf, (unsigned int)strlen(buf), ui.theme.text_dim,
		     13, 0, 0, 0);
	y += 18;

	{
		int v = seek_set ? (int)seek_pending : (int)at;

		r = (struct ngui_rect){ x, y, w - 32, 16 };
		if (!total)
			v = 0;
		if (ngui_slider(&ui, ID_SEEK, &seek_slider, r, &v, 0,
				total ? (int)total : 1)) {
			seek_pending = (unsigned int)v;
			seek_set = 1;
			seek_ms = u_ticks_ms();
		}
	}
	y += 30;

	if (volume_ok) {
		int v = volume;

		ngui_icon(&ui, (struct ngui_rect){ x, y, 16, 16 },
			  NGUI_ICON_VOLUME, ui.theme.text);
		ngui_text_px(&ui, x + 22, y, "Volume", 6, ui.theme.text, 13, 0,
			     0, 0);
		{
			char vb[8], *p = vb;

			p = vb;
			put_num(p, (unsigned int)volume);
			p += strlen(vb);
			*p++ = '%';
			*p = '\0';
			ngui_text_px(&ui, x + w - 32 - (int)ngui_text_width_ui(&ui, vb),
				     y, vb, (unsigned int)strlen(vb),
				     ui.theme.text_dim, 13, 0, 0, 0);
		}
		y += 20;
		r = (struct ngui_rect){ x, y, w - 32, 16 };
		if (ngui_slider(&ui, ID_VOL, &vol_slider, r, &v, 0, 100)) {
			int got = u_syscall3(SYS_AUDIO_CTL, SYS_AUDIO_VOLUME,
					     v, 0);

			volume = got >= 0 ? got : v;
		}
		y += 26;
	}

	if (status[0] && status_until &&
	    (int)(u_ticks_ms() - status_until) < 0)
		ngui_text_utf8(&ui, x, y, status,
			       status_err ? ui.theme.error : ui.theme.text_dim);
}

/* ---- main loop ---- */

static void run_dialogs(void)
{
	if (!fd.active)
		return;
	switch (ngui_file_dialog(&ui, &fd)) {
	case NGUI_FILE_ACCEPTED:
		if (open_path(ngui_file_dialog_result(&fd)))
			ngui_file_dialog_close(&fd);
		else
			ngui_file_dialog_error(&fd, status[0] ? status :
					       "Cannot open that file");
		break;
	case NGUI_FILE_CANCELLED:
		ngui_file_dialog_close(&fd);
		break;
	}
}

void _start(const char *arg)
{
	struct win_info wi;
	struct sys_audio_info info;
	unsigned int progress_ms = 0;
	int quit = 0;

	if (u_win_create(PLAYER_W, PLAYER_H, "Player", &wi) != 0) {
		u_puts("player: no graphics window\n");
		u_exit(1);
	}
	ngui_init(&ui, (unsigned short *)wi.fb, (int)wi.width, (int)wi.height);
	ngui_font_attach(&ui);

	if (u_syscall2(SYS_AUDIO_CTL, SYS_AUDIO_INFO, (int)&info) > 0 &&
	    (info.caps & SYS_AUDIO_CAP_PCM16)) {
		volume_ok = 1;
		dev_ok = 1;
		volume = (int)info.volume;
	}
	fd.active = 0;
	status[0] = '\0';
	ngui_invalidate(&ui);

	if (arg && arg[0])
		open_path(arg);

	for (;;) {
		int want = ngui_begin(&ui);
		int k;

		/* Space toggles, S stops, Left/Right seek 5 s, Up/Down change
		 * the volume: playable without a pointer, and testable from
		 * the keyboard. */
		while ((k = ngui_key(&ui)) != 0) {
			if (k == NGUI_KEY_ESC) {
				quit = 1;
				break;
			}
			if (k == ' ') {
				toggle_play();
			} else if (k == 's' || k == 'S') {
				stop_play();
			} else if (k == NGUI_KEY_LEFT || k == NGUI_KEY_RIGHT) {
				seek_rel(k == NGUI_KEY_LEFT ? -5 : 5);
			} else if (k == NGUI_KEY_UP || k == NGUI_KEY_DOWN) {
				int v = volume + (k == NGUI_KEY_UP ? 5 : -5);

				if (v < 0)
					v = 0;
				if (v > 100)
					v = 100;
				volume = u_syscall3(SYS_AUDIO_CTL, SYS_AUDIO_VOLUME,
						    v, 0) >= 0 ? v : volume;
				ngui_invalidate(&ui);
			}
		}
		if (quit)
			break;
		if (want) {
			draw();
			if (!loading)
				feed();
		} else if (!loading) {
			feed();
		}
		if (seek_set && !(ui.buttons & 1) &&
		    u_ticks_ms() - seek_ms > 150) {
			do_seek(seek_pending);
			seek_set = 0;
		}
		ngui_end_ex(&ui, want);
		run_dialogs();
		if (loading) {
			load_step();
			continue;
		}
		if (status_until &&
		    (int)(u_ticks_ms() - status_until) >= 0) {
			status[0] = '\0';
			status_until = 0;
			ngui_invalidate(&ui);
		}
		/* The time/slider only advances once per second: redraw then
		 * instead of repainting the whole 560x300 window on every
		 * pass (the full redraw plus diff cost more than the decode
		 * time on the Pentium 1 and starved the audio feed). */
		if (playing && have_file) {
			unsigned int now = u_ticks_ms();

			if (!progress_ms || now - progress_ms >= 1000u) {
				progress_ms = now;
				ngui_invalidate(&ui);
			}
		} else {
			progress_ms = 0;
		}
		u_sleep_ms(10);
	}
	close_stream();
	if (have_file)
		afile_close(&af);
	free(file_data);
	ngui_font_detach(&ui);
	u_win_close();
	u_exit(0);
}
