/* Cirrus Logic GD5446 BitBLT acceleration.
   Reference: QEMU hw/display/cirrus_vga.c (register offsets, ROP codes). */

#include "cirrus.h"
#include "blit.h"
#include "cursor.h"
#include "pci.h"
#include "serial.h"
#include "vga.h"

/* Sequencer (0x3C4/0x3C5). */
#define SR_UNLOCK     0x06
#define SR_UNLOCK_VAL 0x12
#define SR_CURSOR_X   0x10
#define SR_CURSOR_Y   0x11
#define SR_CURSOR_ATTR 0x12
#define SR_CURSOR_PAT 0x13

#define CURSOR_SHOW     0x01
#define CURSOR_HIDDENPEL 0x02

/* Graphics controller BitBLT registers (0x3CE/0x3CF). */
#define GR_WIDTH_LO    0x20
#define GR_WIDTH_HI    0x21
#define GR_HEIGHT_LO   0x22
#define GR_HEIGHT_HI   0x23
#define GR_DSTPITCH_LO 0x24
#define GR_DSTPITCH_HI 0x25
#define GR_SRCPITCH_LO 0x26
#define GR_SRCPITCH_HI 0x27
#define GR_DSTADDR_LO  0x28
#define GR_DSTADDR_MID 0x29
#define GR_DSTADDR_HI  0x2a
#define GR_SRCADDR_LO  0x2c
#define GR_SRCADDR_MID 0x2d
#define GR_SRCADDR_HI  0x2e
#define GR_MODE        0x30
#define GR_STATUS      0x31
#define GR_ROP         0x32
#define GR_MODEEXT     0x33

#define BLT_BUSY  0x01
#define BLT_START 0x02

#define BLTMODE_BACKWARDS      0x01
#define BLTMODE_PIXELWIDTH_MASK 0x30
#define BLTMODE_PIXELWIDTH16   0x10
#define BLTMODE_PIXELWIDTH24   0x20
#define BLTMODE_PIXELWIDTH32   0x30
#define BLTMODE_PATTERNCOPY    0x40
#define BLTMODE_COLOREXPAND    0x80

#define BLTMODEEXT_SOLIDFILL   0x04

#define ROP_SRC 0x0d

static int cirrus_present;
static int cirrus_engine_ok;
static int cirrus_logged_busy;
static unsigned int cirrus_lfb_off;
static unsigned int cirrus_vram_bytes;
static unsigned int cirrus_next_off;

static void gr_write(unsigned char idx, unsigned char val)
{
	port_outb(0x3CE, idx);
	port_outb(0x3CF, val);
}

static unsigned char gr_read(unsigned char idx)
{
	port_outb(0x3CE, idx);
	return port_inb(0x3CF);
}

static void sr_write(unsigned char idx, unsigned char val)
{
	port_outb(0x3C4, idx);
	port_outb(0x3C5, val);
}

static unsigned char sr_read(unsigned char idx)
{
	port_outb(0x3C4, idx);
	return port_inb(0x3C5);
}

/* Wait for the BitBLT engine to go idle; bounded so a dead engine can never
 * wedge the kernel.  Returns 0 when idle, -1 on timeout. */
static int blt_wait(void)
{
	unsigned int i;

	for (i = 0; i < 2000000u; i++) {
		if (!(gr_read(GR_STATUS) & BLT_BUSY))
			return 0;
	}
	if (!cirrus_logged_busy) {
		cirrus_logged_busy = 1;
		serial_puts(SERIAL_COM1, "cirrus: BitBLT timeout, using software\n");
	}
	cirrus_engine_ok = 0;
	return -1;
}

