/* Intel 8255x (PRO/100) Fast Ethernet driver.
 *
 * The 8255x family covers the 82557/82558/82559/82550/82551 MACs and the
 * 82562 integrated PHY parts, including the 82562GT "PRO/100 VE" that the
 * Sony VAIO PCG-7H1M (Centrino Duo, i945PM) exposes as 8086:1092 and the
 * 82562 PRO/100 VE (LOM) of the PCG-7D1M (Pentium M, i915PM) as 8086:1068.
 * QEMU's eepro100 models (i82557a..i82562) program the same register set.
 *
 * The register file is BAR0: a 4 KB memory window with the SCB (status /
 * command / pointer / port), the EEPROM bit-bang port and the MDI (PHY)
 * control register.  Receive uses an RFD list in "simplified memory mode"
 * (RBD = 0xFFFFFFFF, so the frame lands immediately after the 16-byte RFD
 * header) and transmit uses a small ring of command blocks with one TBD
 * each.  Everything is polled: interrupts stay masked and the descriptor
 * status is sampled directly, like the other nebos NIC drivers.
 *
 * A command block (CB) chain is a ring; the CU executes a CB with the S
 * (suspend) bit set and then waits for a pointer.  The first command after
 * a reset uses CU start, every later one CU resume.  The receive list is
 * restarted from RFD 0 whenever the RU runs out of buffers (its last RFD
 * carries the end-of-list bit), which keeps the bookkeeping in one place.
 *
 * All descriptors and buffers are page-allocated: the kernel BSS sits close
 * to its low-memory wall.
 */
#include "e100.h"
#include "bootcon.h"
#include "io.h"
#include "mm.h"
#include "netdev.h"
#include "paging.h"
#include "pci.h"
#include "serial.h"

/* ---- SCB / CSR (BAR0 offsets) ---- */
#define CSR_STATUS    0x00
#define CSR_ACK       0x01
#define CSR_CMD       0x02
#define CSR_INTMASK   0x03
#define CSR_PTR       0x04
#define CSR_PORT      0x08
#define CSR_EEPROM    0x0E
#define CSR_MDI       0x10

/* SCB status: CU state in bits 7:6, RU state in bits 5:2. */
#define RUS_NORES     0x08      /* receive unit stopped: out of RFDs */

/* SCB acknowledge bits (write 1 to clear). */
#define ACK_SWGEN     0x04
#define ACK_RNR       0x10
#define ACK_CNA       0x20
#define ACK_FRAME     0x40
#define ACK_CUCMD     0x80
#define ACK_ALL       (ACK_SWGEN | ACK_RNR | ACK_CNA | ACK_FRAME | ACK_CUCMD)

/* SCB commands. */
#define CU_NOP        0x00
#define CU_START      0x10
#define CU_RESUME     0x20
#define CU_LOADBASE   0x60
#define RU_START      0x01
#define RU_LOADBASE   0x06

/* SCB port: reset / self-test. */
#define PORT_SWRESET  0
#define PORT_SELFTEST 1
#define PORT_SELRESET 2

/* 93C46 EEPROM control bits and opcodes (the e100 clocks it by hand). */
#define EE_SK         0x01
#define EE_CS         0x02
#define EE_DI         0x04
#define EE_DO         0x08
#define EE_OP_READ    0x06

/* MDI (MII) control. */
#define MDI_WRITE     0x04000000u
#define MDI_READ      0x08000000u
#define MDI_READY     0x10000000u

#define MII_BMCR      0
#define MII_BMSR      1
#define MII_PHYID1    2
#define MII_PHYID2    3
#define MII_ANAR      4
#define BMCR_ANENABLE  0x1000
#define BMCR_ANRESTART 0x0200
#define BMCR_ISOLATE   0x0400
#define BMSR_LSTATUS   0x0004
#define ANAR_10_100    0x01E1    /* 10H/10F/100H/100F */

/* Command block and RFD bits. */
#define CB_C          0x8000     /* status: completed */
#define CB_OK         0x2000     /* status: no error */
#define CB_IAADDR     0x0001
#define CB_CONFIG     0x0002
#define CB_MULTI      0x0003
#define CB_TX         0x0004
#define CB_TX_SF      0x0008     /* Tx: insert FCS (CRC) */
#define CB_CID        0x1F00     /* interrupt delay count (82558+) */
#define CB_S          0x4000     /* suspend the CU after this command */
#define CB_EL         0x8000     /* RFD: last descriptor of the list */

/* ---- descriptor rings ---- */
#define E100_NRX       32
#define E100_RX_HDR    16
#define E100_RX_BUFSZ  1536
#define E100_RX_STRIDE (E100_RX_HDR + E100_RX_BUFSZ)
#define E100_RX_USABLE (E100_NRX - 1)   /* RFD[N-1] ends the list */
#define E100_RX_AREA   (E100_NRX * E100_RX_STRIDE)
#define E100_RX_PAGES  ((E100_RX_AREA + PAGE_SIZE - 1) / PAGE_SIZE)
#define E100_NCB       4
#define E100_TX_BUFSZ  2048
#define E100_TX_MAX    1514
#define E100_TX_TIMEOUT_MS 100

