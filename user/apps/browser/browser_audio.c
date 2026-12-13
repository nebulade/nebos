/* Browser audio engine: WAV/MP3 decoding and PCM playback for <audio>
 * elements (see browser_audio.h).
 *
 * Decoding and seeking are the shared user/lib/audio/afile.c engine (the
 * same one `play` and the `player` app use); this file owns the PCM stream:
 * 16-bit stereo S16LE into the kernel ring, with the `play` command's 16.16
 * linear resampler when the codec rate differs from the rate the device
 * achieved.  The device is opened at the file's own rate first, so the AC'97
 * VRA codecs play 44.1 kHz MP3s without resampling.
 *
 * The pump is pull based: ba_pump() asks the kernel how much of the ring is
 * still queued and decodes only while there is room, so a playing page never
 * blocks the browser loop on SYS_AUDIO_WRITE. */

#include <stdlib.h>
#include <string.h>

#include "ucmd_lib.h"
#include "afile.h"
#include "browser_audio.h"

#define BA_OUT_FRAMES 8192       /* stereo frames per decoded chunk */
#define BA_TYPE_LEN 8

struct ba_track {
	unsigned int node;
	unsigned char *data;
	unsigned int len;
	struct afile f;
	int loop;
	unsigned int rate;       /* source sample rate */
	unsigned int channels;
	unsigned int dur_ms;
	int state;
	int loaded;
	int ended;
	int eof;
	int volume;
	int muted;
	char type[BA_TYPE_LEN];
	char err[64];
};

static struct ba_track tr;
static short obuf[BA_OUT_FRAMES * 2];
static short sbuf[AFILE_MAX_FRAME * 2];
static unsigned int ocount;      /* device frames in obuf */
static int dev_open;
static unsigned int out_rate;
static int have_pcm;
static int probed;

/* Position accounting: the kernel's `played` byte counter restarts at OPEN,
 * so a paused/seeked track keeps a base (milliseconds at that moment) and
 * the counter delta is added at the device rate. */
static unsigned int pos_base_ms;
static unsigned int played_base;

/* Resampler state: position between the previous and the current source
 * frame, 16.16 fixed point. */
static unsigned int rs_acc;
static unsigned int rs_step;
static short rs_pl, rs_pr;
static int rs_have;

/* Room for the worst case of one source frame: 8 kHz into 48 kHz is 6
 * output frames. */
#define BA_EMIT_ROOM 8

/* ---- helpers ---- */

static void set_error(const char *s)
{
	unsigned int i;

	for (i = 0; i + 1 < sizeof(tr.err) && s[i]; i++)
		tr.err[i] = s[i];
	tr.err[i] = '\0';
}

static void clear_error(void)
{
	tr.err[0] = '\0';
}

static void copy_type(const char *t)
{
	unsigned int i;

	for (i = 0; i + 1 < BA_TYPE_LEN && t[i]; i++)
		tr.type[i] = t[i];
	tr.type[i] = '\0';
}

/* ---- source decoder ---- */

static void rs_reset(void)
{
	rs_acc = 0;
	rs_have = 0;
	rs_pl = rs_pr = 0;
	if (tr.rate && out_rate)
		rs_step = (unsigned int)(((unsigned long long)tr.rate << 16) /
					 out_rate);
	else
		rs_step = 65536;
}

static void out_frame(short l, short r)
{
	obuf[ocount * 2] = l;
	obuf[ocount * 2 + 1] = r;
	ocount++;
}

static void volume_scale(short *l, short *r)
{
	int v = tr.volume;

	if (tr.muted)
		v = 0;
	if (v >= 100)
		return;
	*l = (short)((int)*l * v / 100);
	*r = (short)((int)*r * v / 100);
}

/* Feed one source frame; copies at matching rates, interpolates otherwise.
 * The caller guarantees BA_EMIT_ROOM free output frames. */
static void emit(short l, short r)
{
	if (tr.rate == out_rate) {
		out_frame(l, r);
		return;
	}
	if (!rs_have) {
		rs_pl = l;
		rs_pr = r;
		rs_have = 1;
		rs_step = (unsigned int)(((unsigned long long)tr.rate << 16) /
					 (out_rate ? out_rate : 1));
		out_frame(l, r);
		rs_acc = rs_step;
		return;
	}
	while (rs_acc < 65536 && ocount + 1 < BA_OUT_FRAMES) {
		unsigned int f = rs_acc;
		short il = (short)(rs_pl + (((int)l - rs_pl) * (int)f >> 16));
		short ir = (short)(rs_pr + (((int)r - rs_pr) * (int)f >> 16));

		out_frame(il, ir);
		rs_acc += rs_step;
	}
	rs_acc -= 65536;
	rs_pl = l;
	rs_pr = r;
}

