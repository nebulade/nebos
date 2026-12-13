/* Host test for the vendored minimp3 decoder and the `play` assumptions.
 *
 * Decodes testdata/audio/tone440.mp3 (3 s, 44.1 kHz joint stereo, 128 kb/s)
 * and checks the frame count, sample rate, channel count and an FNV-1a hash
 * of the decoded PCM.  A second run with a sine at a different rate checks
 * that the decoder follows `info.hz`, and the decode rate is printed for the
 * C3 real-time question.
 *
 * Build/run: make test-mp3   (host gcc, no NebOS objects)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "minimp3.h"

/* Expected values for testdata/audio/tone440.mp3 (lame -b 128, 3 s sine at
 * 440 Hz).  Regenerate only when the fixture itself changes. */
#define EXPECT_FRAMES   117
#define EXPECT_HZ       44100
#define EXPECT_CH       2
#define EXPECT_HASH     0x3cdaf6e7u

static unsigned int fnv1a(const void *p, size_t n, unsigned int h)
{
	const unsigned char *b = (const unsigned char *)p;
	size_t i;

	for (i = 0; i < n; i++) {
		h ^= b[i];
		h *= 16777619u;
	}
	return h;
}

int main(int argc, char **argv)
{
	const char *path = argc > 1 ? argv[1] : "testdata/audio/tone440.mp3";
	unsigned char *data;
	long sz;
	FILE *f;
	mp3dec_t dec;
	mp3dec_frame_info_t info;
	static mp3d_sample_t pcm[MINIMP3_MAX_SAMPLES_PER_FRAME];
	unsigned int pos = 0, frames = 0, samples = 0, hash = 2166136261u;
	int first_hz = 0, channels = 0, bad = 0;
	struct timespec t0, t1;
	double wall_ms, audio_ms;

	f = fopen(path, "rb");
	if (!f) {
		fprintf(stderr, "cannot open %s\n", path);
		return 2;
	}
	fseek(f, 0, SEEK_END);
	sz = ftell(f);
	rewind(f);
	data = (unsigned char *)malloc((size_t)sz);
	if (!data || fread(data, 1, (size_t)sz, f) != (size_t)sz) {
		fprintf(stderr, "short read\n");
		return 2;
	}
	fclose(f);

	clock_gettime(CLOCK_MONOTONIC, &t0);
	mp3dec_init(&dec);
	while (pos + 4 <= (unsigned int)sz) {
		int n = mp3dec_decode_frame(&dec, data + pos, (int)sz - (int)pos,
					    pcm, &info);

		if (!info.frame_bytes)
			break;
		pos += (unsigned int)info.frame_bytes;
		if (!n)
			continue;
		if (!first_hz) {
			first_hz = info.hz;
			channels = info.channels;
		}
		if (info.hz != first_hz || info.channels != channels) {
			fprintf(stderr, "format changed mid-stream: %d Hz %d ch\n",
				info.hz, info.channels);
			bad = 1;
		}
		frames++;
		samples += (unsigned int)n;
		hash = fnv1a(pcm, (size_t)n * (size_t)info.channels * sizeof(short),
			     hash);
	}
	clock_gettime(CLOCK_MONOTONIC, &t1);

	wall_ms = (t1.tv_sec - t0.tv_sec) * 1000.0 +
		  (t1.tv_nsec - t0.tv_nsec) / 1e6;
	audio_ms = first_hz ? (double)samples * 1000.0 / first_hz : 0;

	printf("%s: %u frames, %u samples, %d Hz, %d ch, hash %08x\n",
	       path, frames, samples, first_hz, channels, hash);
	printf("  audio %.0f ms decoded in %.1f ms (%.1fx real time)\n",
	       audio_ms, wall_ms, wall_ms > 0 ? audio_ms / wall_ms : 0);

	if (!frames || !samples) {
		fprintf(stderr, "FAIL: no audio decoded\n");
		return 1;
	}
	if (strstr(path, "tone440.mp3")) {
		if (frames != EXPECT_FRAMES) {
			fprintf(stderr, "FAIL: frames %u != %u\n", frames,
				EXPECT_FRAMES);
			bad = 1;
		}
		if (first_hz != EXPECT_HZ || channels != EXPECT_CH) {
			fprintf(stderr, "FAIL: %d Hz/%d ch != %d Hz/%d ch\n",
				first_hz, channels, EXPECT_HZ, EXPECT_CH);
			bad = 1;
		}
		if (EXPECT_HASH && hash != EXPECT_HASH) {
			fprintf(stderr, "FAIL: hash %08x != %08x\n", hash,
				EXPECT_HASH);
			bad = 1;
		}
	}
	if (bad)
		return 1;
	printf("PASS\n");
	return 0;
}
