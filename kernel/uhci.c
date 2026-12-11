/* UHCI (USB 1.1) host controller driver.
   PCI discovery, register access, frame-list / queue-head / transfer-
   descriptor schedule, root-hub port control, polling control transfers,
   interrupt-IN endpoints (mouse/keyboard) and bulk transfers (USB mass
   storage and USB Ethernet).  Polling based (no IRQ); the PIC slave (and
   thus the UHCI IRQ) is masked, so we poll TD status.

   Only the first controller instance is driven (the frame list lives at a
   fixed low-memory address); among several PCI functions we pick the one
   whose root port has a device attached. */

#include "mm.h"
#include "usb.h"
#include "pci.h"
#include "serial.h"
#include "timer.h"
#include "uhci.h"
#include "usb_hcd.h"

/* Register offsets from the I/O base. */
#define USBCMD       0x00
#define USBSTS       0x02
#define USBINTR      0x04
#define USBFLBASEADD 0x08
#define USBPORTSC1   0x10
#define USBPORTSC2   0x12

/* USBCMD bits. */
#define USBCMD_RS      0x0001
#define USBCMD_HCRESET 0x0002
#define USBCMD_GRESET  0x0004
#define USBCMD_CF      0x0040
#define USBCMD_MAXP    0x0080

/* USBSTS bits. */
#define USBSTS_HCH 0x0020

/* PORTSC bits. */
#define USBPORTSC_CCS  0x0001
#define USBPORTSC_CSC  0x0002
#define USBPORTSC_PE   0x0004
#define USBPORTSC_PEC  0x0008
#define USBPORTSC_LSDA 0x0100
#define USBPORTSC_PR   0x0200

/* TD status bits. */
#define TD_ACTIVE   0x00800000u
#define TD_LS       0x04000000u
#define TD_SPD      0x20000000u   /* short packet detect (IN) */
#define TD_CERR_3   0x18000000u
#define TD_NAK      0x00080000u
#define TD_ERR_MASK 0x007E0000u
#define TD_ERR_NO_NAK (TD_ERR_MASK & ~TD_NAK)
#define TD_ACTLEN   0x000007FFu

/* TD token PIDs (UHCI-encoded). */
#define TD_PID_SETUP 0x2Du
#define TD_PID_IN    0x69u
#define TD_PID_OUT   0xE1u

/* PCI: base class 0x0C (serial), subclass 0x03 (USB), prog.if 0x00 (UHCI). */
#define PCI_USB_CLASS 0x0C03u

struct uhci_td {
	unsigned int link;
	volatile unsigned int status;
	unsigned int token;
	unsigned int buffer;
} __attribute__((aligned(16)));

struct uhci_qh {
	unsigned int link;
	unsigned int element;
} __attribute__((aligned(16)));

/* Control transfers are built from SETUP + one TD per max-packet chunk +
 * STATUS in this fixed array.  32 entries cover a full 2 KB descriptor read
 * at 64-byte packets (and the RNDIS 1 KB control/config buffers). */
#define UHCI_NUM_TD 32

/* Frame list lives in low memory (below the kernel at 0x7E00) to avoid
   bloating the kernel's BSS past its link-time budget (see kernel.ld). It
   must be 4 KB aligned; 0x3000 is free after boot (see AGENTS.md memory
   map). */
#define UHCI_FRAME_LIST_ADDR 0x3000u

static struct uhci_td tds[UHCI_NUM_TD];
static struct uhci_qh qh;

static unsigned char setup_buf[8];

/* Interrupt-IN endpoints (slot 0 = mouse, slot 1 = keyboard): one TD and
   one scheduled QH each, both serviced every frame. */
struct uhci_int_ep {
	struct uhci_td td;
	struct uhci_qh qh;
	unsigned char buf[USB_INT_MAX] __attribute__((aligned(16)));
	unsigned int addr, ep, mps;
	unsigned int toggle;
	int low;
	int armed;
};
static struct uhci_int_ep int_eps[USB_HCD_INT_SLOTS];

