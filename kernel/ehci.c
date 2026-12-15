/* EHCI (USB 2.0) host controller driver.
 *
 * Scope: high-speed devices on the root ports.  The EHCI controller is paired
 * with UHCI/OHCI companions on most chipsets; low/full-speed devices are left
 * to those controllers (the hardware routes them back when a port reset shows
 * a non-high-speed device).  usb.c enumerates every controller type, so a
 * high-speed USB Ethernet dongle on EHCI and a full-speed mouse/keyboard on a
 * companion both work.
 *
 * The schedule is polled (no IRQs), like the UHCI/OHCI drivers.  All control,
 * bulk and interrupt endpoints live in the asynchronous schedule: a circular
 * QH list with the control QH after the reclamation head.  Interrupt endpoints
 * are retried every microframe rather than through the periodic list; for a
 * handful of boot HID devices the extra NAK traffic is negligible and it keeps
 * the schedule simple.
 *
 * Descriptors (frame list, QHs, qTDs, bounce buffers) come from the page
 * allocator, so the driver does not grow the kernel BSS. */

#include "usb.h"
#include "ehci.h"
#include "io.h"
#include "mm.h"
#include "paging.h"
#include "pci.h"
#include "serial.h"
#include "timer.h"

/* ---- capability / operational register offsets (bytes) ----------------- */
#define EHCI_CAP_CAPLENGTH	0x00
#define EHCI_CAP_HCSPARAMS	0x04
#define EHCI_CAP_HCCPARAMS	0x08

#define EHCI_OP_USBCMD		0x00
#define EHCI_OP_USBSTS		0x04
#define EHCI_OP_USBINTR		0x08
#define EHCI_OP_FRINDEX		0x0C
#define EHCI_OP_CTRLDSSEGMENT	0x10
#define EHCI_OP_PERIODICLIST	0x14
#define EHCI_OP_ASYNCLIST	0x18
#define EHCI_OP_CONFIGFLAG	0x40
#define EHCI_OP_PORTSC		0x44

/* USBCMD */
#define CMD_RUN			0x00000001u
#define CMD_RESET		0x00000002u
#define CMD_PSE			0x00000010u
#define CMD_ASE			0x00000020u
#define CMD_IAAD		0x00000040u
#define CMD_ITC_8		0x00080000u

/* USBSTS */
#define STS_INT			0x00000001u
#define STS_ERR			0x00000002u
#define STS_PCD			0x00000004u
#define STS_FLR			0x00000008u
#define STS_FATAL		0x00000010u
#define STS_IAA			0x00000020u
#define STS_HALT		0x00001000u
#define STS_RECL		0x00002000u
#define STS_PSS			0x00004000u
#define STS_ASS			0x00008000u

/* PORTSC */
#define PORT_CONNECT		0x00000001u
#define PORT_CSC		0x00000002u
#define PORT_PE			0x00000004u
#define PORT_PEC		0x00000008u
#define PORT_OC			0x00000010u
#define PORT_OCC		0x00000020u
#define PORT_RESUME		0x00000040u
#define PORT_SUSPEND		0x00000080u
#define PORT_RESET		0x00000100u
#define PORT_LS_MASK		0x00000C00u
#define PORT_POWER		0x00001000u
#define PORT_OWNER		0x00002000u
#define PORT_RWC		(PORT_CSC | PORT_PEC | PORT_OCC)
#define PORT_USB11(ps)		(((ps) & PORT_LS_MASK) == (1u << 10))

/* qTD token bits (EHCI 3.5.3). */
#define QTD_ACTIVE		0x00000080u
#define QTD_HALT		0x00000040u
#define QTD_DBE			0x00000020u
#define QTD_BABBLE		0x00000010u
#define QTD_XACT		0x00000008u
#define QTD_MMF			0x00000004u
#define QTD_PING		0x00000001u
#define QTD_ERRORS		(QTD_HALT | QTD_DBE | QTD_BABBLE | \
				 QTD_XACT | QTD_MMF)
#define QTD_TOGGLE		0x80000000u
#define QTD_PID_OUT		0u
#define QTD_PID_IN		1u
#define QTD_PID_SETUP		2u
#define QTD_CERR_3		(3u << 10)
#define QTD_LEN(tok)		(((tok) >> 16) & 0x7FFFu)

/* QH endpoint characteristics (EHCI 3.6). */
#define QH_DEVADDR(a)		((a) & 0x7Fu)
#define QH_ENDPT(e)		(((e) & 0x0Fu) << 8)
#define QH_EPS_HIGH		(2u << 12)
#define QH_DTC			(1u << 14)
#define QH_HEAD			(1u << 15)
#define QH_MPS(m)		(((m) & 0x7FFu) << 16)
#define QH_CTRL_EP		(1u << 27)
#define QH_RL(n)		(((n) & 7u) << 28)

/* QH endpoint capabilities. */
#define QH_MULT(n)		(((n) & 3u) << 30)

/* Link pointers: bit 0 terminates, bits 2:1 select the structure type. */
#define QH_LIST_END		1u
#define QH_NEXT(a)		(((a) & ~0x1Fu) | 0x2u)

#define EHCI_MAX_QH		(4 + USB_HCD_INT_SLOTS)
#define EHCI_QH_STRIDE		128
#define EHCI_QTD_STRIDE		64

/* One qTD can describe five 4 KB buffers, so a larger bulk-OUT transfer
 * must be split over several chained qTDs.  A 16 KiB chunk (a multiple of
 * every bulk max-packet size) always fits the five buffer pointers, even
 * when the buffer starts in the middle of a page.  Mass storage sends a
 * 62-sector (31 KiB) data stage per WRITE(10); four qTDs cover the 0x7FFF
 * byte bulk limit with room to spare. */
#define EHCI_TX_QTD		4
#define EHCI_TX_CHUNK		0x4000u
/* A cheap flash stick can NAK a data stage for seconds while it flushes its
 * internal buffer.  Waiting is better than a BOT reset mid-write; a qTD
 * error or a halted controller still ends the wait immediately. */
#define EHCI_TX_TIMEOUT_MS	5000u

struct ehci_qh {
	volatile unsigned int next;
	volatile unsigned int info1;
	volatile unsigned int info2;
	volatile unsigned int current;
	volatile unsigned int qtd_next;
	volatile unsigned int alt_next;
	volatile unsigned int token;
	volatile unsigned int buf[5];
	volatile unsigned int buf_hi[5];   /* 64-bit addressing extension */
} __attribute__((aligned(32)));

struct ehci_qtd {
	volatile unsigned int next;
	volatile unsigned int alt_next;
	volatile unsigned int token;
	volatile unsigned int buf[5];
	volatile unsigned int buf_hi[5];   /* 64-bit addressing extension */
} __attribute__((aligned(32)));

struct ehci_ctrl;

struct ehci_bulk {
	struct ehci_qh *qh;
	struct ehci_qtd *qtd;
	struct ehci_qtd *zqtd;      /* zero-length packet, bulk OUT only */
	unsigned int addr;
	unsigned int ep;
	unsigned int mps;
	unsigned int buf_len;       /* capacity of the HCD's IN bounce buffer */
	unsigned int armed_len;     /* length the current IN qTD was armed with */
	unsigned int toggle;
	unsigned int arm_ms;
	int armed;
	int sched;
	struct ehci_ctrl *owner;
};

struct ehci_int {
	struct ehci_qh *qh;
	struct ehci_qtd *qtd;
	unsigned char *buf;
	unsigned int mps;
	unsigned int buf_len;
	unsigned int toggle;
	int active;
	struct ehci_ctrl *owner;
};

struct ehci_ctrl {
	unsigned int base;      /* kernel mapping of the register BAR */
	unsigned int phys;      /* the BAR itself (reported by lsusb) */
	unsigned int cap_len;
	unsigned int bus, dev, func;
	unsigned int n_ports;
	int ppc;
	int last_port;
	unsigned int cc_ports;  /* ports handed to a companion (bitmask) */
	unsigned int hcs;
	unsigned int hcc;

	unsigned int frame_list;
	unsigned int desc_page;
	unsigned int data_page;

	struct ehci_qh *head;
	struct ehci_qh *ctl_qh;
	struct ehci_qh *bin_qh;
	struct ehci_qh *bout_qh;
	struct ehci_qh *int_qh[USB_HCD_INT_SLOTS];

	struct ehci_qtd *ctl_qtd[3];
	struct ehci_qtd *bin_qtd;
	struct ehci_qtd *bout_qtd[EHCI_TX_QTD];
	struct ehci_qtd *bout_zqtd;
	struct ehci_qtd *int_qtd[USB_HCD_INT_SLOTS];

	unsigned char *setup;
	unsigned char *rx_buf;
	unsigned char *int_buf[USB_HCD_INT_SLOTS];

	struct ehci_bulk bin;
	struct ehci_bulk bout;
	struct ehci_int ints[USB_HCD_INT_SLOTS];

