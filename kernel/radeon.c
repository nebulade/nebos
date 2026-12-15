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
#include "blit.h"
#include "cursor.h"
#include "mm.h"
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
#define RADEON_CUR_VRAM_OFS          0xFE0000

/* R100/R200 2D GUI engine (BAR2 MMIO).  Register names follow the Linux
 * radeonfb/radeon_reg headers. */
#define RADEON_RBBM_SOFT_RESET       0x00F0
#define RADEON_CLOCK_CNTL_INDEX      0x0008
#define RADEON_CLOCK_CNTL_DATA       0x000C
#define RADEON_HOST_PATH_CNTL        0x0130
#define RADEON_MC_FB_LOCATION        0x0148
#define RADEON_RBBM_STATUS           0x0E40
#define RADEON_DST_PITCH_OFFSET      0x142C
#define RADEON_SRC_PITCH_OFFSET      0x1428
#define RADEON_SRC_Y_X               0x1434
#define RADEON_DST_Y_X               0x1438
#define RADEON_DST_HEIGHT_WIDTH      0x143C
#define RADEON_DP_GUI_MASTER_CNTL    0x146C
#define RADEON_DP_BRUSH_BKGD_CLR     0x1478
#define RADEON_DP_BRUSH_FRGD_CLR     0x147C
#define RADEON_DST_WIDTH_HEIGHT      0x1598
#define RADEON_DP_SRC_FRGD_CLR       0x15D8
#define RADEON_DP_SRC_BKGD_CLR       0x15DC
#define RADEON_DST_LINE_START        0x1600
#define RADEON_DST_LINE_END          0x1604
#define RADEON_DP_CNTL               0x16C0
#define RADEON_DP_DATATYPE           0x16C4
#define RADEON_DP_WRITE_MSK          0x16CC
#define RADEON_DEFAULT_PITCH_OFFSET  0x16E0
#define RADEON_DEFAULT_SC_BOTTOM_RIGHT 0x16E8
#define RADEON_DEFAULT_SC_TOP_LEFT   0x16EC
#define RADEON_DSTCACHE_CTLSTAT      0x1714
#define RADEON_WAIT_UNTIL            0x1720
#define RADEON_RB2D_DSTCACHE_MODE    0x3428
#define RADEON_RB3D_CNTL             0x1C3C

#define RADEON_GUI_ACTIVE            0x80000000u
#define RADEON_DC_FLUSH_ALL          0x00000005u
#define RADEON_DC_BUSY               0x80000000u
#define RADEON_WAIT_2D_IDLE          0x00010200u

#define RADEON_GMC_SRC_PITCH_LEAVE    0x00000001u
#define RADEON_GMC_DST_PITCH_LEAVE    0x00000002u
#define RADEON_GMC_DST_16BPP         0x00000400u
#define RADEON_GMC_DST_32BPP         0x00000600u
#define RADEON_GMC_CLR_CMP_DIS       (1u << 28)
#define RADEON_GMC_BRUSH_SOLID       0x000000D0u
#define RADEON_GMC_BRUSH_NONE        0x000000F0u
#define RADEON_GMC_SRC_DSTCOLOR      0x00003000u
#define RADEON_ROP3_P                0x00F00000u
#define RADEON_ROP3_S                0x00CC0000u
#define RADEON_DP_SRC_MEMORY         0x02000000u

#define RADEON_DST_X_LTR             0x00000001u
#define RADEON_DST_Y_TTB             0x00000002u

#define RADEON_MCLK_CNTL_IDX         0x0012u
#define RADEON_MCLK_FORCE_ON         0x003F0000u
#define RADEON_HDP_SOFT_RESET        (1u << 26)
#define RADEON_SOFT_RESET_2D         0x0000007Fu

#define RADEON_FREE_MAX 128
struct radeon_free_block {
	unsigned int off;
	unsigned int bytes;
};

struct radeon_2d {
	unsigned int fb_local_base;
	unsigned int next_off;
	unsigned int alloc_limit;
	int ready;
	struct radeon_free_block *free_blocks;
	unsigned int free_count;
};

static struct radeon_2d r2d;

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

static int radeon_2d_wait(int check_flush)
{
	unsigned int i;

	for (i = 0; i < 2000000u; i++) {
		if ((mmio_read(RADEON_RBBM_STATUS) & 0x7Fu) >= 64u)
			break;
	}
	if (i >= 2000000u) {
		r2d.ready = 0;
		return -1;
	}
	for (i = 0; i < 2000000u; i++) {
		if (!(mmio_read(RADEON_RBBM_STATUS) & RADEON_GUI_ACTIVE))
			break;
	}
	if (i >= 2000000u) {
		r2d.ready = 0;
		return -1;
	}
	if (check_flush) {
		mmio_write(RADEON_DSTCACHE_CTLSTAT, RADEON_DC_FLUSH_ALL);
		for (i = 0; i < 2000000u; i++) {
			if (!(mmio_read(RADEON_DSTCACHE_CTLSTAT) &
			      RADEON_DC_BUSY))
				return 0;
		}
		r2d.ready = 0;
		return -1;
	}
	return 0;
}