/* RFD: simplified memory mode, the frame follows the header. */
struct e100_rfd {
	volatile unsigned short status;
	volatile unsigned short command;
	volatile unsigned int link;
	volatile unsigned int rbd;          /* 0xFFFFFFFF: data follows */
	volatile unsigned short actual_size;
	volatile unsigned short size;
} __attribute__((packed));

struct e100_tbd {
	unsigned int addr;
	unsigned short size;
	unsigned short eol;
} __attribute__((packed));

struct e100_cb {
	volatile unsigned short status;
	volatile unsigned short command;
	unsigned int link;
	unsigned int tbd_addr;
	unsigned short tcb_bytes;
	unsigned char threshold;
	unsigned char tbd_count;
	/* One used TBD plus a zero-length, end-of-list spare: the 82558+
	 * extended TCB path reads a second TBD to look for the EOL bit. */
	struct e100_tbd tbd[2];
} __attribute__((packed));

/* ---- state ---- */
static unsigned char *mmio;
static int present, inited;
static unsigned char mac[6];
static unsigned int bar_base;
static unsigned int pci_bus, pci_dev, pci_func;
static unsigned int device_id;
static int phy_addr = -1;
static unsigned int phy_id;

static struct e100_rfd *rx_area;
static struct e100_cb *cbs;
static volatile unsigned int *self_mem;   /* self-test signature/result */
static unsigned char *tx_buf;
static unsigned int rx_head;
static unsigned int cb_next;
static unsigned int cuc_cmd = CU_START;

static unsigned int rx_ok, rx_err, rx_drop;
static unsigned int rx_bad_len;          /* length of the last dropped frame */
static unsigned int tx_ok, tx_err, tx_fail_run;

static int e100_link_up(void);
static unsigned char last_rx_dst[6];
/* 1 while the link is 10 Mb/s half duplex: the ICH-class MACs (the
 * 8086:1092 is one) can hang the transmitter there, so a NOP command goes
 * out before each frame, like Linux's ich_10h_workaround. */
static int half10;

/* ---- tiny helpers ---- */
static void copy_bytes(unsigned char *dst, const unsigned char *src,
		       unsigned int n)
{
	unsigned int i;

	for (i = 0; i < n; i++)
		dst[i] = src[i];
}

/* ~1 us per port 0x80 read.  Delays use this instead of the PIT tick: the
 * probe and reset run from syscalls that enter with interrupts off, where
 * get_ticks_ms() is frozen. */
static void e100_udelay(unsigned int us)
{
	while (us--)
		port_inb(0x80);
}

static inline unsigned int r32(unsigned int reg)
{
	return *(volatile unsigned int *)(mmio + reg);
}

static inline unsigned short r16(unsigned int reg)
{
	return *(volatile unsigned short *)(mmio + reg);
}

static inline unsigned char r8(unsigned int reg)
{
	return *(volatile unsigned char *)(mmio + reg);
}

static inline void w32(unsigned int reg, unsigned int v)
{
	*(volatile unsigned int *)(mmio + reg) = v;
}

static inline void w16(unsigned int reg, unsigned short v)
{
	*(volatile unsigned short *)(mmio + reg) = v;
}

static inline void w8(unsigned int reg, unsigned char v)
{
	*(volatile unsigned char *)(mmio + reg) = v;
}

/* Posted MMIO writes reach the device when a read comes back. */
static void e100_flush(void)
{
	(void)r8(CSR_STATUS);
}

/* ---- serial + boot-console trail (netmon carries it on a serial-less
 * laptop, the boot console shows it with `make nowm`) ---- */
static void dbg(const char *s)
{
	serial_puts(SERIAL_COM1, "e100: ");
	serial_puts(SERIAL_COM1, s);
	serial_puts(SERIAL_COM1, "\n");
	bootcon_puts("e100: ");
	bootcon_puts(s);
	bootcon_puts("\n");
}

static void dbg_hex(const char *name, unsigned int v)
{
	static const char hx[] = "0123456789ABCDEF";
	char buf[48];
	unsigned int i = 0;
	int shift;

	while (*name && i < 24)
		buf[i++] = *name++;
	buf[i++] = '=';
	buf[i++] = '0';
	buf[i++] = 'x';
	for (shift = 28; shift >= 0; shift -= 4)
		buf[i++] = hx[(v >> shift) & 0xF];
	buf[i] = '\0';
	dbg(buf);
}

static void put_dec(unsigned int v)
{
	char b[12];
	int i = 0;

	if (!v) {
		io_putchar('0');
		return;
	}
	while (v) {
		b[i++] = (char)('0' + v % 10);
		v /= 10;
	}
	while (i)
		io_putchar(b[--i]);
}

static void put_hex2(unsigned int v)
{
	static const char hx[] = "0123456789ABCDEF";

	io_putchar(hx[(v >> 4) & 0xF]);
	io_putchar(hx[v & 0xF]);
}

static void put_mac(const unsigned char *m)
{
	unsigned int i;

	for (i = 0; i < 6; i++) {
		put_hex2(m[i]);
		if (i != 5)
			io_putchar(':');
	}
}