	int ctl_busy;
	int recovering;
	int sched_on;
	int sched_refs;
	int halt_logged;		/* a halted controller was already reported */
	unsigned int last_async_ms;	/* last async transfer, for idle IAA */
	/* The bulk QH is shared by every device and endpoint, so the data
	 * toggle travels with (address, endpoint): 128 addresses x 16
	 * endpoints bits per direction.  Resetting it to DATA0 on a switch
	 * makes real hardware discard the first packet, and keying only by
	 * address breaks multifunction devices whose interfaces use different
	 * bulk endpoint pairs.  Both 256-byte tables live in one page-allocated
	 * block (the kernel BSS budget is below the 0x9C000 wall). */
	unsigned int toggle_page;
	unsigned char *bin_toggle;
	unsigned char *bout_toggle;
	unsigned char addr_port[128];
};

static struct ehci_ctrl *ctrls;
static unsigned int n_ctrls;
_Static_assert(sizeof(struct ehci_ctrl) * USB_HCD_MAX_CTRL <= 4096,
	       "EHCI controller state must fit one page");
static struct ehci_int *slot_int[USB_HCD_INT_SLOTS];

static int ehci_start(struct ehci_ctrl *c);

static unsigned int rd32(unsigned int addr)
{
	return *(volatile unsigned int *)addr;
}

static void wr32(unsigned int addr, unsigned int val)
{
	*(volatile unsigned int *)addr = val;
}

static unsigned int op_reg(struct ehci_ctrl *c, unsigned int off)
{
	return c->base + c->cap_len + off;
}

/* A halted controller ignores every transfer; a bulk data buffer error (for
 * example an over-long qTD buffer list) leaves it in exactly that state. */
static int ehci_halted(struct ehci_ctrl *c)
{
	return (rd32(op_reg(c, EHCI_OP_USBSTS)) & STS_HALT) != 0;
}

/* The asynchronous schedule is only enabled while a transfer or an armed
 * interrupt endpoint needs it.  With it off the controller stops fetching
 * QHs and qTDs, which lets the package reach deep C-states while the
 * machine is idle; the port hotplug watcher only reads PORTSC and does not
 * need the schedule. */
static void ehci_sched_set(struct ehci_ctrl *c, int on)
{
	unsigned int v, t0;

	if (on == c->sched_on) {
		/* The software flag can be stale if the controller lost ASE
		 * (an error or an unexpected reset); re-check the hardware
		 * before assuming the async schedule is running. */
		if (!on || (rd32(op_reg(c, EHCI_OP_USBCMD)) & CMD_ASE))
			return;
	}
	v = rd32(op_reg(c, EHCI_OP_USBCMD));
	if (on) {
		wr32(op_reg(c, EHCI_OP_USBCMD), v | CMD_ASE);
		t0 = get_ticks_ms();
		while (!(rd32(op_reg(c, EHCI_OP_USBSTS)) & STS_ASS)) {
			if (get_ticks_ms() - t0 > 10)
				break;
		}
	} else {
		/* Clear ASE and let the controller retire the current
		 * microframe; a pending IAA status must be acknowledged or the
		 * next enable can stall. */
		wr32(op_reg(c, EHCI_OP_USBCMD), v & ~CMD_ASE);
		t0 = get_ticks_ms();
		while (rd32(op_reg(c, EHCI_OP_USBSTS)) & STS_ASS) {
			if (get_ticks_ms() - t0 > 10)
				break;
		}
		wr32(op_reg(c, EHCI_OP_USBSTS), STS_IAA);
	}
	c->sched_on = on;
}

static void ehci_sched_get(struct ehci_ctrl *c)
{
	c->sched_refs++;
	ehci_sched_set(c, 1);
}

static void ehci_sched_put(struct ehci_ctrl *c)
{
	if (c->sched_refs > 0)
		c->sched_refs--;
	if (!c->sched_refs)
		ehci_sched_set(c, 0);
}

static unsigned int port_reg(struct ehci_ctrl *c, unsigned int port)
{
	return c->base + c->cap_len + EHCI_OP_PORTSC + port * 4u;
}

static void delay_ms(unsigned int ms)
{
	usb_delay_ms(ms);    /* sleeps inside a sleepable scan */
}

static void zero_region(unsigned int addr, unsigned int len)
{
	unsigned int *p = (unsigned int *)addr;
	while (len >= 4) {
		*p++ = 0;
		len -= 4;
	}
}

static int ep_toggle_get(struct ehci_ctrl *c, int dir_in,
			 unsigned int addr, unsigned int ep)
{
	unsigned char *t;
	unsigned int idx;

	if (!c->bin_toggle || addr >= 128 || ep < 1 || ep > 15)
		return 0;
	t = dir_in ? c->bin_toggle : c->bout_toggle;
	idx = addr * 16u + ep;
	return (t[idx >> 3] >> (idx & 7u)) & 1;
}

static void ep_toggle_set(struct ehci_ctrl *c, int dir_in,
			  unsigned int addr, unsigned int ep, int v)
{
	unsigned char *t;
	unsigned int idx;
	unsigned char bit;

	if (!c->bin_toggle || addr >= 128 || ep < 1 || ep > 15)
		return;
	t = dir_in ? c->bin_toggle : c->bout_toggle;
	idx = addr * 16u + ep;
	bit = (unsigned char)(1u << (idx & 7u));
	if (v)
		t[idx >> 3] |= bit;
	else
		t[idx >> 3] &= (unsigned char)~bit;
}

static void zero_ctrl(struct ehci_ctrl *c)
{
	unsigned char *p = (unsigned char *)c;
	unsigned int i;

	for (i = 0; i < sizeof(*c); i++)
		p[i] = 0;
}

/* ---- descriptor helpers ------------------------------------------------ */
static void qh_init(struct ehci_qh *qh)
{
	unsigned int i;

	qh->info1 = 0;
	qh->info2 = 0;
	qh->current = 0;
	qh->qtd_next = QH_LIST_END;
	qh->alt_next = QH_LIST_END;
	qh->token = QTD_HALT;
	for (i = 0; i < 5; i++) {
		qh->buf[i] = 0;
		qh->buf_hi[i] = 0;
	}
}

static void qh_configure(struct ehci_qh *qh, unsigned int addr,
			 unsigned int ep, unsigned int mps, int control)
{
	qh->info1 = QH_DEVADDR(addr) | QH_ENDPT(ep) | QH_EPS_HIGH |
		    QH_MPS(mps) | QH_RL(4);
	if (control)
		qh->info1 |= QH_CTRL_EP | QH_DTC;
	qh->info2 = QH_MULT(1);
}

static void qh_arm(struct ehci_qh *qh, struct ehci_qtd *qtd)
{
	__asm__ volatile ("" ::: "memory");
	qh->qtd_next = (unsigned int)qtd;
	qh->alt_next = QH_LIST_END;
	qh->token &= (QTD_TOGGLE | QTD_PING);
	__asm__ volatile ("" ::: "memory");
}

static void qh_disarm(struct ehci_qh *qh)
{
	qh->qtd_next = QH_LIST_END;
	qh->token = (qh->token & (QTD_TOGGLE | QTD_PING)) | QTD_HALT;
	__asm__ volatile ("" ::: "memory");
}

/* Fill one qTD.  Up to five 4 KB pages are described (all current callers
   are well below that); the C_PAGE field starts at zero. */
static void qtd_fill(struct ehci_qtd *qtd, const void *buf, unsigned int len,
		     unsigned int pid, int toggle)
{
	unsigned int addr = (unsigned int)buf;
	unsigned int left, chunk, i;

	qtd->next = QH_LIST_END;
	qtd->alt_next = QH_LIST_END;
	for (i = 0; i < 5; i++) {
		qtd->buf[i] = 0;
		qtd->buf_hi[i] = 0;
	}
	qtd->token = ((len & 0x7FFFu) << 16) |
		     ((pid & 3u) << 8) | QTD_CERR_3 | QTD_ACTIVE |
		     (toggle ? QTD_TOGGLE : 0);

	/* Keep the caller's buffer pointer even for a zero-length qTD: the
	 * bulk-OUT zero-length packet points one past the data, and some
	 * controllers fault on a null buffer (a control status stage passes
	 * NULL and does not use it). */
	qtd->buf[0] = addr;
	if (!len)
		return;

	left = len;
	chunk = 0x1000u - (addr & 0xFFFu);
	if (chunk > left)
		chunk = left;
	left -= chunk;
	addr += chunk;

	i = 1;
	while (left && i < 5) {
		qtd->buf[i++] = addr & 0xFFFFF000u;
		chunk = (left > 0x1000u) ? 0x1000u : left;
		left -= chunk;
		addr += chunk;
	}
}

static int qtd_error(unsigned int token)
{
	return (token & QTD_ERRORS) != 0;
}

/* Wait for the qTD to retire.  If early is non-NULL and has halted, stop
   waiting immediately (a control data-stage STALL leaves the status qTD
   armed forever). */
static int qtd_wait(struct ehci_qtd *qtd, struct ehci_qtd *early,
		    unsigned int ms)
{
	unsigned int t0 = get_ticks_ms();

	while (qtd->token & QTD_ACTIVE) {
		if (early && !(early->token & QTD_ACTIVE) &&
		    (early->token & QTD_HALT))
			return -1;
		if (get_ticks_ms() - t0 >= ms)
			return -1;
		usb_poll_relax(t0);
		__asm__ volatile ("pause");
	}
	return 0;
}