static unsigned int radeon_2d_pitch_off(unsigned int pitch,
					unsigned int vram_off)
{
	unsigned int units = ((pitch + 63u) & ~63u) >> 6;
	unsigned int off = (r2d.fb_local_base + vram_off) >> 10;

	return (units << 22) | (off & 0x003FFFFFu);
}

static void radeon_2d_reset(void)
{
	unsigned int clk_idx, mclk, host, rst, i;

	mmio_write(RADEON_DSTCACHE_CTLSTAT, RADEON_DC_FLUSH_ALL);
	for (i = 0; i < 100000u; i++)
		if (!(mmio_read(RADEON_DSTCACHE_CTLSTAT) & RADEON_DC_BUSY))
			break;
	clk_idx = mmio_read(RADEON_CLOCK_CNTL_INDEX);
	mmio_write(RADEON_CLOCK_CNTL_INDEX, RADEON_MCLK_CNTL_IDX & 0x3Fu);
	mclk = mmio_read(RADEON_CLOCK_CNTL_DATA);
	mmio_write(RADEON_CLOCK_CNTL_INDEX,
		   (RADEON_MCLK_CNTL_IDX & 0x3Fu) | 0x80u);
	mmio_write(RADEON_CLOCK_CNTL_DATA, mclk | RADEON_MCLK_FORCE_ON);
	host = mmio_read(RADEON_HOST_PATH_CNTL);
	rst = mmio_read(RADEON_RBBM_SOFT_RESET);
	mmio_write(RADEON_RBBM_SOFT_RESET, rst | RADEON_SOFT_RESET_2D);
	(void)mmio_read(RADEON_RBBM_SOFT_RESET);
	mmio_write(RADEON_RBBM_SOFT_RESET, rst & ~RADEON_SOFT_RESET_2D);
	(void)mmio_read(RADEON_RBBM_SOFT_RESET);
	mmio_write(RADEON_HOST_PATH_CNTL, host | RADEON_HDP_SOFT_RESET);
	(void)mmio_read(RADEON_HOST_PATH_CNTL);
	mmio_write(RADEON_HOST_PATH_CNTL, host);
	(void)mmio_read(RADEON_HOST_PATH_CNTL);
	mmio_write(RADEON_RBBM_SOFT_RESET, rst);
	mmio_write(RADEON_CLOCK_CNTL_INDEX, clk_idx);
	mmio_write(RADEON_CLOCK_CNTL_INDEX,
		   (RADEON_MCLK_CNTL_IDX & 0x3Fu) | 0x80u);
	mmio_write(RADEON_CLOCK_CNTL_DATA, mclk);
}

