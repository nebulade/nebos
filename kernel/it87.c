/* ITE IT87xx hardware monitor (read-only).
 *
 * The ASUS AT3IONT-I exposes CPU/MB temperatures and its three fan tach
 * inputs through an IT87xx Super I/O.  This gives an independent cross-check
 * for the CPU DTS (whose TjMax is not published for the Atom 330) and shows
 * whether the CPU fan is actually turning.
 *
 * Only the standard config-space probe and the environment controller's
 * read-only registers are touched; nothing is written to the fan control.
 */
#include "it87.h"
#include "pci.h"   /* port_inb/port_outb */
#include "serial.h"

static unsigned short cfg_port;
static int it87_absent;    /* probed once and found nothing */

static unsigned char sio_inb(unsigned char reg)
{
	port_outb(cfg_port, reg);
	return port_inb(cfg_port + 1);
}

static void sio_outb(unsigned char reg, unsigned char val)
{
	port_outb(cfg_port, reg);
	port_outb(cfg_port + 1, val);
}

static void sio_enter(unsigned short port)
{
	cfg_port = port;
	port_outb(cfg_port, 0x87);
	port_outb(cfg_port, 0x01);
	port_outb(cfg_port, 0x55);
	port_outb(cfg_port, port == 0x4E ? 0xAA : 0x55);
}

static void sio_exit(void)
{
	port_outb(cfg_port, 0x02);
	port_outb(cfg_port + 1, 0x02);
}

/* The VIA VT1211 uses a two-byte 0x87 key, logical device 0x0B and the
 * 0xAA exit key (Linux's vt1211 driver). */
static void vt1211_enter(unsigned short port)
{
	cfg_port = port;
	port_outb(cfg_port, 0x87);
	port_outb(cfg_port, 0x87);
}

static void vt1211_exit(void)
{
	port_outb(cfg_port, 0xAA);
}

/* Fill the shared snapshot from a VT1211 I/O base.  temp1 is the Intel
 * thermal diode (register degrees C), temp2 the internal diode (-51 C) and
 * temp3 the NTC channel when UCH_CONFIG enables it. */
static void vt1211_read_regs(struct it87_info *out, unsigned int base,
			     unsigned int id)
{
	static int logged;
	unsigned int i, uch, t1, t2, t3, f1, f2, fdiv;
	unsigned char div;

	out->present = 1;
	out->chip_id = id;
	out->base = base;
	out->temp_enable = 0x07;   /* the three channels filled below */
	out->temp_extra = 0;
	for (i = 0; i < IT87_TEMP_COUNT; i++)
		out->temp_c[i] = -128;
	for (i = 0; i < IT87_FAN_COUNT; i++)
		out->fan_rpm[i] = 0;

	uch = port_inb((unsigned short)(base + 0x4A));
	t1 = port_inb((unsigned short)(base + 0x1F));
	t2 = port_inb((unsigned short)(base + 0x20));
	t3 = port_inb((unsigned short)(base + 0x21));
	fdiv = port_inb((unsigned short)(base + 0x47));
	f1 = port_inb((unsigned short)(base + 0x29));
	f2 = port_inb((unsigned short)(base + 0x2A));
	if (!logged) {
		logged = 1;
		serial_puts(SERIAL_COM1, "vt1211: uch ");
		serial_puthex(SERIAL_COM1, uch);
		serial_puts(SERIAL_COM1, " t1 ");
		serial_puthex(SERIAL_COM1, t1);
		serial_puts(SERIAL_COM1, " t2 ");
		serial_puthex(SERIAL_COM1, t2);
		serial_puts(SERIAL_COM1, " t3 ");
		serial_puthex(SERIAL_COM1, t3);
		serial_puts(SERIAL_COM1, " fan ");
		serial_puthex(SERIAL_COM1, f1);
		serial_puthex(SERIAL_COM1, f2);
		serial_puts(SERIAL_COM1, " div ");
		serial_puthex(SERIAL_COM1, fdiv);
		serial_putc(SERIAL_COM1, '\n');
	}

	if (t1 != 0 && t1 != 0xFF)
		out->temp_c[0] = (int)t1;
	if (t2 >= 51)
		out->temp_c[1] = (int)t2 - 51;
	if ((uch >> 2) & 1u) {                         /* temp3: NTC */
		out->temp_c[2] = (int)(((253 - t3) * 2200 + 105) / 210 / 1000);
	}

	div = (unsigned char)fdiv;
	for (i = 0; i < 2; i++) {
		unsigned int count = i ? f2 : f1;
		unsigned int d = 1u << ((div >> (4 + i * 2)) & 3u);

		if (count != 0 && count < 0xFF)
			out->fan_rpm[i] = 1310720u / (count * d);
	}
}