/* ---- bulk endpoints ---------------------------------------------------- */
static void bulk_stop(struct ehci_bulk *b)
{
	if (b->qh)
		qh_disarm(b->qh);
	if (b->qtd)
		b->qtd->token = 0;
	if (b->zqtd)
		b->zqtd->token = 0;
	b->armed = 0;
	if (b->sched && b->owner) {
		ehci_sched_put(b->owner);
		b->sched = 0;
	}
}

static void bulk_reset(struct ehci_bulk *b)
{
	bulk_stop(b);
	b->addr = 0xFFFFFFFFu;
	b->ep = 0;
	b->mps = 0;
	b->buf_len = 0;
	b->armed_len = 0;
	b->toggle = 0;
}

static void bulk_configure(struct ehci_bulk *b, unsigned int addr,
			   unsigned int ep, unsigned int mps,
			   unsigned int buf_len, int dir_in)
{
	struct ehci_ctrl *c = b->owner;

	if (b->addr == addr && b->ep == ep && b->mps == mps)
		return;
	bulk_stop(b);
	/* A QH carries the endpoint data toggle, and this one is reused for
	 * every device and endpoint.  Save the outgoing (addr, ep) toggle and
	 * restore the incoming one, or the first packet after a switch is
	 * DATA0 while the device expects DATA1 (and silently discards it). */
	ep_toggle_set(c, dir_in, b->addr, b->ep, (int)b->toggle);
	b->addr = addr;
	b->ep = ep;
	b->mps = mps;
	b->buf_len = buf_len;
	b->armed_len = 0;
	b->toggle = (unsigned int)ep_toggle_get(c, dir_in, addr, ep);
	qh_init(b->qh);                 /* keeps the link pointer out of it */
	qh_configure(b->qh, addr, ep, mps, 0);
	b->qh->token = 0;               /* DATA0, not halted */
	b->armed = 0;
}

/* Restart a halted controller.  A Host System Error stops it completely:
 * every later qTD stays ACTIVE until the 2 s deadline.  The device addresses
 * are not guaranteed to survive a host controller reset, so bump the USB
 * generation: the kworker's HID watcher then runs a full bus scan (and the
 * mass-storage probes re-enumerate) once the caller releases the bus. */
static int ehci_recover(struct ehci_ctrl *c)
{
	unsigned int i;

	if (!ehci_halted(c))
		return 0;
	if (!c->halt_logged) {
		c->halt_logged = 1;
		serial_puts(SERIAL_COM1, "ehci: controller halted, restarting\n");
	}
	if (ehci_start(c) < 0)
		return -1;
	bulk_reset(&c->bin);
	bulk_reset(&c->bout);
	for (i = 0; i < 256; i++) {
		c->bin_toggle[i] = 0;
		c->bout_toggle[i] = 0;
	}
	for (i = 0; i < USB_HCD_INT_SLOTS; i++) {
		c->ints[i].active = 0;
		qh_disarm(c->ints[i].qh);
	}
	c->ctl_busy = 0;
	c->last_async_ms = 0;
	usb_generation_bump();
	return 1;
}

/* Ask the controller to release the async-schedule state it has cached.
 * NVIDIA/MCP79 can keep a halted QH's old qTD cached and never fetch the
 * re-armed one, so the first transfer after an idle gap (a USB disk's first
 * read after enumeration) stays ACTIVE and times out forever.  Linux and
 * U-Boot work around this with the IAAD doorbell. */
static void ehci_iaa_wait(struct ehci_ctrl *c)
{
	unsigned int v, t0;

	if (rd32(op_reg(c, EHCI_OP_USBSTS)) & STS_HALT) {
		serial_puts(SERIAL_COM1, "ehci: controller halted\n");
		return;
	}
	/* Drop a stale acknowledgement before ringing the doorbell. */
	wr32(op_reg(c, EHCI_OP_USBSTS), STS_IAA);
	v = rd32(op_reg(c, EHCI_OP_USBCMD));
	wr32(op_reg(c, EHCI_OP_USBCMD), v | CMD_IAAD);
	t0 = get_ticks_ms();
	while (!(rd32(op_reg(c, EHCI_OP_USBSTS)) & STS_IAA)) {
		if (get_ticks_ms() - t0 > 10) {
			serial_puts(SERIAL_COM1, "ehci: IAA timeout\n");
			break;
		}
		usb_poll_relax(t0);
	}
	wr32(op_reg(c, EHCI_OP_USBSTS), STS_IAA);
}

static void bulk_arm(struct ehci_bulk *b)
{
	unsigned int now;

	if (!b->sched && b->owner) {
		ehci_sched_get(b->owner);
		b->sched = 1;
	}
	now = get_ticks_ms();
	if (b->owner && b->owner->last_async_ms &&
	    now - b->owner->last_async_ms >= 100)
		ehci_iaa_wait(b->owner);
	if (b->owner)
		b->owner->last_async_ms = now;
	b->qh->token = (b->qh->token & QTD_PING) |
		       (b->toggle ? QTD_TOGGLE : 0);
	qh_arm(b->qh, b->qtd);
	b->armed = 1;
	b->arm_ms = now;
}

static int ehci_bulk_out(unsigned int ctrl, unsigned int addr,
			 unsigned int ep, unsigned int mps,
			 const unsigned char *buf, unsigned int len,
			 int zero_packet)
{
	struct ehci_ctrl *c;
	struct ehci_bulk *b;
	struct ehci_qtd *q[EHCI_TX_QTD + 1];
	unsigned int nqtd = 0, off = 0, left, t0, token, i;
	unsigned int fail_token = 0;
	int zlp, err = 0;

	if (ctrl >= n_ctrls || !buf || !len ||
	    len > EHCI_TX_QTD * EHCI_TX_CHUNK)
		return -1;
	c = &ctrls[ctrl];
	b = &c->bout;
	if (!b->qh || !b->qtd || !b->zqtd)
		return -1;
	if (mps < 1)
		mps = 512;
	if (mps > 1024)
		mps = 1024;

	if (ehci_halted(c)) {
		ehci_recover(c);
		return -1;
	}

	bulk_configure(b, addr, ep, mps, 0, 0);
	bulk_stop(b);
	for (i = 0; i < EHCI_TX_QTD; i++)
		c->bout_qtd[i]->token = 0;
	b->qtd = c->bout_qtd[0];

	/* Split the transfer into qTDs of at most 16 KiB.  A qTD can only
	 * name five 4 KB buffers; sending the 62-sector mass-storage data
	 * stage in one qTD overran that list and halted the controller.
	 * Every chunk but the last is a multiple of the max packet size, so
	 * a packet never spans qTDs and the device cannot mistake a chunk
	 * boundary for the end of the data stage. */
	left = len;
	while (left) {
		unsigned int n = left > EHCI_TX_CHUNK ? EHCI_TX_CHUNK : left;

		q[nqtd] = c->bout_qtd[nqtd];
		qtd_fill(q[nqtd], buf + off, n, QTD_PID_OUT, 0);
		if (nqtd)
			q[nqtd - 1]->next = (unsigned int)q[nqtd];
		off += n;
		left -= n;
		nqtd++;
	}

	/* A bulk transfer that ends on a max-packet boundary needs a
	   zero-length packet when its protocol delimits the message by a short
	   packet (USB Ethernet).  Bulk-Only Transport instead puts the exact
	   length in the CBW; an unexpected ZLP is NAKed forever by real
	   devices, so usbmsc passes zero_packet = 0. */
	zlp = zero_packet && (len % mps) == 0;
	if (zlp) {
		/* A qTD has to name a buffer even when it sends no bytes;
		 * point it one past the data. */
		qtd_fill(b->zqtd, buf + len, 0, QTD_PID_OUT, 0);
		q[nqtd - 1]->next = (unsigned int)b->zqtd;
		q[nqtd++] = b->zqtd;
	}
	bulk_arm(b);

	/* Wait for the whole chain.  A qTD that halts (a STALL or a host
	 * error) must stop the wait at once; waiting only on the last qTD
	 * would spend the full 2 s deadline on a dead transfer. */
	t0 = get_ticks_ms();
	for (;;) {
		unsigned int busy = 0;

		for (i = 0; i < nqtd; i++) {
			token = q[i]->token;
			if (token & QTD_ACTIVE)
				busy = 1;
			else if (qtd_error(token)) {
				err = 1;
				if (!fail_token)
					fail_token = token;
			}
		}
		if (!busy || err)
			break;
		if (get_ticks_ms() - t0 >= EHCI_TX_TIMEOUT_MS)
			break;
		if (ehci_halted(c)) {
			err = 1;
			break;
		}
		usb_poll_relax(t0);
		__asm__ volatile ("pause");
	}

	if (!err && (q[nqtd - 1]->token & QTD_ACTIVE)) {
		err = 1;
		fail_token = q[nqtd - 1]->token;
	}
	bulk_stop(b);

	if (err) {
		serial_puts(SERIAL_COM1, "ehci: bulk out failed len ");
		serial_putdec(SERIAL_COM1, len);
		serial_puts(SERIAL_COM1, " token ");
		serial_puthex(SERIAL_COM1, fail_token);
		serial_puts(SERIAL_COM1, " sts ");
		serial_puthex(SERIAL_COM1, rd32(op_reg(c, EHCI_OP_USBSTS)));
		serial_putc(SERIAL_COM1, '\n');
		/* A failed transfer may have advanced the data toggle or
		 * left the endpoint out of sync. */
		if (ehci_halted(c))
			ehci_recover(c);
		bulk_reset(b);
		return -1;
	}

	{
		unsigned int packets = (len + mps - 1) / mps;

		if (zlp)
			packets++;
		b->toggle ^= packets & 1u;
	}
	c->halt_logged = 0;
	return 0;
}

