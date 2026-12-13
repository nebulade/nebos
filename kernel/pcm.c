/* PCM playback core.
 *
 * One stream at a time, owned by the process that opened it.  The ring is a
 * page-allocated lowmem buffer of AUDIO_PERIODS x AUDIO_PERIOD_BYTES; writers
 * append 16-bit stereo frames and block while it is full, and pcm_poll()
 * (from the kworker, every 2 ms) turns the backend's byte position into
 * consumed bytes, keeps the controller's valid window ahead of it and stops
 * the DMA on an underrun.
 *
 * Everything happens at ring offset 0: a stream always starts with the
 * hardware at the beginning of the ring, and an underrun flushes the ring and
 * resets the write cursor.  The writer therefore never sees a position, only
 * a byte pipe. */

#include "audio.h"
#include "pcspk.h"
#include "pcm.h"
#include "process.h"
#include "sched.h"
#include "serial.h"
#include "syscall.h"
#include "timer.h"

#define PCM_START_PERIODS  8
#define PCM_DEBUG 0

static struct audio_dev *dev;
static unsigned int ring_phys;
static unsigned char *ring;

static unsigned int wr;          /* ring offset of the next write */
static unsigned int fill;        /* bytes queued but not played yet */
static unsigned int hw_off;      /* last backend byte position in the ring */
static unsigned int playing;
static unsigned int owner;       /* pid that opened the stream, 0 = free */
static unsigned int volume = 80;
static unsigned int rate = AUDIO_RATE_DEF;
static unsigned int underruns;
static unsigned long long played;   /* monotonic consumed bytes */
static struct wait_queue pcm_wq;

static void copy_bytes(void *dst, const void *src, unsigned int n)
{
	unsigned char *d = (unsigned char *)dst;
	const unsigned char *s = (const unsigned char *)src;
	unsigned int i;

	for (i = 0; i < n; i++)
		d[i] = s[i];
}

static void zero_bytes(void *dst, unsigned int n)
{
	unsigned char *d = (unsigned char *)dst;
	unsigned int i;

	for (i = 0; i < n; i++)
		d[i] = 0;
}

void pcm_set_ring(unsigned int phys)
{
	dev = audio_active();
	ring_phys = phys;
	ring = phys ? (unsigned char *)phys : 0;   /* lowmem: identity mapped */
	wait_queue_init(&pcm_wq);
	wr = fill = hw_off = 0;
	playing = 0;
	owner = 0;
	played = 0;
	underruns = 0;
}

/* Consume everything the hardware has read since the last poll. */
static void hw_update(void)
{
	unsigned int p, delta;

	p = dev->pos() & (AUDIO_RING_BYTES - 1);
	delta = (p - hw_off) & (AUDIO_RING_BYTES - 1);
	if (delta > fill)
		delta = fill;
	hw_off = p;
	fill -= delta;
	played += delta;
#if PCM_DEBUG
	{
		static unsigned int n;
		if (n < 12) {
			n++;
			serial_puts(SERIAL_COM1, "pcm: pos ");
			serial_puthex(SERIAL_COM1, p);
			serial_puts(SERIAL_COM1, " d ");
			serial_putdec(SERIAL_COM1, delta);
			serial_puts(SERIAL_COM1, " fill ");
			serial_putdec(SERIAL_COM1, fill);
			serial_putc(SERIAL_COM1, '\n');
		}
	}
#endif
}

static int start_stream(void)
{
	unsigned int periods = fill / AUDIO_PERIOD_BYTES;

	if (playing || !dev || periods < PCM_START_PERIODS)
		return -1;
	if (dev->start(periods) != 0)
		return -1;
#if PCM_DEBUG
	serial_puts(SERIAL_COM1, "pcm: started periods ");
	serial_putdec(SERIAL_COM1, periods);
	serial_puts(SERIAL_COM1, " fill ");
	serial_putdec(SERIAL_COM1, fill);
	serial_putc(SERIAL_COM1, '\n');
#endif
	playing = 1;
	hw_off = 0;
	return 0;
}

static void stop_stream(unsigned int flush)
{
	if (dev && playing)
		dev->stop();
	playing = 0;
	if (flush) {
		fill = 0;
		wr = 0;
	}
	hw_off = 0;
	wait_wake_all(&pcm_wq);
}

