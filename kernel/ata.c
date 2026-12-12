/* ATA PIO driver: IDENTIFY + LBA28/LBA48 read/write, polled (no IRQ).
 * The ATA IRQs (14/15) stay masked at boot, so we poll BSY/DRQ/ERR.
 *
 * Channel port bases default to the legacy primary/secondary ports and are
 * replaced by the PCI IDE interface's BARs when it runs in native mode
 * (nVidia MCP79 "compatibility mode" and friends). */

#include "ata.h"
#include "vfs.h"
#include "pci.h"
#include "serial.h"
#include "timer.h"

static unsigned short ata_base[2] = { 0x1F0, 0x170 };
/* Kept for the bring-up log only; transfers poll the command-block status
 * because some controllers' alt-status BAR does not answer correctly. */
static unsigned short ata_ctrl[2] = { 0x3F6, 0x376 };

/* Set when a multi-sector PIO command left DRQ pending on this channel.
 * From then on use one ATA command per sector; slower, but it works on
 * bridges that mishandle multi-sector PIO. */
static int ata_single[2];
static int ata_lba48[2];
static int ata_tf_logged;

/* Register offsets from the I/O base. */
#define REG_DATA    0
#define REG_ERROR   1
#define REG_COUNT   2
#define REG_LBA_LO  3
#define REG_LBA_MID 4
#define REG_LBA_HI  5
#define REG_DRIVE   6
#define REG_CMD     7

/* Status bits (status = base+7, alt-status = ctrl+0). */
#define SR_BSY 0x80
#define SR_DRDY 0x40
#define SR_DRQ 0x08
#define SR_ERR 0x01

/* Commands. */
#define CMD_IDENTIFY  0xEC
#define CMD_READ      0x20   /* LBA28 */
#define CMD_WRITE     0x30   /* LBA28 */
#define CMD_READ_EXT  0x24   /* LBA48 */
#define CMD_WRITE_EXT 0x34   /* LBA48 */

/* A spun-down disk can take several seconds to accept its first command;
 * keep a generous poll budget. */
#define ATA_TIMEOUT_MS 15000

/* Once the data is transferred, the drive should finish the sector quickly.
 * A longer wait here would only delay the single-sector fallback. */
#define ATA_COMPLETE_TIMEOUT_MS 2000

static void ata_reset_channel(unsigned short base, unsigned short ctrl);

/* IDE-class PCI functions found at boot (see ata_init_ports()).  Two
 * channels each: command block and alt-status ports.  A VIA integrated SATA
 * function (VT6420/VT8237) is collected as one more candidate: it exposes
 * the same two SFF task files through BAR0..3 once its native mode is on. */
#define ATA_MAX_CTL 3
struct ata_ctl {
	unsigned short b[2], c[2];
	unsigned int bus, dev, func;
	int sata;
};

static struct ata_ctl ata_ctl[ATA_MAX_CTL];
static unsigned int ata_ctl_n;
static int ata_ports_done;

/* Point the channel globals at controller `i`. */
static void ata_use_ctl(unsigned int i)
{
	ata_base[0] = ata_ctl[i].b[0];
	ata_ctrl[0] = ata_ctl[i].c[0];
	ata_base[1] = ata_ctl[i].b[1];
	ata_ctrl[1] = ata_ctl[i].c[1];
}

/* 1 if any unit of the current controller answers IDENTIFY with a data
 * disk (ATAPI is rejected by ata_identify_parse).  An empty channel floats
 * and fails fast, so trying a controller that has nothing costs little. */
static int ata_any_disk(void)
{
	unsigned int sectors;
	char model[41];
	int ch, unit;

	for (ch = 0; ch < 2; ch++)
		for (unit = 0; unit < 2; unit++)
			if (ata_probe(ch, unit, &sectors, model) == 0)
				return 1;
	return 0;
}

/* VIA VT6420/VT8237 integrated SATA.  In RAID mode the BIOS can leave the
 * channels disabled or in legacy mode; Linux's sata_via enables both channels
 * (config 0x40), native mode (config 0x42 bits 4-7) and the WD FIFO watermark
 * fix (config 0x52 bit 2) before it drives the SFF task files behind BAR0..3.
 * The controller answers standard ATA PIO, so the normal probe works once
 * this is done. */