/* One page of bounce buffer; the caller's buffer stays stable while the
   completed transfer is consumed (see usb_hcd.h). */
#define EHCI_RX_MAX	2048u

static int ehci_bulk_in(unsigned int ctrl, unsigned int addr,
			unsigned int ep, unsigned int mps,
			unsigned char *buf, unsigned int len)
{
	struct ehci_ctrl *c;
	struct ehci_bulk *b;
	unsigned int token, raw, packets, actual, i, alen;

	if (ctrl >= n_ctrls || !buf || !len)
		return -1;
	c = &ctrls[ctrl];
	b = &c->bin;
	if (!b->qh || !b->qtd || !c->rx_buf)
		return -1;
	if (mps < 1)
		mps = 512;
	if (mps > 1024)
		mps = 1024;

	if (ehci_halted(c)) {
		ehci_recover(c);
		return -1;
	}

	bulk_configure(b, addr, ep, mps, EHCI_RX_MAX, 1);

	if (!b->armed) {
		/* Arm exactly the length this call is waiting for.  A device
		 * that ends a transfer which is an exact multiple of the max
		 * packet size without a zero-length packet leaves a larger
		 * qTD active forever (the ION's SanDisk does this for every
		 * 512-byte sector read).  Do not pre-arm the next transfer:
		 * the next call's length can be smaller, because a BOT data
		 * stage's final chunk need not fill the whole bounce buffer. */
		alen = len > EHCI_RX_MAX ? EHCI_RX_MAX : len;
		b->armed_len = alen;
		qtd_fill(b->qtd, c->rx_buf, alen, QTD_PID_IN, 0);
		bulk_arm(b);
		return 0;
	}

	token = b->qtd->token;
	if (token & QTD_ACTIVE)
		return 0;

	b->armed = 0;
	if (qtd_error(token)) {
		serial_puts(SERIAL_COM1, "ehci: bulk in error addr ");
		serial_putdec(SERIAL_COM1, addr);
		serial_puts(SERIAL_COM1, " ep ");
		serial_putdec(SERIAL_COM1, ep);
		serial_puts(SERIAL_COM1, " tok ");
		serial_puthex(SERIAL_COM1, token);
		serial_putc(SERIAL_COM1, '\n');
		/* A qTD error also leaves the endpoint's data toggle
		 * unreliable; drop the state so the next transfer starts at
		 * DATA0 with a fresh QH/qTD. */
		if (ehci_halted(c))
			ehci_recover(c);
		bulk_reset(b);
		return -2;      /* endpoint halted (usually a STALL) */
	}

	raw = QTD_LEN(token) <= b->armed_len ?
		b->armed_len - QTD_LEN(token) : 0;
	actual = raw;
	if (actual > len)
		actual = len;
	for (i = 0; i < actual; i++)
		buf[i] = c->rx_buf[i];

	/* A bulk IN transfer ends with a short packet; a zero-length
	   packet also counts as one successful transaction. */
	packets = raw ? (raw + b->mps - 1) / b->mps : 1;
	b->toggle ^= packets & 1u;

	qh_disarm(b->qh);
	return (int)actual;
}

/* Cancel a bulk transfer and clear the endpoint state, including the data
 * toggle.  A timed-out bulk-IN qTD otherwise stays armed forever and every
 * later transfer sees it as busy; a BOT reset also leaves the device at
 * DATA0 while the host would keep its old toggle. */
static void ehci_bulk_reset(unsigned int ctrl, unsigned int addr,
			    unsigned int ep, int dir_in)
{
	struct ehci_ctrl *c;
	struct ehci_bulk *b;

	if (ctrl >= n_ctrls)
		return;
	c = &ctrls[ctrl];
	b = dir_in ? &c->bin : &c->bout;
	/* The caller has reset this device's endpoint toggle (CLEAR_FEATURE
	 * or SET_CONFIGURATION), even when the shared QH currently serves a
	 * different address or endpoint.  Clearing one endpoint leaves the
	 * device's other interface bulk pipe alone. */
	ep_toggle_set(c, dir_in, addr, ep, 0);
	if (b->addr == addr && b->ep == ep) {
		unsigned int token = b->qtd->token;

		if ((token & QTD_ACTIVE) &&
		    get_ticks_ms() - b->arm_ms > 100) {
			unsigned int port = b->addr < 128 ?
				c->addr_port[b->addr] : 0xFF;
			unsigned int ps = 0;

			if (port < c->n_ports)
				ps = rd32(port_reg(c, port));
			serial_puts(SERIAL_COM1, "ehci: stuck bulk ");
			serial_puts(SERIAL_COM1, dir_in ? "in" : "out");
			serial_puts(SERIAL_COM1, " sts ");
			serial_puthex(SERIAL_COM1,
				      rd32(op_reg(c, EHCI_OP_USBSTS)));
			serial_puts(SERIAL_COM1, " cmd ");
			serial_puthex(SERIAL_COM1,
				      rd32(op_reg(c, EHCI_OP_USBCMD)));
			serial_puts(SERIAL_COM1, " qtd ");
			serial_puthex(SERIAL_COM1, token);
			serial_puts(SERIAL_COM1, " qh ");
			serial_puthex(SERIAL_COM1, b->qh->token);
			serial_puts(SERIAL_COM1, " cur ");
			serial_puthex(SERIAL_COM1, b->qh->current);
			serial_puts(SERIAL_COM1, " port ");
			serial_putdec(SERIAL_COM1, port + 1);
			serial_puts(SERIAL_COM1, " ps ");
			serial_puthex(SERIAL_COM1, ps);
			serial_puts(SERIAL_COM1, " addr ");
			serial_putdec(SERIAL_COM1, b->addr);
			serial_puts(SERIAL_COM1, " ep ");
			serial_putdec(SERIAL_COM1, b->ep);
			serial_puts(SERIAL_COM1, " tgl ");
			serial_putdec(SERIAL_COM1, b->toggle);
			serial_putc(SERIAL_COM1, '\n');
		}
		if (c->sched_on && (token & QTD_ACTIVE))
			ehci_iaa_wait(c);
		bulk_reset(b);
		if (ehci_halted(c))
			ehci_recover(c);
	}
}

/* ---- interrupt-IN endpoints ------------------------------------------- */
static void int_arm(struct ehci_int *in)
{
	in->qh->token = (in->qh->token & QTD_PING) |
			(in->toggle ? QTD_TOGGLE : 0);
	qh_arm(in->qh, in->qtd);
}

static void ehci_int_in_stop(unsigned int slot)
{
	struct ehci_int *in;

	if (slot >= USB_HCD_INT_SLOTS)
		return;
	in = slot_int[slot];
	if (!in)
		return;
	{
		int was_active = in->active;

		in->active = 0;
		if (in->qh)
			qh_disarm(in->qh);
		if (in->qtd)
			in->qtd->token = 0;
		slot_int[slot] = 0;
		if (was_active && in->owner)
			ehci_sched_put(in->owner);
	}
}

static int ehci_int_in_start(unsigned int ctrl, unsigned int slot,
			     unsigned int addr, unsigned int ep,
			     unsigned int mps, unsigned int len, int low_speed,
			     unsigned int interval)
{
	struct ehci_ctrl *c;
	struct ehci_int *in;

	(void)interval;   /* the async QH list is serviced every frame */
	if (ctrl >= n_ctrls || slot >= USB_HCD_INT_SLOTS || low_speed)
		return -1;
	c = &ctrls[ctrl];
	in = &c->ints[slot];
	if (!in->qh || !in->qtd || !in->buf)
		return -1;

	ehci_int_in_stop(slot);

	in->mps = mps ? mps : 8;
	if (in->mps > 1024)
		in->mps = 1024;
	if (!len)
		len = in->mps;
	if (len > USB_INT_MAX)
		len = USB_INT_MAX;
	in->buf_len = len;

	qh_init(in->qh);
	in->qh->info1 = QH_DEVADDR(addr) | QH_ENDPT(ep) | QH_EPS_HIGH |
			QH_MPS(in->mps) | QH_RL(4);
	in->qh->info2 = QH_MULT(1);
	in->qh->token = 0;
	in->toggle = 0;                 /* first report is DATA0 */

	qtd_fill(in->qtd, in->buf, in->buf_len, QTD_PID_IN, 0);
	int_arm(in);
	in->active = 1;
	slot_int[slot] = in;
	ehci_sched_get(c);
	return 0;
}