/* Bulk pipes.  UHCI retires one TD per packet, so a transfer is a chain of
 * max-packet-sized TDs; a chain is capped and longer transfers are sent in
 * batches.  The two queues are separate so an armed bulk-IN (a USB Ethernet
 * ring poll) cannot block a bulk-OUT.  The descriptor arrays and the IN
 * bounce buffer live in one page-allocated block (see bulk_alloc) to keep
 * the kernel BSS below its link-time wall. */
#define UHCI_BULK_TD	32		/* TDs per chain */
#define UHCI_BULK_MAX	2048u		/* largest armed bulk-IN batch */
#define UHCI_BULK_TMO_MS 5000u

static struct uhci_qh bulk_in_qh;
static struct uhci_qh bulk_out_qh;
static struct uhci_td *bulk_in_td;
static struct uhci_td *bulk_out_td;
static unsigned char *bulk_rx;

/* Bulk IN state: the armed chain, the endpoint it belongs to, and the data
 * toggle state of the batch.  bin_done counts the bytes of the current batch
 * the device already delivered into bulk_rx; bin_toggle is the first packet's
 * toggle for the next batch, bin_base for the armed one. */
static unsigned int bin_addr, bin_ep, bin_mps, bin_toggle;
static unsigned int bin_armed, bin_ntd, bin_want, bin_done, bin_base;

/* Bulk OUT state: data toggle of the next packet, and whether a chain is
 * queued (see bulk_sched). */
static unsigned int bout_addr, bout_ep, bout_toggle;
static int bout_armed;

/* Full-speed bandwidth reclamation: point the last QH back at the control
 * queue only while a bulk chain is queued.  The spec suggests the loop
 * whenever full-speed control/bulk traffic is scheduled, but an idle loop
 * makes the controller walk the whole schedule for every frame, and on a
 * slow machine that steals PCI bandwidth from the framebuffer flushes and
 * PIO disk transfers (window drags got visibly slower).  With the loop
 * disabled each queue advances one packet per frame, which is enough for the
 * control/interrupt queues; a bulk chain turns it on for its duration. */
static void bulk_sched(void)
{
	bulk_out_qh.link = (bin_armed || bout_armed) ?
		((unsigned int)&qh | 0x2u) : 0x1u;
}

static unsigned int io_base;
static unsigned int pci_bus, pci_dev, pci_func;
static int found;
static int ctl_busy;

static unsigned short reg_readw(unsigned int reg)
{
	return port_inw((unsigned short)(io_base + reg));
}

static void reg_writew(unsigned int reg, unsigned short val)
{
	port_outw((unsigned short)(io_base + reg), val);
}

static void reg_writel(unsigned int reg, unsigned int val)
{
	port_outl((unsigned short)(io_base + reg), val);
}

static void delay_ms(unsigned int ms)
{
	usb_delay_ms(ms);    /* sleeps inside a sleepable scan */
}

static void td_set(struct uhci_td *td, unsigned int link, unsigned int status,
		   unsigned int token, unsigned int buffer)
{
	td->link = link;
	td->status = status;
	td->token = token;
	td->buffer = buffer;
}

static unsigned int td_token(unsigned int pid, unsigned int addr,
			     unsigned int ep, unsigned int toggle,
			     unsigned int maxlen)
{
	unsigned int explen = (maxlen == 0) ? 0x7FFu
					    : ((maxlen - 1) & 0x7FFu);
	return (pid & 0xFFu) |
	       ((addr & 0x7Fu) << 8) |
	       ((ep & 0xFu) << 15) |
	       ((toggle & 1u) << 19) |
	       (explen << 21);
}

/* Early Intel UHCI controllers (PIIX3/PIIX4) sometimes do not write an
 * advanced element pointer back into the queue head after a TD completes
 * (Linux's uhci_advance_check workaround), which leaves the queue stuck on
 * the inactive TD: the probe's single-TD transfers still work, but the
 * second packet of a chain is never sent.  The HCD may update the element
 * pointer at any time, so point it at the first TD that is still active. */