static void via_sata_enable(const struct ata_ctl *c)
{
	unsigned char v;

	v = pci_cfg_read8(c->bus, c->dev, c->func, 0x40);
	if ((v & 0x03u) != 0x03u)
		pci_cfg_write8(c->bus, c->dev, c->func, 0x40,
			       (unsigned char)(v | 0x03u));
	v = pci_cfg_read8(c->bus, c->dev, c->func, 0x42);
	if ((v & 0xF0u) != 0xF0u)
		pci_cfg_write8(c->bus, c->dev, c->func, 0x42,
			       (unsigned char)(v | 0xF0u));
	v = pci_cfg_read8(c->bus, c->dev, c->func, 0x52);
	pci_cfg_write8(c->bus, c->dev, c->func, 0x52,
		       (unsigned char)(v | 0x04u));
}

/* Point the primary/secondary channels at the PCI IDE interface's native
 * per-channel I/O BARs when it uses native mode, keeping the legacy ports
 * otherwise.  Runs once; without a PCI IDE function the defaults stay.
 *
 * A chipset can expose more than one IDE-class function (ICH7-M: the PATA
 * 27DF at 00:1F.1 with unassigned BARs and the SATA 27C4 at 00:1F.2 in IDE
 * mode), and the first one is not necessarily the one with a disk behind
 * it, so every candidate is collected and the first one that answers a
 * data disk is used. */
