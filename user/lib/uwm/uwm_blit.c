/* Fast per-pixel paths for the dock and the translucent overlay panels.
 *
 * uwm_lib.c builds -Os (the ring-3 ELF images and the gzip rootfs pack are
 * size-limited), which is poor code for the inner loops.  This object builds
 * -O2 and carries only the hot ones:
 *
 *  - the constant-colour / constant-alpha run blend: a horizontal run of one
 *    colour is a per-channel output table (and, for 16 bpp, two small exact
 *    lookup tables that fit L1) instead of an unpack/div255/pack per channel
 *    and per pixel.  The dock panel, the hover label and the popovers repaint
 *    the same colour over long rows every magnification frame;
 *  - cached premultiplied app-icon sprites: the magnification wave changes
 *    the size of only the icons around the pointer, so every other icon is
 *    resampled once and then just blitted.  The scale itself is separable
 *    (horizontal into a row cache, then the vertical pass): a box average for
 *    the downscales, a two-tap lerp for the magnified sizes, instead of
 *    sampling four source pixels per destination pixel.
 *
 * All heap use falls back to the slow paths in uwm_lib.c when the allocation
 * fails, so a low-memory WM still draws.
 */

#include "uwm_lib.h"
#include "div255.h"
#include <stdlib.h>

unsigned short uwm_rowbuf[UWM_ROW_MAX];
int uwm_slow_vram;

static void row_copy(void *dst, const volatile void *src, unsigned int words,
		     int align_dst)
{
	unsigned char *d = (unsigned char *)dst;
	const unsigned char *s = (const unsigned char *)src;
	unsigned long bus = align_dst ? (unsigned long)d : (unsigned long)s;

	if (!words)
		return;
	/* Make the bus side (the uncached VRAM pointer) 4-byte aligned for the
	 * dword string move; an unaligned RAM side is cheap. */
	if (bus & 3u) {
		*(unsigned short *)d = *(const volatile unsigned short *)s;
		d += 2; s += 2; words--;
	}
	if (words >= 2) {
		unsigned int dw = words >> 1;

		__asm__ volatile ("cld; rep movsl"
				  : "+D"(d), "+S"(s), "+c"(dw)
				  :
				  : "memory");
		words &= 1u;
	}
	if (words)
		*(unsigned short *)d = *(const volatile unsigned short *)s;
}

void uwm_row_load(const struct usurf *s, int x, int y, int w)
{
	const unsigned char *src;

	if (!s || !s->px || w <= 0 || y < 0 || y >= (int)s->h)
		return;
	if (w > UWM_ROW_MAX)
		w = UWM_ROW_MAX;
	src = s->px + (unsigned long)(unsigned int)y * s->pitch +
	      (unsigned int)x * 2u;
	row_copy(uwm_rowbuf, src, (unsigned int)w, 0);
}

void uwm_row_store(struct usurf *s, int x, int y, int w)
{
	unsigned char *dst;

	if (!s || !s->px || w <= 0 || y < 0 || y >= (int)s->h)
		return;
	if (w > UWM_ROW_MAX)
		w = UWM_ROW_MAX;
	dst = s->px + (unsigned long)(unsigned int)y * s->pitch +
	      (unsigned int)x * 2u;
	row_copy(dst, uwm_rowbuf, (unsigned int)w, 1);
}

/* ---- constant-alpha runs ------------------------------------------------ */

/* Output tables for the colour/alpha last seen: the 5/6/5 channels for the
 * 16 bpp surface and the three 8-bit channels for 24/32 bpp.  Every entry is
 * exactly what blend_premul_px() computes for that destination value. */
static unsigned char tbl_r5[32], tbl_g6[64], tbl_b5[32];
static unsigned char tbl_r8[256], tbl_g8[256], tbl_b8[256];
static unsigned int tbl_rgb = 0xFFFFFFFFu, tbl_alpha = 0xFFFFFFFFu;

