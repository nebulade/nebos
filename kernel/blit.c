/* Blit backend: software implementation (the fallback for every machine).
 *
 * The ops draw into the current render target, so a later layer compositor can
 * reuse them unchanged; copy() and present() work on the screen.  The software
 * paths are plain cached-memory loops (the target is the shadow buffer in RAM
 * for now; a flip/VRAM backend would replace them with GPU operations). */

#include "blit.h"
#include "cirrus.h"
#include "cpu.h"
#include "gfx.h"
#include "gpu.h"
#include "via.h"
#include "radeon.h"
#include "vga.h"

static unsigned int pixel_bytes(unsigned int bpp)
{
	if (bpp == 16)
		return 2;
	if (bpp == 24)
		return 3;
	return 4;
}

/* Fill `dwords` with `value`; SSE2 for anything worth the call. */
static void fill_dwords(unsigned int *p, unsigned int value, unsigned int dwords)
{
	unsigned int i;

	if (dwords == 0)
		return;
	if (dwords >= 8 && cpu_has_sse2()) {
		vga_fb_fill_row_sse2(p, value, dwords);
		return;
	}
	for (i = 0; i < dwords; i++)
		p[i] = value;
}

/* Solid fill of the target. */
static void software_fill(unsigned int x, unsigned int y, unsigned int w,
			  unsigned int h, unsigned int rgb)
{
	struct surface *t = vga_target();
	unsigned int r = (rgb >> 16) & 0xFF;
	unsigned int g = (rgb >> 8) & 0xFF;
	unsigned int b = rgb & 0xFF;
	unsigned int row, x1, y1;

	if (!t || !t->px || w == 0 || h == 0)
		return;
	if (x >= t->w || y >= t->h)
		return;
	x1 = x + w;
	y1 = y + h;
	if (x1 > t->w)
		x1 = t->w;
	if (y1 > t->h)
		y1 = t->h;

	if (t->bpp == 16) {
		unsigned short val = (unsigned short)(((r >> 3) << 11) |
					((g >> 2) << 5) | (b >> 3));
		unsigned int val32 = (unsigned int)val | ((unsigned int)val << 16);
		for (row = y; row < y1; row++) {
			unsigned int *p = (unsigned int *)(t->px +
					(unsigned long)row * t->pitch + x * 2);
			unsigned int px = x1 - x;
			fill_dwords(p, val32, px / 2);
			if (px & 1)
				((unsigned short *)p)[px - 1] = val;
		}
	} else if (t->bpp == 24) {
		for (row = y; row < y1; row++) {
			unsigned char *p = t->px + (unsigned long)row * t->pitch + x * 3;
			unsigned int xx;
			for (xx = x; xx < x1; xx++) {
				p[0] = (unsigned char)b;
				p[1] = (unsigned char)g;
				p[2] = (unsigned char)r;
				p += 3;
			}
		}
	} else {
		unsigned int val = ((unsigned int)t->alpha << 24) |
				   (r << 16) | (g << 8) | b;
		unsigned int dwords = x1 - x;

		/* Long rows are bigger than the cache: normal stores would
		 * read every line in (RFO) before overwriting it.  Stream
		 * them instead and order once at the end. */
		if (dwords >= 32 && cpu_has_sse2()) {
			for (row = y; row < y1; row++)
				vga_fb_fill_row_nt((unsigned int *)(t->px +
					(unsigned long)row * t->pitch + x * 4),
					val, dwords);
			__asm__ volatile ("sfence" ::: "memory");
		} else {
			for (row = y; row < y1; row++) {
				unsigned int *p = (unsigned int *)(t->px +
						(unsigned long)row * t->pitch + x * 4);
				fill_dwords(p, val, dwords);
			}
		}
	}
	vga_target_damage(x, y, x1 - x, y1 - y);
}