static void qh_advance(struct uhci_qh *qh, struct uhci_td *tds,
		       unsigned int ntd)
{
	unsigned int i;

	for (i = 0; i < ntd; i++)
		if (tds[i].status & TD_ACTIVE)
			break;
	/* Only move the element forward: a queue the controller already
	 * advanced must not be rewound to an earlier TD. */
	if (i > 0 && i < ntd && qh->element < (unsigned int)&tds[i])
		qh->element = (unsigned int)&tds[i];
}

/* Bring the controller up: global + host reset, empty schedule (control QH
   followed by the interrupt QHs and then the bulk queues), run state. */
static void reset_controller(void)
{
	unsigned int *fl = (unsigned int *)UHCI_FRAME_LIST_ADDR;
	unsigned int i;

	reg_writew(USBCMD, USBCMD_GRESET);
	delay_ms(50);
	reg_writew(USBCMD, 0);
	delay_ms(1);

	reg_writew(USBCMD, USBCMD_HCRESET);
	delay_ms(50);
	reg_writew(USBCMD, 0);
	delay_ms(1);

	for (i = 0; i < 1024; i++)
		fl[i] = (unsigned int)&qh | 0x2u;

	for (i = 0; i < USB_HCD_INT_SLOTS; i++) {
		int_eps[i].qh.element = 0x1u;
		int_eps[i].qh.link = (i + 1 < USB_HCD_INT_SLOTS)
			? ((unsigned int)&int_eps[i + 1].qh | 0x2u) : 0x1u;
		int_eps[i].td.status = 0;
		int_eps[i].armed = 0;
	}
	qh.link = (unsigned int)&int_eps[0].qh | 0x2u;
	qh.element = 0x1u;

	/* The controller walks control -> interrupt -> bulk for every frame.
	 * The bulk queues stay linked; an empty queue is just a QH with a
	 * terminated element pointer.  The last QH only loops back to the
	 * control queue while a bulk chain is queued (bulk_sched). */
	int_eps[USB_HCD_INT_SLOTS - 1].qh.link =
		(unsigned int)&bulk_in_qh | 0x2u;
	bulk_in_qh.link = (unsigned int)&bulk_out_qh | 0x2u;
	bulk_in_qh.element = 0x1u;
	bulk_out_qh.element = 0x1u;
	bin_armed = 0;
	bout_armed = 0;
	bulk_sched();

	reg_writel(USBFLBASEADD, UHCI_FRAME_LIST_ADDR);
	reg_writew(USBINTR, 0);
	reg_writew(USBSTS, 0x3Fu);
	reg_writew(USBCMD, USBCMD_RS | USBCMD_CF | USBCMD_MAXP);
}

static int uhci_init(void)
{
	unsigned int bus, dev, func;
	unsigned int first_io = 0, first_bus = 0, first_dev = 0, first_func = 0;
	int have_first = 0;

	if (found)
		return 1;

	for (bus = 0; bus < 256 && !found; bus++) {
		for (dev = 0; dev < 32; dev++) {
			for (func = 0; func < 8; func++) {
				unsigned int id = pci_cfg_read32(bus, dev, func, 0x00);
				unsigned int class_rev, cmd, bar, io, st;

				if (id == 0xFFFFFFFFu || id == 0)
					continue;
				class_rev = pci_cfg_read32(bus, dev, func, 0x08);
				if ((class_rev >> 16) != PCI_USB_CLASS)
					continue;
				if (((class_rev >> 8) & 0xFFu) != 0x00u)
					continue;   /* not UHCI */

				/* Enable I/O space + bus master. */
				cmd = pci_cfg_read32(bus, dev, func, 0x04);
				pci_cfg_write32(bus, dev, func, 0x04, cmd | 0x0005u);

				/* Disable legacy SMI emulation. */
				pci_cfg_write16(bus, dev, func, 0xC0, 0);

				/* The I/O BAR is BAR4 on UHCI controllers. */
				bar = pci_cfg_read32(bus, dev, func, 0x20);
				if (!(bar & 0x1u))
					continue;
				io = bar & 0xFFFFFFFCu;
				if (!io)
					continue;   /* BAR not assigned */

				/* Prefer a controller with something plugged in. */
				st = (unsigned int)port_inw((unsigned short)(io + USBPORTSC1)) |
				     (unsigned int)port_inw((unsigned short)(io + USBPORTSC2));
				if (st & USBPORTSC_CCS) {
					io_base = io;
					pci_bus = bus;
					pci_dev = dev;
					pci_func = func;
					found = 1;
					break;
				}
				if (!have_first) {
					have_first = 1;
					first_io = io;
					first_bus = bus;
					first_dev = dev;
					first_func = func;
				}
			}
			if (found)
				break;
		}
	}

	if (!found && have_first) {
		io_base = first_io;
		pci_bus = first_bus;
		pci_dev = first_dev;
		pci_func = first_func;
		found = 1;
	}
	if (!found)
		return 0;

	reset_controller();

	serial_puts(SERIAL_COM1, "uhci: controller at ");
	serial_putdec(SERIAL_COM1, pci_bus);
	serial_puts(SERIAL_COM1, ":");
	serial_putdec(SERIAL_COM1, pci_dev);
	serial_puts(SERIAL_COM1, ".");
	serial_putdec(SERIAL_COM1, pci_func);
	serial_puts(SERIAL_COM1, ", 2 ports\n");
	return 1;
}