static void build_tables(unsigned int rgb, unsigned int alpha)
{
	unsigned int r = (rgb >> 16) & 0xFF;
	unsigned int g = (rgb >> 8) & 0xFF;
	unsigned int b = rgb & 0xFF;
	unsigned int pr = div255(r * alpha + 127);
	unsigned int pg = div255(g * alpha + 127);
	unsigned int pb = div255(b * alpha + 127);
	unsigned int i, v;

	for (i = 0; i < 32; i++) {
		v = pr + div255((i << 3) * (255 - alpha) + 127);
		tbl_r5[i] = (unsigned char)((v > 255 ? 255 : v) >> 3);
		v = pb + div255((i << 3) * (255 - alpha) + 127);
		tbl_b5[i] = (unsigned char)((v > 255 ? 255 : v) >> 3);
	}
	for (i = 0; i < 64; i++) {
		v = pg + div255((i << 2) * (255 - alpha) + 127);
		tbl_g6[i] = (unsigned char)((v > 255 ? 255 : v) >> 2);
	}
	for (i = 0; i < 256; i++) {
		v = pr + div255(i * (255 - alpha) + 127);
		tbl_r8[i] = (unsigned char)(v > 255 ? 255 : v);
		v = pg + div255(i * (255 - alpha) + 127);
		tbl_g8[i] = (unsigned char)(v > 255 ? 255 : v);
		v = pb + div255(i * (255 - alpha) + 127);
		tbl_b8[i] = (unsigned char)(v > 255 ? 255 : v);
	}
	tbl_rgb = rgb;
	tbl_alpha = alpha;
}

/* 16 bpp needs the 5/6/5 output for each input value.  The high bits
 * (out_r5 | out_g6) depend only on the input's r5/g6 and the blue output only
 * on its b5, so two exact tables replace the 128 KB full lookup: 8 KB + 32 B
 * stay in L1 even on the 64 KB-cache VIA C3, where a 64 K table would thrash
 * L2 on every panel row.  One slot per distinct colour/alpha that is painted
 * in long runs; the dock's rim and interior take the first two and keep them
 * for the life of the process (a slot is never evicted, a miss falls back to
 * the per-channel tables below). */
#define LUT16_SLOTS 6
struct lut16_slot {
	unsigned int rgb;
	unsigned int alpha;
	unsigned short hi[4096];   /* (out_r5 << 11) | (out_g6 << 5) */
	unsigned char lo[32];      /* out_b5 */
};
static struct lut16_slot lut16[LUT16_SLOTS];
static int lut16_used;

static const struct lut16_slot *lut16_for(unsigned int rgb,
					  unsigned int alpha)
{
	struct lut16_slot *l;
	int i;

	for (i = 0; i < lut16_used; i++)
		if (lut16[i].rgb == rgb && lut16[i].alpha == alpha)
			return &lut16[i];
	if (lut16_used >= LUT16_SLOTS)
		return 0;
	if (tbl_rgb != rgb || tbl_alpha != alpha)
		build_tables(rgb, alpha);
	l = &lut16[lut16_used++];
	l->rgb = rgb;
	l->alpha = alpha;
	for (i = 0; i < 4096; i++)
		l->hi[i] = (unsigned short)(
			((unsigned int)tbl_r5[(i >> 6) & 31] << 11) |
			((unsigned int)tbl_g6[i & 63] << 5));
	for (i = 0; i < 32; i++)
		l->lo[i] = tbl_b5[i];
	return l;
}