/* ---- PCI ---- */
static int is_e100(unsigned int dev)
{
	switch (dev) {
	case 0x1030: case 0x1031: case 0x1032: case 0x1033:
	case 0x1034: case 0x1038: case 0x1039: case 0x103A:
	case 0x103B: case 0x103C: case 0x103D: case 0x103E:
	case 0x1050: case 0x1051: case 0x1052: case 0x1053:
	case 0x1054: case 0x1055: case 0x1056: case 0x1057:
	case 0x1059:
	case 0x1064: case 0x1065: case 0x1066: case 0x1067:
	case 0x1068: case 0x1069: case 0x106A: case 0x106B:
	case 0x1091: case 0x1092: case 0x1093: case 0x1094:
	case 0x1095: case 0x10FE:
	case 0x1209: case 0x1229:
	case 0x2449: case 0x2459: case 0x245D:
	case 0x27DC:
		return 1;
	default:
		return 0;
	}
}

static const char *chip_name(unsigned int dev, unsigned int rev)
{
	switch (dev) {
	case 0x1092:
		return "82562GT (PRO/100 VE)";
	case 0x1091: case 0x1093: case 0x1094: case 0x1095:
		return "82562 (PRO/100)";
	case 0x1050: case 0x1051: case 0x1052: case 0x1053:
	case 0x1054: case 0x1055: case 0x1056: case 0x1057:
	case 0x1059:
		return "82551/82550";
	case 0x1209:
		return "82551 (8255x)";
	case 0x1229:
		return rev >= 4 ? "82558/82559" : "82557";
	case 0x2449: case 0x2459: case 0x245D:
		return "82801 ICH LAN";
	default:
		return "8255x";
	}
}

/* Scan every bus/function; the Sony's NIC sits behind the i82801 PCI
 * bridge on a secondary bus, so bus 0 alone is not enough. */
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
				unsigned int idf, cmd, bar, dev_id, rev;

				idf = pci_cfg_read32(bus, dev, func, 0x00);
				if ((idf & 0xFFFFu) != 0x8086u)
					continue;
				dev_id = (idf >> 16) & 0xFFFFu;
				if (!is_e100(dev_id))
					continue;
				/* 8086:1229 is shared by the 82557 A/B/C and
				 * the 82558/82559; only the latter have the
				 * extended TCB this driver programs. */
				rev = pci_cfg_read32(bus, dev, func, 0x08) &
				      0xFFu;
				if (dev_id == 0x1229 && rev < 4)
					continue;

				/* Memory space + bus master + INTx disabled:
				 * polled driver, no interrupt handler. */
				cmd = pci_cfg_read32(bus, dev, func, 0x04);
				pci_cfg_write32(bus, dev, func, 0x04,
						(cmd & 0xFFFFu) | 0x0006u |
						0x0400u);

				bar = pci_cfg_read32(bus, dev, func, 0x10);
				if (!bar || bar == 0xFFFFFFFFu || (bar & 1u))
					continue;

				pci_bus = bus;
				pci_dev = dev;
				pci_func = func;
				device_id = (idf >> 16) & 0xFFFFu;
				bar_base = bar & 0xFFFFFFF0u;
				return 0;
			}
		}
	}
	return -1;
}

/* Walk the capability list and clear PMCSR.PS (D0).  A BIOS/PM left D3hot
 * leaves the register file returning 0xFF.  Returns 1 when it actually
 * changed the state (the caller then waits the PCI 10 ms D3hot->D0 time). */
static int pci_set_d0(void)
{
	unsigned int status = pci_cfg_read32(pci_bus, pci_dev, pci_func, 0x04);
	unsigned int cap, guard = 0;

	if (!((status >> 16) & 0x10u))
		return 0;
	cap = pci_cfg_read32(pci_bus, pci_dev, pci_func, 0x34) & 0xFCu;
	while (cap && guard++ < 48) {
		unsigned int hdr = pci_cfg_read32(pci_bus, pci_dev, pci_func, cap);

		if ((hdr & 0xFFu) == 0x01u) {
			unsigned int pmcsr = pci_cfg_read32(pci_bus, pci_dev,
							    pci_func, cap + 4);

			if (pmcsr & 3u) {
				pci_cfg_write32(pci_bus, pci_dev, pci_func,
						cap + 4, pmcsr & ~3u);
				return 1;
			}
			return 0;
		}
		cap = (hdr >> 8) & 0xFCu;
	}
	return 0;
}

/* ---- MDI / PHY ---- */
static int mdi_ready(void)
{
	unsigned int i;

	for (i = 0; i < 200; i++) {
		if (r32(CSR_MDI) & MDI_READY)
			return 0;
		e100_udelay(10);
	}
	return -1;
}

static int mdi_read(unsigned int phy, unsigned int reg)
{
	if (mdi_ready() != 0)
		return -1;
	w32(CSR_MDI, (reg << 16) | (phy << 21) | MDI_READ);
	if (mdi_ready() != 0)
		return -1;
	return (int)(r32(CSR_MDI) & 0xFFFFu);
}

static int mdi_write(unsigned int phy, unsigned int reg, unsigned int val)
{
	if (mdi_ready() != 0)
		return -1;
	w32(CSR_MDI, (reg << 16) | (phy << 21) | MDI_WRITE | (val & 0xFFFFu));
	return mdi_ready();
}