/* Overlap-safe row copy (dword when aligned, bytes otherwise). */
static void row_move(unsigned char *dst, const unsigned char *src, unsigned int n)
{
	if (dst == src || n == 0)
		return;

	if ((((unsigned long)dst | (unsigned long)src) & 3) == 0) {
		unsigned int words = n >> 2;
		unsigned int i;
		unsigned int *dw = (unsigned int *)dst;
		const unsigned int *sw = (const unsigned int *)src;

		if (dst < src) {
			for (i = 0; i < words; i++)
				dw[i] = sw[i];
			for (i = words << 2; i < n; i++)
				dst[i] = src[i];
		} else {
			/* Overlapping move down: back to front. */
			for (i = n; i > (words << 2); i--)
				dst[i - 1] = src[i - 1];
			for (i = words; i-- > 0; )
				dw[i] = sw[i];
		}
		return;
	}

	if (dst < src) {
		unsigned int i;
		for (i = 0; i < n; i++)
			dst[i] = src[i];
	} else {
		while (n--)
			dst[n] = src[n];
	}
}

/* Rectangle copy inside the target (a window move). */
static void software_copy(unsigned int dx, unsigned int dy, unsigned int sx,
			  unsigned int sy, unsigned int w, unsigned int h)
{
	struct surface *t = vga_target();
	unsigned int pb, row_bytes, r;

	if (!t || !t->px || w == 0 || h == 0)
		return;
	pb = pixel_bytes(t->bpp);
	if (dx >= t->w || dy >= t->h || sx >= t->w || sy >= t->h)
		return;
	if (w > t->w - dx) w = t->w - dx;
	if (w > t->w - sx) w = t->w - sx;
	if (h > t->h - dy) h = t->h - dy;
	if (h > t->h - sy) h = t->h - sy;
	if (w == 0 || h == 0)
		return;
	row_bytes = w * pb;

	if (dy > sy || (dy == sy && dx > sx)) {
		for (r = h; r-- > 0; )
			row_move(t->px + (unsigned long)(dy + r) * t->pitch + dx * pb,
				 t->px + (unsigned long)(sy + r) * t->pitch + sx * pb,
				 row_bytes);
	} else {
		for (r = 0; r < h; r++)
			row_move(t->px + (unsigned long)(dy + r) * t->pitch + dx * pb,
				 t->px + (unsigned long)(sy + r) * t->pitch + sx * pb,
				 row_bytes);
	}
	vga_target_damage(dx, dy, w, h);
}

/* Blend an ARGB8888 source onto the target (uniform alpha, 32 bpp only).
 * The source alpha byte is the per-pixel coverage; `alpha` scales it. */
static void software_blend(unsigned int x, unsigned int y, unsigned int w,
			   unsigned int h, const struct surface *src,
			   unsigned int sx, unsigned int sy, unsigned int alpha)
{
	struct surface *t = vga_target();
	unsigned int row, col;

	if (!t || !t->px || !src || !src->px)
		return;
	if (t->bpp != 32 || src->bpp != 32 || w == 0 || h == 0)
		return;
	if (x >= t->w || y >= t->h || sx >= src->w || sy >= src->h)
		return;
	if (w > t->w - x) w = t->w - x;
	if (w > src->w - sx) w = src->w - sx;
	if (h > t->h - y) h = t->h - y;
	if (h > src->h - sy) h = src->h - sy;
	if (w == 0 || h == 0)
		return;

	for (row = 0; row < h; row++) {
		unsigned int *d = (unsigned int *)(t->px +
				(unsigned long)(y + row) * t->pitch + x * 4);
		const unsigned int *s = (const unsigned int *)(src->px +
				(unsigned long)(sy + row) * src->pitch + sx * 4);
		for (col = 0; col < w; col++) {
			unsigned int sv = s[col];
			unsigned int a = (sv >> 24) & 0xFF;
			unsigned int dv = d[col];
			unsigned int ia;

			if (alpha != 255)
				a = (a * alpha) / 255;
			if (a == 0)
				continue;
			if (a == 255) {
				d[col] = sv & 0x00FFFFFFu;
				continue;
			}
			ia = 255 - a;
			d[col] = ((((((sv >> 16) & 0xFF) * a + ((dv >> 16) & 0xFF) * ia) / 255) & 0xFF) << 16) |
				 ((((((sv >> 8) & 0xFF) * a + ((dv >> 8) & 0xFF) * ia) / 255) & 0xFF) << 8) |
				  ((((sv & 0xFF) * a + (dv & 0xFF) * ia) / 255) & 0xFF);
		}
	}
	vga_target_damage(x, y, w, h);
}