void uwm_blend_run_const(struct usurf *s, int x, int y, int w,
			 unsigned int r, unsigned int g, unsigned int b,
			 unsigned int alpha)
{
	unsigned int rgb;
	int i;

	if (!s || !s->px || w <= 0 || y < 0 || y >= (int)s->h || alpha == 0)
		return;
	if (x < 0) {
		w += x;
		x = 0;
	}
	if (x >= (int)s->w)
		return;
	if (x + w > (int)s->w)
		w = (int)s->w - x;
	if (w <= 0)
		return;
	usurf_pixels += (unsigned int)w;
	rgb = (r << 16) | (g << 8) | b;

	if (s->bpp == 16) {
		unsigned short *d;
		int slow = s->slow_vram && w <= UWM_ROW_MAX;

		if (slow) {
			uwm_row_load(s, x, y, w);
			d = uwm_rowbuf;
		} else
			d = (unsigned short *)(s->px +
				(unsigned long)(unsigned int)y * s->pitch) + x;

		if (alpha >= 255) {
			unsigned short v = (unsigned short)(((r >> 3) << 11) |
						((g >> 2) << 5) | (b >> 3));

			for (i = 0; i < w; i++)
				d[i] = v;
			if (slow)
				uwm_row_store(s, x, y, w);
			return;
		}
		if (w >= 8) {
			const struct lut16_slot *l = lut16_for(rgb, alpha);

			if (l) {
				for (i = 0; i < w; i++) {
					unsigned int v = d[i];

					d[i] = (unsigned short)(l->hi[v >> 5] |
								l->lo[v & 31]);
				}
				if (slow)
					uwm_row_store(s, x, y, w);
				return;
			}
		}
		if (tbl_rgb != rgb || tbl_alpha != alpha)
			build_tables(rgb, alpha);
		for (i = 0; i < w; i++) {
			unsigned int v = d[i];

			d[i] = (unsigned short)(
				((unsigned int)tbl_r5[(v >> 11) & 31] << 11) |
				((unsigned int)tbl_g6[(v >> 5) & 63] << 5) |
				tbl_b5[v & 31]);
		}
		if (slow)
			uwm_row_store(s, x, y, w);
		return;
	}

	{
		unsigned int pb = s->bpp / 8;
		unsigned char *p = s->px +
			(unsigned long)(unsigned int)y * s->pitch +
			(unsigned int)x * pb;

		if (alpha >= 255) {
			for (i = 0; i < w; i++) {
				p[0] = (unsigned char)b;
				p[1] = (unsigned char)g;
				p[2] = (unsigned char)r;
				if (pb == 4)
					p[3] = 0xFF;
				p += pb;
			}
			return;
		}
		if (tbl_rgb != rgb || tbl_alpha != alpha)
			build_tables(rgb, alpha);
		for (i = 0; i < w; i++) {
			p[0] = tbl_b8[p[0]];
			p[1] = tbl_g8[p[1]];
			p[2] = tbl_r8[p[2]];
			if (pb == 4)
				p[3] = 0xFF;
			p += pb;
		}
	}
}

/* ---- app icon sprites --------------------------------------------------- */

/* Expanded bundle entries (96x96 premultiplied RGBA), built on first use. */
static unsigned char *icon_rgba[APP_ICON_COUNT];
/* Horizontal pass: 96 source rows x `size` columns of RGBA. */
static unsigned char hpass[APP_ICON_PX * APP_ICON_PX * 4];

static unsigned char *icon_expand(unsigned int icon)
{
	const unsigned char *src;
	unsigned char *e;
	int i;

	if (icon >= APP_ICON_COUNT)
		return 0;
	if (icon_rgba[icon])
		return icon_rgba[icon];
	src = usurf_app_icon_source(icon);
	if (!src)
		return 0;
	e = malloc(APP_ICON_PX * APP_ICON_PX * 4);
	if (!e)
		return 0;
	for (i = 0; i < APP_ICON_PX * APP_ICON_PX; i++) {
		unsigned int v = (unsigned int)src[i * 3] |
				 ((unsigned int)src[i * 3 + 1] << 8);
		unsigned int r5 = (v >> 11) & 0x1F;
		unsigned int g6 = (v >> 5) & 0x3F;
		unsigned int b5 = v & 0x1F;

		e[i * 4 + 0] = (unsigned char)((r5 << 3) | (r5 >> 2));
		e[i * 4 + 1] = (unsigned char)((g6 << 2) | (g6 >> 4));
		e[i * 4 + 2] = (unsigned char)((b5 << 3) | (b5 >> 2));
		e[i * 4 + 3] = src[i * 3 + 2];
	}
	icon_rgba[icon] = e;
	return e;
}

static void sprite_bake_rgb(struct uwm_sprite *sp)
{
	unsigned int i, n = (unsigned int)sp->w * (unsigned int)sp->h;
	const unsigned char *p = sp->px;
	unsigned short *d = sp->rgb;

	if (!d)
		return;
	for (i = 0; i < n; i++, p += 4, d++) {
		if (p[3] == 255)
			*d = (unsigned short)(((p[0] >> 3) << 11) |
					      ((p[1] >> 2) << 5) |
					      (p[2] >> 3));
		else
			*d = 0;
	}
}

