/*
 * NVIDIA GPU support.
 *
 * Unlike ATI Mach64/Rage which need manual CRTC_OFF_PITCH fixups, NVIDIA
 * cards handle VBE mode sets cleanly through their VBIOS: the real-mode stage
 * provides a working LFB and no display fixup is needed.  The standard VGA
 * CRTC registers at 0x3D4/0x3D5 must NOT be touched on NVIDIA -- the display
 * engine ignores or misinterprets legacy VGA CRTC writes, which can cause
 * display corruption or a reboot.
 *
 * What this file adds on top of the (VBE-only) no-op is identification: the
 * register aperture (BAR0, 16 MB on nv50+) is mapped and validated by reading
 * NV_PMC_BOOT_0, from which the chipset id is decoded.  That aperture is also
 * what the nv50-family display engine (ION/MCP79) is programmed through.
 *
 * NOTE: nv50-era VBIOSes under-report VBE TotalMemory (the AT3IONT-I reports
 * 14 MB for a mode that needs 5 MB); don't trust it for VRAM sizing.
 */

#include "nvidia.h"
#include "nv50.h"
#include "pci.h"
#include "process.h"
#include "serial.h"
#include "paging.h"
#include "vga.h"

#define NV_VENDOR_ID     0x10DE
#define NV_BAR0_SIZE     0x1000000   /* register aperture (16 MB on nv50+) */

static unsigned int nv_present;      /* BAR0 mapped + PMC_BOOT_0 sane */
static unsigned int nv_boot0;
static unsigned int nv_chipset;
static unsigned int nv_bar0;
static unsigned int nv_regs;   /* kernel mapping of BAR0 */
static unsigned int nv_bar1;
static unsigned int nv_bar1_size;
static unsigned int nv_bar3;
static unsigned int nv_bar3_size;
static unsigned int nv_vram_base;
static unsigned int nv_vram_size;
static const char  *nv_name = "NVIDIA";

struct nv_name {
	unsigned short device_id;
	const char *name;
};

/* Known display devices.  Not exhaustive -- unknown ids fall back to
 * "NVIDIA"; the PCI id is printed separately by `display`. */
static const struct nv_name nv_names[] = {
	{ 0x0865, "C79 [GeForce 9300 / ION]" },
	{ 0x0869, "MCP7A [GeForce 9400]" },
	{ 0x086D, "C79 [GeForce 9200]" },
	{ 0x0870, "C79 [GeForce 9400M]" },
	{ 0x0874, "C79 [ION]" },
	{ 0x0876, "C79 [GeForce 9400M / ION]" },
	{ 0x087D, "C79 [ION]" },
	{ 0x087E, "C79 [ION LE]" },
	{ 0x0A64, "GT218 [ION]" },
	{ 0x0A6F, "GT218M [ION]" },
	{ 0x0A76, "GT218M [ION 2]" },
	{ 0x1401, "GM206 [GeForce GTX 960]" },
};

/* Read a memory BAR's size in bytes (probe-and-restore, like lspci; handles
 * 64-bit BARs by clearing/restoring the high dword as well). */
static unsigned int nv_bar_size(unsigned int bus, unsigned int dev,
				unsigned int reg, unsigned int is64)
{
	unsigned int val = pci_cfg_read32(bus, dev, 0, reg);
	unsigned int hi = 0, raw;

	if (val & 1)
		return 0;                       /* I/O BAR */
	if (is64)
		hi = pci_cfg_read32(bus, dev, 0, reg + 4);
	pci_cfg_write32(bus, dev, 0, reg, 0xFFFFFFFF);
	if (is64)
		pci_cfg_write32(bus, dev, 0, reg + 4, 0xFFFFFFFF);
	raw = pci_cfg_read32(bus, dev, 0, reg) & 0xFFFFFFF0u;
	pci_cfg_write32(bus, dev, 0, reg, val);
	if (is64)
		pci_cfg_write32(bus, dev, 0, reg + 4, hi);

	if (raw == 0)
		return 0;
	return ~raw + 1;
}

