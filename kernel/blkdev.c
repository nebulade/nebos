/* Block device registry: floppy (via FDC) + IDE (via ATA PIO) + SATA (AHCI)
 * + eMMC (SDHCI). */

#include "blkdev.h"
#include "ahci.h"
#include "ata.h"
#include "disk.h"
#include "mm.h"
#include "sdhci.h"
#include "serial.h"
#include "timer.h"
#include "usbmsc.h"

blk_dev_t blk_devs[BLKDEV_MAX];
unsigned int blk_dev_count;

/* Names for SATA disks, built from the AHCI port number ("sata0".."sata31"). */
static char sata_names[AHCI_MAX_DISKS][8];

static const char *sata_name(unsigned int idx, unsigned int port)
{
	char *b = sata_names[idx];
	unsigned int i = 4;

	b[0] = 's'; b[1] = 'a'; b[2] = 't'; b[3] = 'a';
	if (port >= 10)
		b[i++] = (char)('0' + (port / 10) % 10);
	b[i++] = (char)('0' + port % 10);
	b[i] = '\0';
	return b;
}

static blk_dev_t *add(const char *name, blk_kind_t kind,
		      unsigned int bus, unsigned int unit)
{
	blk_dev_t *d;
	if (blk_dev_count >= BLKDEV_MAX)
		return 0;
	d = &blk_devs[blk_dev_count++];
	d->name = name;
	d->kind = kind;
	d->bus = bus;
	d->unit = unit;
	d->present = 0;
	d->total_sectors = 0;
	d->model[0] = '\0';
	return d;
}

static void blk_trace(const char *name, int present, unsigned int ms)
{
	serial_puts(SERIAL_COM1, "blk: ");
	serial_puts(SERIAL_COM1, name);
	serial_puts(SERIAL_COM1, present ? " present " : " absent ");
	serial_putdec(SERIAL_COM1, ms);
	serial_puts(SERIAL_COM1, " ms\n");
}

void blk_scan(void)
{
	blk_dev_t *d;
	unsigned int t0;

	blk_dev_count = 0;

	/* Floppy drives 0 and 1.  Probe for media instead of assuming both
	 * drives exist: an empty drive would otherwise go through the full
	 * ten-retry recovery loop at every mount. */
	t0 = get_ticks_ms();
	d = add("floppy0", BLK_FLOPPY, 0, 0);
	if (d) {
		d->present = disk_probe(0);
		d->total_sectors = 2880;
	}
	blk_trace("floppy0", d ? d->present : 0, get_ticks_ms() - t0);

	t0 = get_ticks_ms();
	d = add("floppy1", BLK_FLOPPY, 1, 0);
	if (d) {
		d->present = disk_probe(1);
		d->total_sectors = 2880;
	}
	blk_trace("floppy1", d ? d->present : 0, get_ticks_ms() - t0);

	/* IDE: primary + secondary, master + slave.  The channel port bases
	 * come from the PCI IDE interface (native mode) or the legacy default. */
	ata_init_ports();
	{
		static const char *names[4] = { "ide0", "ide1", "ide2", "ide3" };
		unsigned int i;
		for (i = 0; i < 4; i++) {
			unsigned int sectors = 0;
			char model[41];
			int ok;

			d = add(names[i], BLK_IDE, i / 2, i % 2);
			if (!d)
				continue;
			t0 = get_ticks_ms();
			ok = ata_probe(i / 2, i % 2, &sectors, model) == 0;
			blk_trace(names[i], ok, get_ticks_ms() - t0);
			if (ok) {
				unsigned int j;
				d->present = 1;
				d->total_sectors = sectors;
				for (j = 0; j < 40; j++)
					d->model[j] = model[j];
				d->model[40] = '\0';
				/* Name the disk that was actually found: on a
				 * board whose storage ports do not match the
				 * BIOS mode this line says whether a drive or a
				 * floating bus answered IDENTIFY. */
				serial_puts(SERIAL_COM1, "blk: ");
				serial_puts(SERIAL_COM1, names[i]);
				serial_puts(SERIAL_COM1, ": ");
				serial_puts(SERIAL_COM1, d->model);
				serial_puts(SERIAL_COM1, " ");
				serial_putdec(SERIAL_COM1, d->total_sectors);
				serial_puts(SERIAL_COM1, " sectors\n");
			}
		}
	}

	/* SATA/AHCI: only present disks are registered, named by port index. */
	{
		struct ahci_disk disks[AHCI_MAX_DISKS];
		unsigned int n, i;

		t0 = get_ticks_ms();
		n = ahci_scan(disks, AHCI_MAX_DISKS);
		serial_puts(SERIAL_COM1, "blk: ahci ");
		serial_putdec(SERIAL_COM1, n);
		serial_puts(SERIAL_COM1, " disk(s) ");
		serial_putdec(SERIAL_COM1, get_ticks_ms() - t0);
		serial_puts(SERIAL_COM1, " ms\n");
		for (i = 0; i < n; i++) {
			unsigned int j;
			d = add(sata_name(i, disks[i].port), BLK_SATA, 0, disks[i].port);
			if (!d)
				break;
			d->present = 1;
			d->total_sectors = disks[i].sectors;
			for (j = 0; j < 40; j++)
				d->model[j] = disks[i].model[j];
			d->model[40] = '\0';
		}
	}

	/* eMMC: the Intel Braswell SDHCI controller, one soldered card. */
	{
		struct sdhci_disk disk;
		unsigned int n;

		t0 = get_ticks_ms();
		n = sdhci_scan(&disk, 1);
		blk_trace("mmc0", n ? 1 : 0, get_ticks_ms() - t0);
		if (n) {
			unsigned int j;

			d = add("mmc0", BLK_MMC, 0, 0);
			if (d) {
				d->present = 1;
				d->total_sectors = disk.sectors;
				for (j = 0; j < 40; j++)
					d->model[j] = disk.model[j];
				d->model[40] = '\0';
			}
		}
	}

	/* USB mass storage: the bus scan ran before the first blk_scan;
	 * register the devices it found. */
	usbmsc_blk_scan();
}

