/* 3Com EtherLink XL PCI 3C900 "Boomerang" (10BASE-T / 3C900-COMBO).
 *
 * Target boards: 3C900-TPO (10b7:9000) and 3C900-COMBO (10b7:9001), the
 * original 3C90x generation.  The register file is I/O BAR0 (64 bytes):
 * command/status at 0x0e, windowed registers selected by command 1, and
 * the Boomerang bus-master registers at 0x20..0x3f.  TX uses one download
 * descriptor (FSH length, polling DnListPtr), RX a 16-entry upload ring.  All
 * waits are bounded port-I/O loops (the probe also runs from an
 * interrupts-off syscall), interrupts stay masked and the rings/status
 * are polled.  The 15-pin connector on the Combo card is AUI, not a
 * joystick port; this driver selects the RJ-45 10BASE-T transceiver.
 */

#include "io.h"
#include "mm.h"
#include "netdev.h"
#include "pci.h"
#include "serial.h"
#include "3c900.h"

/* I/O register offsets (relative to BAR0). */
#define EL3_CMD        0x0E   /* command write / status read (16-bit) */
#define TX_STATUS      0x1B   /* window 1 is always mapped at 0x10.. */
#define TX_FREE        0x1C

#define W0_EEPROM_CMD  0x0A
#define W0_EEPROM_DATA 0x0C

#define W2_STATION     0x00
#define W2_MASK        0x06

#define W3_CONFIG      0x00   /* InternalConfig (32-bit) */
#define W3_OPTIONS     0x08   /* MediaOptions / ResetOptions */

#define W4_MEDIA       0x0A   /* MediaStatus */

#define DMACTRL        0x20   /* DmaCtrl / PktStatus (32-bit) */
#define DOWN_LIST_PTR  0x24
#define TX_FREE_THRESH 0x2F
#define UP_LIST_PTR    0x38

/* Command codes (written as (code << 11) | parameter). */
#define CMD_GLOBAL_RESET   0
#define CMD_SELECT_WINDOW  1
#define CMD_RX_DISABLE     3
#define CMD_RX_ENABLE      4
#define CMD_RX_RESET       5
#define CMD_STALL_CTL      6
#define CMD_TX_ENABLE      9
#define CMD_TX_DISABLE     10
#define CMD_TX_RESET       11
#define CMD_ACK_INTR       13
#define CMD_SET_INTR_ENB   14
#define CMD_SET_STATUS_ENB 15
#define CMD_SET_RX_FILTER  16
#define CMD_SET_RX_THRESH  17

#define STALL_UP           0
#define STALL_UP_UNSTALL   1
#define STALL_DOWN         2
#define STALL_DOWN_UNSTALL 3

#define STATUS_CMD_BUSY    0x1000
#define STATUS_TX_COMPLETE 0x0004
#define STATUS_UP_COMPLETE 0x0400

#define INTR_TX_COMPLETE   0x0004
#define INTR_UP_COMPLETE   0x0400

#define CFG_XCVR_MASK      (0xFu << 20)   /* xcvrSelect: 0 = 10BASE-T */

#define MEDIA_10TP         0x00C0         /* link beat + jabber, 10BASE-T */
#define MEDIA_SQE          0x0008
#define MEDIA_LNKBEAT      0x0800

#define EEPROM_READ        0x0080
#define EEPROM_BUSY        0x8000

#define RX_COMPLETE        0x00008000u
#define RX_ERROR           0x00004000u
#define RX_OVERFLOW        0x01000000u
#define RX_LEN_MASK        0x00001FFFu
#define LAST_FRAG          0x80000000u

#define NRX                16
#define RX_BUFSZ           1536
#define RX_BUF_PAGES       ((NRX * RX_BUFSZ) / PAGE_SIZE)

#define VENDOR_3COM        0x10B7u

/* One 16-byte descriptor serves both lists; RX status has upComplete /
 * upError, TX frame-start-header carries the length (low 13 bits). */
struct bdesc {
	volatile unsigned int next;
	volatile unsigned int status;
	volatile unsigned int addr;
	volatile unsigned int length;
};

static unsigned short iobase;
static unsigned int pci_bus, pci_dev, pci_func;
static unsigned short device_id;
static int present, inited;
static int cur_win = -1;
static unsigned char mac[6];