static unsigned int uhci_count(void)
{
	return found ? 1u : 0u;
}

static void uhci_info(unsigned int ctrl, unsigned int *bus, unsigned int *dev,
		      unsigned int *func, unsigned int *base, int *mmio)
{
	(void)ctrl;
	*bus = pci_bus;
	*dev = pci_dev;
	*func = pci_func;
	*base = io_base;
	*mmio = 0;
}

static unsigned int uhci_port_count(unsigned int ctrl)
{
	(void)ctrl;
	return 2;
}

static int uhci_port_connected(unsigned int ctrl, unsigned int port)
{
	unsigned int reg = (port == 0) ? USBPORTSC1 : USBPORTSC2;
	(void)ctrl;
	return (reg_readw(reg) & USBPORTSC_CCS) ? 1 : 0;
}

static int uhci_port_low_speed(unsigned int ctrl, unsigned int port)
{
	unsigned int reg = (port == 0) ? USBPORTSC1 : USBPORTSC2;
	(void)ctrl;
	return (reg_readw(reg) & USBPORTSC_LSDA) ? 1 : 0;
}

static int uhci_port_take_change(unsigned int ctrl, unsigned int port)
{
	unsigned int reg = (port == 0) ? USBPORTSC1 : USBPORTSC2;
	(void)ctrl;
	if (!(reg_readw(reg) & USBPORTSC_CSC))
		return 0;
	reg_writew(reg, USBPORTSC_CSC);   /* write-1-to-clear */
	return 1;
}

static int uhci_port_reset(unsigned int ctrl, unsigned int port)
{
	unsigned int reg = (port == 0) ? USBPORTSC1 : USBPORTSC2;
	unsigned int st;
	(void)ctrl;

	/* Assert reset (this also resets the attached device). */
	st = reg_readw(reg);
	reg_writew(reg, (unsigned short)((st & ~USBPORTSC_PE) | USBPORTSC_PR));
	delay_ms(50);

	/* Deassert reset and clear the connect/enable change bits. */
	st = reg_readw(reg);
	reg_writew(reg, (unsigned short)((st & ~USBPORTSC_PR) |
					 USBPORTSC_CSC | USBPORTSC_PEC));
	delay_ms(20);

	/* Enable the port: QEMU (and some hardware) require software to
	   set PE explicitly after a reset. */
	st = reg_readw(reg);
	reg_writew(reg, (unsigned short)(st | USBPORTSC_PE));
	delay_ms(10);

	st = reg_readw(reg);
	if (!(st & USBPORTSC_PE))
		return -1;
	return 0;
}