void nvidia_init(unsigned int bus, unsigned int dev, unsigned int device_id)
{
	unsigned int bar0, boot0, i;

	nv_present = 0;
	nv_boot0 = 0;
	nv_chipset = 0;
	nv_bar0 = 0;
	nv_bar1 = 0;
	nv_bar1_size = 0;
	nv_bar3 = 0;
	nv_bar3_size = 0;
	nv_vram_base = 0;
	nv_vram_size = 0;
	nv_name = "NVIDIA";

	for (i = 0; i < sizeof(nv_names) / sizeof(nv_names[0]); i++) {
		if (nv_names[i].device_id == device_id) {
			nv_name = nv_names[i].name;
			break;
		}
	}

	/* BAR0: register aperture.  The nv50+ display engine registers
	 * (EVO/PDISPLAY) live in it starting at 0x00610000. */
	bar0 = pci_cfg_read32(bus, dev, 0, 0x10);
	if (!(bar0 & 1) && (bar0 & 0xFFFFFFF0)) {
		nv_bar0 = bar0 & 0xFFFFFFF0;
		nv_regs = (unsigned int)ioremap(nv_bar0, NV_BAR0_SIZE,
						IOREMAP_MMIO);

		boot0 = nv_regs ? *(volatile unsigned int *)nv_regs : 0;
		if (boot0 != 0 && boot0 != 0xFFFFFFFF) {
			nv_boot0 = boot0;
			nv_chipset = (boot0 >> 20) & 0xFF;
			nv_present = 1;
		}
	}

	/* BAR1: VRAM window (64-bit prefetchable on nv50+); BAR3: a second
	 * (32 MB) VRAM alias the VBIOS uses for the VBE linear framebuffer. */
	{
		unsigned int b1 = pci_cfg_read32(bus, dev, 0, 0x14);
		unsigned int b1hi = pci_cfg_read32(bus, dev, 0, 0x18);
		unsigned int b3, b3hi;

		if (!(b1 & 1) && (b1 & 0xFFFFFFF0) && b1hi == 0)
			nv_bar1 = b1 & 0xFFFFFFF0;
		if (nv_bar1) {
			nv_bar1_size = nv_bar_size(bus, dev, 0x14, b1 & 4);
			if (nv_bar1_size > 0x10000000u)   /* cap the size */
				nv_bar1_size = 0x10000000u;
			/* Not mapped: nothing dereferences BAR1. */
		}

		b3 = pci_cfg_read32(bus, dev, 0, 0x1C);
		b3hi = pci_cfg_read32(bus, dev, 0, 0x20);
		if (!(b3 & 1) && (b3 & 0xFFFFFFF0) && b3hi == 0)
			nv_bar3 = b3 & 0xFFFFFFF0;
		if (nv_bar3) {
			nv_bar3_size = nv_bar_size(bus, dev, 0x1C, b3 & 4);
			if (nv_bar3_size > 0x04000000u)
				nv_bar3_size = 0x04000000u;
			/* Not mapped: the VBE LFB inside it has its own
			 * mapping (paging_lfb_va()). */
		}
	}

	/* MCP77/78/79/89 (UMA): the memory controller reports the stolen
	 * region's physical base and size at 0x100E10/0x100E14 (1 MB units).
	 * The VBE framebuffer sits at its start, so subtracting the base gives
	 * the display engine's VRAM address for the LFB. */
	if (nv_present && (nv_chipset == 0xaa || nv_chipset == 0xac ||
			   nv_chipset == 0xaf)) {
		unsigned int vb = *(volatile unsigned int *)(nv_regs + 0x100E10);
		unsigned int vs = *(volatile unsigned int *)(nv_regs + 0x100E14);

		nv_vram_base = vb << 12;
		nv_vram_size = vs << 12;
	}

	serial_puts(SERIAL_COM1, "nvidia: ");
	serial_puts(SERIAL_COM1, nv_name);
	serial_puts(SERIAL_COM1, " dev ");
	serial_puthex(SERIAL_COM1, (NV_VENDOR_ID << 16) | device_id);
	if (nv_present) {
		serial_puts(SERIAL_COM1, " chipset ");
		serial_puthex(SERIAL_COM1, nv_chipset);
		serial_puts(SERIAL_COM1, " boot0 ");
		serial_puthex(SERIAL_COM1, nv_boot0);
		serial_puts(SERIAL_COM1, " regs ");
		serial_puthex(SERIAL_COM1, nv_bar0);
		serial_puts(SERIAL_COM1, " bar1 ");
		serial_puthex(SERIAL_COM1, nv_bar1);
		serial_puts(SERIAL_COM1, " bar3 ");
		serial_puthex(SERIAL_COM1, nv_bar3);
	} else {
		serial_puts(SERIAL_COM1, " regs unavailable");
	}
	serial_puts(SERIAL_COM1, "\n");

	if (nv_vram_size) {
		serial_puts(SERIAL_COM1, "nvidia: vram base ");
		serial_puthex(SERIAL_COM1, nv_vram_base);
		serial_puts(SERIAL_COM1, " size ");
		serial_puthex(SERIAL_COM1, nv_vram_size);
		serial_puts(SERIAL_COM1, "\n");
	}

	/* Read-only look at the nv50-family display engine (EVO channels,
	 * object table, cursor state).  The register layout is nv50-specific;
	 * Maxwell and later parts must not be poked through it. */
	if (nv_present && (nv_chipset == 0xaa || nv_chipset == 0xac ||
			    nv_chipset == 0xaf))
		nv50_probe();
}