static struct bdesc *rx_ring;
static struct bdesc *tx_desc;
static unsigned char *rx_bufs;
static unsigned char *tx_buf;
static unsigned int rx_cur;
static unsigned int rx_ok, rx_err, tx_ok, tx_err;

static unsigned char r8(unsigned int off)
{
	return port_inb((unsigned short)(iobase + off));
}

static void w8(unsigned int off, unsigned char v)
{
	port_outb((unsigned short)(iobase + off), v);
}

static unsigned short r16(unsigned int off)
{
	return port_inw((unsigned short)(iobase + off));
}

static void w16(unsigned int off, unsigned short v)
{
	port_outw((unsigned short)(iobase + off), v);
}

static unsigned int r32(unsigned int off)
{
	return port_inl((unsigned short)(iobase + off));
}

static void w32(unsigned int off, unsigned int v)
{
	port_outl((unsigned short)(iobase + off), v);
}

static inline void dma_barrier(void)
{
	__asm__ volatile ("" ::: "memory");
}

static void io_delay(void)
{
	unsigned int i;

	for (i = 0; i < 2000; i++)
		port_inb(0x80);
}

/* Issue a command and wait for cmdInProgress to clear.  On a card that is
 * physically present this takes only a few reads; the bound keeps a wedged
 * or absent device from hanging a probe or a syscall. */
static int issue(unsigned int code, unsigned int param)
{
	unsigned int i;
	unsigned short cmd = (unsigned short)((code << 11) | (param & 0x7FFu));

	w16(EL3_CMD, cmd);
	for (i = 0; i < 200000; i++) {
		if (!(r16(EL3_CMD) & STATUS_CMD_BUSY))
			return 0;
	}
	return -1;
}

static int win_select(unsigned int win)
{
	if (cur_win == (int)win)
		return 0;
	if (issue(CMD_SELECT_WINDOW, win) != 0) {
		cur_win = -1;
		return -1;
	}
	cur_win = (int)win;
	return 0;
}

/* ---- PCI probe ---- */

static int probe_pci(void)
{
	unsigned int bus, dev, func;

	for (bus = 0; bus < 256; bus++) {
		for (dev = 0; dev < 32; dev++) {
			unsigned int id = pci_cfg_read32(bus, dev, 0, 0x00);
			unsigned int htype, nfunc;

			if (id == 0xFFFFFFFFu || id == 0)
				continue;
			htype = (pci_cfg_read32(bus, dev, 0, 0x0C) >> 16) & 0xFFu;
			nfunc = (htype & 0x80u) ? 8u : 1u;

			for (func = 0; func < nfunc; func++) {
				unsigned int idf = pci_cfg_read32(bus, dev, func, 0x00);
				unsigned int devid, bar;
				unsigned short cmd;

				if (idf == 0xFFFFFFFFu || idf == 0)
					continue;
				if ((idf & 0xFFFFu) != VENDOR_3COM)
					continue;
				devid = (idf >> 16) & 0xFFFFu;
				if (devid != 0x9000u && devid != 0x9001u)
					continue;

				/* I/O space + PCI bus master. */
				cmd = pci_cfg_read16(bus, dev, func, 0x04);
				pci_cfg_write16(bus, dev, func, 0x04,
						(unsigned short)(cmd | 0x0005u));

				bar = pci_cfg_read32(bus, dev, func, 0x10);
				/* 3C90x I/O BAR is 64 bytes (bits 5:0 zero). */
				if (!(bar & 1u) || (bar & 0xFFC0u) == 0)
					continue;

				iobase = (unsigned short)(bar & 0xFFC0u);
				pci_bus = bus;
				pci_dev = dev;
				pci_func = func;
				device_id = (unsigned short)devid;
				return 0;
			}
		}
	}
	return -1;
}

/* ---- EEPROM / MAC ---- */

static int eeprom_read(unsigned int addr, unsigned short *out)
{
	unsigned int i;

	if (win_select(0) != 0)
		return -1;
	for (i = 0; i < 100000; i++) {
		if (!(r16(W0_EEPROM_CMD) & EEPROM_BUSY))
			break;
	}
	if (i == 100000)
		return -1;

	w16(W0_EEPROM_CMD, (unsigned short)(EEPROM_READ | (addr & 0x3Fu)));
	/* Data is valid 162 us after the read command: give it that long,
	 * then wait the busy bit out. */
	io_delay();
	for (i = 0; i < 100000; i++) {
		if (!(r16(W0_EEPROM_CMD) & EEPROM_BUSY))
			break;
	}
	if (i == 100000)
		return -1;
	*out = r16(W0_EEPROM_DATA);
	return 0;
}

