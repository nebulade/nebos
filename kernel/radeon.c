/*
 * ATI Radeon (R200-family / RV280) hardware cursor.
 *
 * The RV280's VBIOS sets a clean VBE mode, so (unlike Mach64/Rage) it needs
 * no CRTC fixup.  What it can give us is a hardware cursor: a 64x64 ARGB8888
 * overlay composited by the display engine, so moving the pointer no longer
 * costs a save/restore + dirty-row flush on the CPU.
 *
 * Register semantics follow the Linux "radeon" driver (R100/R200 legacy
 * cursor path):
 *
 *  - Cursor image: 64x64 ARGB8888 (32 bpp, 16 KB), byte order B,G,R,A.
 *  - RADEON_CUR_* are direct-MMIO registers in BAR2.
 *  - RADEON_CRTC_GEN_CNTL is an MM register file entry, accessed via
 *    RADEON_MM_INDEX / RADEON_MM_DATA.
 *  - Position format is (x << 16) | y (x in bits 30:16, y in bits 15:0).
 *  - Cursor mode is RADEON_CRTC_CUR_MODE_24BPP (2) in bits 22:20.
 *
 * NOTE: the bitmap is written straight into VRAM.  Do not use a local
 * [16 KB] array -- the kernel stack is 8 KB (the in-image .stack section,
 * see kernel.ld) and a 16 KB stack allocation overflows it.
 */

#include "radeon.h"
#include "cursor.h"
#include "pci.h"
#include "paging.h"
#include "serial.h"
#include "vga.h"

static unsigned int radeon_mmio;   /* kernel mapping of the BAR2 registers */
static int radeon_present;

#define RADEON_MM_INDEX              0x0000
#define RADEON_MM_DATA               0x0004

#define RADEON_CRTC_GEN_CNTL         0x0050
#define  RADEON_CRTC_CUR_EN          (1u << 16)
#define  RADEON_CRTC_CUR_MODE_MASK   (7u << 20)
#define  RADEON_CRTC_CUR_MODE_24BPP  (2u << 20)

#define RADEON_CUR_OFFSET            0x0260
#define RADEON_CUR_HORZ_VERT_POSN    0x0264
#define RADEON_CUR_HORZ_VERT_OFF     0x0268

#define RADEON_CUR_SIZE              64          /* 64x64 pixels */
#define RADEON_CUR_BYTES             (RADEON_CUR_SIZE * RADEON_CUR_SIZE * 4)

/* Cursor bitmap byte offset within card memory (offscreen, above the visible
   scanout and inside the 16 MB mapped LFB window). */
#define RADEON_CUR_VRAM_OFS          0x800000

static inline unsigned int mmio_read(unsigned int ofs)
{
	volatile unsigned int *p =
		(volatile unsigned int *)(radeon_mmio + ofs);
	return *p;
}

static inline void mmio_write(unsigned int ofs, unsigned int v)
{
	volatile unsigned int *p =
		(volatile unsigned int *)(radeon_mmio + ofs);
	*p = v;
}

/* Access an MM register-file entry via MM_INDEX / MM_DATA. */
static inline unsigned int mmio_mm_read(unsigned int reg)
{
	mmio_write(RADEON_MM_INDEX, reg);
	return mmio_read(RADEON_MM_DATA);
}

static inline void mmio_mm_write(unsigned int reg, unsigned int v)
{
	mmio_write(RADEON_MM_INDEX, reg);
	mmio_write(RADEON_MM_DATA, v);
}

void radeon_init(unsigned int bus, unsigned int dev, unsigned int device_id)
{
	unsigned int bar2, bar2_base, bar2_size;

	radeon_present = 0;
	radeon_mmio = 0;
	(void)device_id;

	/* BAR2 is the register aperture on Radeon. */
	bar2 = pci_cfg_read32(bus, dev, 0, 0x18);
	if ((bar2 & 1) || !(bar2 & 0xFFFFFFF0))
		return;
	bar2_base = bar2 & 0xFFFFFFF0;

	pci_cfg_write32(bus, dev, 0, 0x18, 0xFFFFFFFF);
	bar2_size = pci_cfg_read32(bus, dev, 0, 0x18);
	pci_cfg_write32(bus, dev, 0, 0x18, bar2);
	bar2_size = (~(bar2_size & 0xFFFFFFF0)) + 1;
	if (bar2_size < 0x10000)
		return;

	radeon_mmio = (unsigned int)ioremap(bar2_base, bar2_size, IOREMAP_MMIO);
	if (!radeon_mmio)
		return;

	/* Validate the aperture: a master abort reads back all-ones. */
	mmio_write(RADEON_MM_INDEX, RADEON_CRTC_GEN_CNTL);
	if (mmio_read(RADEON_MM_DATA) == 0xFFFFFFFF) {
		radeon_mmio = 0;
		return;
	}

	radeon_present = 1;
	serial_puts(SERIAL_COM1, "radeon: cursor MMIO ");
	serial_puthex(SERIAL_COM1, bar2_base);
	serial_puts(SERIAL_COM1, "\n");
}

