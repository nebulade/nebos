/* play: PCM audio player (WAV and MP3).
 *
 *   play [-v N] [--stats] [--tone <hz> [secs]] <file>...
 *
 * One file plays at a time, in file order.  The PCM device (SYS_AUDIO_*,
 * see kernel/pcm.h) is opened at the file's own rate; both AC'97 codecs the
 * kernel drives support variable rate, so 44.1 kHz MP3s play without
 * resampling.  If the device reports another rate (a fixed 48 kHz codec),
 * a linear resampler converts.  Writes block while the kernel ring is full,
 * which paces the decoder to real time.
 *
 * MP3 decoding is the vendored minimp3 (third_party/minimp3, CC0).  WAV is
 * RIFF PCM (8/16-bit, mono/stereo).  The file is read whole (libc stdio)
 * into the libc heap, so a file is capped by that whole-file read.
 *
 * The stereo stream is owned by this process: Ctrl-C or closing the window
 * kills it and the reaper stops the DMA. */

#include "ucmd_lib.h"

#include <stdlib.h>
#include <string.h>

#include "minimp3.h"

static int out_rate;
static int out_open;
static int verbose = 1;
static int stats;

/* ---- device ---- */

static int audio_start(unsigned int rate)
{
	int got;

	if (out_open)
		u_syscall3(SYS_AUDIO_CTL, SYS_AUDIO_CLOSE, 0, 0);
	out_open = 0;
	got = u_syscall3(SYS_AUDIO_CTL, SYS_AUDIO_OPEN, (int)rate, 0);
	if (got < 0) {
		u_puts("play: no PCM device");
		if (got == SYS_AUDIO_EBUSY)
			u_puts(" (busy)");
		u_puts("\n");
		return got;
	}
	out_rate = got;
	out_open = 1;
	return got;
}

static int audio_write(const void *buf, int len)
{
	int r = u_syscall3(SYS_AUDIO_WRITE, (int)buf, len, 0);

	if (r < 0) {
		u_puts("play: device write failed\n");
		return r;
	}
	return r;
}

/* Wait until the kernel ring has played everything queued, so stopping the
 * stream does not cut the tail of a short file. */
static void audio_drain(void)
{
	struct sys_audio_info info;
	unsigned int t0 = u_ticks_ms();

	for (;;) {
		if (u_syscall2(SYS_AUDIO_CTL, SYS_AUDIO_INFO, (int)&info) <= 0)
			return;
		/* Stop once less than one period is left: the kernel flushes
		 * that tail, and waiting for exactly zero would let the pump
		 * see an empty ring and count it as an underrun. */
		if (info.queued < info.period)
			return;
		if (u_ticks_ms() - t0 > 120000)
			return;
		u_sleep_ms(10);
	}
}

/* ---- output stage: stereo S16, resampling when the device rate differs ---- */

static short obuf[2048 * 2];
static unsigned ocount;
static unsigned long long out_frames;

static void flush_out(void)
{
	if (!ocount)
		return;
	audio_write(obuf, (int)(ocount * 4));
	out_frames += ocount;
	ocount = 0;
}

static void out_frame(short l, short r)
{
	obuf[ocount * 2] = l;
	obuf[ocount * 2 + 1] = r;
	if (++ocount == 2048)
		flush_out();
}

/* Resampler state: position between the previous and the current input
 * frame, in 16.16 fixed point. */
static unsigned int rs_acc;      /* 0..65535 between prev and cur */
static unsigned int rs_step;
static short rs_pl, rs_pr;
static int rs_have;

static void rs_begin(unsigned int src, unsigned int dst)
{
	rs_acc = 0;
	rs_step = (unsigned int)(((unsigned long long)src << 16) / dst);
	rs_have = 0;
}

/* Feed one source frame; emits every output sample that falls before the
 * next source frame. */
static void rs_frame(short l, short r)
{
	if (!rs_have) {
		rs_pl = l;
		rs_pr = r;
		rs_have = 1;
		out_frame(l, r);
		rs_acc = rs_step;
		return;
	}
	while (rs_acc < 65536) {
		unsigned int f = rs_acc;
		/* 64-bit product: a full-scale 16-bit step times f overflows a
		 * signed 32-bit multiply and used to put spikes into the
		 * resampled stream (fixed-rate codecs only). */
		long long dl = (long long)l - rs_pl;
		long long dr = (long long)r - rs_pr;
		short il = (short)(rs_pl + (int)((dl * f) >> 16));
		short ir = (short)(rs_pr + (int)((dr * f) >> 16));

		out_frame(il, ir);
		rs_acc += rs_step;
	}
	rs_acc -= 65536;
	rs_pl = l;
	rs_pr = r;
}