void ata_init_ports(void)
{
	unsigned int bus, dev, func, i;

	if (ata_ports_done)
		return;
	ata_ports_done = 1;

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
				unsigned int crev, cls, sub, prog;
				unsigned int bar0, bar1, bar2, bar3, cmd;
				unsigned short b0, c0, b1, c1;
				int sata = 0;

				if (idf == 0xFFFFFFFFu || idf == 0)
					continue;
				crev = pci_cfg_read32(bus, dev, func, 0x08);
				cls  = (crev >> 24) & 0xFFu;
				sub  = (crev >> 16) & 0xFFu;
				prog = (crev >> 8) & 0xFFu;
				if (cls != 0x01)
					continue;
				if (sub == 0x04) {
					/* Only the VIA VT6420 has the standard
					 * BAR0..3 SFF layout; the VT6421's
					 * third port lives at BAR2 with its
					 * control block at cmd+8. */
					if ((idf & 0xFFFFu) != 0x1106u ||
					    ((idf >> 16) & 0xFFFFu) != 0x3149u)
						continue;
					sata = 1;
				} else if (sub != 0x01) {
					continue;
				}

				cmd = pci_cfg_read32(bus, dev, func, 0x04);
				pci_cfg_write32(bus, dev, func, 0x04, cmd | 0x0005u);
				bar0 = pci_cfg_read32(bus, dev, func, 0x10);
				bar1 = pci_cfg_read32(bus, dev, func, 0x14);
				bar2 = pci_cfg_read32(bus, dev, func, 0x18);
				bar3 = pci_cfg_read32(bus, dev, func, 0x1C);

				if (sata) {
					/* 8/4/8/4-byte I/O BARs: command and
					 * control block of each channel. */
					if (!(bar0 & 1u) || !(bar1 & 1u) ||
					    !(bar2 & 1u) || !(bar3 & 1u) ||
					    !(bar0 & 0xFFFCu) || !(bar2 & 0xFFFCu)) {
						serial_puts(SERIAL_COM1,
							    "ata: via sata bars ");
						serial_puthex(SERIAL_COM1, bar0);
						serial_putc(SERIAL_COM1, ' ');
						serial_puthex(SERIAL_COM1, bar1);
						serial_putc(SERIAL_COM1, ' ');
						serial_puthex(SERIAL_COM1, bar2);
						serial_putc(SERIAL_COM1, ' ');
						serial_puthex(SERIAL_COM1, bar3);
						serial_puts(SERIAL_COM1,
							    " (no I/O task files)\n");
						continue;
					}
					b0 = (unsigned short)(bar0 & 0xFFFCu);
					c0 = (unsigned short)(bar1 & 0xFFFCu);
					b1 = (unsigned short)(bar2 & 0xFFFCu);
					c1 = (unsigned short)(bar3 & 0xFFFCu);
				} else {
					/* prog-if bit 0/2: primary/secondary
					 * native mode. */
					if ((prog & 0x01u) && (bar0 & 0x1u)) {
						b0 = (unsigned short)(bar0 & 0xFFFCu);
						/* A native-mode BAR1 of 0 is
						 * malformed; the legacy control
						 * port is a safer fallback than
						 * b0+8. */
						c0 = (bar1 & 0x1u)
							? (unsigned short)(bar1 & 0xFFFCu)
							: (unsigned short)0x3F6;
					} else {
						b0 = 0x1F0; c0 = 0x3F6;
					}
					if ((prog & 0x04u) && (bar2 & 0x1u)) {
						b1 = (unsigned short)(bar2 & 0xFFFCu);
						c1 = (bar3 & 0x1u)
							? (unsigned short)(bar3 & 0xFFFCu)
							: (unsigned short)0x376;
					} else {
						b1 = 0x170; c1 = 0x376;
					}
				}

				/* Remember the candidate and keep looking;
				 * the first IDE-class function is not
				 * necessarily the one with a disk. */
				if (ata_ctl_n < ATA_MAX_CTL) {
					struct ata_ctl *c = &ata_ctl[ata_ctl_n];

					c->b[0] = b0; c->c[0] = c0;
					c->b[1] = b1; c->c[1] = c1;
					c->bus = bus; c->dev = dev;
					c->func = func; c->sata = sata;
					serial_puts(SERIAL_COM1, "ata: ide ");
					serial_putdec(SERIAL_COM1, ata_ctl_n);
					serial_puts(SERIAL_COM1, sata
						    ? " sata pci " : " pci ");
					serial_putdec(SERIAL_COM1, bus);
					serial_putc(SERIAL_COM1, ':');
					serial_putdec(SERIAL_COM1, dev);
					serial_putc(SERIAL_COM1, '.');
					serial_putdec(SERIAL_COM1, func);
					serial_puts(SERIAL_COM1, " prog ");
					serial_puthex(SERIAL_COM1, prog);
					serial_puts(SERIAL_COM1, " ch0 ");
					serial_puthex(SERIAL_COM1, b0);
					serial_putc(SERIAL_COM1, '-');
					serial_puthex(SERIAL_COM1, c0);
					serial_puts(SERIAL_COM1, " ch1 ");
					serial_puthex(SERIAL_COM1, b1);
					serial_putc(SERIAL_COM1, '-');
					serial_puthex(SERIAL_COM1, c1);
					serial_putc(SERIAL_COM1, '\n');
					ata_ctl_n++;
				}
				if (ata_ctl_n == ATA_MAX_CTL)
					goto have;
			}
		}
	}
have:
	if (!ata_ctl_n) {
		serial_puts(SERIAL_COM1,
			    "ata: no PCI IDE function, legacy ports\n");
		return;
	}
	for (i = 0; i < ata_ctl_n; i++) {
		ata_use_ctl(i);
		if (ata_ctl[i].sata)
			via_sata_enable(&ata_ctl[i]);
		ata_reset_channel(ata_base[0], ata_ctrl[0]);
		ata_reset_channel(ata_base[1], ata_ctrl[1]);
		if (ata_any_disk()) {
			serial_puts(SERIAL_COM1, "ata: using controller ");
			serial_putdec(SERIAL_COM1, i);
			serial_putc(SERIAL_COM1, '\n');
			return;
		}
	}
	ata_use_ctl(0);
	serial_puts(SERIAL_COM1, "ata: no disk on any controller, using 0\n");
}

/* Delay 400 ns by reading the command-block status register a few times.
 * The alt-status port is not used for polling: some IDE functions expose a
 * BAR that does not answer correctly, and a bogus BSY bit there made every
 * transfer time out even though the command block reported ready. */
