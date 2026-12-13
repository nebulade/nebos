/* AC'97 codec bring-up shared by the VIA DXS and Intel NABM controllers.
 *
 * The codec side of AC'97 is controller independent: the mixer registers are
 * 16-bit little-endian words at even offsets, the vendor ID sits at 0x7c/0x7e
 * and the front DAC rate lives at 0x2c (only writable when the extended audio
 * control register has VRA set).  The two controllers differ only in how
 * those words are reached, which struct ac97_bus abstracts. */

#include "ac97.h"
#include "pci.h"
#include "serial.h"

/* Bounded busy wait; the audio path runs before (and outside) the scheduler
 * often enough that a port-0x80 delay is the safe primitive here. */
static void codec_delay_ms(unsigned int ms)
{
	unsigned int i;

	while (ms--)
		for (i = 0; i < 1000; i++)
			(void)port_inb(0x80);
}

/* 5-bit attenuation for a percentage; 0 = 0 dB, 31 = -46.5 dB. */
static unsigned short atten_word(unsigned int pct)
{
	unsigned int atten;

	if (pct > 100)
		pct = 100;
	atten = (100 - pct) * AC97_VOL_MAX_ATTEN / 100;
	if (pct == 0)
		atten = AC97_VOL_MAX_ATTEN;
	return (unsigned short)((atten << 8) | atten);
}

int ac97_codec_set_rate(const struct ac97_bus *bus, unsigned int hz)
{
	if (hz < 8000 || hz > 48000)
		return -1;

	/* VRA must be on before the rate register accepts a value. */
	bus->write(AC97_EXT_AUDIO_CTRL,
		   (unsigned short)(bus->read(AC97_EXT_AUDIO_CTRL) |
				    AC97_EA_VRA));
	bus->write(AC97_FRONT_DAC_RATE, (unsigned short)hz);
	if (bus->read(AC97_FRONT_DAC_RATE) != hz)
		return -1;
	return 0;
}

void ac97_codec_volume(const struct ac97_bus *bus, unsigned int pct)
{
	unsigned short v = atten_word(pct);

	if (pct == 0)
		v |= AC97_VOL_MUTE;
	bus->write(AC97_MASTER_VOL, v);
	bus->write(AC97_PCM_OUT_VOL, v);
}

void ac97_codec_init(const struct ac97_bus *bus, unsigned int hz)
{
	unsigned short ext;

	/* Register 0 resets the codec whatever its data (the AC'97 spec
	 * defines the write as a reset request); the link reset has already
	 * run, this puts a firmware-warm codec back into its default state. */
	bus->write(AC97_RESET, 0x0000);
	codec_delay_ms(20);

	bus->write(AC97_POWERDOWN, 0x0000);

	ext = bus->read(AC97_EXT_AUDIO_ID);
	if (ext & AC97_EA_VRA) {
		bus->write(AC97_EXT_AUDIO_CTRL,
			   (unsigned short)(bus->read(AC97_EXT_AUDIO_CTRL) |
					    AC97_EA_VRA));
	}

	/* Unmute the DAC path at a sane level before any rate change, so a
	 * failed bring-up cannot leave the codec silent at zero. */
	ac97_codec_volume(bus, 80);

	if (ac97_codec_set_rate(bus, hz) != 0) {
		/* Fixed-rate codec: it stays at its default 48 kHz and the
		 * player resamples.  The backend reports that in set_rate(). */
		ac97_codec_set_rate(bus, 48000);
	}
}

void ac97_codec_print(const struct ac97_bus *bus)
{
	unsigned short vid1 = bus->read(AC97_VENDOR_ID1);
	unsigned short vid2 = bus->read(AC97_VENDOR_ID2);
	unsigned short ext = bus->read(AC97_EXT_AUDIO_ID);
	unsigned short ctrl = bus->read(AC97_EXT_AUDIO_CTRL);
	unsigned short rate = bus->read(AC97_FRONT_DAC_RATE);

	serial_puts(SERIAL_COM1, "ac97: codec ");
	serial_puthex(SERIAL_COM1, vid1);
	serial_puts(SERIAL_COM1, ":");
	serial_puthex(SERIAL_COM1, vid2);
	serial_puts(SERIAL_COM1, " ext ");
	serial_puthex(SERIAL_COM1, ext);
	serial_puts(SERIAL_COM1, " ctrl ");
	serial_puthex(SERIAL_COM1, ctrl);
	serial_puts(SERIAL_COM1, " rate ");
	serial_putdec(SERIAL_COM1, rate);
	serial_puts(SERIAL_COM1, (ext & AC97_EA_VRA) ? " (VRA)\n" : " (fixed)\n");
}