static void software_canvas(const struct gfx_canvas *c, unsigned int x,
			    unsigned int y, unsigned int cx, unsigned int cy,
			    unsigned int cw, unsigned int ch)
{
	gfx_blit_clip(c, x, y, cx, cy, cw, ch);
}

static void software_present(unsigned int max_bytes)
{
	vga_present_shadow(max_bytes);
}

static void software_flip(void)
{
	/* Single-buffered: present() already pushed the damage to VRAM. */
}

const struct blit_ops blit_software = {
	"software",
	0,
	software_fill,
	software_copy,
	software_blend,
	software_canvas,
	software_present,
	software_flip,
};

const struct blit_ops *blit = &blit_software;

static const struct blit_hw *hw;
unsigned int blit_hw_done;

/* Generic hardware wrappers: they only use the engine on VRAM targets and
 * fall back to software per operation/target. */
static int rect_clip(const struct surface *t, unsigned int *x,
		     unsigned int *y, unsigned int *w, unsigned int *h)
{
	if (!t || !t->px)
		return 0;
	if (*x >= t->w || *y >= t->h)
		return 0;
	if (*w > t->w - *x)
		*w = t->w - *x;
	if (*h > t->h - *y)
		*h = t->h - *y;
	return *w != 0 && *h != 0;
}

static void hw_fill(unsigned int x, unsigned int y, unsigned int w,
		    unsigned int h, unsigned int rgb)
{
	struct surface *t = vga_target();
	unsigned int cx = x, cy = y, cw = w, ch = h;

	if (t && t->vram && (blit->caps & BLIT_CAP_VRAM_FILL) &&
	    rect_clip(t, &cx, &cy, &cw, &ch)) {
		if (hw->fill_surface(t, cx, cy, cw, ch, rgb) == 0) {
			blit_hw_done++;
			vga_target_damage(cx, cy, cw, ch);
			return;
		}
	}
	blit_software.fill(x, y, w, h, rgb);
}

static void hw_copy(unsigned int dx, unsigned int dy, unsigned int sx,
		    unsigned int sy, unsigned int w, unsigned int h)
{
	struct surface *t = vga_target();
	unsigned int cw = w, ch = h;

	if (t && t->vram && (blit->caps & BLIT_CAP_VRAM_COPY) &&
	    dx < t->w && dy < t->h && sx < t->w && sy < t->h) {
		if (cw > t->w - dx) cw = t->w - dx;
		if (cw > t->w - sx) cw = t->w - sx;
		if (ch > t->h - dy) ch = t->h - dy;
		if (ch > t->h - sy) ch = t->h - sy;
		if (cw && ch && hw->copy_rect(t, dx, dy, t, sx, sy, cw, ch) == 0) {
			blit_hw_done++;
			vga_target_damage(dx, dy, cw, ch);
			return;
		}
	}
	blit_software.copy(dx, dy, sx, sy, w, h);
}

static void hw_blend(unsigned int x, unsigned int y, unsigned int w,
		     unsigned int h, const struct surface *src,
		     unsigned int sx, unsigned int sy, unsigned int alpha)
{
	blit_software.blend(x, y, w, h, src, sx, sy, alpha);
}

static void hw_canvas(const struct gfx_canvas *c, unsigned int x,
		      unsigned int y, unsigned int cx, unsigned int cy,
		      unsigned int cw, unsigned int ch)
{
	blit_software.canvas(c, x, y, cx, cy, cw, ch);
}

static void hw_present(unsigned int max_bytes)
{
	blit_software.present(max_bytes);
}

