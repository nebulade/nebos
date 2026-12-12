/* Hot drawing paths for ngui, built -O2 (ngui.c itself is -Os for the gzip
 * rootfs pack).  This file carries:
 *
 *  - the horizontal fill span: aligned rep stosl/stosw instead of a word
 *    store loop per pixel, with a short-span word loop (a rep has a startup
 *    cost that is not worth it for a one-pixel edge);
 *  - the frame damage comparison: repz cmpsw per row, then a word scan only
 *    in the rows that differ, so ngui can present just the changed
 *    rectangle instead of the whole canvas;
 *  - cached premultiplied app-icon sprites: Files draws the same 44 px grid
 *    icons every frame, so each (icon,size) is resampled once (separable:
 *    horizontal row pass, then a vertical box/lerp pass) and later just
 *    blended.  The direct path in ngui.c stays as the low-memory fallback.
 */
#include "ngui.h"
#include "div255.h"
#include <stdlib.h>
#include <string.h>

/* ---- span fill ---------------------------------------------------------- */

void ngui_fill_span(unsigned short *p, int n, unsigned short color)
{
	if (!p || n <= 0)
		return;
#if defined(__i386__)
	if (n >= 8) {
		unsigned int v = (unsigned int)color |
				 ((unsigned int)color << 16);
		unsigned int words;

		/* rep stosl writes two pixels per iteration; start it on a
		 * 4-byte boundary so no access is split unnecessarily. */
		if ((unsigned long)p & 2u) {
			*p++ = color;
			n--;
		}
		words = (unsigned int)n >> 1;
		if (words) {
			__asm__ volatile ("cld; rep stosl"
					  : "+D"(p), "+c"(words)
					  : "a"(v)
					  : "memory");
			n -= (int)(((unsigned int)n >> 1) * 2u);
		}
		if (n > 0)
			*p = color;
		return;
	}
#endif
	while (n-- > 0)
		*p++ = color;
}

/* ---- frame damage ------------------------------------------------------- */

/* Compare two RGB565 canvases and return the bounding rectangle of the
 * pixels that differ.  Returns 0 when the frames are identical. */
int ngui_diff_rect(const unsigned short *cur, const unsigned short *prev,
		   int w, int h, struct ngui_rect *out)
{
	int y, minx = w, miny = h, maxx = -1, maxy = -1;

	if (!cur || !prev || !out || w <= 0 || h <= 0)
		return 0;
	for (y = 0; y < h; y++) {
		const unsigned short *a = cur + (unsigned long)y * w;
		const unsigned short *b = prev + (unsigned long)y * w;
		int x;

#if defined(__i386__)
		if ((((unsigned long)a | (unsigned long)b) & 3u) == 0 &&
		    w >= 2) {
			const unsigned int *pa = (const unsigned int *)a;
			const unsigned int *pb = (const unsigned int *)b;
			unsigned int n = (unsigned int)w >> 1;
			unsigned char same;

			__asm__ volatile ("cld; repe cmpsl; sete %0"
					  : "=q"(same), "+S"(pa), "+D"(pb),
					    "+c"(n)
					  :
					  : "memory");
			if (!same)
				goto row_differs;
			if ((w & 1) == 0)
				continue;
			if (a[w - 1] == b[w - 1])
				continue;
			goto row_differs;
		}
		{
			const unsigned short *pa = a, *pb = b;
			unsigned int n = (unsigned int)w;
			unsigned char same;

			__asm__ volatile ("cld; repe cmpsw; sete %0"
					  : "=q"(same), "+S"(pa), "+D"(pb),
					    "+c"(n)
					  :
					  : "memory");
			if (same)
				continue;
		}
#else
		if (memcmp(a, b, (size_t)w * 2u) == 0)
			continue;
#endif
row_differs:
		for (x = 0; x < w; x++)
			if (a[x] != b[x])
				break;
		if (x < minx)
			minx = x;
		for (x = w - 1; x >= 0; x--)
			if (a[x] != b[x])
				break;
		if (x > maxx)
			maxx = x;
		if (y < miny)
			miny = y;
		maxy = y;
	}
	if (maxx < 0)
		return 0;
	out->x = minx;
	out->y = miny;
	out->w = maxx - minx + 1;
	out->h = maxy - miny + 1;
	return 1;
}