static void emit(short l, short r, unsigned int src_rate)
{
	if ((unsigned int)out_rate == src_rate)
		out_frame(l, r);
	else
		rs_frame(l, r);
}

/* ---- WAV ---- */

static unsigned int rd32(const unsigned char *p)
{
	return (unsigned int)p[0] | ((unsigned int)p[1] << 8) |
	       ((unsigned int)p[2] << 16) | ((unsigned int)p[3] << 24);
}

static unsigned int rd16(const unsigned char *p)
{
	return (unsigned int)p[0] | ((unsigned int)p[1] << 8);
}

static int play_wav(const unsigned char *data, unsigned int len, const char *name)
{
	unsigned int pos, channels, rate, bits, i;
	const unsigned char *pcm = 0;
	unsigned int pcm_len = 0;
	unsigned int t0, frames = 0;

	if (len < 12 || memcmp(data, "RIFF", 4) || memcmp(data + 8, "WAVE", 4)) {
		u_puts("play: not a WAV file\n");
		return -1;
	}
	pos = 12;
	channels = rate = bits = 0;
	while (pos + 8 <= len) {
		unsigned int id = rd32(data + pos);
		unsigned int sz = rd32(data + pos + 4);
		const unsigned char *body = data + pos + 8;

		if (pos + 8 + sz > len)
			sz = len - pos - 8;
		if (id == 0x20746d66 /* "fmt " */ && sz >= 16) {
			channels = rd16(body + 2);
			rate = rd32(body + 4);
			bits = rd16(body + 14);
			if (rd16(body) != 1) {
				u_puts("play: only PCM WAV is supported\n");
				return -1;
			}
		} else if (id == 0x61746164 /* "data" */) {
			pcm = body;
			pcm_len = sz;
		}
		pos += 8 + sz + (sz & 1);
	}
	if (!pcm || !channels || !rate || (bits != 8 && bits != 16)) {
		u_puts("play: unsupported WAV layout\n");
		return -1;
	}
	if (audio_start(rate) < 0)
		return -1;
	rs_begin(rate, (unsigned int)out_rate);
	if (verbose) {
		u_puts("play: ");
		u_puts(name);
		u_puts(" WAV ");
		u_putdec(rate);
		u_puts(" Hz ");
		u_puts(channels > 1 ? "stereo" : "mono");
		u_puts(" ");
		u_putdec(bits);
		u_puts("-bit\n");
	}

	t0 = u_ticks_ms();
	for (i = 0; i + channels * (bits / 8) <= pcm_len; i += channels * (bits / 8)) {
		short l, r;

		if (bits == 8) {
			l = (short)(((int)pcm[i] - 128) << 8);
			r = channels > 1 ? (short)(((int)pcm[i + 1] - 128) << 8) : l;
		} else {
			l = (short)(int16_t)(pcm[i] | (pcm[i + 1] << 8));
			r = channels > 1
				? (short)(int16_t)(pcm[i + 2] | (pcm[i + 3] << 8))
				: l;
		}
		emit(l, r, rate);
		frames++;
		if ((frames & 0x3FFF) == 0 && u_ticks_ms() - t0 > 1000 && verbose) {
			u_puts("play: ");
			u_putdec((unsigned int)((unsigned long long)frames * 1000 /
						rate));
			u_puts(" ms\n");
			t0 = u_ticks_ms();
		}
	}
	flush_out();
	audio_drain();
	u_syscall3(SYS_AUDIO_CTL, SYS_AUDIO_STOP, 0, 0);
	u_syscall3(SYS_AUDIO_CTL, SYS_AUDIO_CLOSE, 0, 0);
	return 0;
}

/* ---- MP3 ---- */