/* ---- EEPROM (93C46 bit-bang through CSR_EEPROM) ---- */
static unsigned char ee_read(void)
{
	e100_flush();
	return r8(CSR_EEPROM);
}

static void ee_write(unsigned char v)
{
	w8(CSR_EEPROM, v);
	e100_flush();
}

/* Clock one 32-bit command/address frame out of the EEPROM and shift the
 * reply in.  The chip drives a dummy zero once it has the complete address,
 * which is how the address width (6 bits on a 93C46, 8 on a 93C56) is
 * discovered: shorten addr_len when that zero arrives early. */
static unsigned short ee_frame(unsigned int *addr_len, unsigned int addr)
{
	unsigned int cmd = (((unsigned int)EE_OP_READ << *addr_len) | addr) << 16;
	unsigned short data = 0;
	unsigned char ctrl;
	int i;

	ee_write(EE_CS | EE_SK);
	e100_udelay(4);
	for (i = 31; i >= 0; i--) {
		ctrl = (cmd & (1u << i)) ? (EE_CS | EE_DI) : EE_CS;
		ee_write(ctrl);
		e100_udelay(4);
		ee_write(ctrl | EE_SK);
		e100_udelay(4);
		ctrl = ee_read();
		if (!(ctrl & EE_DO) && i > 16 &&
		    (unsigned int)(i - 16) < *addr_len) {
			*addr_len -= (unsigned int)(i - 16);
			i = 17;
		}
		data = (unsigned short)((data << 1) | ((ctrl & EE_DO) ? 1 : 0));
	}
	ee_write(0);
	e100_udelay(4);
	return data;
}

static int mac_valid(const unsigned char *m)
{
	unsigned int i, any = 0, all_ff = 1;

	for (i = 0; i < 6; i++) {
		any |= m[i];
		if (m[i] != 0xFF)
			all_ff = 0;
	}
	return any && !all_ff && !(m[0] & 0x01);
}

static void read_mac(void)
{
	unsigned int addr_len = 8, i;
	unsigned short w[3];

	/* A first frame discovers the address width (see ee_frame()). */
	(void)ee_frame(&addr_len, 0);
	for (i = 0; i < 3; i++)
		w[i] = ee_frame(&addr_len, i);

	mac[0] = (unsigned char)(w[0] & 0xFF);
	mac[1] = (unsigned char)(w[0] >> 8);
	mac[2] = (unsigned char)(w[1] & 0xFF);
	mac[3] = (unsigned char)(w[1] >> 8);
	mac[4] = (unsigned char)(w[2] & 0xFF);
	mac[5] = (unsigned char)(w[2] >> 8);

	dbg_hex("eeprom w0", w[0]);
	dbg_hex("eeprom w1", w[1]);
	dbg_hex("eeprom w2", w[2]);
	dbg_hex("eeprom addr_len", addr_len);

	if (!mac_valid(mac)) {
		dbg("invalid MAC in EEPROM, using 02:00:00:00:00:01");
		mac[0] = 0x02;
		mac[1] = 0;
		mac[2] = 0;
		mac[3] = 0;
		mac[4] = 0;
		mac[5] = 1;
	}
}

/* ---- reset ---- */
static void hw_reset(void)
{
	/* Selective reset parks the CU/RU and gets the device off the bus,
	 * the software reset clears everything else. */
	w32(CSR_PORT, PORT_SELRESET);
	e100_flush();
	e100_udelay(20);
	w32(CSR_PORT, PORT_SWRESET);
	e100_flush();
	e100_udelay(20);
	w8(CSR_INTMASK, 0x01);            /* mask every interrupt source */
	e100_flush();
}

static void self_test(void)
{
	if (!self_mem)
		return;
	self_mem[0] = 0;                  /* signature */
	self_mem[1] = 0xFFFFFFFFu;        /* result */
	w32(CSR_PORT, PORT_SELFTEST | (unsigned int)self_mem);
	e100_flush();
	e100_udelay(10000);
	w8(CSR_INTMASK, 0x01);
	e100_flush();
	if (self_mem[1] != 0 || self_mem[0] == 0) {
		dbg_hex("self-test failed result", self_mem[1]);
		return;
	}
	dbg("self-test ok");
}