static int mac_valid(const unsigned char *m)
{
	unsigned int i;
	int any = 0;

	if (m[0] & 1)            /* multicast/broadcast, incl. ff:ff.. */
		return 0;
	for (i = 0; i < 6; i++)
		if (m[i])
			any = 1;
	return any;
}

static void words_to_mac(unsigned short w0, unsigned short w1,
			 unsigned short w2, unsigned char *m)
{
	m[0] = (unsigned char)(w0 >> 8);
	m[1] = (unsigned char)w0;
	m[2] = (unsigned char)(w1 >> 8);
	m[3] = (unsigned char)w1;
	m[4] = (unsigned char)(w2 >> 8);
	m[5] = (unsigned char)w2;
}

static void read_mac(void)
{
	unsigned short w0, w1, w2;

	if (eeprom_read(10, &w0) == 0 && eeprom_read(11, &w1) == 0 &&
	    eeprom_read(12, &w2) == 0) {
		words_to_mac(w0, w1, w2, mac);
		if (mac_valid(mac))
			return;
	}
	/* Some boards mirror the station address in words 0..2; try it
	 * before falling back to a locally administered address. */
	if (eeprom_read(0, &w0) == 0 && eeprom_read(1, &w1) == 0 &&
	    eeprom_read(2, &w2) == 0) {
		words_to_mac(w0, w1, w2, mac);
		if (mac_valid(mac))
			return;
	}
	mac[0] = 0x02; mac[1] = 0x00; mac[2] = 0x00;
	mac[3] = 0x3C; mac[4] = 0x90; mac[5] = (unsigned char)(device_id & 0xFF);
}

/* ---- status / error polling ---- */

static void tx_status_drain(void)
{
	unsigned int i;

	for (i = 0; i < 32; i++) {
		unsigned char s = r8(TX_STATUS);

		if (!s) {
			if (i == 0)
				w8(TX_STATUS, 0);
			break;
		}
		w8(TX_STATUS, 0);        /* pop the status byte */
		if (s & 0x30) {          /* txUnderrun / txJabber */
			(void)issue(CMD_TX_RESET, 0);
			w8(TX_FREE_THRESH, RX_BUFSZ >> 8);
			(void)issue(CMD_TX_ENABLE, 0);
			tx_err++;
		} else if (s & (0x04u | 0x08u)) {  /* overflow / max collisions */
			(void)issue(CMD_TX_ENABLE, 0);
			tx_err++;
		} else if (s & 0x02u) {  /* reclaim error (B-rev only) */
			tx_err++;
		}
	}
}

/* Acknowledge indication latches and drain the TxStatus stack (an error
 * there disables the transmitter until TxEnable). */
static void poll_ack(void)
{
	unsigned int status = r16(EL3_CMD) & 0x07FFu;

	if (!status)
		return;
	if (status & STATUS_TX_COMPLETE)
		tx_status_drain();
	(void)issue(CMD_ACK_INTR, status & 0x0661u);
}

/* ---- ring setup / hardware start ---- */

static void rings_init(void)
{
	unsigned int i;

	for (i = 0; i < NRX; i++) {
		rx_ring[i].next = (unsigned int)&rx_ring[(i + 1) % NRX];
		rx_ring[i].status = 0;
		rx_ring[i].addr = (unsigned int)(rx_bufs + i * RX_BUFSZ);
		rx_ring[i].length = RX_BUFSZ | LAST_FRAG;
	}
	tx_desc->next = 0;
	tx_desc->status = 0;
	tx_desc->addr = (unsigned int)tx_buf;
	tx_desc->length = 0;
	dma_barrier();
	rx_cur = 0;
}

static int hw_reset(void)
{
	if (issue(CMD_GLOBAL_RESET, 0x0004) != 0)
		return -1;
	cur_win = -1;
	return 0;
}

