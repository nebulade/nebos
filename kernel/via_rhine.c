/* VIA Rhine Fast Ethernet driver (VT86C100A Rhine-I, VT6102 Rhine-II,
 * VT6105/6105L/6105M Rhine-III, including the integrated MACs of the
 * VT8231/VT8233/VT8235/VT8237 southbridges).
 *
 * Target chip: the VT6103 PHY + VT6105-class MAC on the VIA EPIA boards.
 * Polled, no IRQ; the register window is the I/O BAR0 (256 bytes for every
 * revision we support), and RX/TX run from 16-byte DMA descriptors that the
 * chip writes back into lowmem.
 *
 * The sequence mirrors Linux's via-rhine: chip reset, EEPROM reload (the soft
 * reset clears the EEPROM-loaded MAC and ConfigA-D), ring setup, MII
 * auto-negotiation and RX/TX enable.  Every wait is bounded so a missing or
 * wedged chip reports a bring-up failure instead of hanging the boot.
 */

#include "io.h"
#include "mm.h"
#include "netdev.h"
#include "pci.h"
#include "serial.h"
#include "timer.h"
#include "via_rhine.h"

/* ---- register offsets (I/O BAR0) ---- */
#define StationAddr    0x00   /* 6 bytes */
#define RxConfig       0x06
#define TxConfig       0x07
#define ChipCmd        0x08   /* 16-bit: ChipCmd low, ChipCmd1 high */
#define ChipCmd1       0x09
#define TQWake         0x0A
#define IntrStatus     0x0C   /* 16-bit */
#define IntrEnable     0x0E   /* 16-bit */
#define Multicast0     0x10   /* 32-bit hash */
#define Multicast1     0x14
#define RxRingPtr      0x18   /* 32-bit */
#define TxRingPtr      0x1C   /* 32-bit */
#define MIIPhyAddr     0x6C
#define PCIBusConfig   0x6E   /* 16-bit */
#define MIICmd         0x70
#define MIIRegAddr     0x71
#define MIIData        0x72   /* 16-bit */
#define MACRegEEcsr    0x74
#define ConfigA        0x78
#define MiscCmd        0x81
#define IntrStatus2    0x84

/* ChipCmd (0x08) / ChipCmd1 (0x09) bits. */
#define CmdStart       0x02
#define CmdStop        0x04
#define CmdRxOn        0x08
#define CmdTxOn        0x10
#define Cmd1TxDemand   0x20
#define Cmd1NoTxPoll   0x08
#define Cmd1Reset      0x80

/* TxConfig: initial FIFO threshold (Linux writes 0x20 then raises it). */
#define TCR_THRESHOLD  0x20

/* RxConfig: accept multicast + broadcast + all physical (promiscuous, like
 * the ne2000 driver: it keeps NIC/switch filtering out of bring-up). */
#define RCR_PROMISC    0x1C

/* Descriptor status bits. */
#define DescOwn        0x80000000u

/* RX completion: bits 8-9 must be 11 (whole packet) and the error bits
 * 0..3/7 clear. */
#define RxWholePkt     0x0300
#define RxErr          0x008F

/* Initial Tx descriptor length word; the frame length is ORed into the low
 * bits and the chip clears the owner bit on completion. */
#define TXDESC         0x00E08000u

/* MII registers. */
#define MII_BMCR       0
#define MII_BMSR       1
#define MII_ANAR       4

#define BMCR_ISOLATE   0x0400
#define BMCR_AUTONEG   0x1000
#define BMCR_RESTART   0x0200
#define BMCR_LOOPBACK  0x4000
#define BMCR_100       0x2000
#define BMCR_FULL      0x0100
#define BMSR_LINK      0x0004

/* Rings: 16 RX slots of 1536 bytes (one max frame plus FCS) and 4 TX slots.
 * The descriptors fit in one page; the buffers are page-allocated lowmem. */
#define RHINE_NRX      16
#define RHINE_NTX      4
#define RHINE_BUFSZ    1536

#define RHINE_VENDOR   0x1106u