static int control_transfer(unsigned int dev_addr, unsigned int mps,
			    int low_speed, const unsigned char *setup,
			    unsigned char *data, unsigned int len, int dir_in)
{
	unsigned int i, ntd = 0, n_data = 0;
	unsigned int base = TD_ACTIVE | TD_CERR_3 | (low_speed ? TD_LS : 0);
	unsigned int t0;

	if (!found)
		return -1;
	if (mps == 0 || mps > 64)
		mps = 64;
	if (len > (UHCI_NUM_TD - 2) * mps)
		return -1;

	for (i = 0; i < 8; i++)
		setup_buf[i] = setup[i];

	/* SETUP stage (8 bytes, DATA0). */
	td_set(&tds[ntd++], 0, base, td_token(TD_PID_SETUP, dev_addr, 0, 0, 8),
	       (unsigned int)setup_buf);

	/* DATA stage (split into max-packet-sized TDs, DATA1/DATA0/...). */
	if (len > 0) {
		unsigned int n = (len + mps - 1) / mps;
		unsigned int offset = 0;
		unsigned int toggle = 1;
		for (i = 0; i < n; i++) {
			unsigned int chunk = len - offset;
			if (chunk > mps)
				chunk = mps;
			td_set(&tds[ntd++], 0, base,
			       td_token(dir_in ? TD_PID_IN : TD_PID_OUT,
					dev_addr, 0, toggle, chunk),
			       (unsigned int)(data + offset));
			offset += chunk;
			toggle ^= 1u;
		}
		n_data = n;
	}

	/* STATUS stage (0 bytes, DATA1). */
	td_set(&tds[ntd++], 0, base,
	       td_token(dir_in ? TD_PID_OUT : TD_PID_IN, dev_addr, 0, 1, 0), 0);

	/* Chain the TDs. */
	for (i = 0; i + 1 < ntd; i++)
		tds[i].link = (unsigned int)&tds[i + 1];
	tds[ntd - 1].link = 0x1u;

	qh.element = (unsigned int)&tds[0];

	/* Run and poll until all TDs complete. */
	reg_writew(USBCMD, USBCMD_RS | USBCMD_CF | USBCMD_MAXP);

	t0 = get_ticks_ms();
	for (;;) {
		int done = 1;
		for (i = 0; i < ntd; i++) {
			unsigned int st = tds[i].status;
			if (st & TD_ACTIVE) {
				done = 0;
				continue;
			}
			if (st & TD_ERR_MASK) {
				qh.element = 0x1u;
				return -1;
			}
		}
		if (done)
			break;
		qh_advance(&qh, tds, ntd);
		if (get_ticks_ms() - t0 > 2000) {
			qh.element = 0x1u;
			return -1;
		}
		usb_poll_relax(t0);
	}

	qh.element = 0x1u;

	{
		unsigned int total = 0;
		for (i = 0; i < n_data; i++) {
			unsigned int st = tds[1 + i].status;
			total += ((st & TD_ACTLEN) + 1) & TD_ACTLEN;
		}
		return (int)total;
	}
}

static int uhci_control_transfer(unsigned int ctrl, unsigned int addr,
				 unsigned int mps, int low_speed,
				 const unsigned char *setup,
				 unsigned char *data, unsigned int len,
				 int dir_in)
{
	int r;

	(void)ctrl;
	if (ctl_busy)
		return -1;
	ctl_busy = 1;
	r = control_transfer(addr, mps, low_speed, setup, data, len, dir_in);
	ctl_busy = 0;
	return r;
}

/* Queue the armed interrupt TD of one slot.  Only call when it is retired. */
static void int_rearm(struct uhci_int_ep *ep)
{
	ep->td.link = 0x1u;
	ep->td.buffer = (unsigned int)ep->buf;
	ep->td.token = td_token(TD_PID_IN, ep->addr, ep->ep, ep->toggle, ep->mps);
	ep->td.status = TD_ACTIVE | TD_CERR_3 | (ep->low ? TD_LS : 0);
	ep->qh.element = (unsigned int)&ep->td;
}

static int uhci_int_in_start(unsigned int ctrl, unsigned int slot,
			     unsigned int addr, unsigned int ep_num,
			     unsigned int mps, unsigned int len, int low_speed,
			     unsigned int interval)
{
	struct uhci_int_ep *ep;

	(void)ctrl;
	(void)len;   /* UHCI transfers one packet per TD; boot HID reports only */
	(void)interval;   /* UHCI polls every frame */
	if (!found || slot >= USB_HCD_INT_SLOTS)
		return -1;
	ep = &int_eps[slot];

	/* Drop any old TD from the schedule, then write the new one. */
	ep->armed = 0;
	ep->qh.element = 0x1u;
	delay_ms(2);

	ep->addr = addr;
	ep->ep = ep_num;
	ep->mps = mps ? mps : 8;
	ep->low = low_speed;
	ep->toggle = 0;   /* first report is DATA0 */
	int_rearm(ep);
	ep->armed = 1;
	return 0;
}