static int ehci_int_in_poll(unsigned int slot, unsigned char *buf,
			    unsigned int len)
{
	struct ehci_int *in;
	unsigned int token, raw, packets, actual, i;

	if (slot >= USB_HCD_INT_SLOTS)
		return 0;
	in = slot_int[slot];
	if (!in || !in->active)
		return 0;
	if (ehci_halted(in->owner)) {
		ehci_recover(in->owner);
		return 0;
	}

	token = in->qtd->token;
	if (token & QTD_ACTIVE)
		return 0;

	if (qtd_error(token)) {
		qh_disarm(in->qh);
		qtd_fill(in->qtd, in->buf, in->buf_len, QTD_PID_IN, 0);
		int_arm(in);
		return -1;
	}

	raw = QTD_LEN(token) <= in->buf_len ?
		in->buf_len - QTD_LEN(token) : 0;
	actual = raw;
	if (actual > len)
		actual = len;
	for (i = 0; i < actual; i++)
		buf[i] = in->buf[i];

	packets = raw ? (raw + in->mps - 1) / in->mps : 1;
	in->toggle ^= packets & 1u;

	qh_disarm(in->qh);
	qtd_fill(in->qtd, in->buf, in->buf_len, QTD_PID_IN, 0);
	int_arm(in);
	return (int)actual;
}

/* ---- control transfers ------------------------------------------------- */
static void ehci_ctl_fail(struct ehci_ctrl *c, const char *why,
			  unsigned int addr, unsigned int len, int dir_in,
			  const unsigned char *setup,
			  unsigned int t0_tok, unsigned int t1_tok,
			  unsigned int t2_tok)
{
	serial_puts(SERIAL_COM1, "ehci: ctl ");
	serial_puts(SERIAL_COM1, why);
	serial_puts(SERIAL_COM1, " pci ");
	serial_putdec(SERIAL_COM1, c->bus);
	serial_puts(SERIAL_COM1, ":");
	serial_putdec(SERIAL_COM1, c->dev);
	serial_puts(SERIAL_COM1, ".");
	serial_putdec(SERIAL_COM1, c->func);
	serial_puts(SERIAL_COM1, " addr ");
	serial_putdec(SERIAL_COM1, addr);
	serial_puts(SERIAL_COM1, " req ");
	serial_puthex(SERIAL_COM1, setup[0]);
	serial_putc(SERIAL_COM1, '/');
	serial_puthex(SERIAL_COM1, setup[1]);
	serial_puts(SERIAL_COM1, " val ");
	serial_putdec(SERIAL_COM1, (unsigned int)setup[2] |
		      ((unsigned int)setup[3] << 8));
	serial_puts(SERIAL_COM1, " idx ");
	serial_putdec(SERIAL_COM1, (unsigned int)setup[4] |
		      ((unsigned int)setup[5] << 8));
	serial_puts(SERIAL_COM1, " len ");
	serial_putdec(SERIAL_COM1, len);
	serial_puts(SERIAL_COM1, dir_in ? " in" : " out");
	serial_puts(SERIAL_COM1, " port ");
	serial_putdec(SERIAL_COM1, c->last_port + 1);
	serial_puts(SERIAL_COM1, " ps ");
	serial_puthex(SERIAL_COM1, c->last_port >= 0 ?
		      rd32(port_reg(c, (unsigned int)c->last_port)) : 0);
	serial_puts(SERIAL_COM1, "\nehci:   tok ");
	serial_puthex(SERIAL_COM1, t0_tok);
	serial_putc(SERIAL_COM1, ' ');
	serial_puthex(SERIAL_COM1, t1_tok);
	serial_putc(SERIAL_COM1, ' ');
	serial_puthex(SERIAL_COM1, t2_tok);
	serial_putc(SERIAL_COM1, '\n');
}

static int ehci_control(struct ehci_ctrl *c, unsigned int addr,
			unsigned int mps, int low_speed,
			const unsigned char *setup, unsigned char *data,
			unsigned int len, int dir_in)
{
	struct ehci_qh *qh;
	struct ehci_qtd *q0, *q1, *q2, *last, *early;
	unsigned int i, actual = 0, residual;

	(void)mps;
	if (!c->ctl_qh || !c->setup || !setup || c->ctl_busy || low_speed)
		return -1;
	if (len && !data)
		return -1;
	if (ehci_halted(c)) {
		ehci_recover(c);
		return -1;
	}

	qh = c->ctl_qh;
	q0 = c->ctl_qtd[0];
	q1 = c->ctl_qtd[1];
	q2 = c->ctl_qtd[2];
	ehci_sched_get(c);
	c->ctl_busy = 1;

	{
		unsigned int now = get_ticks_ms();

		if (c->last_async_ms && now - c->last_async_ms >= 100)
			ehci_iaa_wait(c);
		c->last_async_ms = now;
	}

	for (i = 0; i < 8; i++)
		c->setup[i] = setup[i];

	qh_init(qh);
	qh_configure(qh, addr, 0, 64, 1);
	qh->token = 0;                  /* control toggles come from the qTDs */

	qtd_fill(q0, c->setup, 8, QTD_PID_SETUP, 0);
	if (len) {
		qtd_fill(q1, data, len,
			 dir_in ? QTD_PID_IN : QTD_PID_OUT, 1);
		qtd_fill(q2, 0, 0,
			 dir_in ? QTD_PID_OUT : QTD_PID_IN, 1);
		q0->next = (unsigned int)q1;
		q1->next = (unsigned int)q2;
		last = q2;
		early = q1;
	} else {
		qtd_fill(q2, 0, 0, QTD_PID_IN, 1);
		q0->next = (unsigned int)q2;
		last = q2;
		early = q0;
	}
	q2->next = QH_LIST_END;

	qh_arm(qh, q0);
	if (qtd_wait(last, early, 2000) < 0) {
		ehci_ctl_fail(c, "timeout", addr, len, dir_in, setup,
			      q0->token, q1->token, q2->token);
		qh_disarm(qh);
		delay_ms(1);
		c->ctl_busy = 0;
		ehci_sched_put(c);
		if (ehci_halted(c))
			ehci_recover(c);
		return -1;
	}
	qh_disarm(qh);

	/* A setup-stage error whose data and status stages completed is a
	 * latched retry, not a failure: the VT8237 sets Transaction Error on
	 * the setup qTD when its first setup attempt times out (the device is
	 * still applying the new address) and the retry succeeds.  The
	 * descriptor/response in the data stage is valid, and a real setup
	 * stall leaves the later qTDs active and ends in qtd_wait instead. */
	if (qtd_error(q2->token) || (len && qtd_error(q1->token))) {
		ehci_ctl_fail(c, "error", addr, len, dir_in, setup,
			      q0->token, q1->token, q2->token);
		if (data && len >= 8) {
			serial_puts(SERIAL_COM1, "ehci:   data ");
			for (i = 0; i < 8; i++) {
				serial_puthex(SERIAL_COM1, data[i]);
				serial_putc(SERIAL_COM1, ' ');
			}
			serial_putc(SERIAL_COM1, '\n');
		}
		c->ctl_busy = 0;
		ehci_sched_put(c);
		if (ehci_halted(c))
			ehci_recover(c);
		return -1;
	}

	if (len && dir_in) {
		residual = QTD_LEN(q1->token);
		actual = residual >= len ? 0 : len - residual;
	} else if (len) {
		actual = len;
	}

	/* The device changes address after the status stage.  Remember which
	   root port it came from so a port reset can drop this controller's
	   bulk state without touching an unrelated port. */
	if (addr == 0 && setup[0] == 0x00 && setup[1] == 0x05) {
		unsigned int new_addr = (unsigned int)setup[2] |
					((unsigned int)setup[3] << 8);
		if (new_addr > 0 && new_addr < 128 && c->last_port >= 0)
			c->addr_port[new_addr] = (unsigned char)c->last_port;
	}

	c->ctl_busy = 0;
	ehci_sched_put(c);

	/* Some devices need a short gap before they accept the next SETUP:
	 * the Alcor card reader timed out its 32-byte config-descriptor read
	 * when it followed the 9-byte header immediately (the controller
	 * exhausted its setup retries and halted the qTD).  A 20 ms settle
	 * makes enumeration repeatable. */
	delay_ms(20);
	return (int)actual;
}

static int ehci_control_transfer(unsigned int ctrl, unsigned int addr,
				 unsigned int mps, int low_speed,
				 const unsigned char *setup,
				 unsigned char *data, unsigned int len,
				 int dir_in)
{
	unsigned int try;
	int r;

	if (ctrl >= n_ctrls)
		return -1;
	for (try = 0; try < 2; try++) {
		r = ehci_control(&ctrls[ctrl], addr, mps, low_speed, setup,
				 data, len, dir_in);
		if (r >= 0)
			return r;
		/* The VT8237 occasionally misses the first SETUP after a
		 * burst of transfers (the card reader's CLEAR_FEATURE after a
		 * failed BOT command); the same request works on a retry. */
		delay_ms(20);
	}
	return -1;
}