static void hw_flip(void)
{
	blit_software.flip();
}

static struct blit_ops blit_hw_ops = {
	"hw", 0, hw_fill, hw_copy, hw_blend, hw_canvas, hw_present, hw_flip,
};

/* Pick the active backend once the GPU probe and shadow setup have run.
 * Software stays the default and the fallback on every machine. */
void blit_init(void)
{
	const struct blit_hw *h = 0;

	if (gpu_vendor() == GPU_VENDOR_CIRRUS && cirrus_available())
		h = cirrus_blit_hw();
	else if (gpu_vendor() == GPU_VENDOR_VIA)
		h = via_blit_hw();
	else if (gpu_vendor() == GPU_VENDOR_ATI)
		h = radeon_blit_hw();
	hw = h;
	if (h) {
		blit_hw_ops.name = h->name;
		blit_hw_ops.caps = h->caps;
		blit = &blit_hw_ops;
	} else {
		blit = &blit_software;
	}
}

void blit_select_software(void)
{
	hw = 0;
	blit = &blit_software;
}


int blit_screen_fill(int x, int y, unsigned int w, unsigned int h,
		     unsigned int rgb)
{
	struct surface *s = vga_wm_surface();
	int x1, y1;

	if (!hw || !s || !s->px || !s->vram ||
	    !(blit->caps & BLIT_CAP_VRAM_FILL) || w == 0 || h == 0)
		return -1;
	if (x < 0) { w -= (unsigned int)(-x); x = 0; }
	if (y < 0) { h -= (unsigned int)(-y); y = 0; }
	if (x >= (int)s->w || y >= (int)s->h)
		return 0;
	x1 = x + (int)w;
	y1 = y + (int)h;
	if (x1 > (int)s->w) x1 = (int)s->w;
	if (y1 > (int)s->h) y1 = (int)s->h;
	if (x1 <= x || y1 <= y)
		return 0;
	if (hw->fill_surface(s, (unsigned int)x, (unsigned int)y,
			     (unsigned int)(x1 - x), (unsigned int)(y1 - y),
			     rgb) != 0)
		return -1;
	blit_hw_done++;
	return 0;
}

int blit_screen_copy(int dx, int dy, int sx, int sy,
		     unsigned int w, unsigned int h)
{
	struct surface *s = vga_wm_surface();
	unsigned int cw = w, ch = h;

	if (!hw || !s || !s->px || !s->vram ||
	    !(blit->caps & BLIT_CAP_VRAM_COPY) || w == 0 || h == 0)
		return -1;
	if (dx < 0 || dy < 0 || sx < 0 || sy < 0 ||
	    dx >= (int)s->w || dy >= (int)s->h ||
	    sx >= (int)s->w || sy >= (int)s->h)
		return -1;
	if (cw > (unsigned int)((int)s->w - dx)) cw = (unsigned int)((int)s->w - dx);
	if (cw > (unsigned int)((int)s->w - sx)) cw = (unsigned int)((int)s->w - sx);
	if (ch > (unsigned int)((int)s->h - dy)) ch = (unsigned int)((int)s->h - dy);
	if (ch > (unsigned int)((int)s->h - sy)) ch = (unsigned int)((int)s->h - sy);
	if (!cw || !ch ||
	    hw->copy_rect(s, (unsigned int)dx, (unsigned int)dy,
			  s, (unsigned int)sx, (unsigned int)sy, cw, ch) != 0)
		return -1;
	blit_hw_done++;
	return 0;
}