int nvidia_available(void)
{
	return (int)nv_present;
}

const char *nvidia_chip_name(void)
{
	return nv_name;
}

unsigned int nvidia_chipset(void)
{
	return nv_chipset;
}

unsigned int nvidia_bar0(void)
{
	return nv_bar0;
}

unsigned int nvidia_regs(void)
{
	return nv_regs;
}

unsigned int nvidia_bar1(void)
{
	return nv_bar1;
}

unsigned int nvidia_bar1_size(void)
{
	return nv_bar1_size;
}

unsigned int nvidia_bar3(void)
{
	return nv_bar3;
}

unsigned int nvidia_bar3_size(void)
{
	return nv_bar3_size;
}

unsigned int nvidia_vram_base(void)
{
	return nv_vram_base;
}

unsigned int nvidia_vram_size(void)
{
	return nv_vram_size;
}

/* The VBE LFB is a BAR3 window into the stolen VRAM, which is ordinary DRAM:
 * writing it through the PCIe aperture costs ~33 MB/s (separate uncached
 * transactions, see the MTRR notes), while the DRAM alias runs at DRAM
 * speed.  Find where the framebuffer lives in the stolen VRAM by writing a
 * marker through the LFB and scanning the VRAM at page granularity (the LFB
 * and the frame are page-aligned, so the marker can only start on a page). */
unsigned int nvidia_lfb_in_vram(void)
{
	static const unsigned int mark[4] = { 0xA5C3F00Du, 0x5A3C0FF0u,
					      0xDEADBEEFu, 0x12345678u };
	unsigned int vram = nv_vram_base, vsize = nv_vram_size;
	unsigned int lfb_phys = vga_fb_lfb_phys();
	unsigned int lfb = (unsigned int)vga_fb_lfb_addr();   /* mapped */
	unsigned int off, i, hit = 0;

	if (!vram || vsize < 0x01000000u || !nv_bar3 || !nv_bar3_size)
		return 0;
	if (lfb_phys < nv_bar3 || lfb_phys > nv_bar3 + nv_bar3_size - 0x1000u)
		return 0;          /* the VBE LFB is not in the VRAM aperture */
	if (nv_bar3_size < 0x00801000u)
		return 0;          /* no room for a marker past the window */

	/* The stolen VRAM is DRAM: map it write-back (the WC MTRR the caller
	 * adds over it makes the effective type WC). */
	vram = (unsigned int)ioremap(vram, vsize, IOREMAP_RAM);
	if (!vram)
		return 0;

	/* Marker at LFB + 8 MB: past any 1920x1080x32 frame. */
	{
		volatile unsigned int *p =
			(volatile unsigned int *)(lfb + 0x00800000u);

		for (i = 0; i < 4; i++)
			p[i] = mark[i];
	}

	for (off = 0; off + 0x00800010u <= vsize; off += 0x1000u) {
		const unsigned int *q = (const unsigned int *)(vram + off);

		if (q[0] == mark[0] && q[1] == mark[1] &&
		    q[2] == mark[2] && q[3] == mark[3]) {
			hit = off;
			break;
		}
	}

	/* Clear the marker again (off-screen VRAM). */
	{
		volatile unsigned int *p =
			(volatile unsigned int *)(lfb + 0x00800000u);

		for (i = 0; i < 4; i++)
			p[i] = 0;
	}

	if (!hit)
		return 0;
	/* The marker was at frame + 8 MB. */
	return vram + (hit - 0x00800000u);
}