struct rhine_desc {
	volatile unsigned int status;
	volatile unsigned int length;
	volatile unsigned int addr;
	volatile unsigned int next;
};

static unsigned short iobase;
static unsigned int rev;
static int present;
static int inited;
static int phy_addr = 1;
static unsigned char mac[6];

static struct rhine_desc *rx_ring, *tx_ring;
static unsigned char *rx_bufs, *tx_bufs;
static unsigned int rx_cur, tx_cur;

static unsigned int rx_ok, rx_err, tx_ok, tx_err;
static unsigned int last_tx_status;

/* ---- I/O accessors ---- */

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

/* Posted PCI writes must complete before the next register read matters. */
static void iosync(void)
{
	(void)r8(StationAddr);
}

static inline void dma_barrier(void)
{
	__asm__ volatile ("" ::: "memory");
}

/* Bounded poll of one register bit.  A port-0x80 read is the standard x86
 * I/O delay; a loop count is used instead of get_ticks_ms() because the
 * driver's probe also runs from syscalls with interrupts off, where the
 * millisecond tick does not advance. */
static int wait_bit(unsigned int off, unsigned char mask, int high,
		    unsigned int limit)
{
	while (limit--) {
		unsigned char v = r8(off);

		if (high ? ((v & mask) != 0) : ((v & mask) == 0))
			return 0;
		port_inb(0x80);
	}
	return -1;
}

static const char *chip_name(void)
{
	if (rev < 0x20)
		return "VT86C100A Rhine";
	if (rev < 0x40)
		return "Rhine";
	if (rev == 0x40)
		return "VT6102 Rhine II";
	if (rev == 0x74)
		return "VT8235 Rhine";
	if (rev == 0x78)
		return "VT8237 Rhine";
	if (rev < 0x80)
		return "VT823x Rhine";
	if (rev == 0x8C)
		return "VT6107 Rhine";
	if (rev >= 0x90)
		return "VT6105M Rhine";
	return "VT6105 Rhine";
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
				unsigned int devid, cmd, bar;

				if (idf == 0xFFFFFFFFu || idf == 0)
					continue;
				if ((idf & 0xFFFFu) != RHINE_VENDOR)
					continue;
				devid = (idf >> 16) & 0xFFFFu;
				if (devid != 0x3043u && devid != 0x3065u &&
				    devid != 0x3106u && devid != 0x3053u)
					continue;

				cmd = pci_cfg_read32(bus, dev, func, 0x04);
				pci_cfg_write32(bus, dev, func, 0x04, cmd | 0x0005u);

				bar = pci_cfg_read32(bus, dev, func, 0x10);
				if (!(bar & 1u) || (bar & 0xFFFCu) == 0)
					continue;

				iobase = (unsigned short)(bar & 0xFFFCu);
				rev = pci_cfg_read32(bus, dev, func, 0x08) & 0xFFu;
				return 0;
			}
		}
	}
	return -1;
}

/* ---- chip bring-up ---- */

/* Put the chip back into D0 and turn off the wake-on-LAN sources.  A BIOS
 * that ran a PXE boot or left WOL armed can keep the Rhine in D3, where the
 * MAC and MDIO do not answer.  Linux's via-rhine does this before the chip
 * reset on every revision from the VT6102 up. */
static void power_init(void)
{
	if (rev < 0x40)
		return;
	w8(0x83, (unsigned char)(r8(0x83) & 0xFCu));   /* StickyHW: D0 */
	w8(0xA7, 0x80);                                /* WOLcgClr */
	w8(0xA4, 0xFF);                                /* WOLcrClr */
	if (rev >= 0x83)
		w8(0xA6, 0x03);                        /* WOLcrClr1 */
	w8(0xAC, 0xFF);                                /* PwrcsrClr */
	if (rev >= 0x83)
		w8(0xAD, 0x03);                        /* PwrcsrClr1 */
	iosync();
}

