/* Sound Blaster 16 / Vibra 16XV (CT4170) ISA backend (see sb16.c). */
#ifndef SB16_H
#define SB16_H

struct audio_dev;

/* One ISA PnP logical device's programmed resources (readback). */
struct sb16_pnp_dev {
	unsigned char csn;
	unsigned char active;
	unsigned short port0, port1, port2;
	unsigned char irq;
	unsigned char dma0, dma1;
};

struct audio_dev *sb16_dev(void);

/* Read logical device `logdev` of the card found at boot; when `activate` is
 * set, enable it at the standard address if the BIOS left it inactive. */
int sb16_pnp_logdev(unsigned int logdev, int activate,
		    struct sb16_pnp_dev *out);

#endif