void cirrus_init(unsigned int bus, unsigned int dev)
{
	unsigned int bar0, lfb, vram_kb;

	cirrus_present = 0;
	cirrus_engine_ok = 0;
	cirrus_logged_busy = 0;
	sr_write(SR_UNLOCK, SR_UNLOCK_VAL);
	if (sr_read(SR_UNLOCK) != SR_UNLOCK_VAL)
		return;
	cirrus_present = 1;

	/* Memory decode must be on before the engine touches VRAM. */
	if (!(pci_cfg_read16(bus, dev, 0, 0x04) & 0x0002))
		pci_cfg_write16(bus, dev, 0, 0x04,
				(unsigned short)(pci_cfg_read16(bus, dev, 0, 0x04) | 2));
	bar0 = pci_cfg_read32(bus, dev, 0, 0x10) & 0xFFFFFFF0u;
	lfb = vga_fb_lfb_phys();
	cirrus_lfb_off = (bar0 && lfb >= bar0) ? lfb - bar0 : 0;
	vram_kb = vga_fb_vram_kb();
	cirrus_vram_bytes = vram_kb * 1024u;
	if (!cirrus_vram_bytes)
		cirrus_vram_bytes = 16u << 20;
	/* The visible LFB must lie inside VRAM and fit the 16 MB mapping the
	 * kernel keeps for it; offscreen surfaces live after it in that map. */
	if (cirrus_lfb_off + vga_fb_pitch() * vga_fb_height() <= cirrus_vram_bytes &&
	    cirrus_lfb_off + vga_fb_pitch() * vga_fb_height() <= (16u << 20)) {
		vga_screen_set_vram_offset(cirrus_lfb_off);
		cirrus_next_off = cirrus_lfb_off +
			((vga_fb_pitch() * vga_fb_height() + 7u) & ~7u);
		cirrus_engine_ok = 1;
	} else {
		cirrus_logged_busy = 1;
	}
}

int cirrus_available(void)
{
	return cirrus_present;
}

static unsigned int pb_for(unsigned int bpp)
{
	if (bpp == 16)
		return 2;
	if (bpp == 24)
		return 3;
	return 4;
}