static int has_16bit_fans(unsigned int id)
{
	/* IT8705F/IT8712F use 8-bit tachometers; IT8716F and later have
	 * 16-bit counters (low byte at 0x0D..0x0F, high at 0x18..0x1A). */
	return id != 0x8705 && id != 0x8712;
}

void it87_read(struct it87_info *out)
{
	unsigned int i, base = 0;
	unsigned char div;

	out->present = 0;
	out->chip_id = 0;
	out->base = 0;
	out->temp_enable = 0;
	out->temp_extra = 0;
	for (i = 0; i < IT87_TEMP_COUNT; i++)
		out->temp_c[i] = -128;
	for (i = 0; i < IT87_FAN_COUNT; i++)
		out->fan_rpm[i] = 0;
	if (it87_absent)
		return;

	for (i = 0; i < 2; i++) {
		unsigned short port = i ? 0x4E : 0x2E;
		unsigned int id;

		sio_enter(port);
		id = ((unsigned int)sio_inb(0x20) << 8) | sio_inb(0x21);
		if ((id & 0xFF00u) != 0x8700u) {
			sio_exit();
			continue;
		}
		/* Environment controller (logical device 4) base address. */
		sio_outb(0x07, 0x04);
		base = ((unsigned int)sio_inb(0x60) << 8) | sio_inb(0x61);
		base &= ~7u;
		if (sio_inb(0x30) != 0x01) {
			sio_exit();
			continue;
		}
		sio_exit();
		if (base < 0x100 || base > 0xFFF0)
			continue;
		out->present = 1;
		out->chip_id = id;
		out->base = base;
		break;
	}
	if (!out->present) {
		/* No IT87xx: try the VIA VT1211 (the EPIA's Super I/O). */
		for (i = 0; i < 2 && !out->present; i++) {
			unsigned short port = i ? 0x4E : 0x2E;
			unsigned int id;

			vt1211_enter(port);
			id = ((unsigned int)sio_inb(0x20) << 8) | sio_inb(0x21);
			if ((id & 0xFF00u) != 0x3C00u) {
				vt1211_exit();
				continue;
			}
			sio_outb(0x07, 0x0B);          /* hardware monitor LDN */
			base = ((unsigned int)sio_inb(0x60) << 8) | sio_inb(0x61);
			base &= 0xFF00u;
			if (!(sio_inb(0x30) & 1u) ||
			    base < 0x100 || base > 0xFF00) {
				vt1211_exit();
				continue;
			}
			vt1211_exit();
			vt1211_read_regs(out, base, id);
		}
	}
	if (!out->present) {
		it87_absent = 1;
		return;
	}
	if ((out->chip_id & 0xFF00u) == 0x3C00u)
		return;                    /* VT1211 registers already filled */

	for (i = 0; i < IT87_TEMP_COUNT; i++)
		out->temp_c[i] =
			(signed char)port_inb((unsigned short)(base + 0x29 + i));
	out->temp_enable = port_inb((unsigned short)(base + 0x51));
	out->temp_extra = port_inb((unsigned short)(base + 0x55));

	div = port_inb((unsigned short)(base + 0x0B));
	for (i = 0; i < IT87_FAN_COUNT; i++) {
		unsigned int count, d;

		count = port_inb((unsigned short)(base + 0x0D + i));
		if (has_16bit_fans(out->chip_id)) {
			count |= (unsigned int)port_inb((unsigned short)(base + 0x18 + i)) << 8;
			if (count == 0 || count == 0xFFFF)
				out->fan_rpm[i] = 0;
			else
				out->fan_rpm[i] = 1350000u / (count * 2);
			continue;
		}
		d = 1u << ((div >> (2 + i * 2)) & 3u);
		if (count == 0 || count >= 0xFF)
			out->fan_rpm[i] = 0;
		else
			out->fan_rpm[i] = 1350000u / (count * d);
	}
}

int it87_temp_c(void)
{
	struct it87_info info;
	int t;

	it87_read(&info);
	if (!info.present)
		return -1;
	/* The VT1211's temp1 is the remote thermal diode; on a board that does
	 * not wire it (the EPIA reads 0x72 = 114 C while the chip itself is
	 * 50 C), use its internal diode for the top-bar/board temperature.
	 * `sensors` still prints both channels. */
	t = (info.chip_id & 0xFF00u) == 0x3C00u ? info.temp_c[1]
					       : info.temp_c[0];
	return t <= -50 ? -1 : t;
}