static int chip_reset(void)
{
	w8(ChipCmd1, Cmd1Reset);
	iosync();

	if (wait_bit(ChipCmd1, Cmd1Reset, 0, 20000) == 0)
		return 0;
	/* Linux's "force reset" for the VT6102 and later. */
	w8(MiscCmd, 0x40);
	iosync();
	return wait_bit(ChipCmd1, Cmd1Reset, 0, 200000);
}

/* A soft reset clears the EEPROM-loaded MAC address and ConfigA-D; reload
 * them and wait for the EEPROM controller to finish. */
static void reload_eeprom(void)
{
	unsigned char v;

	w8(MACRegEEcsr, 0x20);
	iosync();
	(void)wait_bit(MACRegEEcsr, 0x20, 0, 20000);
	/* The EEPROM reload also restores ConfigA-D; turn off the
	 * EEPROM-controlled wake-up bits again. */
	v = r8(ConfigA);
	w8(ConfigA, (unsigned char)(v & 0xFCu));
	iosync();
}

static void read_mac(void)
{
	unsigned int i;

	for (i = 0; i < 6; i++)
		mac[i] = r8(StationAddr + i);

	/* An unprogrammed or floating EEPROM leaves 00:00:.. or ff:ff:..;
	 * DHCP and ARP need a unicast address, so fall back to a stable
	 * locally administered one. */
	if ((mac[0] == 0 && mac[1] == 0 && mac[2] == 0 &&
	     mac[3] == 0 && mac[4] == 0 && mac[5] == 0) ||
	    (mac[0] == 0xFF && mac[1] == 0xFF && mac[2] == 0xFF &&
	     mac[3] == 0xFF && mac[4] == 0xFF && mac[5] == 0xFF) ||
	    (mac[0] & 0x01)) {
		mac[0] = 0x02;
		mac[1] = 0x00;
		mac[2] = 0x00;
		mac[3] = 0x56;
		mac[4] = 0x49;
		mac[5] = 0x41;
	}
}

/* ---- MDIO (MII management) ---- */

/* The chip auto-polls its PHY for link changes; the MDIO registers cannot be
 * used while that runs.  Linux stops the poll, does the access and restarts
 * it around every read/write. */
static void linkmon_off(void)
{
	w8(MIICmd, 0);
	if (rev < 0x20) {
		/* Rhine-I needs the old sequence: select the status register,
		 * wait ~1 ms, raise the command bit and wait for it to clear. */
		unsigned int i;

		w8(MIIRegAddr, MII_BMSR);
		for (i = 0; i < 1000; i++)
			port_inb(0x80);
		w8(MIICmd, 0x80);
		(void)wait_bit(MIIRegAddr, 0x20, 1, 10000);
		w8(MIICmd, 0);
	} else {
		(void)wait_bit(MIIRegAddr, 0x80, 1, 10000);
	}
}

static void linkmon_on(void)
{
	w8(MIICmd, 0);
	w8(MIIRegAddr, MII_BMSR);
	w8(MIICmd, 0x80);
	(void)wait_bit(MIIRegAddr, 0x20, 1, 10000);
	w8(MIIRegAddr, MII_BMSR | 0x40);
}

static int mdio_read(unsigned int reg)
{
	unsigned short v;

	linkmon_off();
	w8(MIIPhyAddr, (unsigned char)phy_addr);
	w8(MIIRegAddr, (unsigned char)reg);
	w8(MIICmd, 0x40);
	if (wait_bit(MIICmd, 0x40, 0, 10000) != 0) {
		linkmon_on();
		return -1;
	}
	v = r16(MIIData);
	linkmon_on();
	return (int)v;
}

static void mdio_write(unsigned int reg, unsigned short value)
{
	linkmon_off();
	w8(MIIPhyAddr, (unsigned char)phy_addr);
	w8(MIIRegAddr, (unsigned char)reg);
	w16(MIIData, value);
	w8(MIICmd, 0x20);
	(void)wait_bit(MIICmd, 0x20, 0, 10000);
	linkmon_on();
}

static int phy_present(void)
{
	int s;

	s = mdio_read(MII_BMSR);
	return s > 0 && s != 0xFFFF;
}