/* ---- PHY setup ---- */
static void phy_init(void)
{
	unsigned int a;
	int bmcr = -1, bmsr = -1, adv;

	/* Search {1, 0, 2, ... 31}: an absent PHY reads back 0xFFFF (or all
	 * zero), which is how a missing MII is detected. */
	for (a = 0; a < 32; a++) {
		unsigned int addr = (a == 0) ? 1 : (a == 1) ? 0 : a;

		bmcr = mdi_read(addr, MII_BMCR);
		bmsr = mdi_read(addr, MII_BMSR);
		bmsr = mdi_read(addr, MII_BMSR);
		if (bmcr < 0 || bmsr < 0)
			continue;
		bmcr &= 0xFFFF;
		bmsr &= 0xFFFF;
		if (bmcr == 0xFFFF || (bmsr == 0 && bmcr == 0))
			continue;
		phy_addr = (int)addr;
		break;
	}

	if (phy_addr < 0) {
		dbg("no MII PHY found");
		return;
	}

	phy_id = ((unsigned int)mdi_read(phy_addr, MII_PHYID1) & 0xFFFFu) << 16;
	phy_id |= (unsigned int)mdi_read(phy_addr, MII_PHYID2) & 0xFFFFu;
	dbg_hex("phy addr", (unsigned int)phy_addr);
	dbg_hex("phy id", phy_id);

	/* Keep only the discovered PHY: isolate every other address (a write
	 * to an absent address is harmless). */
	for (a = 0; a < 32; a++) {
		if ((int)a == phy_addr) {
			int b = mdi_read(a, MII_BMCR);

			if (b >= 0)
				mdi_write(a, MII_BMCR,
					  ((unsigned int)b & 0xFFFFu) &
					  ~BMCR_ISOLATE);
		} else {
			mdi_write(a, MII_BMCR, BMCR_ISOLATE);
		}
	}

	/* Make sure autonegotiation advertises 10/100 and restart it.  The
	 * PHY default is normally fine, but a previous OS can leave the
	 * advertisement or the isolate bit in an odd state. */
	adv = mdi_read(phy_addr, MII_ANAR);
	if (adv < 0 || (adv & 0xFFFF) == 0 || (adv & 0xFFFF) == 0xFFFF)
		mdi_write(phy_addr, MII_ANAR, ANAR_10_100);
	bmcr = mdi_read(phy_addr, MII_BMCR);
	if (bmcr >= 0)
		mdi_write(phy_addr, MII_BMCR,
			  ((unsigned int)bmcr & 0xFFFFu & ~BMCR_ISOLATE) |
			  BMCR_ANENABLE | BMCR_ANRESTART);
}

/* ---- SCB commands ---- */
static int scb_cmd(unsigned int cmd, unsigned int addr)
{
	unsigned int i;

	/* The previous command is accepted once the command byte clears. */
	for (i = 0; i < 2000; i++) {
		if (!r8(CSR_CMD))
			break;
		e100_udelay(5);
	}
	if (i == 2000)
		return -1;
	if (cmd != CU_RESUME)
		w32(CSR_PTR, addr);
	w8(CSR_CMD, (unsigned char)cmd);
	return 0;
}

/* Run the command block at cbs[idx] and wait for its completion bit. */
static int exec_cb(unsigned int idx)
{
	struct e100_cb *cb = &cbs[idx];
	unsigned int i, n, st;

	cb->status = 0;
	cb->command |= CB_S;
	__sync_synchronize();
	/* Order matters: set the new suspend bit, then release the previous
	 * block (the CU resumes at this one). */
	cbs[(idx + E100_NCB - 1) % E100_NCB].command &= ~CB_S;
	__sync_synchronize();

	if (scb_cmd(cuc_cmd, (unsigned int)cb) != 0)
		return -1;
	cuc_cmd = CU_RESUME;

	for (i = 0, n = E100_TX_TIMEOUT_MS * 10; i < n; i++) {
		if (cb->status & CB_C)
			break;
		e100_udelay(100);
	}
	st = cb->status;
	cb->command &= ~CB_S;
	cb->status = 0;
	w8(CSR_ACK, ACK_ALL);
	return (st & CB_C) && (st & CB_OK) ? 0 : -1;
}

/* ---- command blocks ---- */
static void cb_ring_init(void)
{
	unsigned int i;

	for (i = 0; i < E100_NCB; i++) {
		cbs[i].status = 0;
		cbs[i].command = 0;
		cbs[i].link = (unsigned int)&cbs[(i + 1) % E100_NCB];
		cbs[i].tbd_addr = (unsigned int)&cbs[i].tbd[0];
		cbs[i].tcb_bytes = 0;
		cbs[i].threshold = 0xE0;   /* quadwords in the FIFO before TX */
		cbs[i].tbd_count = 0;
		cbs[i].tbd[0].addr = 0;
		cbs[i].tbd[0].size = 0;
		cbs[i].tbd[0].eol = 0;
		cbs[i].tbd[1].addr = 0;
		cbs[i].tbd[1].size = 0;
		cbs[i].tbd[1].eol = 1;
	}
	__sync_synchronize();
	cb_next = 0;
	cuc_cmd = CU_START;
}

#define E100_CFG_BYTES 22
/* The 82558+/82559 configuration block (the layout Linux's e100 driver
 * programs): 16-byte MAC FIFO, MII mode, extended TCBs, no source-address
 * insertion, 7-byte preamble, CRC stripped, magic-packet wake disabled,
 * promiscuous receive.  byte_count = 0x16 (22 bytes). */
static const unsigned char e100_config[E100_CFG_BYTES] = {
	0x16, 0x08, 0x00, 0x01, 0x00, 0x00, 0x06, 0x07,
	0x01, 0x00, 0x2E, 0x00, 0x60, 0x00, 0xF2, 0x49,
	0x00, 0x40, 0xFA, 0x86, 0x3F, 0x05,
};

static int send_config(void)
{
	unsigned int i;
	unsigned char *p = (unsigned char *)&cbs[cb_next];

	for (i = 0; i < E100_CFG_BYTES; i++)
		p[8 + i] = e100_config[i];
	cbs[cb_next].command = CB_CONFIG;
	if (exec_cb(cb_next) != 0)
		return -1;
	cb_next = (cb_next + 1) % E100_NCB;
	return 0;
}