int radeon_available(void)
{
	return radeon_present;
}

#define RADEON_CUR_LOCK              (1u << 31)

/* Copy a cursor image into the top-left of the 64x64 ARGB plane (the image
 * is premultiplied ARGB8888, which the R200 cursor blends as-is). */
void radeon_cursor_load(const struct cursor_image *img)
{
	unsigned int *dst;
	unsigned int i, r, c;

	if (!radeon_present)
		return;
	dst = (unsigned int *)(vga_fb_lfb_addr() + RADEON_CUR_VRAM_OFS);
	for (i = 0; i < RADEON_CUR_SIZE * RADEON_CUR_SIZE; i++)
		dst[i] = 0;
	if (!img || !img->px)
		return;
	for (r = 0; r < img->h && r < RADEON_CUR_SIZE; r++)
		for (c = 0; c < img->w && c < RADEON_CUR_SIZE; c++)
			dst[r * RADEON_CUR_SIZE + c] = img->px[r * img->w + c];
}

void radeon_cursor_setup(const struct cursor_image *img)
{
	unsigned int vram, g;

	if (!radeon_present)
		return;

	vram = vga_fb_vram_kb() * 1024;
	if (vram < RADEON_CUR_VRAM_OFS + RADEON_CUR_BYTES) {
		radeon_present = 0;
		return;
	}

	radeon_cursor_load(img);
	mmio_write(RADEON_CUR_OFFSET, RADEON_CUR_VRAM_OFS);
	mmio_write(RADEON_CUR_HORZ_VERT_OFF, 0);
	mmio_write(RADEON_CUR_HORZ_VERT_POSN, 0);   /* position set on move */

	/* Enable the 24 bpp (ARGB8888) hardware cursor. */
	g = mmio_mm_read(RADEON_CRTC_GEN_CNTL);
	g &= ~(RADEON_CRTC_CUR_EN | RADEON_CRTC_CUR_MODE_MASK);
	g |= RADEON_CRTC_CUR_EN | RADEON_CRTC_CUR_MODE_24BPP;
	mmio_mm_write(RADEON_CRTC_GEN_CNTL, g);
}

/* (x,y) is the image's top-left.  The position register cannot go
 * negative: like Linux's legacy radeon_cursor_move_locked(), clamp it at 0
 * and skip the hidden part through HORZ_VERT_OFF (x) and a CUR_OFFSET that
 * starts yorigin rows (256 bytes each) into the image. */
void radeon_cursor_move(int x, int y)
{
	unsigned int xo = 0, yo = 0;

	if (!radeon_present)
		return;
	if (x < 0) {
		xo = (unsigned int)-x;
		if (xo > RADEON_CUR_SIZE - 1)
			xo = RADEON_CUR_SIZE - 1;
		x = 0;
	}
	if (y < 0) {
		yo = (unsigned int)-y;
		if (yo > RADEON_CUR_SIZE - 1)
			yo = RADEON_CUR_SIZE - 1;
		y = 0;
	}
	mmio_write(RADEON_CUR_HORZ_VERT_OFF, RADEON_CUR_LOCK | (xo << 16) | yo);
	mmio_write(RADEON_CUR_HORZ_VERT_POSN, RADEON_CUR_LOCK |
		   ((unsigned int)x << 16) | (unsigned int)y);
	mmio_write(RADEON_CUR_OFFSET, RADEON_CUR_VRAM_OFS + yo * 256);
}

void radeon_cursor_show(int show)
{
	unsigned int g;
	if (!radeon_present)
		return;
	g = mmio_mm_read(RADEON_CRTC_GEN_CNTL);
	if (show)
		g |= RADEON_CRTC_CUR_EN;
	else
		g &= ~RADEON_CRTC_CUR_EN;
	mmio_mm_write(RADEON_CRTC_GEN_CNTL, g);
}