/* 1 = link up, 0 = link down, -1 = no usable PHY (MDIO timed out or the PHY
 * returned all ones/zero).  -1 must not be treated as a set BMSR_LINK bit:
 * that mistake made a missing PHY look like a live cable. */
static int link_status(void)
{
	int s = mdio_read(MII_BMSR);

	if (s <= 0 || s == 0xFFFF)
		return -1;
	return (s & BMSR_LINK) ? 1 : 0;
}

/* ---- rings ---- */

static void rings_init(void)
{
	unsigned int i;

	for (i = 0; i < RHINE_NRX; i++) {
		rx_ring[i].status = DescOwn;
		rx_ring[i].length = RHINE_BUFSZ;
		rx_ring[i].addr = (unsigned int)(rx_bufs + i * RHINE_BUFSZ);
		rx_ring[i].next = (unsigned int)&rx_ring[(i + 1) % RHINE_NRX];
	}
	for (i = 0; i < RHINE_NTX; i++) {
		tx_ring[i].status = 0;
		tx_ring[i].length = TXDESC;
		tx_ring[i].addr = (unsigned int)(tx_bufs + i * RHINE_BUFSZ);
		tx_ring[i].next = (unsigned int)&tx_ring[(i + 1) % RHINE_NTX];
	}
	dma_barrier();
	rx_cur = 0;
	tx_cur = 0;
}

static void hw_start(int restart_phy)
{
	unsigned int i;
	int bmsr, bmcr;

	for (i = 0; i < 6; i++)
		w8(StationAddr + i, mac[i]);

	w16(PCIBusConfig, 0x0006);
	w8(TxConfig, TCR_THRESHOLD);
	w32(RxRingPtr, (unsigned int)rx_ring);
	w32(TxRingPtr, (unsigned int)tx_ring);

	/* Promiscuous + broadcast/multicast, the same bring-up choice as the
	 * other drivers: ARP/DHCP still work, and netrecv sees everything. */
	w32(Multicast0, 0xFFFFFFFFu);
	w32(Multicast1, 0xFFFFFFFFu);
	w8(RxConfig, RCR_PROMISC);

	w16(IntrEnable, 0);
	w16(IntrStatus, 0xFFFF);
	iosync();

	bmsr = mdio_read(MII_BMSR);
	if (bmsr >= 0 && bmsr != 0xFFFF && bmsr != 0) {
		/* Clear the isolate bit; only restart auto-negotiation when the
		 * firmware has not already brought the link up. */
		bmcr = mdio_read(MII_BMCR);
		if (bmcr >= 0) {
			unsigned short v = (unsigned short)bmcr;

			v &= ~BMCR_ISOLATE;
			if (restart_phy || !(bmsr & BMSR_LINK)) {
				mdio_write(MII_ANAR, 0x01E1);
				v |= BMCR_AUTONEG | BMCR_RESTART;
			}
			mdio_write(MII_BMCR, v);
		}
	}

	w16(ChipCmd, CmdStart | CmdTxOn | CmdRxOn |
		     (Cmd1NoTxPoll << 8));
	iosync();
}

static int wait_link(unsigned int timeout_ms)
{
	unsigned int rounds = timeout_ms / 5;
	unsigned int i, j;

	for (i = 0; i < rounds; i++) {
		int s = mdio_read(MII_BMSR);

		if (s > 0 && s != 0xFFFF && (s & BMSR_LINK))
			return 1;
		/* ~5 ms without get_ticks_ms(), so a probe from an
		 * interrupts-off syscall still makes progress. */
		for (j = 0; j < 5000; j++)
			port_inb(0x80);
	}
	return 0;
}

/* ---- netdev interface ---- */

static void ser_hex2(unsigned char v)
{
	static const char hex[] = "0123456789ABCDEF";

	serial_putc(SERIAL_COM1, hex[(v >> 4) & 0xF]);
	serial_putc(SERIAL_COM1, hex[v & 0xF]);
}