int uwm_sprite_build(struct uwm_sprite *sp, enum app_icon icon, int size)
{
	const unsigned char *src;
	unsigned char *dst;
	unsigned int need;
	int i, j, step, sx, sy;

	if (!sp || size <= 0 || (unsigned int)icon >= APP_ICON_COUNT)
		return 0;
	if (size > APP_ICON_PX)
		size = APP_ICON_PX;
	if (sp->px && sp->icon == (int)icon && sp->w == (unsigned int)size)
		return 1;
	src = icon_expand((unsigned int)icon);
	if (!src)
		return 0;
	need = (unsigned int)size * (unsigned int)size;
	if (need > sp->cap) {
		unsigned char *n = realloc(sp->px, need * 4);

		if (!n) {
			free(sp->px);
			sp->px = 0;
			free(sp->rgb);
			sp->rgb = 0;
			sp->cap = 0;
			sp->w = sp->h = 0;
			sp->icon = -1;
			return 0;
		}
		sp->px = n;
		if (uwm_slow_vram) {
			unsigned short *r = (unsigned short *)realloc(sp->rgb,
								      need * 2);

			if (!r) {
				free(sp->px);
				sp->px = 0;
				free(sp->rgb);
				sp->rgb = 0;
				sp->cap = 0;
				sp->w = sp->h = 0;
				sp->icon = -1;
				return 0;
			}
			sp->rgb = r;
		}
		sp->cap = need;
	} else if (uwm_slow_vram && !sp->rgb) {
		sp->rgb = (unsigned short *)malloc(need * 2);
		if (!sp->rgb) {
			free(sp->px);
			sp->px = 0;
			sp->cap = 0;
			sp->w = sp->h = 0;
			sp->icon = -1;
			return 0;
		}
	}

	/* Two separable passes, matching the reference path in
	 * usurf_app_icon(): a small downscale averages a taps x taps grid
	 * (the 48 px dock base has fine detail and aliases badly under point
	 * sampling), a magnification bilinearly samples the source centre.
	 * Pass 1 scales every source row horizontally into the row cache. */
	step = (APP_ICON_PX * 256) / size;
	if (size * 2 <= APP_ICON_PX) {
		int taps = APP_ICON_PX >= size * 4 ? 4 : 2;
		int den = taps * 2;
		int shift = taps == 4 ? 3 : 2;
		int half = taps / 2;
		int col[APP_ICON_PX][4];
		int row[APP_ICON_PX][4];

		for (i = 0; i < size; i++) {
			int x0 = i * APP_ICON_PX / size;
			int x1 = ((i + 1) * APP_ICON_PX + size - 1) / size;
			int y0 = x0, y1 = x1;
			int t;

			for (t = 0; t < 4; t++) {
				int sx = (x0 * den + (x1 - x0) * (2 * t + 1)) >>
					 shift;
				int sy = (y0 * den + (y1 - y0) * (2 * t + 1)) >>
					 shift;

				if (sx >= APP_ICON_PX)
					sx = APP_ICON_PX - 1;
				if (sy >= APP_ICON_PX)
					sy = APP_ICON_PX - 1;
				col[i][t] = sx;
				row[i][t] = sy;
			}
		}
		for (j = 0; j < APP_ICON_PX; j++) {
			const unsigned char *srow = src +
				(unsigned int)j * APP_ICON_PX * 4;
			unsigned char *hrow = hpass +
				(unsigned int)j * (unsigned int)size * 4;

			for (i = 0; i < size; i++) {
				unsigned int sum[4] = { 0, 0, 0, 0 };
				int t, k;

				for (t = 0; t < taps; t++) {
					const unsigned char *p =
						srow + (unsigned int)col[i][t] * 4;

					for (k = 0; k < 4; k++)
						sum[k] += p[k];
				}
				for (k = 0; k < 4; k++)
					hrow[i * 4 + k] = (unsigned char)
						((sum[k] + (unsigned int)half) >>
						 (taps == 4 ? 2 : 1));
			}
		}
		dst = sp->px;
		for (j = 0; j < size; j++) {
			const unsigned char *rows[4];
			int k, t;

			for (t = 0; t < taps; t++)
				rows[t] = hpass +
					(unsigned int)row[j][t] *
					(unsigned int)size * 4;
			for (k = 0; k < size * 4; k++) {
				unsigned int sum = 0;

				for (t = 0; t < taps; t++)
					sum += rows[t][k];
				dst[k] = (unsigned char)((sum +
							  (unsigned int)half) >>
							 (taps == 4 ? 2 : 1));
			}
			dst += size * 4;
		}

		sp->w = sp->h = (unsigned short)size;
		sp->icon = (int)icon;
		sprite_bake_rgb(sp);
		return 1;
	}

	for (j = 0; j < APP_ICON_PX; j++) {
		const unsigned char *srow = src +
			(unsigned int)j * APP_ICON_PX * 4;
		unsigned char *hrow = hpass +
			(unsigned int)j * (unsigned int)size * 4;

		sx = step / 2 - 128;
		for (i = 0; i < size; i++) {
			int x0 = sx >> 8;
			int fx = sx & 255;
			int k;

			if (x0 < 0) {
				x0 = 0;
				fx = 0;
			} else if (x0 >= APP_ICON_PX - 1) {
				x0 = APP_ICON_PX - 2;
				fx = 255;
			}
			for (k = 0; k < 4; k++)
				hrow[i * 4 + k] = (unsigned char)
					((srow[x0 * 4 + k] * (256 - fx) +
					  srow[(x0 + 1) * 4 + k] * fx) >> 8);
			sx += step;
		}
	}

	/* Pass 2: lerp two cached rows per destination row. */
	dst = sp->px;
	sy = step / 2 - 128;
	for (j = 0; j < size; j++) {
		int y0 = sy >> 8;
		int fy = sy & 255;
		const unsigned char *r0, *r1;

		if (y0 < 0) {
			y0 = 0;
			fy = 0;
		} else if (y0 >= APP_ICON_PX - 1) {
			y0 = APP_ICON_PX - 2;
			fy = 255;
		}
		r0 = hpass + (unsigned int)y0 * (unsigned int)size * 4;
		r1 = r0 + (unsigned int)size * 4;
		for (i = 0; i < size * 4; i++)
			dst[i] = (unsigned char)((r0[i] * (256 - fy) +
						  r1[i] * fy) >> 8);
		dst += size * 4;
		sy += step;
	}

	sp->w = sp->h = (unsigned short)size;
	sp->icon = (int)icon;
	sprite_bake_rgb(sp);
	return 1;
}

