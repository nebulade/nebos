/* Alpha-blended glyph blitters.  Separate from the rasterizer so ngui
 * (RGB565 canvas) and uwm_lib (16/24/32-bit shadow) share the same math.
 *
 * The glyph box is intersected with the canvas and the caller's clip once;
 * the inner loop then has no coordinate tests and no per-pixel multiply for
 * the row offset, which was most of the cost on a slow CPU. */
#include "ufont.h"
#include "div255.h"

int ufont_blit_rgb565(unsigned short *px, int w, int h,
		      int x, int baseline, const struct ufont_glyph *g,
		      unsigned short color,
		      int cx, int cy, int cw, int ch)
{
	int gx, gy, x0, x1, y0, y1, row;
	int fr, fg, fb, touched = 0;

	if (!px || !g || !g->mask || w <= 0 || h <= 0)
		return 0;
	gx = x + g->xoff;
	gy = baseline + g->yoff;
	x0 = gx;
	if (x0 < 0)
		x0 = 0;
	if (x0 < cx)
		x0 = cx;
	x1 = gx + (int)g->w;
	if (x1 > w)
		x1 = w;
	if (x1 > cx + cw)
		x1 = cx + cw;
	y0 = gy;
	if (y0 < 0)
		y0 = 0;
	if (y0 < cy)
		y0 = cy;
	y1 = gy + (int)g->h;
	if (y1 > h)
		y1 = h;
	if (y1 > cy + ch)
		y1 = cy + ch;
	if (x1 <= x0 || y1 <= y0)
		return 0;

	fr = (color >> 11) & 0x1F;
	fg = (color >> 5) & 0x3F;
	fb = color & 0x1F;
	for (row = y0; row < y1; row++) {
		const unsigned char *m = g->mask +
			(unsigned int)(row - gy) * g->w + (x0 - gx);
		unsigned short *d = px + row * w + x0;
		int n = x1 - x0, i;

		for (i = 0; i < n; i++) {
			unsigned int a = m[i];
			unsigned int dst, dr, dg, db;

			if (!a)
				continue;
			if (a >= 255) {
				d[i] = color;
				touched++;
				continue;
			}
			dst = d[i];
			dr = (dst >> 11) & 0x1F;
			dg = (dst >> 5) & 0x3F;
			db = dst & 0x1F;
			dr = div255((unsigned int)fr * a + dr * (255 - a) + 127);
			dg = div255((unsigned int)fg * a + dg * (255 - a) + 127);
			db = div255((unsigned int)fb * a + db * (255 - a) + 127);
			d[i] = (unsigned short)((dr << 11) | (dg << 5) | db);
			touched++;
		}
	}
	return touched;
}

int ufont_blit_rgb(void *pxv, int w, int h, int pitch, int bpp,
		   int x, int baseline, const struct ufont_glyph *g,
		   unsigned int rgb,
		   int cx, int cy, int cw, int ch)
{
	unsigned char *px = (unsigned char *)pxv;
	unsigned int fr = (rgb >> 16) & 0xFF;
	unsigned int fg = (rgb >> 8) & 0xFF;
	unsigned int fb = rgb & 0xFF;
	int gx, gy, x0, x1, y0, y1, row, touched = 0;

	if (!px || !g || !g->mask || w <= 0 || h <= 0)
		return 0;
	gx = x + g->xoff;
	gy = baseline + g->yoff;
	x0 = gx;
	if (x0 < 0)
		x0 = 0;
	if (x0 < cx)
		x0 = cx;
	x1 = gx + (int)g->w;
	if (x1 > w)
		x1 = w;
	if (x1 > cx + cw)
		x1 = cx + cw;
	y0 = gy;
	if (y0 < 0)
		y0 = 0;
	if (y0 < cy)
		y0 = cy;
	y1 = gy + (int)g->h;
	if (y1 > h)
		y1 = h;
	if (y1 > cy + ch)
		y1 = cy + ch;
	if (x1 <= x0 || y1 <= y0)
		return 0;

	if (bpp == 16) {
		for (row = y0; row < y1; row++) {
			const unsigned char *m = g->mask +
				(unsigned int)(row - gy) * g->w + (x0 - gx);
			unsigned short *d = (unsigned short *)(px +
				(unsigned long)row * (unsigned int)pitch) + x0;
			int n = x1 - x0, i;

			for (i = 0; i < n; i++) {
				unsigned int a = m[i];
				unsigned int dst, dr, dg, db;

				if (!a)
					continue;
				dst = d[i];
				dr = (dst >> 11) & 0x1F;
				dg = (dst >> 5) & 0x3F;
				db = dst & 0x1F;
				dr = div255((fr >> 3) * a +
					    dr * (255 - a) + 127);
				dg = div255((fg >> 2) * a +
					    dg * (255 - a) + 127);
				db = div255((fb >> 3) * a +
					    db * (255 - a) + 127);
				d[i] = (unsigned short)((dr << 11) |
							(dg << 5) | db);
				touched++;
			}
		}
		return touched;
	}

	for (row = y0; row < y1; row++) {
		const unsigned char *m = g->mask +
			(unsigned int)(row - gy) * g->w + (x0 - gx);
		unsigned char *line = px +
			(unsigned long)row * (unsigned int)pitch;
		unsigned char *d = line + (unsigned int)x0 * (bpp / 8);
		int n = x1 - x0, i;

		for (i = 0; i < n; i++, d += bpp / 8) {
			unsigned int a = m[i];

			if (!a)
				continue;
			if (a >= 255) {
				d[0] = (unsigned char)fb;
				d[1] = (unsigned char)fg;
				d[2] = (unsigned char)fr;
			} else {
				d[0] = (unsigned char)div255(fb * a +
					d[0] * (255 - a) + 127);
				d[1] = (unsigned char)div255(fg * a +
					d[1] * (255 - a) + 127);
				d[2] = (unsigned char)div255(fr * a +
					d[2] * (255 - a) + 127);
			}
			if (bpp == 32)
				d[3] = 0xFF;
			touched++;
		}
	}
	return touched;
}
