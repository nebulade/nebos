/* PCM playback core: one ring, one stream, polled.
 *
 * The ring is AUDIO_PERIODS x AUDIO_PERIOD_BYTES of lowmem; a backend's
 * descriptor list walks it from offset 0 while writers keep `fill` bytes
 * queued.  The kworker calls pcm_poll() every 2 ms, which turns the backend's
 * byte position into consumed bytes, stops the DMA on an underrun, and wakes
 * blocked writers.  A killed owner stops playback (pcm_reap). */
#ifndef PCM_H
#define PCM_H

struct sys_audio_info;
struct sys_audio_tone;

/* Fill in the device description; 1 when a device is present. */
int  pcm_info(struct sys_audio_info *out);

/* Take the stream for `pid` at `rate` Hz; returns the achieved rate or a
 * negative SYS_* error (SYS_AUDIO_EBUSY when another process owns it). */
int  pcm_open(unsigned int pid, unsigned int rate);
void pcm_close(unsigned int pid);
void pcm_reap(unsigned int pid);

/* Queue S16LE stereo frames, blocking while the ring is full.  Returns the
 * bytes accepted, or SYS_ENODEV when the backend has no PCM path. */
int  pcm_write_user(unsigned int pid, const void *buf, unsigned int len);

/* The ring allocated by audio.c (lowmem physical address). */
void pcm_set_ring(unsigned int phys);

/* 0..100; returns the applied value. */
int  pcm_volume(int pct);

/* Flush the ring and stop (owner only). */
int  pcm_stop(unsigned int pid);

/* Synthesised sine, blocking until it has been played; also drives the
 * tone-only PC speaker backend. */
int  pcm_tone(unsigned int pid, unsigned int hz, unsigned int ms);

/* Called from the kworker. */
void pcm_poll(void);

/* Stop the DMA for a kexec. */
void pcm_shutdown(void);

#endif