/* Slow uncached-VRAM sprite blit: write fully opaque runs straight from the
 * baked RGB565 image (no destination read), and load/blend/store only the
 * antialiased edge runs. */
static void sprite_blit_slow16(struct usurf *s, const struct uwm_sprite *sp,
			       int x, int y, int x0, int y0, int x1, int y1)
{
	int dy;

	for (dy = y0; dy < y1; dy++) {
		unsigned int sofs = (unsigned int)(dy - y) * sp->w +
				    (unsigned int)(x0 - x);
		const unsigned char *p = sp->px + (unsigned long)sofs * 4u;
		const unsigned short *rgb = sp->rgb + sofs;
		unsigned short *drow = (unsigned short *)(s->px +
					 (unsigned long)(unsigned int)dy * s->pitch);
		int col = x0;

		while (col < x1) {
			int start;

			while (col < x1 && p[3] == 0) {
				col++;
				p += 4;
				rgb++;
			}
			if (col >= x1)
				break;
			start = col;
			if (p[3] == 255) {
				const unsigned short *src = rgb;
				unsigned int n;

				while (col < x1 && p[3] == 255) {
					col++;
					p += 4;
					rgb++;
				}
				n = (unsigned int)(col - start);
				usurf_pixels += n;
				row_copy(drow + start, src, n, 1);
			} else {
				const unsigned char *pp = p;
				unsigned short *d = uwm_rowbuf;
				unsigned int n, k;

				while (col < x1 && p[3] != 0 && p[3] != 255) {
					col++;
					p += 4;
					rgb++;
				}
				n = (unsigned int)(col - start);
				row_copy(uwm_rowbuf, drow + start, n, 0);
				for (k = 0; k < n; k++, pp += 4, d++) {
					unsigned int a = pp[3];
					unsigned int sr = ((*d >> 11) & 0x1F) << 3;
					unsigned int sg = ((*d >> 5) & 0x3F) << 2;
					unsigned int sb = (*d & 0x1F) << 3;

					usurf_pixels++;
					sr = pp[0] + div255(sr * (255 - a) + 127);
					sg = pp[1] + div255(sg * (255 - a) + 127);
					sb = pp[2] + div255(sb * (255 - a) + 127);
					if (sr > 255) sr = 255;
					if (sg > 255) sg = 255;
					if (sb > 255) sb = 255;
					*d = (unsigned short)(((sr >> 3) << 11) |
							      ((sg >> 2) << 5) |
							      (sb >> 3));
				}
				row_copy(drow + start, uwm_rowbuf, n, 1);
			}
		}
	}
}