/* Append bytes to the ring, blocking while it is full. */
static int write_bytes(const void *buf, unsigned int len)
{
	const unsigned char *s = (const unsigned char *)buf;
	unsigned int done = 0;

	while (done < len) {
		unsigned int free = AUDIO_RING_BYTES - fill;
		unsigned int chunk;

		if (!free) {
			(void)start_stream();
			free = AUDIO_RING_BYTES - fill;
			if (!free) {
#if PCM_DEBUG
				{
					static unsigned int blk;
					if ((++blk % 64) == 0) {
						serial_puts(SERIAL_COM1, "pcm: writer blocked fill ");
						serial_putdec(SERIAL_COM1, fill);
						serial_puts(SERIAL_COM1, " playing ");
						serial_putdec(SERIAL_COM1, playing);
						serial_putc(SERIAL_COM1, '\n');
					}
				}
#endif
				sched_block_timeout(&pcm_wq, 20);
				continue;
			}
		}
		chunk = len - done;
		if (chunk > free)
			chunk = free;
		if (chunk > AUDIO_RING_BYTES - wr)
			chunk = AUDIO_RING_BYTES - wr;
		copy_bytes(ring + wr, s + done, chunk);
		wr = (wr + chunk) % AUDIO_RING_BYTES;
		fill += chunk;
		done += chunk;
		if (!playing && fill >= PCM_START_PERIODS * AUDIO_PERIOD_BYTES &&
		    start_stream() != 0)
			return SYS_EIO;
	}
	return (int)done;
}

void pcm_poll(void)
{
	if (!dev)
		return;
	if (playing) {
		hw_update();
		if (!fill) {
			/* Everything queued has been played and the writer
			 * has not produced more: end of stream. */
			underruns++;
			stop_stream(1);
		} else if (dev->limits) {
			dev->limits(hw_off / AUDIO_PERIOD_BYTES,
				    fill / AUDIO_PERIOD_BYTES);
		}
	}
	wait_wake_all(&pcm_wq);
#if PCM_DEBUG
	{
		static unsigned int beat;
		if ((++beat % 500) == 0) {
			serial_puts(SERIAL_COM1, "pcm: beat fill ");
			serial_putdec(SERIAL_COM1, fill);
			serial_puts(SERIAL_COM1, " playing ");
			serial_putdec(SERIAL_COM1, playing);
			serial_puts(SERIAL_COM1, " played ");
			serial_putdec(SERIAL_COM1, (unsigned int)played);
			serial_puts(SERIAL_COM1, " under ");
			serial_putdec(SERIAL_COM1, underruns);
			serial_putc(SERIAL_COM1, '\n');
		}
	}
#endif
}

int pcm_info(struct sys_audio_info *out)
{
	unsigned int i;

	if (!out)
		return -1;
	if (!dev) {
		zero_bytes(out, sizeof(*out));
		return 0;
	}
	out->caps = dev->caps;
	out->rate = rate;
	out->channels = 2;
	out->volume = volume;
	out->ring = AUDIO_RING_BYTES;
	out->period = AUDIO_PERIOD_BYTES;
	out->played = (unsigned int)played;
	out->queued = fill;
	out->underruns = underruns;
	for (i = 0; i + 1 < sizeof(out->name) && dev->name[i]; i++)
		out->name[i] = dev->name[i];
	out->name[i] = '\0';
	return 1;
}

/* A stream whose owner died stops at the next poll via pcm_reap(); until
 * then a new process may take it over rather than wait for the reaper. */
static int owner_busy(unsigned int pid)
{
	if (!owner || owner == pid)
		return 0;
	if (!process_is_alive(owner)) {
		stop_stream(1);
		owner = 0;
		return 0;
	}
	return 1;
}

int pcm_open(unsigned int pid, unsigned int hz)
{
	int got;

	if (!dev)
		return SYS_ENODEV;
	if (!(dev->caps & AUDIO_CAP_PCM16))
		return SYS_ENODEV;
	if (owner_busy(pid))
		return SYS_AUDIO_EBUSY;

	if (hz < AUDIO_RATE_MIN || hz > AUDIO_RATE_MAX)
		hz = AUDIO_RATE_DEF;
	got = dev->set_rate(hz);
	if (got <= 0) {
		got = rate ? (int)rate : AUDIO_RATE_DEF;
	}
	rate = (unsigned int)got;

	if (!owner) {
		owner = pid;
		stop_stream(1);
		played = 0;
		underruns = 0;
	}
	dev->volume(volume);
	return (int)rate;
}