static int hw_start(void)
{
	unsigned int i, cfg, media;

	rings_init();

	/* Force the RJ-45 10BASE-T transceiver (the EEPROM default on a
	 * 3C900-COMBO can also be BNC/AUI or autoselect). */
	if (win_select(3) != 0)
		return -1;
	cfg = r32(W3_CONFIG);
	cfg &= ~CFG_XCVR_MASK;
	w32(W3_CONFIG, cfg);

	if (issue(CMD_TX_RESET, 0) != 0)
		return -1;
	if (issue(CMD_RX_RESET, 0x0004) != 0)
		return -1;
	if (issue(CMD_SET_STATUS_ENB, 0) != 0)
		return -1;

	if (win_select(2) != 0)
		return -1;
	for (i = 0; i < 6; i++)
		w8(W2_STATION + i, mac[i]);
	for (i = 0; i < 6; i++)
		w8(W2_MASK + i, 0);

	if (win_select(4) != 0)
		return -1;
	media = r16(W4_MEDIA);
	media = (media & ~(MEDIA_10TP | MEDIA_SQE)) | MEDIA_10TP;
	w16(W4_MEDIA, (unsigned short)media);

	/* Whole-frame uploads (RxEarlyThresh = 1536), then arm the list. */
	if (issue(CMD_SET_RX_THRESH, RX_BUFSZ >> 2) != 0)
		return -1;
	w32(DMACTRL, 0x0020u);
	w32(UP_LIST_PTR, (unsigned int)rx_ring);
	w8(TX_FREE_THRESH, RX_BUFSZ >> 8);
	w32(DOWN_LIST_PTR, 0);
	dma_barrier();

	/* Promiscuous + station + multicast + broadcast, as on the other
	 * polled drivers (DHCP and raw netrecv just work). */
	if (issue(CMD_SET_RX_FILTER, 0x000F) != 0)
		return -1;
	if (issue(CMD_RX_ENABLE, 0) != 0)
		return -1;
	if (issue(CMD_TX_ENABLE, 0) != 0)
		return -1;

	/* Indication latches for polling; no PCI interrupt is enabled. */
	if (issue(CMD_SET_STATUS_ENB,
		  INTR_TX_COMPLETE | INTR_UP_COMPLETE) != 0)
		return -1;
	if (issue(CMD_SET_INTR_ENB, 0) != 0)
		return -1;
	if (issue(CMD_ACK_INTR, 0x0661) != 0)
		return -1;
	return 0;
}

/* ---- netdev interface ---- */

static void ser_hex2(unsigned char v)
{
	static const char hex[] = "0123456789ABCDEF";

	serial_putc(SERIAL_COM1, hex[(v >> 4) & 0xF]);
	serial_putc(SERIAL_COM1, hex[v & 0xF]);
}

int c900_init(void)
{
	unsigned int cfg, opts;

	if (inited)
		return present ? 0 : -1;
	inited = 1;

	if (probe_pci() != 0) {
		serial_puts(SERIAL_COM1, "3c900: no 3C900 found\n");
		return -1;
	}
	serial_puts(SERIAL_COM1, "3c900: 10b7:");
	serial_puthex(SERIAL_COM1, device_id);
	serial_puts(SERIAL_COM1, " iobase ");
	serial_puthex(SERIAL_COM1, iobase);
	serial_putc(SERIAL_COM1, '\n');

	if (hw_reset() != 0) {
		serial_puts(SERIAL_COM1, "3c900: reset timeout\n");
		return -1;
	}
	read_mac();

	rx_ring = (struct bdesc *)mm_alloc_page();
	tx_desc = rx_ring ? &rx_ring[NRX] : 0;
	rx_bufs = (unsigned char *)mm_alloc_pages(RX_BUF_PAGES);
	tx_buf = (unsigned char *)mm_alloc_page();
	if (!rx_ring || !rx_bufs || !tx_buf) {
		serial_puts(SERIAL_COM1, "3c900: no memory for rings\n");
		return -1;
	}

	if (win_select(3) == 0) {
		cfg = r32(W3_CONFIG);
		opts = r16(W3_OPTIONS);
		serial_puts(SERIAL_COM1, "3c900: cfg ");
		serial_puthex(SERIAL_COM1, cfg);
		serial_puts(SERIAL_COM1, " opts ");
		serial_puthex(SERIAL_COM1, opts);
		serial_putc(SERIAL_COM1, '\n');
	}

	if (hw_start() != 0) {
		serial_puts(SERIAL_COM1, "3c900: start failed\n");
		return -1;
	}
	present = 1;

	/* Let 10BASE-T link beat settle so the boot DHCP sees the link; the
	 * automatic policy still notices a later cable plug. */
	{
		unsigned int i, j;

		for (i = 0; i < 400; i++) {
			if (c900_link_up())
				break;
			for (j = 0; j < 5000; j++)
				port_inb(0x80);
		}
	}

	serial_puts(SERIAL_COM1, "3c900: mac ");
	{
		unsigned int i;

		for (i = 0; i < 6; i++) {
			ser_hex2(mac[i]);
			if (i != 5)
				serial_putc(SERIAL_COM1, ':');
		}
	}
	serial_puts(SERIAL_COM1, c900_link_up()
		     ? " link up (10BASE-T)\n" : " link down\n");
	return 0;
}