int blit_present_rect(int x, int y, unsigned int w, unsigned int h)
{
	struct surface *disp = vga_screen_surface();
	struct surface *draw = vga_wm_surface();
	unsigned int pb, row, n;

	if (!draw || !disp || !draw->px || !disp->px || !draw->vram ||
	    !disp->vram || x < 0 || y < 0 || w == 0 || h == 0)
		return -1;
	if ((unsigned int)x >= disp->w || (unsigned int)y >= disp->h)
		return 0;
	if (w > disp->w - (unsigned int)x) w = disp->w - (unsigned int)x;
	if (h > disp->h - (unsigned int)y) h = disp->h - (unsigned int)y;
	if (hw && (blit->caps & BLIT_CAP_VRAM_COPY) &&
	    hw->copy_rect(disp, (unsigned int)x, (unsigned int)y,
			  draw, (unsigned int)x, (unsigned int)y, w, h) == 0)
		return 0;
	/* CPU fallback through the two mappings. */
	pb = draw->bpp == 16 ? 2 : draw->bpp == 24 ? 3 : 4;
	n = w * pb;
	for (row = 0; row < h; row++) {
		unsigned char *d = disp->px + (unsigned long)(y + row) * disp->pitch +
				   (unsigned long)x * pb;
		const unsigned char *s = draw->px +
			(unsigned long)(y + row) * draw->pitch +
			(unsigned long)x * pb;
		unsigned int i;
		for (i = 0; i < n; i++)
			d[i] = s[i];
	}
	return 0;
}

int blit_vram_surface(struct surface *s, unsigned int w, unsigned int h,
		      unsigned int bpp)
{
	unsigned int pb, pitch, bytes, off, lfb_off, align;

	if (!s || !hw || !(blit->caps & BLIT_CAP_VRAM_SURFACE) || !w || !h)
		return -1;
	*s = (struct surface){ 0 };
	if (w > 4096 || h > 4096)
		return -1;
	pb = bpp == 16 ? 2 : bpp == 24 ? 3 : bpp == 32 ? 4 : 0;
	if (!pb)
		return -1;
	align = hw->pitch_align ? hw->pitch_align : 8u;
	if (align & (align - 1u))
		return -1;
	pitch = (w * pb + align - 1u) & ~(align - 1u);
	bytes = pitch * h;
	off = hw->vram_alloc(w, h, bpp, pitch, bytes);
	if (!off)
		return -1;
	lfb_off = vga_screen_vram_offset();
	if (off < lfb_off)
		return -1;
	s->px = (unsigned char *)vga_fb_lfb_addr() + (off - lfb_off);
	s->w = w;
	s->h = h;
	s->pitch = pitch;
	s->bpp = bpp;
	s->alpha = 255;
	s->vram = 1;
	s->vram_off = off;
	return 0;
}

void blit_vram_release(struct surface *s)
{
	if (!s)
		return;
	if (s->px && s->vram && hw)
		hw->vram_free(s->vram_off, s->pitch * s->h);
	s->px = 0;
	s->w = s->h = 0;
	s->pitch = 0;
	s->vram = 0;
	s->vram_off = 0;
}

int blit_vram_fill(struct surface *s, unsigned int rgb)
{
	if (!hw || !s || !s->px || !s->vram || !s->w || !s->h ||
	    !(blit->caps & BLIT_CAP_VRAM_FILL))
		return -1;
	if (hw->fill_surface(s, 0, 0, s->w, s->h, rgb) != 0)
		return -1;
	blit_hw_done++;
	return 0;
}

int blit_vram_copy(struct surface *dst, unsigned int dx, unsigned int dy,
		   const struct surface *src, unsigned int sx,
		   unsigned int sy, unsigned int w, unsigned int h)
{
	if (!hw || !dst || !src || !dst->px || !src->px || !dst->vram ||
	    !src->vram || dst->bpp != src->bpp || !w || !h ||
	    !(blit->caps & BLIT_CAP_VRAM_COPY))
		return -1;
	if (dx >= dst->w || dy >= dst->h || sx >= src->w || sy >= src->h)
		return -1;
	if (w > dst->w - dx) w = dst->w - dx;
	if (w > src->w - sx) w = src->w - sx;
	if (h > dst->h - dy) h = dst->h - dy;
	if (h > src->h - sy) h = src->h - sy;
	if (!w || !h ||
	    hw->copy_rect(dst, dx, dy, src, sx, sy, w, h) != 0)
		return -1;
	blit_hw_done++;
	return 0;
}