/* ---- root hub ports ---------------------------------------------------- */
static void port_endpoints_reset(struct ehci_ctrl *c, unsigned int port)
{
	unsigned int i;

	if (c->bin.addr < 128 && c->addr_port[c->bin.addr] == port)
		bulk_reset(&c->bin);
	if (c->bout.addr < 128 && c->addr_port[c->bout.addr] == port)
		bulk_reset(&c->bout);
	for (i = 0; i < 128; i++)
		if (c->addr_port[i] == port)
			c->addr_port[i] = 0xFF;
}

static unsigned int ehci_port_count(unsigned int ctrl)
{
	return ctrl < n_ctrls ? ctrls[ctrl].n_ports : 0;
}

static int ehci_port_connected(unsigned int ctrl, unsigned int port)
{
	struct ehci_ctrl *c;
	unsigned int ps;

	if (ctrl >= n_ctrls || port >= ctrls[ctrl].n_ports)
		return 0;
	c = &ctrls[ctrl];
	ps = rd32(port_reg(c, port));
	return (ps & PORT_CONNECT) ? 1 : 0;
}

static int ehci_port_low_speed(unsigned int ctrl, unsigned int port)
{
	(void)ctrl;
	(void)port;
	return 0;                       /* EHCI only drives high-speed devices */
}

static int ehci_port_take_change(unsigned int ctrl, unsigned int port)
{
	struct ehci_ctrl *c;
	unsigned int ps;

	if (ctrl >= n_ctrls || port >= ctrls[ctrl].n_ports)
		return 0;
	c = &ctrls[ctrl];
	ps = rd32(port_reg(c, port));
	if (!(ps & PORT_CSC))
		return 0;
	wr32(port_reg(c, port),
	     (ps & ~PORT_RWC) | PORT_CSC | PORT_PEC | PORT_OCC);
	return 1;
}

/* HCSPARAMS N_CC: the number of companion controllers. */
static unsigned int n_companions(const struct ehci_ctrl *c)
{
	return (c->hcs >> 12) & 0x0Fu;
}

/* Give a non-high-speed device to the companion controller. */
static void port_to_companion(struct ehci_ctrl *c, unsigned int port,
			      unsigned int ps)
{
	wr32(port_reg(c, port),
	     (ps & ~(PORT_RWC | PORT_PE | PORT_RESET)) | PORT_OWNER |
	     PORT_CSC | PORT_PEC | PORT_OCC);
	if (!(c->cc_ports & (1u << port))) {
		c->cc_ports |= 1u << port;
		serial_puts(SERIAL_COM1, "ehci: port ");
		serial_putdec(SERIAL_COM1, port + 1);
		serial_puts(SERIAL_COM1, " not high-speed, handed to companion\n");
	}
}

static int ehci_port_reset_once(unsigned int ctrl, unsigned int port)
{
	struct ehci_ctrl *c;
	unsigned int ps, t0, try;

	if (ctrl >= n_ctrls || port >= ctrls[ctrl].n_ports)
		return -1;
	c = &ctrls[ctrl];

	/* A halted controller ignores port commands; restart it first. */
	if (rd32(op_reg(c, EHCI_OP_USBSTS)) & STS_HALT) {
		serial_puts(SERIAL_COM1, "ehci: controller halted, restarting\n");
		if (ehci_start(c) < 0)
			return -1;
	}

	ps = rd32(port_reg(c, port));
	if (!(ps & PORT_CONNECT))
		return -1;

	/* Drop any reset/suspend state the firmware left behind.  The port
	   can be stuck with PR set; a single clear write is not enough on
	   some PCHs. */
	for (try = 0; try < 10 && (ps & PORT_RESET); try++) {
		wr32(port_reg(c, port),
		     (ps & ~(PORT_RWC | PORT_RESET | PORT_PE |
			     PORT_SUSPEND | PORT_RESUME)) |
		     PORT_CSC | PORT_PEC | PORT_OCC);
		delay_ms(5);
		ps = rd32(port_reg(c, port));
	}
	if ((ps & PORT_RESET) || !(ps & PORT_CONNECT))
		return -2;

	/* The port may still be owned by the companion controller.  A
	   low/full-speed device belongs there; a high-speed one can be taken
	   over by clearing PORT_OWNER (the controller may need more than one
	   write while the port is enabled). */
	/* The hardware returns a port to the EHCI when its device goes away. */
	if (!(ps & PORT_OWNER))
		c->cc_ports &= ~(1u << port);
	if (ps & PORT_OWNER) {
		if (PORT_USB11(ps) || (c->cc_ports & (1u << port)))
			return -1;
		for (try = 0; try < 8 && (ps & PORT_OWNER); try++) {
			wr32(port_reg(c, port),
			     (ps & ~(PORT_RWC | PORT_OWNER | PORT_RESET |
				     PORT_PE | PORT_SUSPEND | PORT_RESUME)) |
			     PORT_CSC | PORT_PEC | PORT_OCC);
			delay_ms(5);
			ps = rd32(port_reg(c, port));
		}
		if ((ps & PORT_OWNER) || !(ps & PORT_CONNECT))
			return -1;
	}

	/* A low-speed device (K state on an unenabled port) is never reset by
	   the EHCI: hand it straight to the companion (EHCI 4.2.2). */
	if (!(ps & PORT_PE) && PORT_USB11(ps) && n_companions(c)) {
		port_to_companion(c, port, ps);
		return -1;
	}

	port_endpoints_reset(c, port);
	c->last_port = (int)port;

	/* Clear stale change bits, then assert reset.  PED is cleared while
	   reset is asserted (like Linux's SetPortFeature(RESET)). */
	wr32(port_reg(c, port),
	     (ps & ~(PORT_RWC | PORT_PE | PORT_SUSPEND | PORT_RESUME)) |
	     PORT_CSC | PORT_PEC | PORT_OCC | PORT_RESET);
	delay_ms(50);

	/* Terminate the reset.  Keep PED: a high-speed handshake can finish
	   while PR is still set, and the EHCI spec lets the controller set
	   PED before software clears PR.  Linux preserves PED here as well;
	   clearing it dropped a successfully negotiated high-speed device
	   (the Alcor card reader on the VT8237) and handed it to the
	   companion, where it cannot run. */
	ps = rd32(port_reg(c, port));
	wr32(port_reg(c, port),
	     (ps & ~(PORT_RWC | PORT_RESET | PORT_SUSPEND | PORT_RESUME)) |
	     PORT_CSC | PORT_PEC | PORT_OCC);
	t0 = get_ticks_ms();
	while (rd32(port_reg(c, port)) & PORT_RESET) {
		if (get_ticks_ms() - t0 > 100)
			break;
		delay_ms(1);
	}

	/* Some controllers need more than one write to release PR. */
	for (try = 0; try < 20; try++) {
		ps = rd32(port_reg(c, port));
		if (!(ps & PORT_RESET))
			break;
		wr32(port_reg(c, port),
		     (ps & ~(PORT_RWC | PORT_RESET | PORT_SUSPEND |
			     PORT_RESUME)) |
		     PORT_CSC | PORT_PEC | PORT_OCC);
		delay_ms(10);
	}
	if (ps & PORT_RESET) {
		serial_puts(SERIAL_COM1, "ehci: reset stuck ");
		serial_putdec(SERIAL_COM1, c->bus);
		serial_putc(SERIAL_COM1, ':');
		serial_putdec(SERIAL_COM1, c->dev);
		serial_putc(SERIAL_COM1, '.');
		serial_putdec(SERIAL_COM1, c->func);
		serial_puts(SERIAL_COM1, " port ");
		serial_putdec(SERIAL_COM1, port + 1);
		serial_puts(SERIAL_COM1, " ps ");
		serial_puthex(SERIAL_COM1, ps);
		serial_putc(SERIAL_COM1, '\n');
		return -2;
	}

	t0 = get_ticks_ms();
	while (!(rd32(port_reg(c, port)) & PORT_PE)) {
		if (get_ticks_ms() - t0 > 100)
			break;
		usb_poll_relax(t0);
	}
	ps = rd32(port_reg(c, port));

	if (!(ps & PORT_PE)) {
		if (ps & PORT_OWNER)
			return -1;
		/* Not enabled after the reset: the device did not chirp
		   high-speed.  Usually that is a full-speed device, which
		   belongs to the companion, but the VT8237 also loses the
		   occasional high-speed chirp, so the caller retries the
		   reset before handing the port over. */
		if (!n_companions(c))
			return -2;
		return -3;
	}
	if (ps & PORT_OWNER)
		return -1;
	return 0;
}

/* A stuck HS port reset on some Intel PCHs only completes after the whole
   EHCI controller is reset.  Retry the port reset once in that case. */
static int ehci_port_reset(unsigned int ctrl, unsigned int port)
{
	struct ehci_ctrl *c;
	int r;

	if (ctrl >= n_ctrls || port >= ctrls[ctrl].n_ports)
		return -1;
	c = &ctrls[ctrl];
	r = ehci_port_reset_once(ctrl, port);

	/* A device that lost the high-speed chirp looks exactly like a
	   full-speed device after one reset.  Try once more before giving
	   the port to the companion: the VT8237 EHCI drops the occasional
	   chirp on a warm port, and a handed-off high-speed-only device
	   then fails enumeration under the UHCI companion. */
	if (r == -3) {
		delay_ms(10);
		r = ehci_port_reset_once(ctrl, port);
		if (r == -3) {
			port_to_companion(c, port, rd32(port_reg(c, port)));
			r = -1;
		}
	}

	if (r == -2 && !c->recovering) {
		c->recovering = 1;
		serial_puts(SERIAL_COM1,
			    "ehci: port reset retry after controller reset\n");
		if (ehci_start(c) == 0)
			r = ehci_port_reset_once(ctrl, port);
		else
			r = -1;
		c->recovering = 0;
	}
	return r < 0 ? -1 : 0;
}