static void ata_400ns(unsigned short base)
{
	(void)port_inb(base + REG_CMD);
	(void)port_inb(base + REG_CMD);
	(void)port_inb(base + REG_CMD);
	(void)port_inb(base + REG_CMD);
}

/* A channel with no device floats to 0xFF.  Treat that as "absent" before
 * any reset/wait: otherwise an AHCI-only machine spends a full second in
 * ata_reset_channel() for each of the four legacy targets.  (0x00 is left
 * alone: a drive that has not finished spinning up can report it, and the
 * IDENTIFY path already fails fast when it stays 0x00.)
 *
 * A VIA southbridge reports 0x20 (drive write fault, with neither BSY nor
 * DRDY) on an empty channel; a real device that is ready or busy always
 * sets DRDY, BSY or DRQ.  Without this the EPIA/VT8237's empty PATA
 * channels look like four disks and each mount waits its 15 s timeout. */
static int ata_bus_floating(unsigned short base)
{
	unsigned char st = port_inb(base + REG_CMD);

	return st == 0xFF || st == 0x20;
}

static int ata_wait_not_busy(unsigned short base, unsigned int timeout_ms)
{
	unsigned int t0 = get_ticks_ms();
	while (get_ticks_ms() - t0 < timeout_ms) {
		vfs_scan_poll(t0);
		if (!(port_inb(base + REG_CMD) & SR_BSY))
			return 0;
	}
	return -1;
}

/* Assert SRST for ~10 ms.  This aborts a command a crashed/reloaded kernel
 * left half-transferred (the drive would otherwise stay in DRQ forever and
 * ignore the next IDENTIFY).  Best effort: a malformed control BAR simply
 * makes the reset a no-op. */
static void ata_reset_channel(unsigned short base, unsigned short ctrl)
{
	unsigned int t0;

	port_outb(ctrl, 0x04);                    /* SRST */
	t0 = get_ticks_ms();
	while (get_ticks_ms() - t0 < 10)
		vfs_scan_poll(t0);
	/* nIEN=1: the driver polls, so keep the drive's IRQ line quiet
	 * instead of leaving a masked level-triggered interrupt asserted. */
	port_outb(ctrl, 0x02);
	t0 = get_ticks_ms();
	while (get_ticks_ms() - t0 < 1000) {
		unsigned char st = port_inb(base + REG_CMD);

		vfs_scan_poll(t0);

		if (!(st & SR_BSY) || st == 0x00 || st == 0xFF)
			break;
	}
	ata_400ns(base);
}

static int ata_wait_drq(unsigned short base, unsigned int timeout_ms)
{
	unsigned int t0 = get_ticks_ms();
	while (get_ticks_ms() - t0 < timeout_ms) {
		vfs_scan_poll(t0);
		unsigned char st = port_inb(base + REG_CMD);
		if (st & SR_ERR)
			return -1;
		if (st & SR_DRQ)
			return 0;
	}
	return -1;
}

/* A command is done only when both BSY and DRQ are clear.  Waiting for BSY
 * alone can return while the last sector is still pending; the next command
 * is then ignored and the drive stays in DRQ, which looks like a zeroed /
 * unmountable filesystem. */
static int ata_wait_idle(unsigned short base, unsigned int timeout_ms)
{
	unsigned int t0 = get_ticks_ms();

	while (get_ticks_ms() - t0 < timeout_ms) {
		vfs_scan_poll(t0);
		unsigned char st = port_inb(base + REG_CMD);

		if (st & SR_ERR)
			return -1;
		if (!(st & (SR_BSY | SR_DRQ)))
			return 0;
	}
	return -1;
}