/* ---- app icon sprite cache --------------------------------------------- */

#define SPRITE_SLOTS 40
#define SPRITE_BUDGET (320u * 1024u)

struct sprite {
	unsigned char *px;         /* premultiplied RGBA, size*size*4 */
	unsigned int size;
	int icon;
	unsigned int stamp;
};

static struct sprite sprites[SPRITE_SLOTS];
static unsigned int sprite_stamp;
static unsigned long sprite_bytes;
/* One horizontal source-row pass, 96 source rows by `size` columns. */
static unsigned char sprite_hpass[APP_ICON_PX * APP_ICON_PX * 4];
/* The bundle stores premultiplied RGB565 + alpha in three bytes; the
 * separable resampler works on expanded RGBA.  Expanded once per missing
 * (icon,size) pair, not kept per icon. */
static unsigned char sprite_src4[APP_ICON_PX * APP_ICON_PX * 4];

static void sprite_expand(unsigned char *dst, const unsigned char *src)
{
	int i;

	for (i = 0; i < APP_ICON_PX * APP_ICON_PX; i++) {
		unsigned int v = (unsigned int)src[i * 3] |
				 ((unsigned int)src[i * 3 + 1] << 8);
		unsigned int r5 = (v >> 11) & 0x1F;
		unsigned int g6 = (v >> 5) & 0x3F;
		unsigned int b5 = v & 0x1F;

		dst[i * 4 + 0] = (unsigned char)((r5 << 3) | (r5 >> 2));
		dst[i * 4 + 1] = (unsigned char)((g6 << 2) | (g6 >> 4));
		dst[i * 4 + 2] = (unsigned char)((b5 << 3) | (b5 >> 2));
		dst[i * 4 + 3] = src[i * 3 + 2];
	}
}

void ngui_sprite_reset(void)
{
	int i;

	for (i = 0; i < SPRITE_SLOTS; i++) {
		free(sprites[i].px);
		sprites[i].px = 0;
		sprites[i].icon = -1;
		sprites[i].size = 0;
		sprites[i].stamp = 0;
	}
	sprite_stamp = 0;
	sprite_bytes = 0;
}

static void sprite_evict(struct sprite *s)
{
	if (!s->px)
		return;
	sprite_bytes -= (unsigned long)s->size * s->size * 4u;
	free(s->px);
	s->px = 0;
	s->icon = -1;
	s->size = 0;
	s->stamp = 0;
}

/* Resample one expanded source icon into `dst` at `size`.  A downscale
 * averages a taps x taps source grid (a 44 px icon aliases badly under point
 * sampling); a magnification lerps between source pixels.  Both passes are
 * separable, so the horizontal work is done once per source row. */
static int sprite_build(unsigned char *dst, const unsigned char *src, int size)
{
	int i, j, step, sx, sy;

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
				int cx = (x0 * den + (x1 - x0) * (2 * t + 1)) >>
					 shift;
				int cy = (y0 * den + (y1 - y0) * (2 * t + 1)) >>
					 shift;

				if (cx >= APP_ICON_PX)
					cx = APP_ICON_PX - 1;
				if (cy >= APP_ICON_PX)
					cy = APP_ICON_PX - 1;
				col[i][t] = cx;
				row[i][t] = cy;
			}
		}
		for (j = 0; j < APP_ICON_PX; j++) {
			const unsigned char *srow = src +
				(unsigned int)j * APP_ICON_PX * 4;
			unsigned char *hrow = sprite_hpass +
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
		for (j = 0; j < size; j++) {
			const unsigned char *rows[4];
			int k, t;

			for (t = 0; t < taps; t++)
				rows[t] = sprite_hpass +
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
		return 1;
	}

	for (j = 0; j < APP_ICON_PX; j++) {
		const unsigned char *srow = src +
			(unsigned int)j * APP_ICON_PX * 4;
		unsigned char *hrow = sprite_hpass +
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
		r0 = sprite_hpass + (unsigned int)y0 * (unsigned int)size * 4;
		r1 = r0 + (unsigned int)size * 4;
		for (i = 0; i < size * 4; i++)
			dst[i] = (unsigned char)((r0[i] * (256 - fy) +
						  r1[i] * fy) >> 8);
		dst += size * 4;
		sy += step;
	}
	return 1;
}