/* ---- schedule / controller setup -------------------------------------- */
static int ehci_sched_init(struct ehci_ctrl *c)
{
	unsigned char *desc = (unsigned char *)c->desc_page;
	unsigned int qtd_base = c->desc_page + EHCI_MAX_QH * EHCI_QH_STRIDE;
	struct ehci_qh *list[EHCI_MAX_QH];
	unsigned int i;

	c->head = (struct ehci_qh *)(desc + 0 * EHCI_QH_STRIDE);
	c->ctl_qh = (struct ehci_qh *)(desc + 1 * EHCI_QH_STRIDE);
	c->bin_qh = (struct ehci_qh *)(desc + 2 * EHCI_QH_STRIDE);
	c->bout_qh = (struct ehci_qh *)(desc + 3 * EHCI_QH_STRIDE);
	for (i = 0; i < USB_HCD_INT_SLOTS; i++)
		c->int_qh[i] = (struct ehci_qh *)(desc +
					(4 + i) * EHCI_QH_STRIDE);

	c->ctl_qtd[0] = (struct ehci_qtd *)(qtd_base + 0 * EHCI_QTD_STRIDE);
	c->ctl_qtd[1] = (struct ehci_qtd *)(qtd_base + 1 * EHCI_QTD_STRIDE);
	c->ctl_qtd[2] = (struct ehci_qtd *)(qtd_base + 2 * EHCI_QTD_STRIDE);
	c->bin_qtd = (struct ehci_qtd *)(qtd_base + 3 * EHCI_QTD_STRIDE);
	/* qTD slots 4..10 are the bulk OUT head plus the six interrupt
	 * endpoints; the rest of the 16 KiB chain lives after the ZLP. */
	c->bout_qtd[0] = (struct ehci_qtd *)(qtd_base + 4 * EHCI_QTD_STRIDE);
	c->bout_zqtd = (struct ehci_qtd *)(qtd_base + 11 * EHCI_QTD_STRIDE);
	for (i = 1; i < EHCI_TX_QTD; i++)
		c->bout_qtd[i] = (struct ehci_qtd *)(qtd_base +
					(11 + i) * EHCI_QTD_STRIDE);
	for (i = 0; i < USB_HCD_INT_SLOTS; i++)
		c->int_qtd[i] = (struct ehci_qtd *)(qtd_base +
					(5 + i) * EHCI_QTD_STRIDE);

	c->rx_buf = (unsigned char *)c->data_page;
	c->setup = (unsigned char *)(c->data_page + 2048);
	for (i = 0; i < USB_HCD_INT_SLOTS; i++)
		c->int_buf[i] = (unsigned char *)(c->data_page + 2112 +
						  i * 64);

	for (i = 0; i < 1024; i++)
		wr32(c->frame_list + i * 4, QH_LIST_END);

	list[0] = c->head;
	list[1] = c->ctl_qh;
	list[2] = c->bin_qh;
	list[3] = c->bout_qh;
	for (i = 0; i < USB_HCD_INT_SLOTS; i++)
		list[4 + i] = c->int_qh[i];

	for (i = 0; i < EHCI_MAX_QH; i++) {
		qh_init(list[i]);
		list[i]->next = QH_NEXT((unsigned int)
					list[(i + 1) % EHCI_MAX_QH]);
	}
	c->head->info1 = QH_HEAD;
	c->head->token = QTD_HALT;

	c->bin.owner = c;
	c->bin.sched = 0;
	c->bout.owner = c;
	c->bout.sched = 0;
	c->bin.qh = c->bin_qh;
	c->bin.qtd = c->bin_qtd;
	c->bin.zqtd = 0;
	c->bin.addr = 0xFFFFFFFFu;
	c->bout.qh = c->bout_qh;
	c->bout.qtd = c->bout_qtd[0];
	c->bout.zqtd = c->bout_zqtd;
	c->bout.addr = 0xFFFFFFFFu;
	for (i = 0; i < USB_HCD_INT_SLOTS; i++) {
		c->ints[i].qh = c->int_qh[i];
		c->ints[i].qtd = c->int_qtd[i];
		c->ints[i].buf = c->int_buf[i];
		c->ints[i].active = 0;
		c->ints[i].owner = c;
	}
	for (i = 0; i < 128; i++)
		c->addr_port[i] = 0xFF;
	c->last_port = -1;
	return 0;
}

static void ehci_halt(struct ehci_ctrl *c)
{
	unsigned int t0;

	wr32(op_reg(c, EHCI_OP_USBINTR), 0);
	wr32(op_reg(c, EHCI_OP_USBCMD), 0);
	t0 = get_ticks_ms();
	while (!(rd32(op_reg(c, EHCI_OP_USBSTS)) & STS_HALT)) {
		if (get_ticks_ms() - t0 > 100)
			break;
	}
}

static int ehci_start(struct ehci_ctrl *c)
{
	unsigned int v, t0, i;

	/* Stop first, then reset.  HCRESET self-clears. */
	ehci_halt(c);
	wr32(op_reg(c, EHCI_OP_USBCMD), CMD_RESET);
	t0 = get_ticks_ms();
	while (rd32(op_reg(c, EHCI_OP_USBCMD)) & CMD_RESET) {
		if (get_ticks_ms() - t0 > 250) {
			serial_puts(SERIAL_COM1, "ehci: reset timeout\n");
			return -1;
		}
	}
	delay_ms(2);

	if (c->hcc & 1u)                /* 64-bit addressing capable */
		wr32(op_reg(c, EHCI_OP_CTRLDSSEGMENT), 0);
	wr32(op_reg(c, EHCI_OP_PERIODICLIST), c->frame_list);
	wr32(op_reg(c, EHCI_OP_ASYNCLIST), (unsigned int)c->head);
	wr32(op_reg(c, EHCI_OP_USBINTR), 0);
	wr32(op_reg(c, EHCI_OP_USBSTS), 0x3Fu);

	c->sched_on = 0;
	c->sched_refs = 0;
	wr32(op_reg(c, EHCI_OP_USBCMD), CMD_RUN | CMD_ITC_8);
	__asm__ volatile ("" ::: "memory");

	t0 = get_ticks_ms();
	while (rd32(op_reg(c, EHCI_OP_USBSTS)) & STS_HALT) {
		if (get_ticks_ms() - t0 > 100) {
			serial_puts(SERIAL_COM1, "ehci: controller did not start, cmd ");
			serial_puthex(SERIAL_COM1, rd32(op_reg(c, EHCI_OP_USBCMD)));
			serial_puts(SERIAL_COM1, " sts ");
			serial_puthex(SERIAL_COM1, rd32(op_reg(c, EHCI_OP_USBSTS)));
			serial_putc(SERIAL_COM1, '\n');
			return -1;
		}
	}

	/* Take the root ports over from the companion controllers. */
	wr32(op_reg(c, EHCI_OP_CONFIGFLAG), 1);
	v = rd32(op_reg(c, EHCI_OP_CONFIGFLAG));
	if (!(v & 1u))
		serial_puts(SERIAL_COM1, "ehci: CONFIGFLAG did not stick\n");
	delay_ms(5);

	if (c->ppc) {
		for (i = 0; i < c->n_ports; i++) {
			v = rd32(port_reg(c, i));
			if (!(v & PORT_POWER))
				wr32(port_reg(c, i),
				     (v & ~PORT_RWC) | PORT_POWER);
		}
		delay_ms(100);
	}

	return 0;
}

/* Best-effort EHCI legacy-support handshake: stop the firmware's SMIs from
   firing on port changes now that the kernel owns the controller. */
static void legacy_smi_disable(unsigned int bus, unsigned int dev,
			       unsigned int func, unsigned int hcc)
{
	unsigned int eecp = (hcc >> 8) & 0xFFu;
	unsigned int guard = 0;

	while (eecp >= 0x40 && guard++ < 16) {
		unsigned int cap = pci_cfg_read32(bus, dev, func, eecp);
		unsigned int id = cap & 0xFFu;
		unsigned int next = (cap >> 8) & 0xFFu;

		if (id == 1) {          /* EHCI Legacy Support */
			pci_cfg_write32(bus, dev, func, eecp,
					(cap | (1u << 24)) & ~(1u << 31));
			cap = pci_cfg_read32(bus, dev, func, eecp + 4);
			pci_cfg_write32(bus, dev, func, eecp + 4,
					cap & 0xFFFF0000u);
			return;
		}
		if (!next || next == eecp)
			return;
		eecp = next;
	}
}