void c900_get_mac(unsigned char out[6])
{
	unsigned int i;

	for (i = 0; i < 6; i++)
		out[i] = mac[i];
}

int c900_link_up(void)
{
	if (!present)
		return 0;
	if (win_select(4) != 0)
		return 0;
	return (r16(W4_MEDIA) & MEDIA_LNKBEAT) ? 1 : 0;
}

int c900_rx(unsigned char *buf, unsigned int maxlen)
{
	unsigned int guard;

	if (!present)
		return -1;
	poll_ack();

	for (guard = 0; guard < NRX; guard++) {
		struct bdesc *d = &rx_ring[rx_cur];
		unsigned int status = d->status;
		unsigned int len;

		if (!(status & RX_COMPLETE))
			return -1;
		dma_barrier();
		len = status & RX_LEN_MASK;
		if (!(status & (RX_ERROR | RX_OVERFLOW)) &&
		    len >= 14 && len <= maxlen) {
			unsigned int i;
			unsigned char *src = rx_bufs + rx_cur * RX_BUFSZ;

			for (i = 0; i < len; i++)
				buf[i] = src[i];
			d->status = 0;
			dma_barrier();
			(void)issue(CMD_STALL_CTL, STALL_UP_UNSTALL);
			rx_cur = (rx_cur + 1) % NRX;
			rx_ok++;
			poll_ack();
			return (int)len;
		}

		/* Error, runt or oversized frame: consume and re-arm. */
		rx_err++;
		d->status = 0;
		dma_barrier();
		(void)issue(CMD_STALL_CTL, STALL_UP_UNSTALL);
		rx_cur = (rx_cur + 1) % NRX;
	}
	return -1;
}

static void tx_recover(void)
{
	(void)issue(CMD_TX_RESET, 0);
	w8(TX_FREE_THRESH, RX_BUFSZ >> 8);
	(void)issue(CMD_TX_ENABLE, 0);
}

int c900_tx(const unsigned char *buf, unsigned int len)
{
	unsigned int i, spin;
	unsigned int target;

	if (!present)
		return -1;
	if (len < 14 || len > 1514)
		return -1;

	/* Catch an earlier transmit error (which disables the transmitter)
	 * before queueing another frame. */
	poll_ack();

	if (r32(DOWN_LIST_PTR) != 0) {
		spin = 0;
		while (r32(DOWN_LIST_PTR) != 0) {
			if (++spin > 200000u) {
				tx_err++;
				tx_recover();
				return -1;
			}
		}
	}

	for (i = 0; i < len; i++)
		tx_buf[i] = buf[i];

	tx_desc->next = 0;
	tx_desc->status = len;                    /* FSH: txLength, no IRQ */
	tx_desc->addr = (unsigned int)tx_buf;
	tx_desc->length = len | LAST_FRAG;
	dma_barrier();

	if (issue(CMD_STALL_CTL, STALL_DOWN) != 0) {
		tx_err++;
		tx_recover();
		return -1;
	}
	target = (unsigned int)tx_desc;
	w32(DOWN_LIST_PTR, target);
	if (r32(DOWN_LIST_PTR) != target) {
		tx_err++;
		tx_recover();
		return -1;
	}
	if (issue(CMD_STALL_CTL, STALL_DOWN_UNSTALL) != 0) {
		tx_err++;
		tx_recover();
		return -1;
	}

	spin = 0;
	while (r32(DOWN_LIST_PTR) == target) {
		if (++spin > 300000u) {
			tx_err++;
			tx_recover();
			return -1;
		}
	}
	/* DnListPtr becomes zero when the chain is exhausted; a newer value
	 * cannot appear because this driver sends one frame at a time. */
	if (r32(DOWN_LIST_PTR) != 0) {
		tx_err++;
		tx_recover();
		return -1;
	}
	dma_barrier();
	tx_ok++;
	poll_ack();
	return 0;
}

