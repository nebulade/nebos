/* EC hotkeys: the Sony VAIO's Fn keys and friends.
 *
 * On these machines the Fn keys never reach the keyboard controller: the
 * embedded controller raises its SCI and expects the OS to read an event code
 * with the ACPI "query" command (0x84).  The DSDT names those codes: the
 * VAIO PCG-7H1M's EC (PNP0C09, _GPE = 0x17) has _Q50.._Q63, and each of them
 * stores a Sony hotkey code and notifies the SNC device - _Q50 is Fn+F5
 * (brightness down), _Q52 Fn+F6 (up), with the odd numbers the releases.
 *
 * There is no ACPI interpreter here, so this module does the two things an
 * OS driver would: report the fix, then act on the query code directly.  The
 * event is picked up by polling the GPE's status bit from the kworker (the
 * SCI line itself stays masked at the PIC), which needs no interrupt routing;
 * `keytest` prints the same codes, which is how the rest of the key map can
 * be discovered.
 */
#include "hotkey.h"
#include "acpi.h"
#include "backlight.h"
#include "ec.h"
#include "pci.h"
#include "serial.h"
#include "io.h"

static int ready;
static int tried;
static unsigned int sts_port, en_port;
static unsigned char gpe_bit;
static unsigned int last_seq;
static unsigned char last_code;
/* Diagnostics for `backlight probe`: how many EC queries were run, and how
 * many in a row returned "nothing pending" (a GPE stuck high). */
static unsigned int queries;
static unsigned int empty_runs;
static unsigned int skip;

void hotkey_init(void)
{
	unsigned int base, len;
	int gpe;

	if (tried)
		return;
	tried = 1;
	gpe = acpi_ec_gpe();
	base = acpi_gpe0_base();
	len = acpi_gpe0_len();
	if (gpe < 0 || gpe > 255 || !base || len < 2 || (len & 1)) {
		serial_puts(SERIAL_COM1, "hotkey: no EC GPE, hotkeys off\n");
		return;
	}
	/* The FADT block is the status register followed by the enable
	 * register of the same size. */
	sts_port = base + (unsigned int)(gpe >> 3);
	en_port = base + len / 2 + (unsigned int)(gpe >> 3);
	gpe_bit = (unsigned char)(1u << (gpe & 7));
	/* Drop a stale event, then let the EC raise this GPE. */
	port_outb((unsigned short)sts_port, gpe_bit);
	port_outb((unsigned short)en_port,
		  (unsigned char)(port_inb((unsigned short)en_port) | gpe_bit));
	ready = 1;
	serial_puts(SERIAL_COM1, "hotkey: EC GPE ");
	serial_putdec(SERIAL_COM1, (unsigned int)gpe);
	serial_puts(SERIAL_COM1, " sts ");
	serial_puthex(SERIAL_COM1, sts_port);
	serial_puts(SERIAL_COM1, " en ");
	serial_puthex(SERIAL_COM1, en_port);
	serial_puts(SERIAL_COM1, "\n");
}

/* One event: dispatch the EC query code.  Only brightness up/down act; the
 * others are reported so they can be mapped later (Fn+F7 = display switch,
 * Fn+F10, Fn+F12 = hibernate, S1/S2 buttons). */
static void hotkey_dispatch(unsigned char code)
{
	switch (code) {
	case 0x50:                      /* Fn+F5 (HF5P, 0x85) */
		backlight_step(-1);
		break;
	case 0x52:                      /* Fn+F6 (HF6P, 0x86) */
		backlight_step(1);
		break;
	case 0x51:                      /* Fn+F5 release */
	case 0x53:                      /* Fn+F6 release */
		break;
	default:
		break;
	}
	last_code = code;
	last_seq++;
	serial_puts(SERIAL_COM1, "hotkey: ec query ");
	serial_puthex(SERIAL_COM1, code);
	serial_puts(SERIAL_COM1, code == 0x50 ? " (brightness down)" :
			     code == 0x52 ? " (brightness up)" : "");
	serial_puts(SERIAL_COM1, "\n");
}

void hotkey_poll(void)
{
	unsigned int guard;
	unsigned char q;

	if (!ready) {
		hotkey_init();
		return;
	}
	if (!(port_inb((unsigned short)sts_port) & gpe_bit))
		return;                 /* the common case: one status read */
	/* A line that never de-asserts must not turn into a query storm: keep
	 * checking, but only every ~100 ms once a burst of empty queries has
	 * been seen.  A real event clears that state and is acted on. */
	if (empty_runs > 32) {
		if (++skip < 50)
			return;
		skip = 0;
	}

	/* A level-triggered GPE re-latches while its source is asserted, so
	 * the enable bit goes away while the event is fetched (the ACPI
	 * sequence); otherwise clearing the status is undone by the next
	 * status read. */
	port_outb((unsigned short)en_port,
		  (unsigned char)(port_inb((unsigned short)en_port) & ~gpe_bit));
	port_outb((unsigned short)sts_port, gpe_bit);
	for (guard = 0; guard < 4; guard++) {
		if (ec_query(&q) != 0)
			break;
		queries++;
		if (q == 0x00 || q == 0xFF) {
			/* "nothing pending" on this EC; not a hotkey. */
			if (empty_runs < 0xFFFFFFFFu)
				empty_runs++;
			break;
		}
		empty_runs = 0;
		hotkey_dispatch(q);
	}
	port_outb((unsigned short)sts_port, gpe_bit);
	port_outb((unsigned short)en_port,
		  (unsigned char)(port_inb((unsigned short)en_port) | gpe_bit));
}

int hotkey_last(unsigned char *code, unsigned int *seq)
{
	if (code)
		*code = last_code;
	if (seq)
		*seq = last_seq;
	return last_seq != 0;
}

void hotkey_debug(void)
{
	unsigned int base, len, n, i;

	io_putstr("  hotkey: ");
	if (!ready) {
		io_putstr("off (no EC GPE)\n");
		return;
	}
	base = acpi_gpe0_base();
	len = acpi_gpe0_len();
	n = len ? len / 2 : 0;
	io_putstr("gpe 0x");
	io_puthex((unsigned int)acpi_ec_gpe());
	io_putstr(" sts");
	for (i = 0; i < n && i < 8; i++) {
		io_putchar(' ');
		io_puthex(port_inb((unsigned short)(base + i)));
	}
	io_putstr("\n          en ");
	for (i = 0; i < n && i < 8; i++) {
		io_putchar(' ');
		io_puthex(port_inb((unsigned short)(base + n + i)));
	}
	io_putstr("  ec66 0x");
	io_puthex(port_inb(0x66));
	io_putstr(" queries 0x");
	io_puthex(queries);
	io_putstr(" empty 0x");
	io_puthex(empty_runs);
	io_putstr(" last 0x");
	io_puthex(last_code);
	io_putchar('\n');
}
