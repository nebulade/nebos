/* PC gameport and analog joystick (Microsoft SideWinder Standard 96679).
 *
 * The CT4170's gameport is ISA PnP logical device 3, normally at 0x200.
 * Reading 0x201 returns the four 558 one-shot outputs (bits 0-3, high while
 * the axis timing pulse runs) and the four active-low button lines (bits
 * 4-7).  Writing any value to 0x201 triggers the one-shots; we poll until
 * each axis bit drops and count loop iterations, calibrated against the PIT
 * millisecond clock so the timeout and reported pulse widths are independent
 * of CPU speed.  Polled on demand only: no IRQ and no background cost. */

#include "gameport.h"
#include "pci.h"
#include "sb16.h"
#include "serial.h"
#include "timer.h"

#define JOY_TIMEOUT_US 3000u
#define JOY_MAX_LOOPS  10000000u

static unsigned int gp_base;
static int gp_ready;
static unsigned int loops_per_ms;

static void gameport_calibrate(void);

int gameport_init(void)
{
	struct sb16_pnp_dev d;
	unsigned int ld, found = 0;

	if (gp_ready)
		return 0;
	/* The CT4170 exposes the gameport as a logical device at 0x201 (some
	 * cards report the 0x200 base instead); pick the device whose port
	 * falls in the gameport range. */
	for (ld = 0; ld < 8; ld++) {
		if (sb16_pnp_logdev(ld, 0, &d) != 0)
			continue;
		if (d.port0 >= 0x200 && d.port0 <= 0x207) {
			found = ld;
			break;
		}
	}
	if (ld >= 8) {
		serial_puts(SERIAL_COM1, "joystick: no gameport logical device\n");
		return -1;
	}
	if (d.active != 1 && sb16_pnp_logdev(found, 1, &d) != 0)
		return -1;
	gp_base = (d.port0 == 0x200) ? 0x201 : d.port0;
	gp_ready = 1;
	gameport_calibrate();
	serial_puts(SERIAL_COM1, "joystick: gameport ");
	serial_puthex(SERIAL_COM1, gp_base);
	serial_puts(SERIAL_COM1, " pnp csn ");
	serial_putdec(SERIAL_COM1, d.csn);
	serial_puts(SERIAL_COM1, " ld ");
	serial_putdec(SERIAL_COM1, found);
	serial_puts(SERIAL_COM1, " active ");
	serial_putdec(SERIAL_COM1, d.active);
	serial_putc(SERIAL_COM1, '\n');
	return 0;
}

int gameport_present(void)
{
	return gp_ready;
}

unsigned int gameport_io(void)
{
	return gp_base;
}

static void gameport_calibrate(void)
{
	unsigned int t0 = get_ticks_ms();
	unsigned int n = 0;

	/* Wait for a tick edge, then count port reads over two full ticks. */
	while (get_ticks_ms() == t0)
		;
	t0 = get_ticks_ms();
	while (get_ticks_ms() - t0 < 2u && n < JOY_MAX_LOOPS) {
		(void)port_inb((unsigned short)gp_base);
		n++;
	}
	loops_per_ms = n / 2u;
	if (loops_per_ms < 50u)
		loops_per_ms = 50u;
}

void joystick_read(struct joystick_state *st)
{
	unsigned int armed, done = 0, raw[4];
	unsigned int timeout, i, j, flags;
	unsigned char v;
	unsigned int buttons;

	st->present_mask = 0;
	st->buttons = 0;
	for (j = 0; j < 4; j++) {
		st->axis_us[j] = ~0u;
	}
	if (!gp_ready)
		return;
	if (!loops_per_ms)
		loops_per_ms = 500;
	timeout = loops_per_ms * JOY_TIMEOUT_US / 1000u;
	if (timeout < 100u)
		timeout = 100u;
	for (j = 0; j < 4; j++)
		raw[j] = timeout;

	/* Keep the one-shot measurement free of timer and device IRQ skew. */
	__asm__ volatile ("pushfl; popl %0; cli" : "=r"(flags) :: "memory");
	port_outb((unsigned short)gp_base, 0xFF);
	v = port_inb((unsigned short)gp_base);
	armed = v & 0x0Fu;
	for (i = 1; i <= timeout && done != armed; i++) {
		v = port_inb((unsigned short)gp_base);
		for (j = 0; j < 4; j++) {
			unsigned int bit = 1u << j;

			if ((armed & bit) && !(done & bit) && !(v & bit)) {
				raw[j] = i;
				done |= bit;
			}
		}
	}
	buttons = ((unsigned int)(~v) >> 4) & 0x0Fu;
	__asm__ volatile ("pushl %0; popfl" :: "r"(flags) : "memory", "cc");

	st->present_mask = done;
	st->buttons = buttons;
	for (j = 0; j < 4; j++) {
		if (done & (1u << j))
			st->axis_us[j] = raw[j] * 1000u / loops_per_ms;
	}
}