static int send_ia(void)
{
	unsigned int i;
	unsigned char *p = (unsigned char *)&cbs[cb_next];

	for (i = 0; i < 6; i++)
		p[8 + i] = mac[i];
	cbs[cb_next].command = CB_IAADDR;
	if (exec_cb(cb_next) != 0)
		return -1;
	cb_next = (cb_next + 1) % E100_NCB;
	return 0;
}

/* Empty multicast hash: the 8255x needs the command once after a reset. */
static int send_multi(void)
{
	cbs[cb_next].tbd_addr = 0;        /* count = 0 entries */
	cbs[cb_next].command = CB_MULTI;
	if (exec_cb(cb_next) != 0)
		return -1;
	cb_next = (cb_next + 1) % E100_NCB;
	return 0;
}

/* ---- receive ---- */
static struct e100_rfd *rfd_at(unsigned int i)
{
	return (struct e100_rfd *)((unsigned char *)rx_area +
				   i * E100_RX_STRIDE);
}

static void rx_restart(void)
{
	unsigned int i;

	if (!mmio || !rx_area)
		return;
	for (i = 0; i < E100_NRX; i++) {
		struct e100_rfd *r = rfd_at(i);

		r->status = 0;
		r->command = 0;
		r->link = (unsigned int)rfd_at((i + 1) % E100_NRX);
		r->rbd = 0xFFFFFFFFu;     /* data follows the RFD header */
		r->actual_size = 0;
		r->size = 0;
	}
	for (i = 0; i < E100_RX_USABLE; i++)
		rfd_at(i)->size = E100_RX_BUFSZ;
	rfd_at(E100_RX_USABLE)->command = CB_EL;
	rfd_at(E100_RX_USABLE)->size = 0;
	__sync_synchronize();

	w8(CSR_ACK, ACK_ALL);
	if (scb_cmd(RU_START, (unsigned int)rfd_at(0)) != 0)
		rx_err++;
	rx_head = 0;
}

int e100_rx(unsigned char *buf, unsigned int maxlen)
{
	unsigned int guard;

	if (!present || !mmio || !rx_area)
		return -1;

	for (guard = 0; guard < 8; guard++) {
		struct e100_rfd *r;
		unsigned int st, len;

		if (rx_head >= E100_RX_USABLE) {
			rx_restart();
			return -1;
		}
		r = rfd_at(rx_head);
		if (!(r->status & CB_C)) {
			/* No pending frame.  If the RU stopped because it
			 * ran out of descriptors, rebuild and restart it. */
			if (r8(CSR_STATUS) & RUS_NORES) {
				rx_restart();
				continue;
			}
			return -1;
		}

		st = r->status;
		len = r->actual_size & 0x3FFFu;
		/* An Ethernet frame is never shorter than 14 bytes, so a
		 * completed descriptor with a zero length means the chip (or
		 * the emulation's DMA) has written the status word but not the
		 * length yet.  Leave the RFD alone and retry on the next poll
		 * instead of throwing the frame away. */
		if (len == 0)
			return -1;
		r->status = 0;
		__sync_synchronize();
		rx_head++;

		if (!(st & CB_OK)) {
			rx_err++;
			continue;
		}
		if (len < 14 || len > maxlen || len > E100_RX_BUFSZ) {
			rx_drop++;
			rx_bad_len = len;
			continue;
		}
		copy_bytes(buf, (const unsigned char *)r + E100_RX_HDR, len);
		copy_bytes(last_rx_dst, buf, 6);
		rx_ok++;
		return (int)len;
	}
	return -1;
}

/* ---- transmit ---- */
int e100_tx(const unsigned char *buf, unsigned int len)
{
	static unsigned char pad[60];
	const unsigned char *p = buf;
	struct e100_cb *cb;
	unsigned int idx, txlen, i;

	if (!present || !mmio || !cbs || !tx_buf)
		return -1;
	/* After repeated timeouts fail fast: the DHCP/ping loops must not hold
	 * the BKL for 100 ms per frame on a dead transmitter. */
	if (tx_fail_run >= 32)
		return -1;
	if (len < 14 || len > E100_TX_MAX)
		return -1;

	if (len < 60) {
		for (i = 0; i < len; i++)
			pad[i] = buf[i];
		for (i = len; i < 60; i++)
			pad[i] = 0;
		p = pad;
		txlen = 60;
	} else {
		txlen = len;
	}
	copy_bytes(tx_buf, p, txlen);

	/* ICH 10 Mb/s half-duplex workaround: a NOP first keeps the
	 * transmitter from wedging on the first frame after an idle gap. */
	if (half10) {
		scb_cmd(CU_NOP, 0);
		e100_udelay(1);
	}

	idx = cb_next;
	cb = &cbs[idx];
	cb->link = (unsigned int)&cbs[(idx + 1) % E100_NCB];
	cb->tbd_addr = (unsigned int)&cb->tbd[0];
	cb->tcb_bytes = 0;
	cb->threshold = 0xE0;
	cb->tbd_count = 1;
	cb->tbd[0].addr = (unsigned int)tx_buf;
	cb->tbd[0].size = (unsigned short)txlen;
	cb->tbd[0].eol = 0;
	cb->tbd[1].addr = 0;
	cb->tbd[1].size = 0;
	cb->tbd[1].eol = 1;
	cb->command = CB_TX | CB_TX_SF | CB_CID;
	__sync_synchronize();

	cb_next = (idx + 1) % E100_NCB;
	if (exec_cb(idx) != 0) {
		tx_err++;
		tx_fail_run++;
		return -1;
	}
	tx_fail_run = 0;
	tx_ok++;
	return 0;
}