static int play_mp3(const unsigned char *data, unsigned int len, const char *name)
{
	mp3dec_t dec;
	mp3dec_frame_info_t info;
	static mp3d_sample_t frame[MINIMP3_MAX_SAMPLES_PER_FRAME];
	unsigned int pos = 0, frames = 0, opened = 0;
	unsigned int t0 = u_ticks_ms(), decode_ms = 0;

	mp3dec_init(&dec);
	if (verbose)
		u_puts("play: ");
	if (verbose)
		u_puts(name);
	if (verbose)
		u_puts(" MP3\n");

	while (pos + 4 <= len) {
		unsigned int t1 = u_ticks_ms();
		int n = mp3dec_decode_frame(&dec, data + pos, (int)(len - pos),
					    frame, &info);
		unsigned int i;

		decode_ms += u_ticks_ms() - t1;
		if (!info.frame_bytes)
			break;
		pos += (unsigned int)info.frame_bytes;
		if (!n)
			continue;               /* ID3/tag or a resync */
		if (!opened || (unsigned int)out_rate != (unsigned int)info.hz) {
			if (audio_start((unsigned int)info.hz) < 0)
				return -1;
			rs_begin((unsigned int)info.hz, (unsigned int)out_rate);
			opened = 1;
			if (verbose) {
				u_puts("play: ");
				u_putdec((unsigned int)info.hz);
				u_puts(" Hz ");
				u_puts(info.channels > 1 ? "stereo" : "mono");
				u_puts(" ");
				u_putdec((unsigned int)info.bitrate_kbps);
				u_puts(" kb/s\n");
			}
		}
		for (i = 0; i < (unsigned int)n; i++) {
			short l = frame[i * info.channels];
			short r = info.channels > 1 ? frame[i * info.channels + 1] : l;

			emit(l, r, (unsigned int)info.hz);
		}
		frames += (unsigned int)n;
		if (verbose && u_ticks_ms() - t0 > 5000) {
			u_puts("play: ");
			u_putdec((unsigned int)((unsigned long long)frames * 1000 /
						info.hz));
			u_puts(" ms played\n");
			t0 = u_ticks_ms();
		}
	}
	flush_out();
	audio_drain();
	if (stats) {
		struct sys_audio_info info;
		unsigned int wall = u_ticks_ms() - t0;

		u_puts("play: decoded ");
		u_putdec((unsigned int)((unsigned long long)frames * 1000 /
					(out_rate ? out_rate : 48000)));
		u_puts(" ms, decode ");
		u_putdec(decode_ms);
		u_puts(" ms, wall ");
		u_putdec(wall);
		u_puts(" ms");
		if (u_syscall2(SYS_AUDIO_CTL, SYS_AUDIO_INFO, (int)&info) > 0) {
			u_puts(", underruns ");
			u_putdec(info.underruns);
		}
		u_puts("\n");
	}
	u_syscall3(SYS_AUDIO_CTL, SYS_AUDIO_STOP, 0, 0);
	u_syscall3(SYS_AUDIO_CTL, SYS_AUDIO_CLOSE, 0, 0);
	return pos ? 0 : -1;
}

/* ---- file loading and dispatch ---- */

/* A file is read whole into one heap buffer (the libc FILE layer caps at
 * 4 MB, which a normal MP3 exceeds; SYS_READ_FILE here has no such limit and
 * needs only one copy).  The ring is 128 KiB and the heap 128 MB, so the cap
 * below is about leaving room for the decoder, not the kernel. */
#define PLAY_FILE_MAX (64u * 1024u * 1024u)

static void put_size(unsigned int n)
{
	if (n >= 1024u * 1024u) {
		u_putdec(n / (1024u * 1024u));
		u_puts(" MB");
	} else if (n >= 1024u) {
		u_putdec(n / 1024u);
		u_puts(" KB");
	} else {
		u_putdec(n);
		u_puts(" bytes");
	}
}

static unsigned char *load_file(const char *path, unsigned int *len_out)
{
	struct sys_stat st;
	unsigned char *buf;
	int r;

	if (u_stat(path, &st) != 0) {
		u_puts("play: ");
		u_puts(path);
		u_puts(": not found\n");
		return 0;
	}
	if (st.is_dir) {
		u_puts("play: ");
		u_puts(path);
		u_puts(": is a directory\n");
		return 0;
	}
	if (st.size > PLAY_FILE_MAX) {
		u_puts("play: ");
		u_puts(path);
		u_puts(": too large (");
		put_size(st.size);
		u_puts(", limit 64 MB)\n");
		return 0;
	}
	if (!st.size) {
		u_puts("play: ");
		u_puts(path);
		u_puts(": empty file\n");
		return 0;
	}
	buf = (unsigned char *)malloc(st.size);
	if (!buf) {
		u_puts("play: ");
		u_puts(path);
		u_puts(": out of memory for ");
		put_size(st.size);
		u_puts("\n");
		return 0;
	}
	r = u_read_file(path, buf, st.size);
	if (r < 0 || (unsigned int)r != st.size) {
		u_puts("play: ");
		u_puts(path);
		u_puts(": read failed\n");
		free(buf);
		return 0;
	}
	*len_out = st.size;
	return buf;
}