int via_rhine_init(void)
{
	int had_link = 0;

	if (inited)
		return present ? 0 : -1;
	inited = 1;

	if (probe_pci() != 0) {
		serial_puts(SERIAL_COM1, "via_rhine: no VIA Rhine found\n");
		return -1;
	}

	serial_puts(SERIAL_COM1, "via_rhine: ");
	serial_puts(SERIAL_COM1, chip_name());
	serial_puts(SERIAL_COM1, " iobase ");
	serial_puthex(SERIAL_COM1, iobase);
	serial_puts(SERIAL_COM1, " rev ");
	serial_puthex(SERIAL_COM1, rev);
	serial_putc(SERIAL_COM1, '\n');

	power_init();
	if (chip_reset() != 0) {
		serial_puts(SERIAL_COM1, "via_rhine: reset timeout\n");
		return -1;
	}
	reload_eeprom();
	read_mac();

	/* The EEPROM byte at 0x6C holds the PHY address on Rhine-I/II (the
	 * register is also the MDIO PHY-address window); the Rhine-III has an
	 * integrated PHY at address 1. */
	if (rev >= 0x80) {
		phy_addr = 1;
	} else {
		phy_addr = r8(MIIPhyAddr);
		if (phy_addr > 0x1F)
			phy_addr = 1;
	}
	had_link = phy_present() && (link_status() > 0);

	rx_ring = (struct rhine_desc *)mm_alloc_page();
	tx_ring = rx_ring ? (struct rhine_desc *)((unsigned int)rx_ring +
			      RHINE_NRX * sizeof(struct rhine_desc)) : 0;
	/* 16 * 1536 = 24 KB, 4 * 1536 = 6 KB: both page-rounded. */
	rx_bufs = (unsigned char *)mm_alloc_pages((RHINE_NRX * RHINE_BUFSZ +
						   PAGE_SIZE - 1) / PAGE_SIZE);
	tx_bufs = (unsigned char *)mm_alloc_pages((RHINE_NTX * RHINE_BUFSZ +
						   PAGE_SIZE - 1) / PAGE_SIZE);
	if (!rx_ring || !rx_bufs || !tx_bufs) {
		serial_puts(SERIAL_COM1, "via_rhine: no memory for rings\n");
		return -1;
	}

	rings_init();
	hw_start(0);

	/* A cable that was linked before the reset keeps the boot DHCP on the
	 * wired path; give auto-negotiation a bounded moment to finish. */
	if (had_link && link_status() <= 0)
		(void)wait_link(3000);

	serial_puts(SERIAL_COM1, "via_rhine: mac ");
	{
		unsigned int i;

		for (i = 0; i < 6; i++) {
			ser_hex2(mac[i]);
			if (i != 5)
				serial_putc(SERIAL_COM1, ':');
		}
	}
	serial_puts(SERIAL_COM1, " phy ");
	serial_putdec(SERIAL_COM1, (unsigned int)phy_addr);
	serial_puts(SERIAL_COM1, (link_status() > 0)
		     ? " link up\n" : " link down\n");

	present = 1;
	return 0;
}

void via_rhine_reset(void)
{
	int had_link;

	if (!present) {
		io_putstr("via_rhine: reset: not initialized\n");
		return;
	}
	had_link = link_status() > 0;
	power_init();
	if (chip_reset() != 0) {
		io_putstr("via_rhine: reset timeout\n");
		return;
	}
	reload_eeprom();
	read_mac();
	rings_init();
	hw_start(1);
	if (had_link && link_status() <= 0)
		(void)wait_link(3000);
	io_putstr("via_rhine: netreset done\n");
}

void via_rhine_get_mac(unsigned char out[6])
{
	unsigned int i;

	for (i = 0; i < 6; i++)
		out[i] = mac[i];
}

void via_rhine_set_mac(const unsigned char new_mac[6])
{
	unsigned int i;

	if (!present || !new_mac)
		return;
	for (i = 0; i < 6; i++)
		mac[i] = new_mac[i];
	for (i = 0; i < 6; i++)
		w8(StationAddr + i, mac[i]);
	iosync();
}