int cirrus_fill_surface(const struct surface *t, unsigned int x,
			unsigned int y, unsigned int w, unsigned int h,
			unsigned int rgb)
{
	unsigned int bpp, pb, pitch, width_bytes, dst, end;
	unsigned int r = (rgb >> 16) & 0xFF;
	unsigned int g = (rgb >> 8) & 0xFF;
	unsigned int b = rgb & 0xFF;
	unsigned int mode;

	if (!cirrus_engine_ok || !t || !t->vram || !t->px || !w || !h)
		return -1;
	bpp = t->bpp;
	if (bpp != 16 && bpp != 24 && bpp != 32)
		return -1;
	pb = pb_for(bpp);
	pitch = t->pitch;
	if (pitch > 0xFFFF || (w * pb) > 0x10000 || h > 0x10000)
		return -1;
	width_bytes = w * pb;
	dst = t->vram_off + (unsigned long)y * pitch + (unsigned long)x * pb;
	end = dst + (unsigned long)(h - 1) * pitch + width_bytes;
	if (dst >= cirrus_vram_bytes || end > cirrus_vram_bytes ||
	    end > 0x1000000u)
		return -1;
	if (blt_wait() != 0)
		return -1;

	mode = BLTMODE_PATTERNCOPY | BLTMODE_COLOREXPAND;
	if (bpp == 16) {
		unsigned short rgb565 = (unsigned short)
			(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
		mode |= BLTMODE_PIXELWIDTH16;
		gr_write(0x01, (unsigned char)(rgb565 & 0xFF));
		gr_write(0x11, (unsigned char)(rgb565 >> 8));
	} else if (bpp == 24) {
		mode |= BLTMODE_PIXELWIDTH24;
		gr_write(0x01, (unsigned char)b);
		gr_write(0x11, (unsigned char)g);
		gr_write(0x13, (unsigned char)r);
	} else {
		mode |= BLTMODE_PIXELWIDTH32;
		gr_write(0x01, (unsigned char)b);
		gr_write(0x11, (unsigned char)g);
		gr_write(0x13, (unsigned char)r);
		gr_write(0x15, t->alpha);
	}

	gr_write(GR_WIDTH_LO, (unsigned char)((width_bytes - 1) & 0xFF));
	gr_write(GR_WIDTH_HI, (unsigned char)(((width_bytes - 1) >> 8) & 0xFF));
	gr_write(GR_HEIGHT_LO, (unsigned char)((h - 1) & 0xFF));
	gr_write(GR_HEIGHT_HI, (unsigned char)(((h - 1) >> 8) & 0xFF));
	gr_write(GR_DSTPITCH_LO, (unsigned char)(pitch & 0xFF));
	gr_write(GR_DSTPITCH_HI, (unsigned char)((pitch >> 8) & 0xFF));
	gr_write(GR_DSTADDR_LO, (unsigned char)(dst & 0xFF));
	gr_write(GR_DSTADDR_MID, (unsigned char)((dst >> 8) & 0xFF));
	gr_write(GR_DSTADDR_HI, (unsigned char)((dst >> 16) & 0xFF));
	gr_write(GR_MODE, (unsigned char)mode);
	gr_write(GR_ROP, ROP_SRC);
	gr_write(GR_MODEEXT, BLTMODEEXT_SOLIDFILL);

	gr_write(GR_STATUS, 0);
	gr_write(GR_STATUS, BLT_START);
	return blt_wait();
}

int cirrus_copy_rect(const struct surface *dt, unsigned int dx,
		     unsigned int dy, const struct surface *st,
		     unsigned int sx, unsigned int sy,
		     unsigned int w, unsigned int h)
{
	unsigned int bpp, pb, dpitch, spitch, width_bytes, src, dst;
	unsigned int src_end, dst_end, mode = 0;
	int overlap;

	if (!cirrus_engine_ok || !dt || !st || !dt->vram || !st->vram ||
	    !dt->px || !st->px || !w || !h || dt->bpp != st->bpp)
		return -1;
	bpp = dt->bpp;
	if (bpp != 16 && bpp != 24 && bpp != 32)
		return -1;
	pb = pb_for(bpp);
	dpitch = dt->pitch;
	spitch = st->pitch;
	if (dpitch > 0xFFFF || spitch > 0xFFFF ||
	    (w * pb) > 0x10000 || h > 0x10000)
		return -1;
	width_bytes = w * pb;
	src = st->vram_off + (unsigned long)sy * spitch + (unsigned long)sx * pb;
	dst = dt->vram_off + (unsigned long)dy * dpitch + (unsigned long)dx * pb;
	src_end = src + (unsigned long)(h - 1) * spitch + width_bytes;
	dst_end = dst + (unsigned long)(h - 1) * dpitch + width_bytes;
	if (src >= cirrus_vram_bytes || dst >= cirrus_vram_bytes ||
	    src_end > cirrus_vram_bytes || dst_end > cirrus_vram_bytes ||
	    src_end > 0x1000000u || dst_end > 0x1000000u)
		return -1;
	if (blt_wait() != 0)
		return -1;

	if (bpp == 16)
		mode |= BLTMODE_PIXELWIDTH16;
	else if (bpp == 24)
		mode |= BLTMODE_PIXELWIDTH24;
	else
		mode |= BLTMODE_PIXELWIDTH32;

	overlap = dt == st && !(dx + w <= sx || sx + w <= dx ||
			       dy + h <= sy || sy + h <= dy);
	if (overlap && (dy > sy || (dy == sy && dx > sx))) {
		mode |= BLTMODE_BACKWARDS;
		src += (unsigned long)(h - 1) * spitch + (width_bytes - 1);
		dst += (unsigned long)(h - 1) * dpitch + (width_bytes - 1);
	}

	gr_write(GR_WIDTH_LO, (unsigned char)((width_bytes - 1) & 0xFF));
	gr_write(GR_WIDTH_HI, (unsigned char)(((width_bytes - 1) >> 8) & 0xFF));
	gr_write(GR_HEIGHT_LO, (unsigned char)((h - 1) & 0xFF));
	gr_write(GR_HEIGHT_HI, (unsigned char)(((h - 1) >> 8) & 0xFF));
	gr_write(GR_DSTPITCH_LO, (unsigned char)(dpitch & 0xFF));
	gr_write(GR_DSTPITCH_HI, (unsigned char)((dpitch >> 8) & 0xFF));
	gr_write(GR_SRCPITCH_LO, (unsigned char)(spitch & 0xFF));
	gr_write(GR_SRCPITCH_HI, (unsigned char)((spitch >> 8) & 0xFF));
	gr_write(GR_DSTADDR_LO, (unsigned char)(dst & 0xFF));
	gr_write(GR_DSTADDR_MID, (unsigned char)((dst >> 8) & 0xFF));
	gr_write(GR_DSTADDR_HI, (unsigned char)((dst >> 16) & 0xFF));
	gr_write(GR_SRCADDR_LO, (unsigned char)(src & 0xFF));
	gr_write(GR_SRCADDR_MID, (unsigned char)((src >> 8) & 0xFF));
	gr_write(GR_SRCADDR_HI, (unsigned char)((src >> 16) & 0xFF));
	gr_write(GR_MODE, (unsigned char)mode);
	gr_write(GR_ROP, ROP_SRC);
	gr_write(GR_MODEEXT, 0);

	gr_write(GR_STATUS, 0);
	gr_write(GR_STATUS, BLT_START);
	return blt_wait();
}


/* 32x32 two-plane cursor: AND plane (offset 0..127), XOR plane (128..255),
 * 4 bytes per row, the image in the top-left of the box:
 *   AND=0 XOR=0 -> transparent
 *   AND=0 XOR=1 -> color0 (white)
 *   AND=1 XOR=1 -> color1 (black)
 * The hidden DAC entries 0 and 15 are programmed white and black.  The ARGB
 * image is reduced to that: alpha >= 50% is opaque, and the (premultiplied)
 * luminance picks white or black. */
void cirrus_cursor_load(const struct cursor_image *img)
{
	unsigned int vram = vga_fb_vram_kb() * 1024;
	unsigned char *dst;
	unsigned int r, c, i;

	dst = (unsigned char *)(vga_fb_lfb_addr() + vram - 16384);
	for (i = 0; i < 256; i++)
		dst[i] = 0;
	if (!img || !img->px)
		return;
	for (r = 0; r < img->h && r < 32; r++)
		for (c = 0; c < img->w && c < 32; c++) {
			unsigned int p = img->px[r * img->w + c];
			unsigned int a = p >> 24;
			unsigned int lum = (((p >> 16) & 0xFF) * 3 +
					    ((p >> 8) & 0xFF) * 6 +
					    (p & 0xFF)) / 10;
			unsigned char bit = (unsigned char)(0x80u >> (c & 7));

			if (a < 128)
				continue;
			dst[128 + r * 4 + c / 8] |= bit;    /* XOR: opaque */
			if (lum * 2 < a)
				dst[r * 4 + c / 8] |= bit;  /* AND: black */
		}
}

void cirrus_cursor_setup(const struct cursor_image *img)
{
	/* SR[0x13] = 0 selects the first 256-byte block at the top of VRAM. */
	sr_write(SR_CURSOR_PAT, 0);
	cirrus_cursor_load(img);

	/* Cursor colors via the hidden DAC palette: entry 0 = white, 15 = black. */
	sr_write(SR_CURSOR_ATTR, CURSOR_HIDDENPEL);
	port_outb(0x3C8, 0);
	port_outb(0x3C9, 63); port_outb(0x3C9, 63); port_outb(0x3C9, 63);
	port_outb(0x3C8, 15);
	port_outb(0x3C9, 0); port_outb(0x3C9, 0); port_outb(0x3C9, 0);
	sr_write(SR_CURSOR_ATTR, CURSOR_SHOW);
}

/* (x,y) is the image's top-left.  The Cirrus position cannot go negative,
 * so near the top/left edge the image is clamped (the hotspot is then off
 * by up to its offset). */
void cirrus_cursor_move(int x, int y)
{
	unsigned int ux = x < 0 ? 0u : (unsigned int)x;
	unsigned int uy = y < 0 ? 0u : (unsigned int)y;

	/* Position is 11 bits; low 3 bits select the index alias, high 8 are data. */
	sr_write(SR_CURSOR_X | ((ux & 0x7) << 5), (unsigned char)(ux >> 3));
	sr_write(SR_CURSOR_Y | ((uy & 0x7) << 5), (unsigned char)(uy >> 3));
}

void cirrus_cursor_show(int show)
{
	unsigned char v = sr_read(SR_CURSOR_ATTR);
	if (show)
		v |= CURSOR_SHOW;
	else
		v &= ~CURSOR_SHOW;
	sr_write(SR_CURSOR_ATTR, v);
}


/* ---- blit_hw hooks ------------------------------------------------------- */

static unsigned int cirrus_vram_alloc(unsigned int w, unsigned int h,
				      unsigned int bpp, unsigned int pitch,
				      unsigned int bytes)
{
	unsigned int off;

	(void)w; (void)h; (void)bpp; (void)pitch;
	if (!cirrus_engine_ok)
		return 0;
	off = (cirrus_next_off + 0xFFFu) & ~0xFFFu;
	if (off > 0x1000000u || bytes > 0x1000000u - off ||
	    off + bytes > cirrus_vram_bytes || off < cirrus_lfb_off ||
	    off - cirrus_lfb_off + bytes > (16u << 20))
		return 0;
	cirrus_next_off = off + bytes;
	return off;
}

static void cirrus_vram_free(unsigned int off, unsigned int bytes)
{
	if (off && off + bytes == cirrus_next_off)
		cirrus_next_off = off;
}

static const struct blit_hw cirrus_hw = {
	"cirrus",
	BLIT_CAP_VRAM_FILL | BLIT_CAP_VRAM_COPY | BLIT_CAP_VRAM_SURFACE,
	8,
	cirrus_vram_alloc,
	cirrus_vram_free,
	cirrus_fill_surface,
	cirrus_copy_rect,
};

const struct blit_hw *cirrus_blit_hw(void)
{
	return cirrus_engine_ok ? &cirrus_hw : 0;
}
