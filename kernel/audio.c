/* Audio backend probe and shutdown.
 *
 * Backends are tried in preference order: the VIA southbridge controller (the
 * EPIA target), then the Intel 82801 AC'97 (QEMU and older Intel boards),
 * then the PC speaker as a tone-only fallback.  The first one that probes
 * successfully owns the PCM ring for the rest of the boot. */

#include "audio.h"
#include "mm.h"
#include "pcspk.h"
#include "pcm.h"
#include "serial.h"
#include "ac97_ich.h"
#include "ac97_via.h"
#include "sb16.h"

static struct audio_dev *active;

struct audio_dev *audio_active(void)
{
	return active;
}

static void log_dev(const char *what, struct audio_dev *d, unsigned int phys)
{
	serial_puts(SERIAL_COM1, "audio: ");
	serial_puts(SERIAL_COM1, what);
	serial_puts(SERIAL_COM1, " ");
	serial_puts(SERIAL_COM1, d->name);
	serial_puts(SERIAL_COM1, " (");
	serial_puts(SERIAL_COM1, d->chip);
	serial_puts(SERIAL_COM1, ") ring ");
	serial_puthex(SERIAL_COM1, phys);
	serial_putc(SERIAL_COM1, '\n');
}

static int try_dev(struct audio_dev *d)
{
	unsigned int phys;

	if (!d || d->init() != 0)
		return -1;
	active = d;
	if (!(d->caps & AUDIO_CAP_PCM16)) {
		pcm_set_ring(0);
		log_dev("tone-only", d, 0);
		return 0;
	}
	phys = mm_alloc_pages(AUDIO_RING_BYTES / 4096);
	if (!phys) {
		active = 0;
		serial_puts(SERIAL_COM1, "audio: no ring memory\n");
		return -1;
	}
	if (d->prepare(phys) != 0) {
		active = 0;
		mm_free_range(phys, AUDIO_RING_BYTES);
		serial_puts(SERIAL_COM1, "audio: descriptor setup failed\n");
		return -1;
	}
	pcm_set_ring(phys);
	log_dev("playback", d, phys);
	return 0;
}

void audio_init(void)
{
	if (active)
		return;
	if (try_dev(ac97_via_dev()) == 0)
		return;
	if (try_dev(ac97_ich_dev()) == 0)
		return;
	if (try_dev(sb16_dev()) == 0)
		return;
	if (try_dev(pcspk_dev()) == 0)
		return;
	serial_puts(SERIAL_COM1, "audio: no playback device\n");
}

void audio_shutdown(void)
{
	if (active && active->stop)
		active->stop();
}