void c900_reset(void)
{
	if (!present) {
		io_putstr("3c900: reset: not initialized\n");
		return;
	}
	if (hw_reset() != 0 || hw_start() != 0) {
		io_putstr("3c900: reset failed\n");
		return;
	}
	(void)c900_link_up();
	io_putstr("3c900: netreset done\n");
}

void c900_stop(void)
{
	if (!present)
		return;
	(void)issue(CMD_RX_DISABLE, 0);
	(void)issue(CMD_TX_DISABLE, 0);
	w32(UP_LIST_PTR, 0);
	w32(DOWN_LIST_PTR, 0);
	(void)issue(CMD_SET_INTR_ENB, 0);
	(void)issue(CMD_SET_STATUS_ENB, 0);
}

/* ---- diagnostics ---- */

static void put_hex2(unsigned char v)
{
	static const char hex[] = "0123456789ABCDEF";

	io_putchar(hex[(v >> 4) & 0xF]);
	io_putchar(hex[v & 0xF]);
}

static void put_dec(unsigned int v)
{
	char buf[10];
	int i = 0;

	if (v == 0) {
		io_putchar('0');
		return;
	}
	while (v != 0) {
		buf[i++] = (char)('0' + (v % 10));
		v /= 10;
	}
	while (i > 0)
		io_putchar(buf[--i]);
}

void c900_print_info(void)
{
	unsigned int i;

	if (!present) {
		io_putstr("net: no 3C900 found\n");
		return;
	}
	io_putstr("3Com 3C900 iobase=0x");
	io_puthex(iobase);
	io_putstr(" pci=");
	io_puthex((pci_bus << 16) | (pci_dev << 8) | pci_func);
	io_putstr(" dev=0x");
	io_puthex(device_id);
	io_putstr(" mac=");
	for (i = 0; i < 6; i++) {
		if (i)
			io_putchar(':');
		put_hex2(mac[i]);
	}
	io_putstr(" link=");
	io_putstr(c900_link_up() ? "up" : "down");
	io_putstr(" rx=");
	put_dec(rx_ok);
	io_putstr(" tx=");
	put_dec(tx_ok);
	io_putchar('\n');
}

void c900_dump_brief(void)
{
	unsigned int status = r16(EL3_CMD);

	io_putstr("3c900: status=0x");
	io_puthex(status);
	io_putstr(" dma=0x");
	io_puthex(r32(DMACTRL));
	io_putstr(" link=");
	io_putstr(c900_link_up() ? "up" : "down");
	io_putstr(" rxo=");
	put_dec(rx_ok);
	io_putstr(" rxe=");
	put_dec(rx_err);
	io_putstr(" txo=");
	put_dec(tx_ok);
	io_putstr(" txe=");
	put_dec(tx_err);
	io_putchar('\n');
}

void c900_dump_regs(void)
{
	unsigned int media = 0, cfg = 0;

	if (!present) {
		io_putstr("3c900: not initialized\n");
		return;
	}
	if (win_select(3) == 0)
		cfg = r32(W3_CONFIG);
	if (win_select(4) == 0)
		media = r16(W4_MEDIA);
	io_putstr("3c900: status=0x");
	io_puthex(r16(EL3_CMD));
	io_putstr(" dma=0x");
	io_puthex(r32(DMACTRL));
	io_putstr(" up=0x");
	io_puthex(r32(UP_LIST_PTR));
	io_putstr(" down=0x");
	io_puthex(r32(DOWN_LIST_PTR));
	io_putstr(" cfg=0x");
	io_puthex(cfg);
	io_putstr(" media=0x");
	io_puthex(media);
	io_putstr(" txstatus=0x");
	io_puthex(r8(TX_STATUS));
	io_putstr(" rxcur=");
	put_dec(rx_cur);
	io_putchar('\n');
}

const struct netdev c900_netdev = {
	"3c900", "3Com EtherLink XL 3C900",
	c900_init, c900_get_mac, c900_rx, c900_tx, c900_print_info,
	c900_dump_regs, 0, c900_reset, 0, 0,
	0, 0, c900_dump_brief,
	c900_stop, c900_link_up,
};