static int ehci_setup_one(unsigned int bus, unsigned int dev,
			  unsigned int func, unsigned int bar)
{
	struct ehci_ctrl *c;
	unsigned int cap_len, hcs, hcc;

	if (n_ctrls >= USB_HCD_MAX_CTRL)
		return -1;
	c = &ctrls[n_ctrls];
	zero_ctrl(c);
	c->phys = bar;
	c->bus = bus;
	c->dev = dev;
	c->func = func;

	serial_puts(SERIAL_COM1, "ehci: found ");
	serial_putdec(SERIAL_COM1, bus);
	serial_puts(SERIAL_COM1, ":");
	serial_putdec(SERIAL_COM1, dev);
	serial_puts(SERIAL_COM1, ".");
	serial_putdec(SERIAL_COM1, func);
	serial_puts(SERIAL_COM1, " bar ");
	serial_puthex(SERIAL_COM1, bar);
	serial_putc(SERIAL_COM1, '\n');

	bar = (unsigned int)ioremap(bar, 0x1000, IOREMAP_MMIO);
	if (!bar) {
		serial_puts(SERIAL_COM1, "ehci: ioremap failed\n");
		return -1;
	}
	c->base = bar;

	if (rd32(bar) == 0xFFFFFFFFu) {
		serial_puts(SERIAL_COM1, "ehci: BAR read failed\n");
		return -1;
	}
	cap_len = rd32(bar + EHCI_CAP_CAPLENGTH) & 0xFFu;
	/* CAPLENGTH is the offset of the operational registers.  The EHCI
	 * capability block is 0x10 bytes (CAPLENGTH, HCIVERSION, HCSPARAMS,
	 * HCCPARAMS), and the VIA VT8237 uses CAPLENGTH 0x10; 0x20 is common
	 * but not a minimum.  Require a 4-byte-aligned value that still
	 * leaves room for the capability block. */
	if (cap_len < 0x10 || cap_len > 0x100 || (cap_len & 3u)) {
		serial_puts(SERIAL_COM1, "ehci: bad caplength ");
		serial_puthex(SERIAL_COM1, rd32(bar + EHCI_CAP_CAPLENGTH));
		serial_putc(SERIAL_COM1, '\n');
		return -1;
	}
	hcs = rd32(bar + EHCI_CAP_HCSPARAMS);
	if (hcs == 0xFFFFFFFFu) {
		serial_puts(SERIAL_COM1, "ehci: HCSPARAMS read failed\n");
		return -1;
	}
	c->cap_len = cap_len;
	c->n_ports = hcs & 0x0Fu;
	c->ppc = (hcs & 0x10u) ? 1 : 0;
	c->hcs = hcs;
	if (!c->n_ports) {
		serial_puts(SERIAL_COM1, "ehci: no root ports hcs ");
		serial_puthex(SERIAL_COM1, hcs);
		serial_putc(SERIAL_COM1, '\n');
		return -1;
	}
	hcc = rd32(bar + EHCI_CAP_HCCPARAMS);
	c->hcc = hcc;
	legacy_smi_disable(bus, dev, func, hcc);

	c->frame_list = mm_alloc_page();
	c->desc_page = mm_alloc_page();
	c->data_page = mm_alloc_page();
	c->toggle_page = mm_alloc_page();
	if (!c->frame_list || !c->desc_page || !c->data_page ||
	    !c->toggle_page) {
		serial_puts(SERIAL_COM1, "ehci: out of pages\n");
		goto fail;
	}
	zero_region(c->frame_list, 4096);
	zero_region(c->desc_page, 4096);
	zero_region(c->data_page, 4096);
	zero_region(c->toggle_page, 4096);
	c->bin_toggle = (unsigned char *)c->toggle_page;
	c->bout_toggle = c->bin_toggle + 256;

	ehci_sched_init(c);
	if (ehci_start(c) < 0) {
		serial_puts(SERIAL_COM1, "ehci: start failed\n");
		goto fail;
	}

	serial_puts(SERIAL_COM1, "ehci: controller at ");
	serial_putdec(SERIAL_COM1, bus);
	serial_puts(SERIAL_COM1, ":");
	serial_putdec(SERIAL_COM1, dev);
	serial_puts(SERIAL_COM1, ".");
	serial_putdec(SERIAL_COM1, func);
	serial_puts(SERIAL_COM1, " ports ");
	serial_putdec(SERIAL_COM1, c->n_ports);
	serial_puts(SERIAL_COM1, "\n");

	n_ctrls++;
	return 0;

fail:
	ehci_halt(c);
	/* Give the shared ports back to the companion controllers. */
	wr32(op_reg(c, EHCI_OP_CONFIGFLAG), 0);
	if (c->frame_list)
		mm_free_page(c->frame_list);
	if (c->desc_page)
		mm_free_page(c->desc_page);
	if (c->data_page)
		mm_free_page(c->data_page);
	if (c->toggle_page)
		mm_free_page(c->toggle_page);
	zero_ctrl(c);
	return -1;
}

static int ehci_init(void)
{
	unsigned int bus, dev, func, i;

	if (n_ctrls)
		return (int)n_ctrls;
	if (!ctrls) {
		unsigned char *p = (unsigned char *)mm_alloc_page();

		if (!p)
			return 0;
		for (i = 0; i < 4096; i++)
			p[i] = 0;
		ctrls = (struct ehci_ctrl *)p;
	}

	for (bus = 0; bus < 256 && n_ctrls < USB_HCD_MAX_CTRL; bus++) {
		for (dev = 0; dev < 32; dev++) {
			for (func = 0; func < 8; func++) {
				unsigned int id = pci_cfg_read32(bus, dev, func,
								 0x00);
				unsigned int class_rev, bar, bar_hi, cmd;

				if (id == 0xFFFFFFFFu || id == 0)
					continue;
				class_rev = pci_cfg_read32(bus, dev, func,
							   0x08);
				if ((class_rev >> 16) != 0x0C03u)
					continue;
				if (((class_rev >> 8) & 0xFFu) != 0x20u)
					continue;   /* not EHCI */

				bar = pci_cfg_read32(bus, dev, func, 0x10);
				if (bar & 1u)
					continue;   /* register block is MMIO */
				bar_hi = 0;
				if (((bar >> 1) & 3u) == 2u)
					bar_hi = pci_cfg_read32(bus, dev, func,
								0x14);
				bar &= 0xFFFFFFF0u;
				if (!bar || bar_hi)
					continue;

				cmd = pci_cfg_read32(bus, dev, func, 0x04);
				pci_cfg_write32(bus, dev, func, 0x04,
						cmd | 0x0006u);

				ehci_setup_one(bus, dev, func, bar);
			}
		}
	}
	return (int)n_ctrls;
}

static unsigned int ehci_count(void)
{
	return n_ctrls;
}

static void ehci_info(unsigned int ctrl, unsigned int *bus, unsigned int *dev,
		      unsigned int *func, unsigned int *base, int *mmio)
{
	struct ehci_ctrl *c = &ctrls[ctrl];

	*bus = c->bus;
	*dev = c->dev;
	*func = c->func;
	*base = c->phys;
	*mmio = 1;
}

/* Raw PORTSC for `lsusb`; useful when a port is connected but owned by a
   companion (bit 13) or not powered (bit 12). */
static void ehci_print_ports(unsigned int ctrl)
{
	struct ehci_ctrl *c;
	unsigned int i, ps, eecp;

	if (ctrl >= n_ctrls)
		return;
	c = &ctrls[ctrl];
	io_putstr("    CMD 0x");
	io_puthex(rd32(op_reg(c, EHCI_OP_USBCMD)));
	io_putstr(" STS 0x");
	io_puthex(rd32(op_reg(c, EHCI_OP_USBSTS)));
	io_putchar('\n');
	io_putstr("    CF 0x");
	io_puthex(rd32(op_reg(c, EHCI_OP_CONFIGFLAG)));
	io_putstr(" HCC 0x");
	io_puthex(c->hcc);
	io_putstr(" HCS 0x");
	io_puthex(c->hcs);
	io_putchar('\n');
	eecp = (c->hcc >> 8) & 0xFFu;
	if (eecp >= 0x40) {
		unsigned int leg = pci_cfg_read32(c->bus, c->dev, c->func,
						 eecp);
		if ((leg & 0xFFu) == 1u) {
			io_putstr("    LEGSUP 0x");
			io_puthex(leg);
			io_putchar('\n');
		}
	}

	for (i = 0; i < c->n_ports; i++) {
		ps = rd32(port_reg(c, i));
		io_putstr("    Port ");
		if (i < 9)
			io_putchar((char)('1' + i));
		else
			io_putchar((char)('A' + i - 9));
		io_putstr(": 0x");
		io_puthex(ps);
		io_putchar('\n');
	}
}

const struct usb_hcd_ops usb_ehci_ops = {
	"EHCI",
	ehci_init,
	ehci_count,
	ehci_info,
	ehci_control_transfer,
	ehci_port_count,
	ehci_port_connected,
	ehci_port_low_speed,
	ehci_port_reset,
	ehci_port_take_change,
	ehci_int_in_start,
	ehci_int_in_poll,
	ehci_int_in_stop,
	ehci_bulk_out,
	ehci_bulk_in,
	ehci_bulk_reset,
	ehci_print_ports,
	0,
	0,
};