void uwm_sprite_blit(struct usurf *s, const struct uwm_sprite *sp, int x, int y)
{
	int x0, y0, x1, y1, dx, dy;

	if (!s || !s->px || !sp || !sp->px || !sp->w || !sp->h)
		return;
	x0 = x;
	y0 = y;
	x1 = x + (int)sp->w;
	y1 = y + (int)sp->h;
	if (x0 < 0) x0 = 0;
	if (y0 < 0) y0 = 0;
	if (x1 > (int)s->w) x1 = (int)s->w;
	if (y1 > (int)s->h) y1 = (int)s->h;
	if (x1 <= x0 || y1 <= y0)
		return;
	if (s->bpp == 16 && s->slow_vram && sp->rgb) {
		sprite_blit_slow16(s, sp, x, y, x0, y0, x1, y1);
		return;
	}

	for (dy = y0; dy < y1; dy++) {
		const unsigned char *p = sp->px +
			(unsigned int)(dy - y) * (unsigned int)sp->w * 4 +
			(unsigned int)(x0 - x) * 4;
		unsigned char *row = s->px +
			(unsigned long)(unsigned int)dy * s->pitch;

		if (s->bpp == 16) {
			int slow = s->slow_vram && (x1 - x0) <= UWM_ROW_MAX;
			unsigned short *d;

			if (slow) {
				uwm_row_load(s, x0, dy, x1 - x0);
				d = uwm_rowbuf;
			} else
				d = (unsigned short *)row + x0;

			for (dx = x0; dx < x1; dx++, p += 4, d++) {
				unsigned int a = p[3];
				unsigned int sr, sg, sb;

				if (!a)
					continue;
				usurf_pixels++;
				if (a == 255) {
					*d = (unsigned short)(
						((p[0] >> 3) << 11) |
						((p[1] >> 2) << 5) |
						(p[2] >> 3));
					continue;
				}
				sr = ((*d >> 11) & 0x1F) << 3;
				sg = ((*d >> 5) & 0x3F) << 2;
				sb = (*d & 0x1F) << 3;
				sr = p[0] + div255(sr * (255 - a) + 127);
				sg = p[1] + div255(sg * (255 - a) + 127);
				sb = p[2] + div255(sb * (255 - a) + 127);
				if (sr > 255)
					sr = 255;
				if (sg > 255)
					sg = 255;
				if (sb > 255)
					sb = 255;
				*d = (unsigned short)(((sr >> 3) << 11) |
						      ((sg >> 2) << 5) |
						      (sb >> 3));
			}
			if (slow)
				uwm_row_store(s, x0, dy, x1 - x0);
		} else {
			unsigned int pb = s->bpp / 8;
			unsigned char *q = row + (unsigned int)x0 * pb;

			for (dx = x0; dx < x1; dx++, p += 4, q += pb) {
				unsigned int a = p[3];
				unsigned int sr, sg, sb;

				if (!a)
					continue;
				usurf_pixels++;
				if (a == 255) {
					q[0] = p[2];
					q[1] = p[1];
					q[2] = p[0];
					if (pb == 4)
						q[3] = 0xFF;
					continue;
				}
				sr = p[0] + div255(q[2] * (255 - a) + 127);
				sg = p[1] + div255(q[1] * (255 - a) + 127);
				sb = p[2] + div255(q[0] * (255 - a) + 127);
				if (sr > 255)
					sr = 255;
				if (sg > 255)
					sg = 255;
				if (sb > 255)
					sb = 255;
				q[0] = (unsigned char)sb;
				q[1] = (unsigned char)sg;
				q[2] = (unsigned char)sr;
				if (pb == 4)
					q[3] = 0xFF;
			}
		}
	}
}