static int looks_mp3(const unsigned char *d, unsigned int n)
{
	unsigned int i;

	if (n < 4)
		return 0;
	if (d[0] == 'I' && d[1] == 'D' && d[2] == '3')
		return 1;
	for (i = 0; i + 1 < n && i < 4096; i++)
		if (d[i] == 0xFF && (d[i + 1] & 0xE0) == 0xE0)
			return 1;
	return 0;
}

static int play_file(const char *path)
{
	unsigned int len = 0;
	unsigned char *data = load_file(path, &len);
	int r;

	if (!data)
		return -1;
	if (len >= 12 && !memcmp(data, "RIFF", 4))
		r = play_wav(data, len, path);
	else if (looks_mp3(data, len))
		r = play_mp3(data, len, path);
	else {
		u_puts("play: unknown format (WAV or MP3)\n");
		r = -1;
	}
	free(data);
	return r;
}

static void usage(void)
{
	u_puts("usage: play [-v N] [--stats] [--tone <hz> [secs]] <file>...\n");
}

static int parse_dec(const char **pp, unsigned int *out)
{
	const char *p = *pp;
	unsigned int v = 0, any = 0;

	while (*p == ' ')
		p++;
	while (*p >= '0' && *p <= '9') {
		v = v * 10 + (unsigned int)(*p++ - '0');
		any = 1;
	}
	*pp = p;
	*out = v;
	return any;
}

void _start(const char *arg)
{
	const char *p = arg ? arg : "";
	int played = 0, failed = 0;
	struct sys_audio_info info;

	while (*p == ' ')
		p++;
	while (*p == '-' && p[1] == '-') {
		if (!strncmp(p, "--stats", 7)) {
			stats = 1;
			p += 7;
		} else if (!strncmp(p, "--tone", 6)) {
			unsigned int hz = 440, secs = 1;
			struct sys_audio_tone tone;

			p += 6;
			if (!parse_dec(&p, &hz))
				hz = 440;
			parse_dec(&p, &secs);
			tone.hz = hz;
			tone.ms = secs * 1000u;
			if (u_syscall3(SYS_AUDIO_CTL, SYS_AUDIO_TONE,
				       (int)&tone, 0) < 0) {
				u_puts("play: tone failed\n");
				u_exit(1);
			}
			u_exit(0);
		} else if (!strncmp(p, "--volume", 8)) {
			unsigned int v = 80;

			p += 8;
			parse_dec(&p, &v);
			u_syscall3(SYS_AUDIO_CTL, SYS_AUDIO_VOLUME, (int)v, 0);
		} else if (!strncmp(p, "--help", 6)) {
			usage();
			u_exit(0);
		} else {
			usage();
			u_exit(0);
		}
		while (*p == ' ')
			p++;
	}
	if (!*p) {
		if (u_syscall2(SYS_AUDIO_CTL, SYS_AUDIO_INFO, (int)&info) > 0 &&
		    (info.caps & SYS_AUDIO_CAP_PCM16)) {
			u_puts("play: ");
			u_puts(info.name);
			u_puts(" ");
			u_putdec(info.rate);
			u_puts(" Hz ring ");
			u_putdec(info.ring);
			u_puts("\n");
		} else {
			u_puts("play: no PCM device on this machine\n");
		}
		usage();
		u_exit(0);
	}
	while (*p) {
		char path[256];
		unsigned int i = 0;

		while (*p == ' ' || *p == '\t')
			p++;
		if (!*p)
			break;
		while (*p && *p != ' ' && i + 1 < sizeof(path))
			path[i++] = *p++;
		path[i] = '\0';
		if (play_file(path) == 0)
			played++;
		else
			failed++;
	}
	if (played && verbose && failed)
		u_puts("play: some files failed\n");
	u_exit(played ? 0 : 1);
}