/* ---- hardware bring-up ---- */
/* Assumes a fresh hw_reset(): the CU/RU are idle and every command block
 * chain starts at the CU base. */
static int hw_init(void)
{
	self_test();
	phy_init();
	cb_ring_init();

	if (scb_cmd(CU_LOADBASE, 0) != 0) {
		dbg("CU load-base failed");
		return -1;
	}
	if (scb_cmd(RU_LOADBASE, 0) != 0) {
		dbg("RU load-base failed");
		return -1;
	}
	if (send_config() != 0) {
		dbg("configure command failed");
		return -1;
	}
	if (send_ia() != 0) {
		dbg("IA setup failed");
		return -1;
	}
	if (send_multi() != 0) {
		dbg("multicast setup failed");
		return -1;
	}
	w8(CSR_INTMASK, 0x01);
	e100_flush();
	rx_restart();
	return 0;
}

static int alloc_mem(void)
{
	unsigned int mem = mm_alloc_pages(E100_RX_PAGES + 1);
	unsigned char *ctrl;

	if (!mem)
		return -1;
	rx_area = (struct e100_rfd *)mem;
	ctrl = (unsigned char *)(mem + E100_RX_PAGES * PAGE_SIZE);
	cbs = (struct e100_cb *)ctrl;                        /* 128 B */
	self_mem = (volatile unsigned int *)(ctrl + 0x200);   /* 8 B */
	tx_buf = ctrl + 0x800;                                /* 2 KB */
	return 0;
}

int e100_init(void)
{
	unsigned int rev;

	if (inited)
		return present ? 0 : -1;
	inited = 1;

	if (probe_pci() != 0)
		return -1;

	rev = pci_cfg_read32(pci_bus, pci_dev, pci_func, 0x08) & 0xFFu;
	/* D3hot->D0 has a 10 ms settle time; an already-active function only
	 * needs a short beat after the command register write. */
	e100_udelay(pci_set_d0() ? 10000 : 100);

	mmio = ioremap(bar_base, 0x1000, IOREMAP_MMIO);
	if (!mmio) {
		dbg("cannot map BAR0");
		return -1;
	}
	dbg_hex("bar0", bar_base);
	dbg_hex("pci", (pci_bus << 16) | (pci_dev << 8) | pci_func);

	if (alloc_mem() != 0) {
		dbg("no memory for descriptors");
		return -1;
	}

	hw_reset();
	read_mac();             /* reads the EEPROM after the reset */

	if (hw_init() != 0)
		return -1;

	present = 1;
	(void)e100_link_up();   /* sample the negotiated mode for the TX path */
	dbg(chip_name(device_id, rev));
	dbg_hex("scb status", r8(CSR_STATUS));
	return 0;
}

void e100_get_mac(unsigned char out[6])
{
	unsigned int i;

	for (i = 0; i < 6; i++)
		out[i] = mac[i];
}

int e100_present(void)
{
	return present;
}

static int e100_link_up(void)
{
	int bmsr, bmcr;

	if (!present || !mmio)
		return 0;
	if (phy_addr < 0)
		return 1;               /* no MII: assume the PHY is live */
	bmsr = mdi_read(phy_addr, MII_BMSR);      /* latch-low, read twice */
	bmsr = mdi_read(phy_addr, MII_BMSR);
	if (bmsr < 0)
		return 1;
	if (!(bmsr & BMSR_LSTATUS)) {
		half10 = 0;
		return 0;
	}
	/* Sample the negotiated mode while the link is up; BMCR bits 13/8
	 * report the resolved speed/duplex after autonegotiation. */
	bmcr = mdi_read(phy_addr, MII_BMCR);
	if (bmcr >= 0)
		half10 = !(bmcr & 0x2000) && !(bmcr & 0x0100);
	return 1;
}

static void e100_reset(void)
{
	if (!present || !mmio || !cbs) {
		io_putstr("e100: reset: not initialized\n");
		return;
	}
	tx_fail_run = 0;
	if (phy_addr >= 0)
		mdi_write((unsigned int)phy_addr, MII_BMCR,
			  (unsigned int)((mdi_read(phy_addr, MII_BMCR) &
					  0xFFFF & ~BMCR_ISOLATE) |
					 BMCR_ANENABLE | BMCR_ANRESTART));
	hw_reset();
	if (hw_init() != 0) {
		io_putstr("e100: reset failed\n");
		return;
	}
	io_putstr("e100: netreset done\n");
}

static void e100_stop(void)
{
	if (!present || !mmio)
		return;
	hw_reset();
}