static int ata_identify(int bus, int unit, unsigned short *id)
{
	unsigned short base = ata_base[bus];
	unsigned char st;
	unsigned int t0;
	unsigned int i;

	if (ata_bus_floating(base))
		return -1;             /* floating bus: no device on this channel */

	/* A previous failed transfer can leave the drive waiting for PIO
	 * data, in which case it ignores IDENTIFY and returns zeros. */
	if (ata_wait_idle(base, 1000) != 0) {
		ata_reset_channel(base, ata_ctrl[bus]);
		/* The reset can turn a phantom channel into the VIA empty
		 * signature (0x20); stop before writing IDENTIFY again. */
		if (ata_bus_floating(base))
			return -1;
	}

	port_outb(base + REG_DRIVE, (unsigned char)(0xA0 | (unit << 4)));
	port_outb(base + REG_COUNT, 0);
	port_outb(base + REG_LBA_LO, 0);
	port_outb(base + REG_LBA_MID, 0);
	port_outb(base + REG_LBA_HI, 0);
	port_outb(base + REG_CMD, CMD_IDENTIFY);

	ata_400ns(base);

	t0 = get_ticks_ms();
	for (;;) {
		st = port_inb(base + REG_CMD);
		if (st == 0 || st == 0xFF)   /* floating bus: no device */
			return -1;
		if (!(st & SR_BSY))
			break;
		if (get_ticks_ms() - t0 > ATA_TIMEOUT_MS)
			return -1;
		vfs_scan_poll(t0);
	}
	if (!(st & SR_DRQ))
		return -1;

	for (i = 0; i < 256; i++)
		id[i] = port_inw(base + REG_DATA);
	return 0;
}

int ata_identify_parse(const unsigned short *id, unsigned int *total_sectors, char model[41])
{
	unsigned int sectors, lo, hi, i;
	int printable = 0;

	if (id[0] & 0x8000)     /* ATAPI (cdrom/zip): not a data disk */
		return -1;

	/* Model string: words 27..46, byte-swapped. */
	for (i = 0; i < 20; i++) {
		unsigned short w = id[27 + i];
		unsigned char a = (unsigned char)(w >> 8);
		unsigned char b = (unsigned char)(w & 0xFF);

		model[i * 2]     = (char)a;
		model[i * 2 + 1] = (char)b;
		if (a > 0x20 && a < 0x7F)
			printable++;
		if (b > 0x20 && b < 0x7F)
			printable++;
	}
	model[40] = '\0';
	for (i = 40; i > 0; i--) {
		if (model[i - 1] == ' ')
			model[i - 1] = '\0';
		else
			break;
	}

	/* Reject a floating/undecoded channel that happened to return DRQ.
	 * A VIA EPIA's empty IDE channels return a constant stream that the
	 * old code accepted as a disk: an empty model (a NUL as the first
	 * byte, with stray printable bytes later), no LBA capability and a
	 * bogus capacity.  A real IDENTIFY response starts with a printable
	 * model string, has LBA support (word 49 bit 9) and a non-zero
	 * capacity.  Without this every mount waited the full 15 s PIO
	 * timeout and four non-existent ide0..3 disks appeared. */
	if (printable < 4 || model[0] <= 0x20 || model[0] >= 0x7F)
		return -1;
	if (!(id[49] & 0x0200))
		return -1;

	sectors = (unsigned int)id[60] | ((unsigned int)id[61] << 16);
	if (id[83] & 0x0400) {  /* LBA48 supported */
		lo = (unsigned int)id[100] | ((unsigned int)id[101] << 16);
		hi = (unsigned int)id[102] | ((unsigned int)id[103] << 16);
		if (lo || hi)
			sectors = lo;
		if (hi)
			sectors = 0xFFFFFFFFu;  /* > 2 TB: clamp to 32-bit LBA */
	}
	if (sectors == 0)
		return -1;
	*total_sectors = sectors;
	return 0;
}

int ata_probe(int bus, int unit, unsigned int *total_sectors, char model[41])
{
	static unsigned short id[256];
	int r;

	if (ata_identify(bus, unit, id) != 0)
		return -1;

	r = ata_identify_parse(id, total_sectors, model);
	if (r == 0)
		ata_lba48[bus] = (id[83] & 0x0400) != 0;
	return r;
}

