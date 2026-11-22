#include "serial.h"
#include "bootcon.h"
#include "serial_ring_buf.h"
#include "netlog.h"
#include "pci.h"
#include "sched.h"
#include "timer.h"

static int serial_dead;   /* COM1 stopped answering (no UART present) */

/* An absent 16550 sits on a floating bus that returns 0xFF from every
 * register.  A real one cannot: LSR bit 7 is reserved-zero and a 16550's IIR
 * is 0x01/0xC1, never 0xFF.  Detect it before programming the port and before
 * the PIT starts polling it. */
static int serial_absent(unsigned int port)
{
	return port_inb(port + 5) == 0xFF && port_inb(port + 2) == 0xFF;
}

void serial_init(unsigned int port)
{
	if (port == SERIAL_COM1) {
		serial_dead = 0;
		if (serial_absent(port)) {
			/* Keep the boot console and netlog mirrors working (they
			 * are fed by serial_putc before the dead check), but
			 * never touch the floating port again. */
			serial_dead = 1;
			bootcon_puts("com1: absent\n");
			return;
		}
	}
	port_outb(port + 1, 0x00);
	port_outb(port + 3, 0x80);
	port_outb(port + 0, 0x01); /* divisor low = 1  -> 115200 baud */
	port_outb(port + 1, 0x00); /* divisor high = 0 */
	port_outb(port + 3, 0x03);
	port_outb(port + 2, 0xC7);
	port_outb(port + 4, 0x03);
}

void serial_putc(unsigned int port, char c)
{
	unsigned int n;

	/* Mirror the debug console to the network first (netlog; a no-op until
	 * the mirror is enabled and the NIC is up).  This must happen even when
	 * COM1 itself is unusable -- boards without a serial port are exactly
	 * the ones that use netlog. */
	if (port == SERIAL_COM1) {
		bootcon_scan_char(c);
		bootcon_serlog_char(c);
		netlog_char(c);
	}

	/* A machine without a serial port can leave LSR.THRE clear forever
	 * (the port is decoded but the UART is absent or clocked off).  Never
	 * hang the boot on it: poll with a bound, then switch COM1 off. */
	if (port == SERIAL_COM1 && serial_dead)
		return;

	for (n = 0; n < 100000u; n++) {
		if (port_inb(port + 5) & 0x20)
			break;
	}
	if (n == 100000u) {
		if (port == SERIAL_COM1)
			serial_dead = 1;
		return;
	}
	port_outb(port, (unsigned char)c);
}

void serial_puts(unsigned int port, const char *s)
{
	while (*s) {
		if (*s == '\n')
			serial_putc(port, '\r');
		serial_putc(port, *s++);
	}
}

void serial_puthex(unsigned int port, unsigned int n)
{
	static const char hex[] = "0123456789ABCDEF";
	int i;
	serial_puts(port, "0x");
	for (i = 28; i >= 0; i -= 4)
		serial_putc(port, hex[(n >> i) & 0xF]);
}

void serial_putdec(unsigned int port, unsigned int n)
{
	char buf[12];
	char *p = buf + sizeof(buf) - 1;
	*p = '\0';
	if (n == 0) {
		serial_putc(port, '0');
		return;
	}
	while (n) {
		*--p = (char)('0' + (n % 10));
		n /= 10;
	}
	serial_puts(port, p);
}

int serial_has_data(unsigned int port)
{
	(void)port;
	return serial_ring_count() > 0;
}

void serial_poll(void)
{
	unsigned char c, lsr;
	unsigned int guard = 0;

	if (serial_dead)
		return;

	/* Read the status before the data.  On a serial-less machine (the
	 * floating bus returns 0xFF) the old drain loop did 256 LSR + 256 data
	 * reads on every PIT tick.  Over eSPI those cost more than the 1 ms
	 * tick itself and starved the boot after [process]; mark the port dead
	 * instead.  A real UART is only polled while DR is set. */
	lsr = (unsigned char)port_inb(SERIAL_COM1 + 5);
	if (lsr == 0xFF) {
		serial_dead = 1;
		return;
	}
	while ((lsr & 0x01) != 0 && guard++ < 256) {
		c = (unsigned char)port_inb(SERIAL_COM1);
		serial_ring_push(c);
		lsr = (unsigned char)port_inb(SERIAL_COM1 + 5);
	}
}

int serial_ring_getc(void)
{
	unsigned char c;
	if (serial_ring_pop(&c))
		return (int)c;
	return 0;
}

int serial_ring_wait(unsigned int timeout_ms, unsigned char *out)
{
	unsigned int start = get_ticks_ms();
	int got = 0;

	/* A kexec/payload receive can take minutes over 115200 baud.  Do not
	 * keep the big kernel lock for that: the WM, terminals and the other
	 * CPU's syscalls must keep running while we wait for bytes. */
	bkl_pause();
	while (get_ticks_ms() - start < timeout_ms) {
		if (serial_ring_pop(out)) {
			got = 1;
			break;
		}
		__asm__ volatile ("hlt");
	}
	bkl_resume();
	return got;
}
