/* Audio playback backends: AC'97 (VIA DXS and Intel NABM controllers) and
 * the PC speaker, behind one PCM device.
 *
 * Everything is polled, like the rest of the kernel: the PCM core owns a
 * page-allocated ring of AUDIO_PERIODS x AUDIO_PERIOD_BYTES, a backend builds
 * its descriptor list over it, and the kworker's pcm_poll() keeps the
 * hardware fed and wakes writers.  There are no interrupts and no mixer: one
 * stream plays at a time, 16-bit signed little-endian stereo.
 *
 * A backend's init() probes its hardware; prepare() points its descriptor
 * list at the ring and is called once.  pos() returns how far the hardware
 * has read into the ring (byte offset), which the core turns into a
 * monotonic byte count; limits() lets the Intel controller keep its
 * last-valid index ahead of the current one (the VIA DXS wraps its table by
 * itself and needs no update). */
#ifndef AUDIO_H
#define AUDIO_H

#define AUDIO_PERIODS       32
#define AUDIO_PERIOD_BYTES  4096
#define AUDIO_RING_BYTES    (AUDIO_PERIODS * AUDIO_PERIOD_BYTES)

/* caps: a real PCM device, or a tone-only backend (the PC speaker). */
#define AUDIO_CAP_PCM16     0x1
#define AUDIO_CAP_TONE      0x2

#define AUDIO_RATE_MIN      8000
#define AUDIO_RATE_MAX      48000
#define AUDIO_RATE_DEF      48000

struct audio_dev {
	const char *name;    /* driver name, e.g. "via8233" */
	const char *chip;    /* detected chip, e.g. "VT8237" */
	unsigned int caps;

	/* Probe + bring the hardware up.  0 = ready, -1 = absent. */
	int  (*init)(void);

	/* Point the descriptor list at the ring (lowmem physical address). */
	int  (*prepare)(unsigned int ring_phys);

	/* Program the codec/controller for `hz`; returns the achieved rate
	 * (0 when the request cannot be honoured). */
	int  (*set_rate)(unsigned int hz);

	/* Mixer volume, 0..100 (silent at 0). */
	void (*volume)(unsigned int pct);

	/* Start/stop the DMA engine.  start() is called with at least two
	 * periods buffered, always at ring offset 0; `periods` is how many of
	 * them hold audio (the controller halts at its valid-buffer limit). */
	int  (*start)(unsigned int periods);
	void (*stop)(void);

	/* Keep the controller's valid-buffer window ahead of the position;
	 * called from the poll with the current index and the number of
	 * filled periods.  May be NULL (the VIA DXS wraps by itself). */
	void (*limits)(unsigned int civ, unsigned int valid);

	/* Bytes the hardware has read within the ring (0..AUDIO_RING_BYTES-1).
	 * Stays put while stopped. */
	unsigned int (*pos)(void);

	/* Non-zero when the engine has run out of valid buffers and stopped
	 * (the Intel controller halts at LVI; the VIA DXS wraps its table and
	 * never does).  May be NULL. */
	int  (*halted)(void);

	/* Register/status dump for bring-up. */
	void (*dump)(void);
};

/* Probe every backend in preference order; called once at boot. */
void audio_init(void);

/* The backend that came up, or 0. */
struct audio_dev *audio_active(void);

/* Stop the DMA before a kexec jump (the ring pages are reused). */
void audio_shutdown(void);

#endif