int via_rhine_link_up(void)
{
	int s;

	if (!present)
		return 0;
	s = link_status();
	if (s < 0)
		return 1;              /* no usable PHY: let DHCP run */
	return s;
}

/* `net100`: force 100BASE-TX/full or restore auto-negotiation.  The PHY
 * link is renegotiated; return -3 when it does not come back within 3 s. */
int via_rhine_set_speed(unsigned int mbps)
{
	int bmcr;

	if (!present)
		return -1;
	if (mbps != 0 && mbps != 100)
		return -1;
	bmcr = mdio_read(MII_BMCR);
	if (bmcr < 0)
		return -1;
	bmcr &= ~(BMCR_ISOLATE | BMCR_LOOPBACK | BMCR_100 | BMCR_FULL |
		  BMCR_AUTONEG | BMCR_RESTART);
	if (mbps == 0) {
		mdio_write(MII_ANAR, 0x01E1);
		mdio_write(MII_BMCR, (unsigned short)(bmcr | BMCR_AUTONEG |
						     BMCR_RESTART));
	} else {
		mdio_write(MII_BMCR, (unsigned short)(bmcr | BMCR_100 | BMCR_FULL));
	}
	return wait_link(3000) ? 0 : -3;
}

/* `netloop`: PHY loopback self-test. */
int via_rhine_set_loopback(int on)
{
	int bmcr;

	if (!present)
		return -1;
	bmcr = mdio_read(MII_BMCR);
	if (bmcr < 0)
		return -1;
	if (on)
		bmcr = (bmcr & ~(BMCR_AUTONEG | BMCR_RESTART)) | BMCR_LOOPBACK;
	else
		bmcr &= ~BMCR_LOOPBACK;
	mdio_write(MII_BMCR, (unsigned short)bmcr);
	return 0;
}

int via_rhine_rx(unsigned char *buf, unsigned int maxlen)
{
	unsigned int guard;

	if (!present)
		return -1;

	for (guard = 0; guard < 32; guard++) {
		struct rhine_desc *d = &rx_ring[rx_cur];
		unsigned int status = d->status;
		unsigned int len;

		if (status & DescOwn)
			return -1;              /* ring drained */
		dma_barrier();

		len = status >> 16;
		if ((status & (RxWholePkt | RxErr)) != RxWholePkt ||
		    len < 4) {
			rx_err++;
		} else if (len - 4 < 14 || len - 4 > maxlen) {
			rx_err++;
		} else {
			unsigned int i;
			unsigned char *src = (unsigned char *)d->addr;
			unsigned int pkt = len - 4;   /* drop the FCS */

			for (i = 0; i < pkt; i++)
				buf[i] = src[i];
			d->status = DescOwn;
			dma_barrier();
			rx_cur = (rx_cur + 1) % RHINE_NRX;
			rx_ok++;
			return (int)pkt;
		}

		d->status = DescOwn;
		dma_barrier();
		rx_cur = (rx_cur + 1) % RHINE_NRX;
	}
	return -1;
}

