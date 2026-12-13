/* PC speaker backend (PIT channel 2).  Tone only; see pcspk.h. */

#include "audio.h"
#include "pcspk.h"
#include "pci.h"
#include "process.h"

#define PIT_FREQ 1193182u

void pcspk_off(void)
{
	unsigned char v = port_inb(0x61);

	port_outb(0x61, (unsigned char)(v & ~0x03));
}

int pcspk_tone(unsigned int hz, unsigned int ms)
{
	unsigned int div;
	unsigned char v;

	if (!ms)
		return 0;
	if (!hz) {
		process_sleep_ms(ms);
		return 0;
	}
	if (hz < 20)
		hz = 20;
	if (hz > 20000)
		hz = 20000;
	div = PIT_FREQ / hz;
	if (!div)
		div = 1;
	if (div > 0xFFFF)
		div = 0xFFFF;

	port_outb(0x43, 0xB6);            /* channel 2, mode 3, binary */
	port_outb(0x42, (unsigned char)(div & 0xFF));
	port_outb(0x42, (unsigned char)(div >> 8));
	v = port_inb(0x61);
	port_outb(0x61, (unsigned char)(v | 0x03));
	process_sleep_ms(ms);
	v = port_inb(0x61);
	port_outb(0x61, (unsigned char)(v & ~0x03));
	return 0;
}

static int pcspk_init(void)
{
	pcspk_off();
	return 0;
}

static struct audio_dev pcspk_dev_s = {
	.name = "pcspeaker",
	.chip = "PIT channel 2",
	.caps = AUDIO_CAP_TONE,
	.init = pcspk_init,
};

struct audio_dev *pcspk_dev(void)
{
	return &pcspk_dev_s;
}