/* Decode the next chunk into obuf (from empty).  Returns the device frames
 * produced, 0 at the end of the stream. */
static unsigned int decode_chunk(void)
{
	int n, i;

	ocount = 0;
	n = afile_read(&tr.f, sbuf, AFILE_MAX_FRAME);
	if (n <= 0)
		return 0;
	if (tr.f.rate != tr.rate) {
		tr.rate = tr.f.rate;
		rs_reset();
	}
	tr.channels = tr.f.channels;
	for (i = 0; i < n && ocount + BA_EMIT_ROOM < BA_OUT_FRAMES; i++) {
		short l = sbuf[i * (int)tr.channels];
		short r = tr.channels > 1 ?
			  sbuf[i * (int)tr.channels + 1] : l;

		volume_scale(&l, &r);
		emit(l, r);
	}
	return ocount;
}

/* ---- device ---- */

void ba_init(void)
{
	struct sys_audio_info info;

	if (probed)
		return;
	probed = 1;
	have_pcm = 0;
	if (u_syscall2(SYS_AUDIO_CTL, SYS_AUDIO_INFO, (int)&info) > 0 &&
	    (info.caps & SYS_AUDIO_CAP_PCM16))
		have_pcm = 1;
}

int ba_pcm_present(void)
{
	ba_init();
	return have_pcm;
}

static unsigned int played_now(void)
{
	struct sys_audio_info info;

	if (dev_open &&
	    u_syscall2(SYS_AUDIO_CTL, SYS_AUDIO_INFO, (int)&info) > 0)
		return info.played;
	return played_base;
}

static unsigned int pos_now(void)
{
	unsigned int bytes = played_now() - played_base;
	unsigned int rate = out_rate ? out_rate : 44100;
	unsigned int frames = bytes / 4;
	unsigned long long ms = (unsigned long long)frames * 1000u / rate +
				pos_base_ms;

	if (ms > 0x7FFFFFFFu)
		ms = 0x7FFFFFFF;
	if (tr.dur_ms && ms > tr.dur_ms)
		ms = tr.dur_ms;
	return (unsigned int)ms;
}

static int dev_start(void)
{
	int got;

	if (dev_open)
		return 0;
	got = u_syscall3(SYS_AUDIO_CTL, SYS_AUDIO_OPEN, (int)tr.rate, 0);
	if (got < 0) {
		set_error(got == SYS_AUDIO_EBUSY ? "Audio device busy" :
						  "No audio device");
		return -1;
	}
	out_rate = (unsigned int)got;
	dev_open = 1;
	played_base = played_now();
	rs_reset();
	return 0;
}

static void dev_stop(void)
{
	if (!dev_open)
		return;
	u_syscall3(SYS_AUDIO_CTL, SYS_AUDIO_STOP, 0, 0);
	u_syscall3(SYS_AUDIO_CTL, SYS_AUDIO_CLOSE, 0, 0);
	dev_open = 0;
	played_base = 0;
}

/* ---- public API ---- */

unsigned int ba_node(void)
{
	return tr.node;
}

int ba_loaded(unsigned int node)
{
	return node && tr.node == node && tr.loaded;
}

const char *ba_error(void)
{
	return tr.err[0] ? tr.err : 0;
}

void ba_clear_error(void)
{
	clear_error();
}

int ba_load(unsigned int node, unsigned char *data, unsigned int len, int loop)
{
	ba_stop();
	tr.node = node;
	tr.data = data;
	tr.len = len;
	tr.loop = loop ? 1 : 0;
	tr.volume = 100;
	tr.muted = 0;
	clear_error();
	if (afile_open(&tr.f, data, len) != 0) {
		set_error("Unsupported audio format");
		free(data);
		tr.data = 0;
		tr.len = 0;
		tr.state = BA_ERROR;
		tr.loaded = 0;
		return -1;
	}
	tr.rate = tr.f.rate;
	tr.channels = tr.f.channels;
	copy_type(tr.f.kind == AFILE_WAV ? "WAV" : "MP3");
	tr.dur_ms = tr.rate ? (unsigned int)
		((unsigned long long)tr.f.total_frames * 1000u / tr.rate) : 0;
	tr.state = BA_READY;
	tr.loaded = 1;
	return 0;
}

static void seek_source(unsigned int ms)
{
	unsigned long long frame = (unsigned long long)ms * tr.rate / 1000u;

	if (frame > tr.f.total_frames)
		frame = tr.f.total_frames;
	afile_seek(&tr.f, (unsigned int)frame);
	tr.eof = 0;
	rs_reset();
}