static int uhci_int_in_poll(unsigned int slot, unsigned char *buf,
			    unsigned int len)
{
	struct uhci_int_ep *ep;
	unsigned int st, n, i;

	if (!found || slot >= USB_HCD_INT_SLOTS)
		return 0;
	ep = &int_eps[slot];
	if (!ep->armed)
		return 0;

	st = ep->td.status;
	if (st & TD_ACTIVE)
		return 0;

	if (st & TD_ERR_NO_NAK) {
		/* Report the error but stay armed (toggle preserved). */
		int_rearm(ep);
		return -1;
	}
	if (st & TD_NAK) {
		/* Some controllers retire a NAKed TD; just retry. */
		int_rearm(ep);
		return 0;
	}

	n = ((st & TD_ACTLEN) + 1) & TD_ACTLEN;
	if (n > len)
		n = len;
	for (i = 0; i < n; i++)
		buf[i] = ep->buf[i];

	ep->toggle ^= 1u;
	int_rearm(ep);
	return (int)n;
}

static void uhci_int_in_stop(unsigned int slot)
{
	struct uhci_int_ep *ep;

	if (slot >= USB_HCD_INT_SLOTS)
		return;
	ep = &int_eps[slot];
	ep->armed = 0;
	if (found)
		ep->qh.element = 0x1u;
}

/* ---- bulk transfers --------------------------------------------------- */

/* One page holds both TD arrays (32 x 16 bytes each) and the bulk-IN bounce
 * buffer.  It is allocated on the first bulk transfer, so a machine without
 * USB storage or a USB NIC never pays for it. */
static int bulk_alloc(void)
{
	unsigned int p;

	if (bulk_in_td)
		return 0;
	p = mm_alloc_page();
	if (!p)
		return -1;
	bulk_in_td = (struct uhci_td *)p;
	bulk_out_td = (struct uhci_td *)(p + 512);
	bulk_rx = (unsigned char *)(p + 1024);
	return 0;
}

/* Build a chain of max-packet-sized TDs.  Returns the number of TDs, which
 * is at most UHCI_BULK_TD (the caller splits a longer transfer).  `in` is
 * the receive buffer, `out` the transmit buffer, `len` the bytes in this
 * chain, `toggle` the data toggle of its first packet. */
static unsigned int bulk_chain(struct uhci_td *tds, unsigned int addr,
			       unsigned int ep, unsigned int mps,
			       unsigned int toggle, int dir_in,
			       unsigned char *in, const unsigned char *out,
			       unsigned int len)
{
	unsigned int i, ntd = (len + mps - 1) / mps;

	if (ntd > UHCI_BULK_TD)
		ntd = UHCI_BULK_TD;
	if (ntd == 0)
		return 0;
	for (i = 0; i < ntd; i++) {
		unsigned int chunk = len - i * mps;
		unsigned int status = TD_ACTIVE | TD_CERR_3;
		unsigned int token;

		if (chunk > mps)
			chunk = mps;
		if (dir_in) {
			status |= TD_SPD;
			token = td_token(TD_PID_IN, addr, ep,
					 (toggle ^ i) & 1u, chunk);
			td_set(&tds[i], 0, status, token,
			       (unsigned int)(in + i * mps));
		} else {
			token = td_token(TD_PID_OUT, addr, ep,
					 (toggle ^ i) & 1u, chunk);
			td_set(&tds[i], 0, status, token,
			       (unsigned int)(out + i * mps));
		}
	}
	for (i = 0; i + 1 < ntd; i++)
		tds[i].link = (unsigned int)&tds[i + 1];
	tds[ntd - 1].link = 0x1u;
	return ntd;
}

/* Cancel an armed chain.  A TD the controller already fetched can still
 * retire, so callers that abort wait two frames before the descriptors are
 * reused (the same guard uhci_int_in_start uses). */