void pcm_close(unsigned int pid)
{
	if (owner != pid)
		return;
	stop_stream(1);
	owner = 0;
	played = 0;
}

void pcm_reap(unsigned int pid)
{
	if (owner == pid)
		pcm_close(pid);
}

int pcm_write_user(unsigned int pid, const void *buf, unsigned int len)
{
	if (!dev || !(dev->caps & AUDIO_CAP_PCM16))
		return SYS_ENODEV;
	if (owner_busy(pid))
		return SYS_AUDIO_EBUSY;
	if (owner != pid)
		return SYS_AUDIO_EBUSY;
	if (!len)
		return 0;
	return write_bytes(buf, len);
}

int pcm_volume(int pct)
{
	if (pct < 0)
		pct = 0;
	if (pct > 100)
		pct = 100;
	volume = (unsigned int)pct;
	if (dev && dev->volume)
		dev->volume(volume);
	return (int)volume;
}

int pcm_stop(unsigned int pid)
{
	if (!dev)
		return SYS_ENODEV;
	if (owner != pid)
		return SYS_AUDIO_EBUSY;
	stop_stream(1);
	/* A clean stop after the ring drained is not an underrun; the player
	 * reads the counter before stopping when it reports --stats. */
	underruns = 0;
	return 0;
}

void pcm_shutdown(void)
{
	if (dev && playing)
		dev->stop();
	playing = 0;
}

/* ---- synthesised tone (bring-up and the PC speaker) ---- */

static const short sine64[64] = {
	     0,   1568,   3121,   4645,   6123,   7542,   8889,  10150,
	 11314,  12368,  13304,  14111,  14782,  15311,  15693,  15923,
	 16000,  15923,  15693,  15311,  14782,  14111,  13304,  12368,
	 11314,  10150,   8889,   7542,   6123,   4645,   3121,   1568,
	     0,  -1568,  -3121,  -4645,  -6123,  -7542,  -8889, -10150,
	-11314, -12368, -13304, -14111, -14782, -15311, -15693, -15923,
	-16000, -15923, -15693, -15311, -14782, -14111, -13304, -12368,
	-11314, -10150,  -8889,  -7542,  -6123,  -4645,  -3121,  -1568,
};

int pcm_tone(unsigned int pid, unsigned int hz, unsigned int ms)
{
	unsigned char buf[2048];
	unsigned int frames, i, done;
	unsigned int inc;
	unsigned int phase = 0;
	unsigned int total;

	if (!dev)
		return SYS_ENODEV;

	if (!(dev->caps & AUDIO_CAP_PCM16)) {
		if (dev->caps & AUDIO_CAP_TONE)
			return pcspk_tone(hz, ms);
		return SYS_ENODEV;
	}

	if (owner_busy(pid))
		return SYS_AUDIO_EBUSY;
	if (!owner)
		owner = pid;
	if (!playing && !fill) {
		played = 0;
		underruns = 0;
	}

	frames = sizeof(buf) / 4;                 /* 16-bit stereo frames */
	/* Phase is Q8 table entries: a full cycle is 64 << 8.  Keeping the
	 * step in 32 bits avoids __udivdi3 in the kernel. */
	inc = (hz * 64u * 256u) / (rate ? rate : AUDIO_RATE_DEF);
	total = 0;
	done = 0;
	while (total < ms) {
		for (i = 0; i < frames; i++) {
			short v = hz ? sine64[(phase >> 8) & 63] : 0;
			buf[i * 4 + 0] = (unsigned char)(v & 0xFF);
			buf[i * 4 + 1] = (unsigned char)((v >> 8) & 0xFF);
			buf[i * 4 + 2] = buf[i * 4 + 0];
			buf[i * 4 + 3] = buf[i * 4 + 1];
			phase += inc;
		}
		(void)write_bytes(buf, sizeof(buf));
		done += frames;
		total = done * 1000u / (rate ? rate : AUDIO_RATE_DEF);
	}
	/* Let the ring drain so the caller returns when the tone is over. */
	{
		unsigned int t0 = get_ticks_ms();

		while (fill >= AUDIO_PERIOD_BYTES && get_ticks_ms() - t0 < ms + 3000)
			sched_block_timeout(&pcm_wq, 10);
	}
	return 0;
}
