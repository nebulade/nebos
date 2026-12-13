/* Host test for the browser's audio engine (user/apps/browser/browser_audio.c)
 * over a fake kernel PCM ring and a fake millisecond clock: header parse,
 * duration, seeking, decode pacing and end-of-stream, without a sound card.
 *
 * The fake ring reports the byte counters the kernel's pcm.c reports, so the
 * engine's position accounting (played bytes at the device rate) is exercised
 * the same way as on a board. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ucmd_lib.h"
#include "browser_audio.h"

#define RING_BYTES   (128u * 1024u)
#define PERIOD_BYTES 4096u

static unsigned int now_ms;
static unsigned int fill;        /* bytes queued in the fake ring */
static unsigned int played;      /* bytes consumed by the "hardware" */
static unsigned int written;     /* bytes accepted */
static int is_open;
static unsigned int rate = 44100;

static int failures;

#define CHECK(cond, what) do { \
	if (!(cond)) { \
		printf("FAIL: %s\n", what); \
		failures++; \
	} \
} while (0)

int u_syscall0(int num)
{
	if (num == SYS_GET_TICKS_MS)
		return (int)now_ms;
	return -1;
}

int u_syscall1(int num, int a1)
{
	if (num == SYS_SLEEP_MS) {
		unsigned int ms = (unsigned int)a1;
		unsigned int bytes;

		now_ms += ms;
		if (is_open) {
			bytes = rate * 4 * ms / 1000;
			if (bytes > fill)
				bytes = fill;
			fill -= bytes;
			played += bytes;
		}
		return 0;
	}
	return -1;
}

int u_syscall2(int num, int a1, int a2)
{
	if (num == SYS_AUDIO_CTL) {
		struct sys_audio_info *info = (struct sys_audio_info *)a2;

		switch (a1) {
		case SYS_AUDIO_INFO:
			memset(info, 0, sizeof(*info));
			info->caps = SYS_AUDIO_CAP_PCM16;
			info->rate = rate;
			info->channels = 2;
			info->volume = 80;
			info->ring = RING_BYTES;
			info->period = PERIOD_BYTES;
			info->played = played;
			info->queued = fill;
			return 1;
		case SYS_AUDIO_STOP:
			fill = 0;
			return 0;
		}
		return -1;
	}
	return -1;
}

int u_syscall3(int num, int a1, int a2, int a3)
{
	(void)a3;
	if (num == SYS_AUDIO_CTL) {
		switch (a1) {
		case SYS_AUDIO_OPEN:
			is_open = 1;
			fill = 0;
			played = 0;
			written = 0;
			rate = a2 > 0 ? (unsigned int)a2 : 48000;
			return (int)rate;
		case SYS_AUDIO_CLOSE:
			is_open = 0;
			return 0;
		}
		return -1;
	}
	if (num == SYS_AUDIO_WRITE) {
		if (!is_open)
			return SYS_AUDIO_EBUSY;
		if (fill + (unsigned int)a2 > RING_BYTES) {
			printf("FAIL: ring overflow\n");
			failures++;
			return -1;
		}
		fill += (unsigned int)a2;
		written += (unsigned int)a2;
		return a2;
	}
	return -1;
}

static unsigned char *slurp(const char *path, unsigned int *len)
{
	FILE *f = fopen(path, "rb");
	unsigned char *b;
	long sz;

	if (!f) {
		printf("FAIL: cannot open %s\n", path);
		failures++;
		return 0;
	}
	fseek(f, 0, SEEK_END);
	sz = ftell(f);
	fseek(f, 0, SEEK_SET);
	b = (unsigned char *)malloc((size_t)sz);
	if (fread(b, 1, (size_t)sz, f) != (size_t)sz) {
		free(b);
		fclose(f);
		printf("FAIL: cannot read %s\n", path);
		failures++;
		return 0;
	}
	fclose(f);
	*len = (unsigned int)sz;
	return b;
}

/* Load, check the metadata, optionally seek, play to the end. */
static void run(const char *path, const char *type, unsigned int want_chan,
		unsigned int want_dur, unsigned int at_least_dur,
		unsigned int seek_ms)
{
	unsigned int len = 0, t0, guard;
	unsigned char *data = slurp(path, &len);
	struct ba_info in;

	if (!data)
		return;
	now_ms = 0;
	CHECK(ba_load(7, data, len, 0) == 0, path);
	ba_state(7, &in);
	CHECK(in.loaded, "loaded flag");
	CHECK(in.type && !strcmp(in.type, type), "format");
	CHECK(in.channels == want_chan, "channels");
	CHECK(in.dur_ms >= at_least_dur && in.dur_ms <= want_dur, "duration");
	if (seek_ms) {
		CHECK(ba_seek(7, seek_ms) == 0, "seek");
		ba_state(7, &in);
		CHECK(in.pos_ms + 5 >= seek_ms && in.pos_ms <= seek_ms + 5,
		      "seek position");
	}
	CHECK(ba_play(7) == 0, "play");
	t0 = now_ms;
	guard = 0;
	while (guard++ < 100000) {
		ba_state(7, &in);
		if (in.ended)
			break;
		ba_pump();
		u_sleep_ms(10);
	}
	CHECK(in.ended, "ended");
	CHECK(in.pos_ms + 20 >= in.dur_ms, "end position");
	if (seek_ms)
		CHECK(now_ms - t0 + 100 >= in.dur_ms - seek_ms,
		      "played the tail after seek");
	CHECK(written > 0, "wrote audio");
	ba_stop();
	CHECK(ba_node() == 0, "stop clears the track");
}

int main(void)
{
	unsigned char junk[64];
	struct ba_info in;

	memset(junk, 0x5A, sizeof(junk));
	ba_init();
	CHECK(ba_pcm_present() == 1, "pcm present");

	run("testdata/audio/tone660.wav", "WAV", 1, 1000, 990, 0);
	run("testdata/audio/tone440.mp3", "MP3", 2, 3100, 2900, 0);
	run("testdata/audio/tone440.mp3", "MP3", 2, 3100, 2900, 1500);

	CHECK(ba_load(9, (unsigned char *)malloc(sizeof(junk)), sizeof(junk),
		      0) == -1, "rejects junk");
	ba_state(9, &in);
	CHECK(!in.loaded, "junk is not loaded");

	printf("%s (%d failure%s)\n", failures ? "browser_audio_test: FAILED" :
	       "browser_audio_test: ok", failures, failures == 1 ? "" : "s");
	return failures ? 1 : 0;
}
