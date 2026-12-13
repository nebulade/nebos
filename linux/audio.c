/* SDL3 audio backend for the Linux harness.
 *
 * The browser's audio engine talks to SYS_AUDIO_CTL / SYS_AUDIO_WRITE, which
 * on NebOS land in kernel/pcm.c.  Here they drive an SDL audio stream, so
 * browser-linux can actually play a page's <audio> on the host (dev only;
 * the target images are unaffected).  The stream's queued-byte count stands
 * in for the kernel ring, so the engine's pacing and position accounting
 * behave the same. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <SDL3/SDL.h>

#include "ucmd_lib.h"
#include "audio.h"

static SDL_AudioStream *stream;
static unsigned int srate = 48000;
static unsigned long long fed;
static int sdl_ready;
static int volume = 80;

static int ensure_sdl(void)
{
	if (sdl_ready)
		return 0;
	if (!SDL_InitSubSystem(SDL_INIT_AUDIO))
		return -1;
	sdl_ready = 1;
	return 0;
}

static int open_stream(unsigned int rate)
{
	SDL_AudioSpec spec;

	if (ensure_sdl() != 0)
		return -1;
	if (stream && rate == srate)
		return 0;
	if (stream) {
		SDL_DestroyAudioStream(stream);
		stream = 0;
	}
	SDL_zero(spec);
	spec.format = SDL_AUDIO_S16LE;
	spec.channels = 2;
	spec.freq = (int)(rate ? rate : 48000);
	stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK,
					   &spec, 0, 0);
	if (!stream)
		return -1;
	SDL_SetAudioStreamGain(stream, (float)volume / 100.0f);
	SDL_ResumeAudioStreamDevice(stream);
	srate = (unsigned int)spec.freq;
	fed = 0;
	return 0;
}

static void close_stream(void)
{
	if (stream)
		SDL_DestroyAudioStream(stream);
	stream = 0;
	fed = 0;
}

int linux_audio_ctl(int op, int arg, int unused)
{
	struct sys_audio_info *info =
		(struct sys_audio_info *)(uintptr_t)(unsigned int)arg;

	(void)unused;
	switch (op) {
	case SYS_AUDIO_INFO:
		if (!info)
			return -1;
		memset(info, 0, sizeof(*info));
		info->caps = SYS_AUDIO_CAP_PCM16;
		info->rate = srate;
		info->channels = 2;
		info->volume = (unsigned int)volume;
		info->ring = 128u * 1024u;
		info->period = 4096;
		info->queued = stream ?
			(unsigned int)SDL_GetAudioStreamQueued(stream) : 0;
		info->played = (unsigned int)(fed > info->queued ?
					      fed - info->queued : 0);
		snprintf(info->name, sizeof(info->name), "sdl");
		return 1;
	case SYS_AUDIO_OPEN:
	case SYS_AUDIO_SET_RATE:
		return open_stream((unsigned int)arg) == 0 ? (int)srate : -1;
	case SYS_AUDIO_VOLUME:
		if (arg < 0)
			arg = 0;
		if (arg > 100)
			arg = 100;
		volume = arg;
		if (stream)
			SDL_SetAudioStreamGain(stream, (float)volume / 100.0f);
		return volume;
	case SYS_AUDIO_STOP:
		if (stream)
			SDL_ClearAudioStream(stream);
		return 0;
	case SYS_AUDIO_CLOSE:
		close_stream();
		return 0;
	case SYS_AUDIO_TONE:
		return -1;
	}
	return SYS_EINVAL;
}

int linux_audio_write(const void *buf, int len)
{
	if (!stream || len <= 0)
		return -1;
	if (!SDL_PutAudioStreamData(stream, buf, len))
		return -1;
	fed += (unsigned long long)len;
	return len;
}