static void bulk_disarm(struct uhci_qh *qh, int in_flight)
{
	qh->element = 0x1u;
	if (in_flight)
		delay_ms(2);
}

static int uhci_bulk_out(unsigned int ctrl, unsigned int addr,
			 unsigned int ep, unsigned int mps,
			 const unsigned char *buf, unsigned int len,
			 int zero_packet)
{
	unsigned int off = 0, t0, packets;

	(void)ctrl;
	if (!found || !buf || !len || bulk_alloc() != 0)
		return -1;
	if (mps == 0 || mps > 64)
		mps = 64;

	if (bout_addr != addr || bout_ep != ep) {
		bout_addr = addr;
		bout_ep = ep;
		bout_toggle = 0;   /* SET_CONFIGURATION returns to DATA0 */
	}

	/* A USB Ethernet frame that ends on a max-packet boundary needs a
	 * zero-length terminator; Bulk-Only Transport carries its length in
	 * the CBW and passes zero_packet = 0. */
	packets = (len + mps - 1) / mps;
	if (zero_packet && (len % mps) == 0)
		packets++;

	t0 = get_ticks_ms();
	while (off < len) {
		unsigned int ntd, i, busy, err;

		ntd = bulk_chain(bulk_out_td, addr, ep, mps,
				 bout_toggle ^ ((off / mps) & 1u), 0, 0,
				 buf + off, len - off);
		bout_armed = 1;
		bulk_sched();
		bulk_out_qh.element = (unsigned int)&bulk_out_td[0];

		/* Wait for the whole chain.  A UHCI controller leaves a
		 * NAKed TD active; QEMU retires it, so make the same packet
		 * active again and retry it (a NAK consumes no data or
		 * toggle). */
		for (;;) {
			busy = err = 0;
			for (i = 0; i < ntd; i++) {
				unsigned int st = bulk_out_td[i].status;

				if (st & TD_ACTIVE) {
					busy = 1;
					continue;
				}
				if (st & TD_ERR_NO_NAK) {
					err = 1;
				} else if (st & TD_NAK) {
					bulk_out_td[i].status =
						TD_ACTIVE | TD_CERR_3;
					busy = 1;
				}
			}
			if (err || !busy)
				break;
			qh_advance(&bulk_out_qh, bulk_out_td, ntd);
			if (get_ticks_ms() - t0 > UHCI_BULK_TMO_MS) {
				err = 1;
				break;
			}
			usb_poll_relax(t0);
		}

		bulk_disarm(&bulk_out_qh, err);
		bout_armed = 0;
		bulk_sched();
		if (err)
			return -1;
		off += ntd * mps;
	}

	if (zero_packet && (len % mps) == 0) {
		/* One zero-length packet at the current toggle. */
		td_set(&bulk_out_td[0], 0x1u, TD_ACTIVE | TD_CERR_3,
		       td_token(TD_PID_OUT, addr, ep, bout_toggle, 0),
		       (unsigned int)(buf + len));
		bout_armed = 1;
		bulk_sched();
		bulk_out_qh.element = (unsigned int)&bulk_out_td[0];
		t0 = get_ticks_ms();
		while (bulk_out_td[0].status & TD_ACTIVE) {
			if (get_ticks_ms() - t0 > UHCI_BULK_TMO_MS) {
				bulk_disarm(&bulk_out_qh, 1);
				return -1;
			}
			usb_poll_relax(t0);
		}
		bulk_disarm(&bulk_out_qh, 0);
		bout_armed = 0;
		bulk_sched();
		if (bulk_out_td[0].status & TD_ERR_NO_NAK)
			return -1;
	}

	bout_toggle ^= packets & 1u;
	return 0;
}