static int radeon_2d_init(void)
{
	unsigned int pitch = vga_fb_pitch();
	unsigned int vram = vga_fb_vram_kb() * 1024u;
	unsigned int bytes = pitch * vga_fb_height();

	r2d.ready = 0;
	r2d.free_count = 0;
	if (!radeon_present || !pitch || (pitch & 63u) > 0)
		return -1;
	if (pitch > 16320u)
		return -1;
	/* The 2D engine addresses VRAM in the chip's local memory map, where
	 * MC_FB_LOCATION's low 16 bits hold the framebuffer start in 64 KB
	 * units (on x86 VBIOS leaves the framebuffer at local 0, while the
	 * PCI LFB aperture sits at 0xF0000000). */
	r2d.fb_local_base = mmio_read(RADEON_MC_FB_LOCATION) << 16;
	r2d.next_off = (bytes + 0xFFFu) & ~0xFFFu;
	r2d.alloc_limit = RADEON_CUR_VRAM_OFS;
	if (!vram)
		vram = 16u << 20;
	if (r2d.alloc_limit > vram)
		r2d.alloc_limit = vram;
	if (r2d.next_off >= r2d.alloc_limit)
		return -1;
	if (radeon_2d_wait(0) != 0)
		return -1;

	mmio_write(RADEON_RB3D_CNTL, 0);
	radeon_2d_reset();
	mmio_write(RADEON_RB2D_DSTCACHE_MODE, 0);
	mmio_write(RADEON_DEFAULT_PITCH_OFFSET,
		   radeon_2d_pitch_off(pitch, 0));
	mmio_write(RADEON_DST_PITCH_OFFSET,
		   radeon_2d_pitch_off(pitch, 0));
	mmio_write(RADEON_SRC_PITCH_OFFSET,
		   radeon_2d_pitch_off(pitch, 0));
	mmio_write(RADEON_DP_DATATYPE, 0);
	mmio_write(RADEON_DEFAULT_SC_TOP_LEFT, 0);
	mmio_write(RADEON_DEFAULT_SC_BOTTOM_RIGHT,
		   0x1FFFu | (0x1FFFu << 16));
	mmio_write(RADEON_DP_GUI_MASTER_CNTL,
		   RADEON_GMC_DST_16BPP | RADEON_GMC_CLR_CMP_DIS |
		   RADEON_GMC_BRUSH_SOLID | RADEON_GMC_SRC_DSTCOLOR);
	mmio_write(RADEON_DST_LINE_START, 0);
	mmio_write(RADEON_DST_LINE_END, 0);
	mmio_write(RADEON_DP_BRUSH_FRGD_CLR, 0xFFFFFFFFu);
	mmio_write(RADEON_DP_BRUSH_BKGD_CLR, 0);
	mmio_write(RADEON_DP_SRC_FRGD_CLR, 0xFFFFFFFFu);
	mmio_write(RADEON_DP_SRC_BKGD_CLR, 0);
	mmio_write(RADEON_DP_WRITE_MSK, 0xFFFFFFFFu);
	if (radeon_2d_wait(1) != 0)
		return -1;
	r2d.ready = 1;
	return 0;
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
	if (radeon_2d_init() == 0) {
		serial_puts(SERIAL_COM1, "radeon: 2D engine ready\n");
	}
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


/* ---- blit_hw hooks ------------------------------------------------------- */

static int radeon_pitch_ok(unsigned int pitch)
{
	return pitch && !(pitch & 63u) && pitch <= 16320u;
}

int radeon_fill_surface(const struct surface *t, unsigned int x,
			unsigned int y, unsigned int w, unsigned int h,
			unsigned int rgb)
{
	unsigned int r = (rgb >> 16) & 0xFF;
	unsigned int g = (rgb >> 8) & 0xFF;
	unsigned int b = rgb & 0xFF;
	unsigned int cmd;

	if (!r2d.ready || !t || !t->vram || !t->px || !w || !h ||
	    t->bpp != 16 || !radeon_pitch_ok(t->pitch))
		return -1;
	if (x + w > 4096u || y + h > 4096u)
		return -1;
	if (radeon_2d_wait(0) != 0)
		return -1;
	cmd = RADEON_GMC_DST_PITCH_LEAVE | RADEON_GMC_DST_16BPP |
	      RADEON_GMC_CLR_CMP_DIS | RADEON_GMC_BRUSH_SOLID |
	      RADEON_ROP3_P;
	mmio_write(RADEON_DP_GUI_MASTER_CNTL, cmd);
	mmio_write(RADEON_DP_BRUSH_FRGD_CLR,
		   ((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
	mmio_write(RADEON_DP_WRITE_MSK, 0xFFFFFFFFu);
	mmio_write(RADEON_DP_CNTL, RADEON_DST_X_LTR | RADEON_DST_Y_TTB);
	mmio_write(RADEON_DST_PITCH_OFFSET,
		   radeon_2d_pitch_off(t->pitch, t->vram_off));
	mmio_write(RADEON_DSTCACHE_CTLSTAT, RADEON_DC_FLUSH_ALL);
	mmio_write(RADEON_WAIT_UNTIL, RADEON_WAIT_2D_IDLE);
	mmio_write(RADEON_DST_Y_X, (y << 16) | x);
	mmio_write(RADEON_DST_WIDTH_HEIGHT, (w << 16) | h);
	return radeon_2d_wait(1);
}

int radeon_copy_rect(const struct surface *dt, unsigned int dx,
		     unsigned int dy, const struct surface *st,
		     unsigned int sx, unsigned int sy,
		     unsigned int w, unsigned int h)
{
	unsigned int cmd;
	int xdir, ydir;

	if (!r2d.ready || !dt || !st || !dt->vram || !st->vram ||
	    !dt->px || !st->px || !w || !h || dt->bpp != 16 ||
	    st->bpp != 16 || !radeon_pitch_ok(dt->pitch) ||
	    !radeon_pitch_ok(st->pitch))
		return -1;
	if (dx + w > 4096u || dy + h > 4096u ||
	    sx + w > 4096u || sy + h > 4096u)
		return -1;
	xdir = (int)sx - (int)dx;
	ydir = (int)sy - (int)dy;
	if (xdir < 0) {
		sx += w - 1;
		dx += w - 1;
	}
	if (ydir < 0) {
		sy += h - 1;
		dy += h - 1;
	}
	if (radeon_2d_wait(0) != 0)
		return -1;
	cmd = RADEON_GMC_SRC_PITCH_LEAVE | RADEON_GMC_DST_PITCH_LEAVE |
	      RADEON_GMC_DST_16BPP | RADEON_GMC_CLR_CMP_DIS |
	      RADEON_GMC_BRUSH_NONE | RADEON_GMC_SRC_DSTCOLOR |
	      RADEON_ROP3_S | RADEON_DP_SRC_MEMORY;
	mmio_write(RADEON_DP_GUI_MASTER_CNTL, cmd);
	mmio_write(RADEON_DP_WRITE_MSK, 0xFFFFFFFFu);
	mmio_write(RADEON_DP_CNTL,
		   (xdir >= 0 ? RADEON_DST_X_LTR : 0) |
		   (ydir >= 0 ? RADEON_DST_Y_TTB : 0));
	mmio_write(RADEON_SRC_PITCH_OFFSET,
		   radeon_2d_pitch_off(st->pitch, st->vram_off));
	mmio_write(RADEON_DST_PITCH_OFFSET,
		   radeon_2d_pitch_off(dt->pitch, dt->vram_off));
	mmio_write(RADEON_DSTCACHE_CTLSTAT, RADEON_DC_FLUSH_ALL);
	mmio_write(RADEON_WAIT_UNTIL, RADEON_WAIT_2D_IDLE);
	mmio_write(RADEON_SRC_Y_X, (sy << 16) | sx);
	mmio_write(RADEON_DST_Y_X, (dy << 16) | dx);
	mmio_write(RADEON_DST_HEIGHT_WIDTH, (h << 16) | w);
	return radeon_2d_wait(1);
}

static unsigned int radeon_vram_alloc(unsigned int w, unsigned int h,
				      unsigned int bpp, unsigned int pitch,
				      unsigned int bytes)
{
	unsigned int off, need, i, spare;

	(void)w; (void)h; (void)bpp;
	if (!r2d.ready || (pitch & 63u) || !bytes || bytes > 0x1000000u)
		return 0;
	need = (bytes + 0xFFFu) & ~0xFFFu;
	if (!r2d.free_blocks)
		r2d.free_blocks = (struct radeon_free_block *)mm_alloc_page();
	if (r2d.free_blocks) {
		for (i = 0; i < r2d.free_count; i++) {
			struct radeon_free_block *b = &r2d.free_blocks[i];

			if (b->bytes < need)
				continue;
			off = b->off;
			spare = b->bytes - need;
			if (spare >= 0x1000u) {
				b->off += need;
				b->bytes = spare;
			} else {
				for (; i + 1 < r2d.free_count; i++)
					r2d.free_blocks[i] = r2d.free_blocks[i + 1];
				r2d.free_count--;
			}
			return off;
		}
	}
	off = (r2d.next_off + 0xFFFu) & ~0xFFFu;
	if (off > r2d.alloc_limit || need > r2d.alloc_limit - off)
		return 0;
	r2d.next_off = off + need;
	return off;
}

static void radeon_vram_free(unsigned int off, unsigned int bytes)
{
	unsigned int need = (bytes + 0xFFFu) & ~0xFFFu;

	if (!off || !need)
		return;
	if (off + need == r2d.next_off) {
		r2d.next_off = off;
		if (r2d.free_blocks) {
			unsigned int i = 0;

			while (i < r2d.free_count) {
				struct radeon_free_block *b = &r2d.free_blocks[i];

				if (b->off + b->bytes == r2d.next_off) {
					r2d.next_off = b->off;
					for (; i + 1 < r2d.free_count; i++)
						r2d.free_blocks[i] =
							r2d.free_blocks[i + 1];
					r2d.free_count--;
					i = 0;
					continue;
				}
				i++;
			}
		}
		return;
	}
	if (r2d.free_blocks && r2d.free_count < RADEON_FREE_MAX) {
		r2d.free_blocks[r2d.free_count].off = off;
		r2d.free_blocks[r2d.free_count].bytes = need;
		r2d.free_count++;
	}
}

static const struct blit_hw radeon_hw = {
	"radeon",
	BLIT_CAP_VRAM_FILL | BLIT_CAP_VRAM_COPY | BLIT_CAP_VRAM_SURFACE |
		BLIT_CAP_VRAM_WINDOWS,
	64,
	radeon_vram_alloc,
	radeon_vram_free,
	radeon_fill_surface,
	radeon_copy_rect,
};

const struct blit_hw *radeon_blit_hw(void)
{
	return r2d.ready ? &radeon_hw : 0;
}