int via_rhine_tx(const unsigned char *buf, unsigned int len)
{
	unsigned int entry, txlen, i, t0, spin;
	const unsigned char *p = buf;
	struct rhine_desc *d;
	unsigned char *dst;

	if (!present)
		return -1;
	if (len < 14 || len > 1514)
		return -1;

	entry = tx_cur;
	d = &tx_ring[entry];

	/* The previous use of this slot has completed before we return from
	 * the last call, so this only guards against a wedged chip. */
	t0 = get_ticks_ms();
	spin = 0;
	while (d->status & DescOwn) {
		if (++spin > 5000000u || get_ticks_ms() - t0 > 100) {
			tx_err++;
			return -1;
		}
	}

	/* The chip requires 32-bit-aligned buffers; the caller's frame may sit
	 * at an odd address (TCP payloads), so copy into the aligned slot and
	 * pad to the 60-byte Ethernet minimum. */
	if (len < 60) {
		txlen = 60;
		dst = tx_bufs + entry * RHINE_BUFSZ;
		for (i = 0; i < len; i++)
			dst[i] = buf[i];
		for (; i < txlen; i++)
			dst[i] = 0;
	} else {
		txlen = len;
		dst = tx_bufs + entry * RHINE_BUFSZ;
		for (i = 0; i < txlen; i++)
			dst[i] = p[i];
	}

	d->addr = (unsigned int)dst;
	d->length = TXDESC | txlen;
	d->status = 0;
	dma_barrier();
	d->status = DescOwn;
	dma_barrier();

	/* Kick the transmit channel (NoTxPoll is set in ChipCmd). */
	w8(ChipCmd1, (unsigned char)(r8(ChipCmd1) | Cmd1TxDemand));
	iosync();

	t0 = get_ticks_ms();
	spin = 0;
	while (d->status & DescOwn) {
		if (++spin > 5000000u || get_ticks_ms() - t0 > 100) {
			tx_err++;
			return -1;
		}
	}
	last_tx_status = d->status;
	tx_cur = (entry + 1) % RHINE_NTX;

	if (last_tx_status & 0x8000) {
		tx_err++;
		return -1;
	}
	tx_ok++;
	return 0;
}

void via_rhine_stop(void)
{
	if (!present)
		return;
	w16(ChipCmd, CmdStop);
	iosync();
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

void via_rhine_print_info(void)
{
	unsigned int i;
	int link;

	if (!present) {
		io_putstr("net: no VIA Rhine found\n");
		return;
	}
	io_putstr(chip_name());
	io_putstr(" iobase=0x");
	io_puthex(iobase);
	io_putstr(" rev=0x");
	io_puthex(rev);
	io_putstr(" mac=");
	for (i = 0; i < 6; i++) {
		if (i)
			io_putchar(':');
		put_hex2(mac[i]);
	}
	link = link_status();
	io_putstr(" phy=");
	put_dec((unsigned int)phy_addr);
	io_putstr(" link=");
	io_putstr(link > 0 ? "up" : (link == 0 ? "down" : "?"));
	io_putstr(" rx=");
	put_dec(rx_ok);
	io_putstr(" tx=");
	put_dec(tx_ok);
	io_putchar('\n');
}

void via_rhine_dump_regs(void)
{
	if (!present) {
		io_putstr("via_rhine: not initialized\n");
		return;
	}
	io_putstr("via_rhine: cmd=0x");
	io_puthex(r16(ChipCmd));
	io_putstr(" intr=0x");
	io_puthex(r16(IntrStatus));
	io_putstr(" rxcfg=0x");
	io_puthex(r8(RxConfig));
	io_putstr(" txcfg=0x");
	io_puthex(r8(TxConfig));
	io_putstr(" cfgA-D=0x");
	io_puthex(r8(ConfigA));
	io_puthex(r8(ConfigA + 1));
	io_puthex(r8(ConfigA + 2));
	io_puthex(r8(ConfigA + 3));
	io_putstr(" rxring=0x");
	io_puthex(r32(RxRingPtr));
	io_putstr(" txring=0x");
	io_puthex(r32(TxRingPtr));
	io_putstr(" last_tx=0x");
	io_puthex(last_tx_status);
	io_putstr(" rxcur=");
	put_dec(rx_cur);
	io_putstr(" txcur=");
	put_dec(tx_cur);
	io_putchar('\n');
}

static const unsigned char rhine_default_ip[4] = { 192, 168, 178, 240 };
static const unsigned char rhine_default_mask[4] = { 0, 0, 0, 0 };

const struct netdev via_rhine_netdev = {
	"via_rhine", "VIA Rhine",
	via_rhine_init, via_rhine_get_mac, via_rhine_rx, via_rhine_tx,
	via_rhine_print_info, via_rhine_dump_regs, via_rhine_set_loopback,
	via_rhine_reset, via_rhine_set_speed,
	via_rhine_set_mac,
	rhine_default_ip, rhine_default_mask, 0,
	via_rhine_stop,
	via_rhine_link_up,
};