static int name_eq(const char *a, const char *b)
{
	while (*a && *b) {
		if (*a != *b)
			return 0;
		a++;
		b++;
	}
	return (*a == *b);
}

blk_dev_t *blk_find(const char *name)
{
	unsigned int i;
	for (i = 0; i < blk_dev_count; i++)
		if (name_eq(blk_devs[i].name, name))
			return &blk_devs[i];
	return 0;
}

static void blk_copy(void *dst, const void *src, unsigned int n)
{
	unsigned char *d = (unsigned char *)dst;
	const unsigned char *s = (const unsigned char *)src;

	while (n--)
		*d++ = *s++;
}

/* The block drivers program DMA with the buffer address as a physical
 * address (the kernel's lowmem is identity mapped).  A ring-3 file buffer at
 * USER_BASE/USER_HEAP_BASE is not identity mapped, and a USB controller then
 * reads or writes unrelated physical memory.  Only a lowmem pointer can go
 * to the device directly; everything else is copied through a lowmem bounce
 * buffer.  Kernel metadata buffers are already lowmem, so the format, mount
 * and scan paths do not pay for the copy. */
static int blk_lowmem(const void *buf, unsigned int count)
{
	unsigned long addr = (unsigned long)buf;
	unsigned long long bytes = (unsigned long long)count * 512u;

	return addr && addr < MM_MAX_PHYS &&
	       bytes <= (unsigned long long)MM_MAX_PHYS - addr;
}

static unsigned int blk_bounce_pages(unsigned int count)
{
	return (unsigned int)(((unsigned long long)count * 512u +
			       PAGE_SIZE - 1) / PAGE_SIZE);
}

static void blk_bounce_free(unsigned int addr, unsigned int pages)
{
	unsigned int i;

	for (i = 0; i < pages; i++)
		mm_free_page(addr + i * PAGE_SIZE);
}

static int blk_read_raw(blk_dev_t *d, unsigned int lba, void *buf,
			unsigned int count)
{
	if (d->kind == BLK_FLOPPY) {
		disk_set_drive(d->bus);
		return disk_read_sectors(lba, buf, count);
	}
	if (d->kind == BLK_SATA)
		return ahci_read_sectors(d->unit, lba, buf, count);
	if (d->kind == BLK_MMC)
		return sdhci_read_sectors(lba, buf, count);
	if (d->kind == BLK_USB)
		return usbmsc_read(d->unit, lba, buf, count);
	return ata_read_sectors(d->bus, d->unit, lba, buf, count);
}

static int blk_write_raw(blk_dev_t *d, unsigned int lba, const void *buf,
			 unsigned int count)
{
	if (d->kind == BLK_FLOPPY) {
		disk_set_drive(d->bus);
		return disk_write_sectors(lba, buf, count);
	}
	if (d->kind == BLK_SATA)
		return ahci_write_sectors(d->unit, lba, buf, count);
	if (d->kind == BLK_MMC)
		return sdhci_write_sectors(lba, buf, count);
	if (d->kind == BLK_USB)
		return usbmsc_write(d->unit, lba, buf, count);
	return ata_write_sectors(d->bus, d->unit, lba, buf, count);
}

int blk_read(blk_dev_t *d, unsigned int lba, void *buf, unsigned int count)
{
	unsigned int pages, addr;
	int r;

	if (!d || !buf || count == 0 || count > 0xFFFFFFFFu / 512u)
		return -1;
	/* AHCI copies through its own DMA bounce, ATA/SDHCI use PIO and the
	 * floppy uses its fixed 0x4000 buffer.  Only the USB HCDs hand the
	 * buffer address to the controller as a physical address. */
	if (d->kind != BLK_USB || blk_lowmem(buf, count))
		return blk_read_raw(d, lba, buf, count);
	pages = blk_bounce_pages(count);
	addr = mm_alloc_pages(pages);
	if (!addr)
		return -1;
	r = blk_read_raw(d, lba, (void *)addr, count);
	if (r == 0)
		blk_copy(buf, (void *)addr, count * 512u);
	blk_bounce_free(addr, pages);
	return r;
}

int blk_write(blk_dev_t *d, unsigned int lba, const void *buf,
	      unsigned int count)
{
	unsigned int pages, addr;
	int r;

	if (!d || !buf || count == 0 || count > 0xFFFFFFFFu / 512u)
		return -1;
	if (d->kind != BLK_USB || blk_lowmem(buf, count))
		return blk_write_raw(d, lba, buf, count);
	pages = blk_bounce_pages(count);
	addr = mm_alloc_pages(pages);
	if (!addr)
		return -1;
	blk_copy((void *)addr, buf, count * 512u);
	r = blk_write_raw(d, lba, (void *)addr, count);
	blk_bounce_free(addr, pages);
	return r;
}

int blk_flush(blk_dev_t *d)
{
	if (!d)
		return -1;
	if (d->kind == BLK_FLOPPY)
		return 0;
	if (d->kind == BLK_SATA)
		return ahci_flush(d->unit);
	if (d->kind == BLK_MMC)
		return sdhci_flush();
	if (d->kind == BLK_USB)
		return usbmsc_flush(d->unit);
	return ata_flush(d->bus, d->unit);
}