const unsigned char *ngui_sprite_get(enum app_icon icon, int size,
				     const unsigned char *src)
{
	struct sprite *slot = 0;
	unsigned int need;
	int i;

	if (!src || size <= 0 || (unsigned int)icon >= APP_ICON_COUNT)
		return 0;
	if (size > APP_ICON_PX)
		size = APP_ICON_PX;
	for (i = 0; i < SPRITE_SLOTS; i++) {
		if (sprites[i].px && sprites[i].icon == (int)icon &&
		    sprites[i].size == (unsigned int)size) {
			sprites[i].stamp = ++sprite_stamp;
			return sprites[i].px;
		}
	}
	for (i = 0; i < SPRITE_SLOTS; i++) {
		if (!sprites[i].px) {
			slot = &sprites[i];
			break;
		}
		if (!slot || sprites[i].stamp < slot->stamp)
			slot = &sprites[i];
	}
	if (!slot)
		return 0;
	need = (unsigned int)size * (unsigned int)size * 4u;
	if (sprite_bytes + need > SPRITE_BUDGET) {
		/* Evict least-recently-used entries until it fits. */
		while (sprite_bytes + need > SPRITE_BUDGET) {
			struct sprite *old = 0;

			for (i = 0; i < SPRITE_SLOTS; i++) {
				if (!sprites[i].px || &sprites[i] == slot)
					continue;
				if (!old || sprites[i].stamp < old->stamp)
					old = &sprites[i];
			}
			if (!old)
				break;
			sprite_evict(old);
		}
		if (sprite_bytes + need > SPRITE_BUDGET)
			return 0;
	}
	sprite_evict(slot);
	slot->px = (unsigned char *)malloc(need);
	if (!slot->px)
		return 0;
	slot->size = (unsigned int)size;
	slot->icon = (int)icon;
	sprite_expand(sprite_src4, src);
	if (!sprite_build(slot->px, sprite_src4, size)) {
		sprite_evict(slot);
		return 0;
	}
	sprite_bytes += need;
	slot->stamp = ++sprite_stamp;
	return slot->px;
}

/* Blend a premultiplied RGBA sprite into an RGB565 canvas. */
void ngui_blit_sprite(unsigned short *dst, int dw, int dh, int x, int y,
		      const unsigned char *sp, int size,
		      int cx, int cy, int cw, int ch)
{
	int x0, y0, x1, y1, dy;

	if (!dst || !sp || size <= 0)
		return;
	x0 = x;
	y0 = y;
	x1 = x + size;
	y1 = y + size;
	if (x0 < 0)
		x0 = 0;
	if (y0 < 0)
		y0 = 0;
	if (x1 > dw)
		x1 = dw;
	if (y1 > dh)
		y1 = dh;
	if (x0 < cx)
		x0 = cx;
	if (y0 < cy)
		y0 = cy;
	if (x1 > cx + cw)
		x1 = cx + cw;
	if (y1 > cy + ch)
		y1 = cy + ch;
	if (x1 <= x0 || y1 <= y0)
		return;

	for (dy = y0; dy < y1; dy++) {
		const unsigned char *p = sp +
			(unsigned int)(dy - y) * (unsigned int)size * 4 +
			(unsigned int)(x0 - x) * 4;
		unsigned short *d = dst + (unsigned long)dy * dw + x0;
		int dx;

		for (dx = x0; dx < x1; dx++, p += 4, d++) {
			unsigned int a = p[3];
			unsigned int r, g, b;

			if (!a)
				continue;
			if (a == 255) {
				*d = (unsigned short)(((p[0] >> 3) << 11) |
						      ((p[1] >> 2) << 5) |
						      (p[2] >> 3));
				continue;
			}
			r = ((*d >> 11) & 0x1F) << 3;
			g = ((*d >> 5) & 0x3F) << 2;
			b = (*d & 0x1F) << 3;
			r = p[0] + div255(r * (255 - a) + 127);
			g = p[1] + div255(g * (255 - a) + 127);
			b = p[2] + div255(b * (255 - a) + 127);
			if (r > 255)
				r = 255;
			if (g > 255)
				g = 255;
			if (b > 255)
				b = 255;
			*d = (unsigned short)(((r >> 3) << 11) |
					      ((g >> 2) << 5) | (b >> 3));
		}
	}
}