static int uhci_bulk_in(unsigned int ctrl, unsigned int addr,
			unsigned int ep, unsigned int mps,
			unsigned char *buf, unsigned int len)
{
	unsigned int i, npkt, off0;
	int done = 1;

	(void)ctrl;
	if (!found || !buf || !len || bulk_alloc() != 0)
		return -1;
	if (mps == 0 || mps > 64)
		mps = 64;

	if (bin_armed && (bin_addr != addr || bin_ep != ep ||
			  bin_mps != mps)) {
		bulk_disarm(&bulk_in_qh, 1);
		bin_armed = 0;
		bulk_sched();
	}
	if (bin_addr != addr || bin_ep != ep) {
		bin_addr = addr;
		bin_ep = ep;
		bin_mps = mps;
		bin_toggle = 0;   /* SET_CONFIGURATION returns to DATA0 */
	}

	if (!bin_armed) {
		unsigned int max = UHCI_BULK_TD * mps;

		bin_want = len > max ? max : len;
		bin_done = 0;
		bin_base = bin_toggle;
		bin_ntd = bulk_chain(bulk_in_td, addr, ep, mps, bin_base,
				     1, bulk_rx, 0, bin_want);
		bin_armed = 1;
		bulk_sched();
		bulk_in_qh.element = (unsigned int)&bulk_in_td[0];
		return 0;
	}

	/* The armed chain retires in order. */
	off0 = bin_done;
	npkt = 0;
	for (i = 0; i < bin_ntd; i++) {
		unsigned int st = bulk_in_td[i].status;
		unsigned int n, chunk;

		if (st & TD_ACTIVE) {
			done = 0;   /* the device has not sent this packet */
			break;
		}
		if (st & TD_NAK) {
			/* A UHCI controller leaves a NAKed TD active; QEMU
			 * retires it.  Make the same transaction active again
			 * (toggle and buffer unchanged) so the next frame
			 * retries it instead of restarting the whole chain. */
			bulk_in_td[i].status = TD_ACTIVE | TD_CERR_3 | TD_SPD;
			if (npkt)
				qh_advance(&bulk_in_qh, bulk_in_td, bin_ntd);
			return 0;
		}
		if (st & TD_ERR_NO_NAK) {
			bulk_disarm(&bulk_in_qh, 1);
			bin_armed = 0;
			bulk_sched();
			return -1;
		}
		chunk = bin_want - bin_done;
		if (chunk > mps)
			chunk = mps;
		n = ((st & TD_ACTLEN) + 1) & TD_ACTLEN;
		if (n > chunk)
			n = chunk;
		bin_done += n;
		npkt++;
		if (n < chunk)
			break;   /* a short packet ends the transfer */
	}
	if (!done) {
		/* Not finished; nudge the element pointer (PIIX bug). */
		if (npkt)
			qh_advance(&bulk_in_qh, bulk_in_td, bin_ntd);
		return 0;
	}

	bin_armed = 0;
	bulk_sched();
	bulk_in_qh.element = 0x1u;
	bin_toggle = bin_base ^ (((off0 / mps) + npkt) & 1u);
	if (bin_done > len)
		bin_done = len;
	for (i = 0; i < bin_done; i++)
		buf[i] = bulk_rx[i];
	return (int)bin_done;
}

/* Abort the armed transfer of one direction and forget its data toggle, so
 * the next transfer starts at DATA0 (a BOT reset / SET_CONFIGURATION did the
 * same on the device). */
static void uhci_bulk_reset(unsigned int ctrl, unsigned int addr,
			    unsigned int ep, int dir_in)
{
	(void)addr;
	(void)ep;
	(void)ctrl;
	if (dir_in) {
		bulk_disarm(&bulk_in_qh, bin_armed);
		bin_armed = 0;
		bin_toggle = 0;
	} else {
		bulk_disarm(&bulk_out_qh, 1);
		bout_armed = 0;
		bout_toggle = 0;
	}
	bulk_sched();
}

const struct usb_hcd_ops usb_uhci_ops = {
	"UHCI",
	uhci_init,
	uhci_count,
	uhci_info,
	uhci_control_transfer,
	uhci_port_count,
	uhci_port_connected,
	uhci_port_low_speed,
	uhci_port_reset,
	uhci_port_take_change,
	uhci_int_in_start,
	uhci_int_in_poll,
	uhci_int_in_stop,
	uhci_bulk_out,
	uhci_bulk_in,
	uhci_bulk_reset,
	0,
	0,
	0,
};