static void ata_log_failure(int write, unsigned int lba, unsigned int count,
			    const char *what, unsigned short base)
{
	unsigned char st = port_inb(base + REG_CMD);
	unsigned char err = port_inb(base + REG_ERROR);

	serial_puts(SERIAL_COM1, "ata: ");
	serial_puts(SERIAL_COM1, write ? "write" : "read");
	serial_puts(SERIAL_COM1, " failed (");
	serial_puts(SERIAL_COM1, what);
	serial_puts(SERIAL_COM1, ") lba ");
	serial_putdec(SERIAL_COM1, lba);
	serial_puts(SERIAL_COM1, " count ");
	serial_putdec(SERIAL_COM1, count);
	serial_puts(SERIAL_COM1, " status ");
	serial_puthex(SERIAL_COM1, st);
	serial_puts(SERIAL_COM1, " error ");
	serial_puthex(SERIAL_COM1, err);
	serial_puts(SERIAL_COM1, " cnt ");
	serial_puthex(SERIAL_COM1, port_inb(base + REG_COUNT));
	serial_puts(SERIAL_COM1, " lba ");
	serial_puthex(SERIAL_COM1,
		      port_inb(base + REG_LBA_LO) |
		      (port_inb(base + REG_LBA_MID) << 8) |
		      (port_inb(base + REG_LBA_HI) << 16));
	serial_putc(SERIAL_COM1, '\n');
}

/* Use explicit 16-bit port reads/writes instead of `rep ins/outs`.  The
 * string form writes through ES:EDI; the C loop uses the normal data
 * segment and is the same path IDENTIFY already uses successfully on the
 * real MCP79 board.  A sector is only 256 words, so the speed difference
 * is small compared with the drive's PIO timing. */
static void ata_insw(unsigned short port, void *dst, unsigned int count)
{
	unsigned short *p = (unsigned short *)dst;

	while (count--)
		*p++ = port_inw(port);
}

static void ata_outsw(unsigned short port, const void *src, unsigned int count)
{
	const unsigned short *p = (const unsigned short *)src;

	while (count--)
		port_outw(port, *p++);
}