static void e100_set_mac(const unsigned char m[6])
{
	unsigned int i;

	if (!present)
		return;
	for (i = 0; i < 6; i++)
		mac[i] = m[i];
	(void)send_ia();
}

/* ---- user-visible status ---- */
static void put_speed_duplex(void)
{
	int bmcr = phy_addr >= 0 ? mdi_read((unsigned int)phy_addr, MII_BMCR) : -1;

	if (bmcr < 0) {
		io_putstr("link unknown");
		return;
	}
	if (bmcr & 0x2000)
		io_putstr("100M");
	else
		io_putstr("10M");
	io_putstr((bmcr & 0x0100) ? " full" : " half");
}

void e100_print_info(void)
{
	unsigned int st;

	if (!present || !mmio) {
		io_putstr("e100: no NIC\n");
		return;
	}

	io_putstr("chip: ");
	io_putstr(chip_name(device_id,
			    pci_cfg_read32(pci_bus, pci_dev, pci_func, 0x08) &
			    0xFFu));
	io_putstr("\npci ");
	put_dec(pci_bus);
	io_putchar(':');
	put_dec(pci_dev);
	io_putchar('.');
	put_dec(pci_func);
	io_putstr(" bar0=0x");
	io_puthex(bar_base);
	io_putstr(" mac ");
	put_mac(mac);
	io_putstr("\nphy ");
	if (phy_addr >= 0) {
		io_putstr("addr=");
		put_dec((unsigned int)phy_addr);
		io_putstr(" id=0x");
		io_puthex(phy_id);
	} else {
		io_putstr("none");
	}
	io_putstr("\nlink ");
	if (e100_link_up())
		put_speed_duplex();
	else
		io_putstr("down");

	st = r8(CSR_STATUS);
	io_putstr("\nscb status=0x");
	io_puthex(st);
	io_putstr(" cu=");
	put_dec((st >> 6) & 3);
	io_putstr(" ru=");
	put_dec((st & 0x3Cu) >> 2);
	io_putstr(" cmd=0x");
	io_puthex(r8(CSR_CMD));
	io_putstr(" rx=");
	put_dec(rx_ok);
	io_putstr(" err=");
	put_dec(rx_err);
	io_putstr(" drop=");
	put_dec(rx_drop);
	io_putstr(" tx=");
	put_dec(tx_ok);
	io_putstr(" txerr=");
	put_dec(tx_err);
	io_putstr(" last_dst=");
	put_mac(last_rx_dst);
	io_putchar('\n');
}

void e100_dump_brief(void)
{
	io_putstr("[e100] rx=");
	put_dec(rx_ok);
	io_putstr(" err=");
	put_dec(rx_err);
	io_putstr(" drop=");
	put_dec(rx_drop);
	io_putstr(" tx=");
	put_dec(tx_ok);
	io_putstr(" txerr=");
	put_dec(tx_err);
	io_putstr(" scb=0x");
	io_puthex(r8(CSR_STATUS));
	io_putstr(" mdi=0x");
	io_puthex(r32(CSR_MDI));
	io_putchar('\n');
}

void e100_dump_regs(void)
{
	unsigned int i;
	static const struct {
		const char *name;
		unsigned int reg;
		unsigned int width;
	} regs[] = {
		{ "scb status", CSR_STATUS, 2 },
		{ "scb cmd",    CSR_CMD,    1 },
		{ "scb ptr",    CSR_PTR,    4 },
		{ "port",       CSR_PORT,   4 },
		{ "eeprom",     CSR_EEPROM, 2 },
		{ "mdi",        CSR_MDI,    4 },
	};

	if (!present || !mmio) {
		io_putstr("e100: no NIC\n");
		return;
	}
	for (i = 0; i < sizeof(regs) / sizeof(regs[0]); i++) {
		io_putstr(regs[i].name);
		io_putstr("=0x");
		if (regs[i].width == 1)
			io_puthex(r8(regs[i].reg));
		else if (regs[i].width == 2)
			io_puthex(r16(regs[i].reg));
		else
			io_puthex(r32(regs[i].reg));
		io_putchar(' ');
	}
	io_putstr("\n  rx_head=");
	put_dec(rx_head);
	io_putstr(" cb_next=");
	put_dec(cb_next);
	io_putstr(" rfd0 status=0x");
	io_puthex(rfd_at(0)->status);
	io_putstr(" size=");
	put_dec(rfd_at(0)->actual_size & 0x3FFFu);
	io_putstr(" rx_ok=");
	put_dec(rx_ok);
	io_putstr(" drop=");
	put_dec(rx_drop);
	io_putstr(" badlen=");
	put_dec(rx_bad_len);
	io_putstr(" tx_ok=");
	put_dec(tx_ok);
	io_putchar('\n');
}

static const unsigned char e100_default_ip[4] = { 192, 168, 178, 240 };
static const unsigned char e100_default_mask[4] = { 255, 255, 255, 0 };

const struct netdev e100_netdev = {
	"e100", "Intel PRO/100",
	e100_init, e100_get_mac, e100_rx, e100_tx, e100_print_info,
	e100_dump_regs, 0, e100_reset, 0, e100_set_mac,
	e100_default_ip, e100_default_mask, e100_dump_brief,
	e100_stop, e100_link_up,
};