int ba_play(unsigned int node)
{
	if (!tr.loaded || tr.node != node)
		return -1;
	if (tr.state == BA_ENDED) {
		seek_source(0);
		pos_base_ms = 0;
		played_base = 0;
		tr.ended = 0;
	}
	if (tr.state == BA_PLAYING)
		return 0;
	if (!ba_pcm_present()) {
		set_error("No audio device");
		tr.state = BA_ERROR;
		return -1;
	}
	if (dev_start() != 0) {
		tr.state = BA_ERROR;
		return -1;
	}
	clear_error();
	tr.state = BA_PLAYING;
	tr.ended = 0;
	/* Prime the ring so the kernel starts the DMA and the position
	 * counter moves before this returns. */
	ba_pump();
	return 0;
}

void ba_pause(void)
{
	if (tr.state != BA_PLAYING)
		return;
	pos_base_ms = pos_now();
	dev_stop();
	tr.state = BA_PAUSED;
}

int ba_toggle(unsigned int node)
{
	if (!tr.loaded || tr.node != node)
		return 0;
	if (tr.state == BA_PLAYING) {
		ba_pause();
		return 0;
	}
	return ba_play(node) == 0 ? 1 : 0;
}

int ba_seek(unsigned int node, unsigned int ms)
{
	if (!tr.loaded || tr.node != node)
		return -1;
	if (tr.dur_ms && ms > tr.dur_ms)
		ms = tr.dur_ms;
	seek_source(ms);
	pos_base_ms = ms;
	tr.ended = 0;
	if (tr.state == BA_PLAYING) {
		if (dev_open) {
			struct sys_audio_info info;

			u_syscall3(SYS_AUDIO_CTL, SYS_AUDIO_STOP, 0, 0);
			if (u_syscall2(SYS_AUDIO_CTL, SYS_AUDIO_INFO,
				       (int)&info) > 0)
				played_base = info.played;
		}
		ba_pump();
	} else if (tr.state == BA_ENDED) {
		tr.state = BA_PAUSED;
	}
	return 0;
}

void ba_set_volume(unsigned int node, int vol, int muted)
{
	if (tr.node != node)
		return;
	if (vol >= 0) {
		if (vol > 100)
			vol = 100;
		tr.volume = vol;
	}
	if (muted >= 0)
		tr.muted = muted ? 1 : 0;
}

int ba_state(unsigned int node, struct ba_info *out)
{
	if (!out)
		return 0;
	memset(out, 0, sizeof(*out));
	out->paused = 1;
	out->volume = 100;
	if (!node || tr.node != node) {
		out->state = BA_IDLE;
		return 0;
	}
	out->state = tr.state;
	out->loaded = tr.loaded;
	out->paused = tr.state != BA_PLAYING;
	out->ended = tr.ended;
	out->volume = tr.volume;
	out->muted = tr.muted;
	out->dur_ms = tr.dur_ms;
	out->pos_ms = tr.state == BA_PLAYING ? pos_now() : pos_base_ms;
	out->rate = tr.rate;
	out->channels = tr.channels;
	out->type = tr.type;
	out->error = tr.err[0] ? tr.err : 0;
	return 1;
}

int ba_playing(void)
{
	return tr.state == BA_PLAYING;
}

void ba_pump(void)
{
	struct sys_audio_info info;

	if (tr.state != BA_PLAYING || !dev_open)
		return;
	if (u_syscall2(SYS_AUDIO_CTL, SYS_AUDIO_INFO, (int)&info) <= 0) {
		set_error("Audio device lost");
		dev_stop();
		tr.state = BA_ERROR;
		return;
	}
	{
		unsigned int target = info.ring / 2;
		int guard = 24;

		while (!tr.eof && info.queued < target && guard-- > 0) {
			unsigned int n = decode_chunk();
			int wr;

			if (!n) {
				tr.eof = 1;
				break;
			}
			wr = u_syscall3(SYS_AUDIO_WRITE, (int)obuf,
					(int)(n * 4), 0);
			if (wr < 0) {
				set_error(wr == SYS_AUDIO_EBUSY ?
					  "Audio device busy" :
					  "Audio playback failed");
				dev_stop();
				tr.state = BA_ERROR;
				return;
			}
			info.queued += (unsigned int)wr;
		}
	}
	if (tr.eof && info.queued < info.period) {
		/* Everything queued has been played. */
		if (tr.loop) {
			seek_source(0);
			pos_base_ms = 0;
			if (u_syscall2(SYS_AUDIO_CTL, SYS_AUDIO_INFO,
				       (int)&info) > 0)
				played_base = info.played;
			return;
		}
		pos_base_ms = tr.dur_ms ? tr.dur_ms : pos_now();
		dev_stop();
		tr.state = BA_ENDED;
		tr.ended = 1;
	}
}

void ba_stop(void)
{
	dev_stop();
	afile_close(&tr.f);
	if (tr.data)
		free(tr.data);
	memset(&tr, 0, sizeof(tr));
	ocount = 0;
	pos_base_ms = 0;
	played_base = 0;
	rs_reset();
}