static int ata_xfer(int bus, int unit, unsigned int lba, void *buf,
		    unsigned int count, int write)
{
	unsigned short base = ata_base[bus];
	unsigned char *p = buf;
	unsigned int done = 0, i;

	if (ata_wait_idle(base, 1000) != 0)
		ata_reset_channel(base, ata_ctrl[bus]);

	while (done < count) {
		unsigned int chunk = count - done;
		int lba48;
		unsigned int cur = lba + done;

		if (ata_single[bus])
			chunk = 1;
		else if (chunk > 255)
			chunk = 255;
		lba48 = ata_lba48[bus] ||
			((cur + chunk - 1) >= 0x10000000u);

		{
			unsigned char cmd;

			if (lba48) {
				port_outb(base + REG_DRIVE, (unsigned char)(0x40 | (unit << 4)));
				port_outb(base + REG_COUNT, (unsigned char)(chunk >> 8));
				port_outb(base + REG_LBA_LO, (unsigned char)(cur >> 24));
				port_outb(base + REG_LBA_MID, 0);
				port_outb(base + REG_LBA_HI, 0);
				port_outb(base + REG_COUNT, (unsigned char)(chunk & 0xFF));
				port_outb(base + REG_LBA_LO, (unsigned char)(cur & 0xFF));
				port_outb(base + REG_LBA_MID, (unsigned char)((cur >> 8) & 0xFF));
				port_outb(base + REG_LBA_HI, (unsigned char)((cur >> 16) & 0xFF));
				cmd = (unsigned char)(write ? CMD_WRITE_EXT : CMD_READ_EXT);
			} else {
				port_outb(base + REG_DRIVE,
					  (unsigned char)(0xE0 | (unit << 4) | ((cur >> 24) & 0x0F)));
				port_outb(base + REG_COUNT, (unsigned char)(chunk & 0xFF));
				port_outb(base + REG_LBA_LO, (unsigned char)(cur & 0xFF));
				port_outb(base + REG_LBA_MID, (unsigned char)((cur >> 8) & 0xFF));
				port_outb(base + REG_LBA_HI, (unsigned char)((cur >> 16) & 0xFF));
				cmd = (unsigned char)(write ? CMD_WRITE : CMD_READ);
			}

			if (!ata_tf_logged) {
				ata_tf_logged = 1;
				serial_puts(SERIAL_COM1, "ata: tf cnt ");
				serial_puthex(SERIAL_COM1, port_inb(base + REG_COUNT));
				serial_puts(SERIAL_COM1, " lba ");
				serial_puthex(SERIAL_COM1,
					      port_inb(base + REG_LBA_LO) |
					      (port_inb(base + REG_LBA_MID) << 8) |
					      (port_inb(base + REG_LBA_HI) << 16));
				serial_puts(SERIAL_COM1, " drv ");
				serial_puthex(SERIAL_COM1, port_inb(base + REG_DRIVE));
				serial_puts(SERIAL_COM1, " cmd ");
				serial_puthex(SERIAL_COM1, cmd);
				serial_putc(SERIAL_COM1, '\n');
			}
			port_outb(base + REG_CMD, cmd);
		}

		ata_400ns(base);

		/* PIO transfers must wait for DRQ before *each* sector: the
		 * drive drops DRQ between sectors while it commits the previous
		 * one, and writing into the data register while DRQ is low is
		 * silently lost.  A single rep outsw over a large chunk looked
		 * fine for one sector but left the drive waiting for more data
		 * (DRQ set, count/LBA registers advanced), so the next command
		 * read stale data and a large format eventually failed. */
		for (i = 0; i < chunk; i++) {
			if (ata_wait_not_busy(base, ATA_TIMEOUT_MS) != 0) {
				ata_log_failure(write, cur + i, 1,
						"busy timeout", base);
				goto xfer_fail;
			}
			if (ata_wait_drq(base, ATA_TIMEOUT_MS) != 0) {
				ata_log_failure(write, cur + i, 1,
						"drq timeout", base);
				goto xfer_fail;
			}
			if (write)
				ata_outsw(base + REG_DATA, p + i * 512, 256);
			else
				ata_insw(base + REG_DATA, p + i * 512, 256);
		}

		/* Let the last sector finish before the next command. */
		if (ata_wait_idle(base, ATA_COMPLETE_TIMEOUT_MS) != 0) {
			ata_log_failure(write, cur, chunk, "completion timeout", base);
			goto xfer_fail;
		}
		if (port_inb(base + REG_CMD) & SR_ERR) {
			ata_log_failure(write, cur, chunk, "transfer error", base);
			goto xfer_fail;
		}

		p += chunk * 512;
		done += chunk;
		continue;

xfer_fail:
		ata_reset_channel(base, ata_ctrl[bus]);
		if (ata_single[bus])
			return -1;
		/* A multi-sector command upset this bridge; retry from the same
		 * sector with one ATA command per sector. */
		ata_single[bus] = 1;
		serial_puts(SERIAL_COM1, "ata: switching to single-sector PIO\n");
	}
	return 0;
}

int ata_read_sectors(int bus, int unit, unsigned int lba, void *buf, unsigned int count)
{
	return ata_xfer(bus, unit, lba, buf, count, 0);
}

int ata_write_sectors(int bus, int unit, unsigned int lba, const void *buf, unsigned int count)
{
	return ata_xfer(bus, unit, lba, (void *)buf, count, 1);
}

int ata_flush(int bus, int unit)
{
	unsigned short base;

	if (bus < 0 || bus > 1)
		return -1;
	base = ata_base[bus];
	if (ata_wait_idle(base, 1000) != 0)
		ata_reset_channel(base, ata_ctrl[bus]);
	port_outb(base + REG_DRIVE, (unsigned char)(0xA0 | (unit << 4)));
	port_outb(base + REG_CMD, 0xE7);          /* FLUSH CACHE */
	ata_400ns(base);
	if (ata_wait_idle(base, ATA_TIMEOUT_MS) != 0) {
		ata_log_failure(1, 0, 0, "cache flush timeout", base);
		ata_reset_channel(base, ata_ctrl[bus]);
		return -1;
	}
	if (port_inb(base + REG_CMD) & SR_ERR) {
		ata_log_failure(1, 0, 0, "cache flush error", base);
		ata_reset_channel(base, ata_ctrl[bus]);
		return -1;
	}
	return 0;
}
