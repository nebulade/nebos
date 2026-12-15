/* Userland drawing primitives for the ring-3 WM.  Mirrors the kernel's
 * fbtext/gfx byte order so the mapped shadow matches the kernel console. */

#include "uwm_lib.h"
#include "div255.h"
#include "ucmd_lib.h"
#include "font_8x16.h"
#include "ufont.h"

#define FONT_H 16

static const unsigned char pal_r[16] = {
	0, 0, 0, 0, 170, 170, 170, 170, 85, 85, 85, 85, 255, 255, 255, 255
};
static const unsigned char pal_g[16] = {
	0, 0, 0, 170, 0, 0, 85, 170, 85, 85, 255, 255, 85, 85, 255, 255
};
static const unsigned char pal_b[16] = {
	0, 0, 170, 0, 170, 170, 0, 170, 85, 255, 85, 255, 85, 255, 85, 255
};

unsigned int usurf_pixels;

void usurf_init(struct usurf *s, void *px, unsigned int w, unsigned int h,
		unsigned int pitch, unsigned int bpp)
{
	s->px = (unsigned char *)px;
	s->w = w;
	s->h = h;
	s->pitch = pitch;
	s->bpp = bpp;
	s->font = 0;
	s->font_px = 16;
	s->gpu = 0;
	s->slow_vram = 0;
}

/* A 1-row cached surface over uwm_rowbuf for staged CPU drawing into VRAM. */
static int usurf_row_slice(struct usurf *row, const struct usurf *s, int w)
{
	if (!s->slow_vram || s->bpp != 16 || w <= 0 || w > UWM_ROW_MAX)
		return 0;
	*row = *s;
	row->px = (unsigned char *)uwm_rowbuf;
	row->w = (unsigned int)w;
	row->h = 1;
	row->pitch = (unsigned int)w * 2u;
	row->gpu = 0;
	row->slow_vram = 0;
	return 1;
}

/* ---- Adwaita icon masks ------------------------------------------------
 * /ramfs/icons/adwaita16.icn (NBICO1, include/icon_abi.h): one 8-bit
 * coverage mask per icon, tinted and blended over the surface.  Loaded once
 * per process into BSS, like ngui's copy, so a page heap reset or a pack
 * swap cannot leave a dangling pointer. */
#define UWM_ICON_PX    16
#define UWM_ICON_BYTES (UWM_ICON_PX * UWM_ICON_PX)

static unsigned char icon_data[sizeof(struct icon_file_hdr) +
			       UWM_ICON_COUNT * UWM_ICON_BYTES + 512];
static int icon_state;          /* 0 untried, 1 loaded, -1 unavailable */
static unsigned int icon_count;

static void icon_load(void)
{
	const struct icon_file_hdr *h = (const struct icon_file_hdr *)icon_data;
	unsigned int max = sizeof(icon_data) - 512, have;
	int n, i;

	icon_state = -1;
	/* The FAT path may write a final partial sector past `max`; the
	 * buffer keeps 512 bytes of slack for it. */
	n = u_syscall3(SYS_READ_FILE, (int)ICON_BUNDLE_PATH, (int)icon_data,
		       (int)max);
	if (n < (int)sizeof(*h))
		return;
	for (i = 0; i < 8; i++)
		if (h->magic[i] != ICON_FILE_MAGIC[i])
			return;
	if (h->size != UWM_ICON_PX)
		return;
	have = ((unsigned int)n - sizeof(*h)) / UWM_ICON_BYTES;
	if (have > h->count)
		have = h->count;
	if (have > UWM_ICON_COUNT)
		have = UWM_ICON_COUNT;
	icon_count = have;
	icon_state = 1;
}

static const unsigned char *icon_mask(unsigned int icon)
{
	if (icon_state == 0)
		icon_load();
	if (icon_state != 1 || icon >= icon_count)
		return 0;
	return icon_data + sizeof(struct icon_file_hdr) +
		icon * UWM_ICON_BYTES;
}

/* Tint a coverage mask with `rgb` and blend it over the canvas, clipped to
 * the rectangle (cx,cy,cw,ch). */
int usurf_icon_clip(struct usurf *s, int x, int y, enum uwm_icon icon,
		    unsigned int rgb, int cx, int cy,
		    unsigned int cw, unsigned int ch)
{
	const unsigned char *m = icon_mask((unsigned int)icon);
	unsigned int sr = (rgb >> 16) & 0xFF;
	unsigned int sg = (rgb >> 8) & 0xFF;
	unsigned int sb = rgb & 0xFF;
	int x1 = cx + (int)cw, y1 = cy + (int)ch;
	int i, j, rx0 = x, rx1 = x + UWM_ICON_PX;
	int stage;

	if (!s || !s->px || !m)
		return 0;
	if (rx0 < cx) rx0 = cx;
	if (rx0 < 0) rx0 = 0;
	if (rx1 > x1) rx1 = x1;
	if (rx1 > (int)s->w) rx1 = (int)s->w;
	stage = rx1 > rx0 && s->slow_vram && s->bpp == 16 &&
		rx1 - rx0 <= UWM_ROW_MAX;
	for (j = 0; j < UWM_ICON_PX; j++) {
		int py = y + j;
		unsigned char *row = 0;
		unsigned short *buf = 0;

		if (py < cy || py >= y1 || py < 0 || py >= (int)s->h)
			continue;
		if (stage) {
			uwm_row_load(s, rx0, py, rx1 - rx0);
			buf = uwm_rowbuf;
		} else {
			row = s->px + (unsigned long)py * s->pitch;
		}
		for (i = 0; i < UWM_ICON_PX; i++) {
			int px = x + i, a = m[j * UWM_ICON_PX + i];
			unsigned int dr, dg, db;

			if (!a || px < cx || px >= x1 ||
			    px < 0 || px >= (int)s->w)
				continue;
			usurf_pixels++;
			if (s->bpp == 16) {
				unsigned short *d = buf ?
					buf + (px - rx0) :
					(unsigned short *)row + px;
				unsigned int v = *d;

				dr = ((v >> 11) & 0x1F) << 3;
				dg = ((v >> 5) & 0x3F) << 2;
				db = (v & 0x1F) << 3;
				dr = div255(dr * (255 - a) + sr * a + 127);
				dg = div255(dg * (255 - a) + sg * a + 127);
				db = div255(db * (255 - a) + sb * a + 127);
				*d = (unsigned short)(((dr >> 3) << 11) |
						      ((dg >> 2) << 5) |
						      (db >> 3));
			} else {
				unsigned char *p = row + px * (s->bpp / 8);

				/* BGR(A) byte order, like put_px(). */
				dr = p[2];
				dg = p[1];
				db = p[0];
				p[0] = (unsigned char)div255(db * (255 - a) +
							sb * a + 127);
				p[1] = (unsigned char)div255(dg * (255 - a) +
							sg * a + 127);
				p[2] = (unsigned char)div255(dr * (255 - a) +
							sr * a + 127);
				if (s->bpp == 32)
					p[3] = 0xFF;
			}
		}
		if (stage)
			uwm_row_store(s, rx0, py, rx1 - rx0);
	}
	return 1;
}

/* The same without clipping, i.e. clipped to the whole canvas. */
int usurf_icon(struct usurf *s, int x, int y, enum uwm_icon icon,
	       unsigned int rgb)
{
	if (!s)
		return 0;
	return usurf_icon_clip(s, x, y, icon, rgb, 0, 0, s->w, s->h);
}

/* ---- Full-colour app icons -------------------------------------------- */
#define UWM_APP_BYTES (APP_ICON_PX * APP_ICON_PX * 3u)

static unsigned char app_icon_data[sizeof(struct app_icon_file_hdr) +
				   APP_ICON_COUNT * UWM_APP_BYTES + 512];
static int app_icon_state;      /* 0 untried, 1 loaded, -1 unavailable */
static unsigned int app_icon_count;

static void app_icon_load(void)
{
	const struct app_icon_file_hdr *h =
		(const struct app_icon_file_hdr *)app_icon_data;
	unsigned int max = sizeof(app_icon_data) - 512, have;
	int n, i;

	app_icon_state = -1;
	/* The FAT path may write a final partial sector past `max`; the
	 * buffer keeps 512 bytes of slack for it. */
	n = u_syscall3(SYS_READ_FILE, (int)APP_ICON_BUNDLE_PATH,
		       (int)app_icon_data, (int)max);
	if (n < (int)sizeof(*h))
		return;
	for (i = 0; i < 8; i++)
		if (h->magic[i] != APP_ICON_FILE_MAGIC[i])
			return;
	if (h->size != APP_ICON_PX)
		return;
	have = ((unsigned int)n - sizeof(*h)) / UWM_APP_BYTES;
	if (have > h->count)
		have = h->count;
	if (have > APP_ICON_COUNT)
		have = APP_ICON_COUNT;
	app_icon_count = have;
	app_icon_state = 1;
}

static const unsigned char *app_icon_src(unsigned int icon)
{
	if (app_icon_state == 0)
		app_icon_load();
	if (app_icon_state != 1 || icon >= app_icon_count)
		return 0;
	return app_icon_data + sizeof(struct app_icon_file_hdr) +
		icon * UWM_APP_BYTES;
}

/* Same lookup for the sprite builder in uwm_blit.c. */
const unsigned char *usurf_app_icon_source(unsigned int icon)
{
	return app_icon_src(icon);
}

/* Premultiplied source-over: dst = src + dst * (255 - a) / 255. */
static void blend_premul_px(struct usurf *s, int x, int y,
			    unsigned int r, unsigned int g, unsigned int b,
			    unsigned int a)
{
	unsigned char *row;
	unsigned int dr, dg, db;

	if (!a || x < 0 || y < 0 || (unsigned int)x >= s->w ||
	    (unsigned int)y >= s->h)
		return;
	usurf_pixels++;
	row = s->px + (unsigned long)(unsigned int)y * s->pitch;
	if (s->bpp == 16) {
		unsigned short *d = (unsigned short *)row + (unsigned int)x;
		unsigned int v = *d;

		dr = ((v >> 11) & 0x1F) << 3;
		dg = ((v >> 5) & 0x3F) << 2;
		db = (v & 0x1F) << 3;
		if (a == 255) {
			dr = r; dg = g; db = b;
		} else {
			dr = r + div255(dr * (255 - a) + 127);
			dg = g + div255(dg * (255 - a) + 127);
			db = b + div255(db * (255 - a) + 127);
		}
		if (dr > 255) dr = 255;
		if (dg > 255) dg = 255;
		if (db > 255) db = 255;
		*d = (unsigned short)(((dr >> 3) << 11) |
				      ((dg >> 2) << 5) | (db >> 3));
	} else {
		unsigned char *p = row + (unsigned int)x * (s->bpp / 8);

		/* BGR(A) byte order, like put_px(). */
		if (a == 255) {
			dr = r; dg = g; db = b;
		} else {
			dr = r + div255(p[2] * (255 - a) + 127);
			dg = g + div255(p[1] * (255 - a) + 127);
			db = b + div255(p[0] * (255 - a) + 127);
		}
		if (dr > 255) dr = 255;
		if (dg > 255) dg = 255;
		if (db > 255) db = 255;
		p[0] = (unsigned char)db;
		p[1] = (unsigned char)dg;
		p[2] = (unsigned char)dr;
		if (s->bpp == 32)
			p[3] = 0xFF;
	}
}

static void app_px(const unsigned char *src, int idx,
		   unsigned int *r, unsigned int *g, unsigned int *b,
		   unsigned int *a)
{
	const unsigned char *p = src + (unsigned long)idx * 3;
	unsigned int v = (unsigned int)p[0] | ((unsigned int)p[1] << 8);
	unsigned int r5 = (v >> 11) & 0x1F;
	unsigned int g6 = (v >> 5) & 0x3F;
	unsigned int b5 = v & 0x1F;

	*r = (r5 << 3) | (r5 >> 2);
	*g = (g6 << 2) | (g6 >> 4);
	*b = (b5 << 3) | (b5 >> 2);
	*a = p[2];
}

int usurf_app_icon(struct usurf *s, int x, int y, int size,
		   enum app_icon icon)
{
	const unsigned char *src;
	int dx, dy;
	int sx0[APP_ICON_PX + 1], sx1[APP_ICON_PX + 1];
	int sy0[APP_ICON_PX + 1], sy1[APP_ICON_PX + 1];
	int taps = 0, dshift = 0, den = 0, step = 0, sx_base = 0, sy25 = 0;

	if (!s || !s->px || size <= 0 || icon < 0 ||
	    (unsigned int)icon >= APP_ICON_COUNT)
		return 0;
	src = app_icon_src((unsigned int)icon);
	if (!src)
		return 0;

	/* The source-box bounds and the bilinear step only depend on `size`,
	 * but the sampling used to divide by `size` for every destination
	 * pixel.  A variable divisor is a hardware DIV on a Pentium (this is
	 * built -Os), so a dock redraw spent more time dividing than
	 * sampling.  Precompute the 97 possible source spans once. */
	if (size != APP_ICON_PX) {
		int i;

		if (size <= APP_ICON_PX) {
			for (i = 0; i < size; i++) {
				sx0[i] = i * APP_ICON_PX / size;
				sx1[i] = ((i + 1) * APP_ICON_PX + size - 1) /
					 size;
				sy0[i] = sx0[i];
				sy1[i] = sx1[i];
			}
		}
		step = (APP_ICON_PX * 256) / size;
		sx_base = step / 2 - 128;
		sy25 = sx_base;
	}
	if (size != APP_ICON_PX && size * 2 <= APP_ICON_PX) {
		taps = APP_ICON_PX >= size * 4 ? 4 : 2;
		den = taps * 2;
		dshift = taps == 4 ? 3 : 2;
	}

	for (dy = 0; dy < size; dy++) {
		int py = y + dy;
		int sx25 = sx_base;
		int slow, row_x0 = 0, row_x1 = 0;
		struct usurf row_s;

		if (py < 0 || py >= (int)s->h) {
			sy25 += step;
			continue;
		}
		slow = s->slow_vram && s->bpp == 16;
		if (slow) {
			row_x0 = x < 0 ? 0 : x;
			row_x1 = x + size;
			if (row_x1 > (int)s->w) row_x1 = (int)s->w;
			if (row_x1 - row_x0 > UWM_ROW_MAX) slow = 0;
		}
		if (slow) {
			uwm_row_load(s, row_x0, py, row_x1 - row_x0);
			row_s = *s;
			row_s.px = (unsigned char *)uwm_rowbuf;
			row_s.w = (unsigned int)(row_x1 - row_x0);
			row_s.h = 1;
			row_s.pitch = row_s.w * 2u;
			row_s.gpu = 0;
			row_s.slow_vram = 0;
		}
		for (dx = 0; dx < size; dx++) {
			int px = x + dx;
			unsigned int r, g, b, a;

			if (px < 0 || px >= (int)s->w) {
				sx25 += step;
				continue;
			}

			if (size == APP_ICON_PX) {
				app_px(src, dy * APP_ICON_PX + dx,
				       &r, &g, &b, &a);
			} else if (taps) {
				/* Downscale: average a 2x2 or 4x4 grid over
				 * the destination pixel's source box.  The
				 * bounds came from the table above; the
				 * average is a shift (n is 4 or 16). */
				int x0 = sx0[dx], x1 = sx1[dx];
				int y0 = sy0[dy], y1 = sy1[dy];
				unsigned int sr = 0, sg = 0, sb = 0, sa = 0;
				int tx, ty, half;

				for (ty = 0; ty < taps; ty++) {
					int sy = (y0 * den + (y1 - y0) *
						  (2 * ty + 1)) >> dshift;

					if (sy >= APP_ICON_PX)
						sy = APP_ICON_PX - 1;
					for (tx = 0; tx < taps; tx++) {
						int sx = (x0 * den +
							  (x1 - x0) *
							  (2 * tx + 1)) >>
							 dshift;

						if (sx >= APP_ICON_PX)
							sx = APP_ICON_PX - 1;
						app_px(src,
						       sy * APP_ICON_PX + sx,
						       &r, &g, &b, &a);
						sr += r; sg += g;
						sb += b; sa += a;
					}
				}
				half = (taps * taps) / 2;
				r = (sr + (unsigned int)half) >>
				    (taps == 4 ? 4 : 2);
				g = (sg + (unsigned int)half) >>
				    (taps == 4 ? 4 : 2);
				b = (sb + (unsigned int)half) >>
				    (taps == 4 ? 4 : 2);
				a = (sa + (unsigned int)half) >>
				    (taps == 4 ? 4 : 2);
			} else {
				/* Upscale (or a small downscale): bilinear
				 * sampling around the destination centre.
				 * sx25/sy25 step by `step` instead of a
				 * division per pixel. */
				int sx = sx25, sy = sy25;
				int x0, y0, fx, fy;
				unsigned int r00, g00, b00, a00;
				unsigned int r10, g10, b10, a10;
				unsigned int r01, g01, b01, a01;
				unsigned int r11, g11, b11, a11;

				if (sx < 0) sx = 0;
				if (sy < 0) sy = 0;
				x0 = sx >> 8;
				y0 = sy >> 8;
				fx = sx & 255;
				fy = sy & 255;
				if (x0 >= APP_ICON_PX - 1) {
					x0 = APP_ICON_PX - 2;
					fx = 255;
				}
				if (y0 >= APP_ICON_PX - 1) {
					y0 = APP_ICON_PX - 2;
					fy = 255;
				}
				app_px(src, y0 * APP_ICON_PX + x0,
				       &r00, &g00, &b00, &a00);
				app_px(src, y0 * APP_ICON_PX + x0 + 1,
				       &r10, &g10, &b10, &a10);
				app_px(src, (y0 + 1) * APP_ICON_PX + x0,
				       &r01, &g01, &b01, &a01);
				app_px(src, (y0 + 1) * APP_ICON_PX + x0 + 1,
				       &r11, &g11, &b11, &a11);
				r = (r00 * (256 - fx) * (256 - fy) +
				     r10 * fx * (256 - fy) +
				     r01 * (256 - fx) * fy +
				     r11 * fx * fy) >> 16;
				g = (g00 * (256 - fx) * (256 - fy) +
				     g10 * fx * (256 - fy) +
				     g01 * (256 - fx) * fy +
				     g11 * fx * fy) >> 16;
				b = (b00 * (256 - fx) * (256 - fy) +
				     b10 * fx * (256 - fy) +
				     b01 * (256 - fx) * fy +
				     b11 * fx * fy) >> 16;
				a = (a00 * (256 - fx) * (256 - fy) +
				     a10 * fx * (256 - fy) +
				     a01 * (256 - fx) * fy +
				     a11 * fx * fy) >> 16;
			}
			if (slow)
				blend_premul_px(&row_s, px - row_x0, 0, r, g, b, a);
			else
				blend_premul_px(s, px, py, r, g, b, a);
			sx25 += step;
		}
		if (slow)
			uwm_row_store(s, row_x0, py, row_x1 - row_x0);
		sy25 += step;
	}
	return 1;
}

/* ---- antialiased rounded fills ---------------------------------------- */

#define UWM_AA_SUBS 4
#define UWM_AA_FULL (UWM_AA_SUBS * 8)

static int uwm_isqrt(int v)
{
	int r = 0, bit = 1 << 30;

	if (v <= 0)
		return 0;
	while (bit > v)
		bit >>= 2;
	while (bit) {
		if (v >= r + bit) {
			v -= r + bit;
			r = (r >> 1) + bit;
		} else {
			r >>= 1;
		}
		bit >>= 2;
	}
	return r;
}

/* Horizontal distance in eighths from a corner circle's centre to its arc
 * at sub-scanline y8 (eighths from the rect top), or -1 between corners. */
static int uwm_round_dx8(int rad, int y8, int h8)
{
	int dy8, m;

	if (rad <= 0)
		return -1;
	if (y8 < rad * 8)
		dy8 = rad * 8 - y8;
	else if (y8 >= h8 - rad * 8)
		dy8 = y8 - (h8 - rad * 8);
	else
		return -1;
	m = 64 * rad * rad - dy8 * dy8;
	if (m < 0)
		m = 0;
	return uwm_isqrt(m);
}

/* Blend one pixel with coverage cov (0..UWM_AA_FULL). */
static void blend_cov_px(struct usurf *s, int x, int y,
			 unsigned int sr, unsigned int sg, unsigned int sb,
			 unsigned int alpha, int cov)
{
	unsigned int a = (alpha * (unsigned int)cov + UWM_AA_FULL / 2) /
			 UWM_AA_FULL;
	unsigned int r, g, b;

	if (!a)
		return;
	r = div255(sr * a + 127);
	g = div255(sg * a + 127);
	b = div255(sb * a + 127);
	blend_premul_px(s, x, y, r, g, b, a);
}

void usurf_fill_round_alpha(struct usurf *s, int x, int y, int w, int h,
			    int radius, unsigned int rgb,
			    unsigned int alpha)
{
	usurf_fill_round_alpha_clip(s, x, y, w, h, radius, rgb, alpha,
				    0, 0, s ? s->w : 0, s ? s->h : 0);
}

void usurf_fill_round_alpha_clip(struct usurf *s, int x, int y, int w, int h,
				 int radius, unsigned int rgb,
				 unsigned int alpha,
				 int cx, int cy, unsigned int cw, unsigned int ch)
{
	unsigned int sr, sg, sb;
	int x0 = x, y0 = y, x1 = x + w, y1 = y + h;
	int vx0, vx1, j;

	if (!s || !s->px || alpha == 0 || w <= 0 || h <= 0)
		return;
	if (x0 < cx) x0 = cx;
	if (y0 < cy) y0 = cy;
	if (x1 > cx + (int)cw) x1 = cx + (int)cw;
	if (y1 > cy + (int)ch) y1 = cy + (int)ch;
	if (x0 < 0) x0 = 0;
	if (y0 < 0) y0 = 0;
	if (x1 > (int)s->w) x1 = (int)s->w;
	if (y1 > (int)s->h) y1 = (int)s->h;
	if (x1 <= x0 || y1 <= y0)
		return;
	if (radius < 0)
		radius = 0;
	if (radius > w / 2)
		radius = w / 2;
	if (radius > h / 2)
		radius = h / 2;
	sr = (rgb >> 16) & 0xFF;
	sg = (rgb >> 8) & 0xFF;
	sb = rgb & 0xFF;
	vx0 = x0 - x;
	vx1 = x1 - x;
	{
		int mt0 = y + radius, mt1 = y + h - radius;

		if (mt0 < y0) mt0 = y0;
		if (mt1 > y1) mt1 = y1;
		if (mt0 < mt1) {
			if (alpha >= 255)
				usurf_fill(s, x + vx0, mt0,
					   (unsigned int)(vx1 - vx0),
					   (unsigned int)(mt1 - mt0), rgb);
			else
				for (j = mt0; j < mt1; j++)
					uwm_blend_run_const(s, x + vx0, j,
							    vx1 - vx0,
							    sr, sg, sb, alpha);
		}
		for (j = y0; j < y1; j++) {
			int yy = j - y;
			int si, xx, lmin, lmax, rmin, rmax, solid0, solid1;
			int xl[UWM_AA_SUBS], xr[UWM_AA_SUBS];
			int rw = vx1 - vx0, slow_row, bx, by;
			struct usurf row_s, *dst = s;

			if (j >= mt0 && j < mt1)
				continue;
			slow_row = usurf_row_slice(&row_s, s, rw);
			if (slow_row) {
				uwm_row_load(s, x + vx0, j, rw);
				dst = &row_s;
				bx = x + vx0;
				by = j;
			} else {
				bx = 0;
				by = 0;
			}
			for (si = 0; si < UWM_AA_SUBS; si++) {
				int d = uwm_round_dx8(radius,
						      yy * 8 + 2 * si + 1,
						      h * 8);

				xl[si] = d < 0 ? 0 : radius * 8 - d;
				xr[si] = d < 0 ? w * 8 :
						(w - radius) * 8 + d;
			}
			lmin = lmax = xl[0];
			rmin = rmax = xr[0];
			for (si = 1; si < UWM_AA_SUBS; si++) {
				if (xl[si] < lmin) lmin = xl[si];
				if (xl[si] > lmax) lmax = xl[si];
				if (xr[si] < rmin) rmin = xr[si];
				if (xr[si] > rmax) rmax = xr[si];
			}
			solid0 = (lmax + 7) >> 3;
			solid1 = rmin >> 3;
			if (solid1 > solid0) {
				int a = solid0 > vx0 ? solid0 : vx0;
				int b = solid1 < vx1 ? solid1 : vx1;

				if (b > a) {
					if (alpha >= 255)
						usurf_fill(dst, x + a - bx,
							   j - by,
							   (unsigned int)(b - a),
							   1, rgb);
					else
						uwm_blend_run_const(
							dst, x + a - bx,
							j - by, b - a,
							sr, sg, sb, alpha);
				}
			}
			for (xx = lmin >> 3; xx < solid0; xx++) {
				int cov = 0;

				if (xx < vx0 || xx >= vx1)
					continue;
				for (si = 0; si < UWM_AA_SUBS; si++) {
					int o = (xx + 1) * 8 - xl[si];

					if (o > 8)
						o = 8;
					if (o > 0)
						cov += o;
				}
				blend_cov_px(dst, x + xx - bx, j - by,
					     sr, sg, sb, alpha, cov);
			}
			for (xx = rmin >> 3; xx < ((rmax + 7) >> 3); xx++) {
				int cov = 0;

				if (xx < vx0 || xx >= vx1)
					continue;
				for (si = 0; si < UWM_AA_SUBS; si++) {
					int o = xr[si] - xx * 8;

					if (o > 8)
						o = 8;
					if (o > 0)
						cov += o;
				}
				blend_cov_px(dst, x + xx - bx, j - by,
					     sr, sg, sb, alpha, cov);
			}
			if (slow_row)
				uwm_row_store(s, x + vx0, j, rw);
		}
	}
}

void usurf_font_attach(struct usurf *s, const char *path, int px)
{
	if (!s)
		return;
	s->font_px = px;
	s->font = ufont_face_open_path(path);
}

unsigned int usurf_text_width(struct usurf *s, const char *str)
{
	unsigned int n = 0;

	if (!str)
		return 0;
	if (s && s->font)
		return (unsigned int)ufont_text_width(s->font, s->font_px,
						     str, -1, 0);
	while (str[n])
		n++;
	return n * 8;
}

static void put_px(struct usurf *s, unsigned int x, unsigned int y,
		   unsigned int r, unsigned int g, unsigned int b)
{
	unsigned char *p;

	if (x >= s->w || y >= s->h)
		return;
	usurf_pixels++;
	p = s->px + (unsigned long)y * s->pitch;
	if (s->bpp == 16) {
		unsigned int v = ((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3);
		unsigned short *d = (unsigned short *)p;
		d[x] = (unsigned short)v;
	} else {
		p += x * (s->bpp / 8);
		p[0] = (unsigned char)b;
		p[1] = (unsigned char)g;
		p[2] = (unsigned char)r;
		if (s->bpp == 32)
			p[3] = 0xFF;
	}
}

void usurf_fill(struct usurf *s, int x, int y, unsigned int w,
		unsigned int h, unsigned int rgb)
{
	unsigned int r = (rgb >> 16) & 0xFF;
	unsigned int g = (rgb >> 8) & 0xFF;
	unsigned int b = rgb & 0xFF;
	unsigned int i, j;

	if (x < 0) {
		w -= (unsigned int)(-x);
		x = 0;
	}
	if (y < 0) {
		h -= (unsigned int)(-y);
		y = 0;
	}
	if ((unsigned int)x >= s->w || (unsigned int)y >= s->h)
		return;
	if ((unsigned int)x + w > s->w)
		w = s->w - (unsigned int)x;
	if ((unsigned int)y + h > s->h)
		h = s->h - (unsigned int)y;
	if (s->gpu) {
		struct wm_gfx_fill f;

		f.x = x;
		f.y = y;
		f.w = w;
		f.h = h;
		f.rgb = rgb;
		if (u_gfx_fill(&f) == 0) {
			usurf_pixels += w * h;
			return;
		}
	}

	usurf_pixels += w * h;
	if (s->bpp == 32) {
		unsigned int v = 0xFF000000u | (r << 16) | (g << 8) | b;

		for (j = 0; j < h; j++) {
			unsigned int *p = (unsigned int *)(s->px +
				(unsigned long)((unsigned int)y + j) * s->pitch) +
				(unsigned int)x;
			unsigned int n = w;

			__asm__ volatile ("cld; rep stosl"
					  : "+D"(p), "+c"(n)
					  : "a"(v)
					  : "memory");
		}
	} else if (s->bpp == 16) {
		unsigned short v = (unsigned short)(((r >> 3) << 11) |
					((g >> 2) << 5) | (b >> 3));

		for (j = 0; j < h; j++) {
			unsigned short *p = (unsigned short *)(s->px +
				(unsigned long)((unsigned int)y + j) * s->pitch) +
				(unsigned int)x;
			unsigned int n = w;

			__asm__ volatile ("cld; rep stosw"
					  : "+D"(p), "+c"(n)
					  : "a"(v)
					  : "memory");
		}
	} else {
		for (j = 0; j < h; j++) {
			unsigned char *p = s->px +
				(unsigned long)((unsigned int)y + j) * s->pitch +
				(unsigned int)x * 3;
			for (i = 0; i < w; i++) {
				p[0] = (unsigned char)b;
				p[1] = (unsigned char)g;
				p[2] = (unsigned char)r;
				p += 3;
			}
		}
	}
}

void usurf_copy(struct usurf *s, int dx, int dy, int sx, int sy,
		unsigned int w, unsigned int h)
{
	unsigned int pb = s->bpp / 8;
	int backwards;

	if (w == 0 || h == 0 || dx < 0 || dy < 0 || sx < 0 || sy < 0)
		return;
	if ((unsigned int)dx + w > s->w || (unsigned int)sx + w > s->w ||
	    (unsigned int)dy + h > s->h || (unsigned int)sy + h > s->h)
		return;
	if (s->gpu) {
		struct wm_gfx_copy c;

		c.dx = dx;
		c.dy = dy;
		c.sx = sx;
		c.sy = sy;
		c.w = w;
		c.h = h;
		if (u_gfx_copy(&c) == 0) {
			usurf_pixels += w * h;
			return;
		}
	}

	usurf_pixels += w * h;
	backwards = (dy > sy) || (dy == sy && dx > sx);
	{
		unsigned int i;
		for (i = 0; i < h; i++) {
			unsigned int syy = backwards ? (unsigned int)(sy + (int)h - 1 - (int)i)
						     : (unsigned int)sy + i;
			unsigned int dyy = backwards ? (unsigned int)(dy + (int)h - 1 - (int)i)
						     : (unsigned int)dy + i;
			unsigned char *src = s->px + (unsigned long)syy * s->pitch +
					     (unsigned int)sx * pb;
			unsigned char *dst = s->px + (unsigned long)dyy * s->pitch +
					     (unsigned int)dx * pb;
			unsigned int n = w;

			if (pb == 4) {
				unsigned int *d = (unsigned int *)dst;
				const unsigned int *s32 = (const unsigned int *)src;

				if (backwards) {
					while (n--)
						d[n] = s32[n];
				} else {
					__asm__ volatile ("cld; rep movsl"
							  : "+D"(d), "+c"(n), "+S"(s32)
							  :
							  : "memory");
				}
			} else if (pb == 2) {
				unsigned short *d = (unsigned short *)dst;
				const unsigned short *s16 = (const unsigned short *)src;

				if (backwards) {
					while (n--)
						d[n] = s16[n];
				} else {
					__asm__ volatile ("cld; rep movsw"
							  : "+D"(d), "+c"(n), "+S"(s16)
							  :
							  : "memory");
				}
			} else {
				unsigned int k = w * 3;

				if (backwards) {
					while (k--)
						dst[k] = src[k];
				} else {
					__asm__ volatile ("cld; rep movsb"
							  : "+D"(dst), "+c"(k), "+S"(src)
							  :
							  : "memory");
				}
			}
		}
	}
}

void usurf_glyph(struct usurf *s, int x, int y, unsigned char c,
		 unsigned int fg, unsigned int bg, int transparent,
		 unsigned int height,
		 int cx, int cy, unsigned int cw, unsigned int ch)
{
	const unsigned char *glyph = &font_8x16[(unsigned int)c * FONT_8X16_ROWS];
	unsigned int fr = (fg >> 16) & 0xFF, fgn = (fg >> 8) & 0xFF, fb = fg & 0xFF;
	unsigned int br = (bg >> 16) & 0xFF, bgn = (bg >> 8) & 0xFF, bb = bg & 0xFF;
	unsigned int py, px;

	if (s->bpp == 16) {
		/* The terminal's cell path.  Convert the two colours once and
		 * write words directly instead of a bounds/bpp/colour check per
		 * pixel: a full scroll repaints thousands of cells on a
		 * Pentium 1, where the per-pixel overhead was the cost. */
		unsigned short fgv = (unsigned short)(((fr >> 3) << 11) |
					((fgn >> 2) << 5) | (fb >> 3));
		unsigned short bgv = (unsigned short)(((br >> 3) << 11) |
					((bgn >> 2) << 5) | (bb >> 3));
		int x0 = x, x1 = x + 8;
		int slow;

		if (x0 < cx)
			x0 = cx;
		if (x1 > cx + (int)cw)
			x1 = cx + (int)cw;
		if (x1 > (int)s->w)
			x1 = (int)s->w;
		if (x1 <= x0)
			return;
		slow = s->slow_vram && x1 - x0 <= UWM_ROW_MAX;
		for (py = 0; py < height; py++) {
			unsigned char bits = (py < FONT_H) ? glyph[py] : 0;
			int yy = y + (int)py;
			unsigned short *d;
			int xx, any = 0;

			if (yy < cy || yy >= cy + (int)ch ||
			    yy < 0 || yy >= (int)s->h)
				continue;
			if (slow) {
				if (transparent) {
					for (xx = x0; xx < x1; xx++)
						if (bits & (0x80u >>
							    (xx - x))) {
							any = 1;
							break;
						}
					if (!any)
						continue;
					uwm_row_load(s, x0, yy, x1 - x0);
				}
				d = uwm_rowbuf;
				for (xx = x0; xx < x1; xx++) {
					if (bits & (0x80u >> (xx - x))) {
						d[xx - x0] = fgv;
						usurf_pixels++;
					} else if (!transparent) {
						d[xx - x0] = bgv;
						usurf_pixels++;
					}
				}
				uwm_row_store(s, x0, yy, x1 - x0);
				continue;
			}
			d = (unsigned short *)(s->px +
				(unsigned long)yy * s->pitch);
			for (xx = x0; xx < x1; xx++) {
				if (bits & (0x80u >> (xx - x))) {
					d[xx] = fgv;
					usurf_pixels++;
				} else if (!transparent) {
					d[xx] = bgv;
					usurf_pixels++;
				}
			}
		}
		return;
	}

	for (py = 0; py < height; py++) {
		unsigned char bits = (py < FONT_H) ? glyph[py] : 0;
		int yy = y + (int)py;

		if (yy < cy || yy >= cy + (int)ch)
			continue;
		for (px = 0; px < 8; px++) {
			int xx = x + (int)px;
			int on = (bits & (0x80u >> px)) != 0;

			if (xx < cx || xx >= cx + (int)cw)
				continue;
			if (on)
				put_px(s, (unsigned int)xx, (unsigned int)yy,
				       fr, fgn, fb);
			else if (!transparent)
				put_px(s, (unsigned int)xx, (unsigned int)yy,
				       br, bgn, bb);
		}
	}
}

static unsigned int usurf_text_glyph_staged(struct usurf *s, int x,
					     int baseline,
					     const struct ufont_glyph *g,
					     unsigned int fg,
					     int cx, int cy, unsigned int cw,
					     unsigned int ch)
{
	int gx = x + g->xoff;
	int gy = baseline + g->yoff;
	int x0 = gx, x1 = gx + (int)g->w;
	int y0 = gy, y1 = gy + (int)g->h;
	int row, w;
	unsigned int touched = 0;

	if (x0 < 0)
		x0 = 0;
	if (x0 < cx)
		x0 = cx;
	if (x1 > (int)s->w)
		x1 = (int)s->w;
	if (x1 > cx + (int)cw)
		x1 = cx + (int)cw;
	if (y0 < 0)
		y0 = 0;
	if (y0 < cy)
		y0 = cy;
	if (y1 > (int)s->h)
		y1 = (int)s->h;
	if (y1 > cy + (int)ch)
		y1 = cy + (int)ch;
	if (x1 <= x0 || y1 <= y0)
		return 0;
	w = x1 - x0;
	if (w > UWM_ROW_MAX)
		return (unsigned int)ufont_blit_rgb(
			s->px, (int)s->w, (int)s->h, (int)s->pitch,
			(int)s->bpp, x, baseline, g, fg, cx, cy, cw, ch);
	for (row = y0; row < y1; row++) {
		const unsigned char *m = g->mask +
			(unsigned int)(row - gy) * g->w;
		struct ufont_glyph tmp = *g;
		int gx0 = x0 - gx, gx1 = x1 - gx;
		int first = -1, last = -1, k, rw, rx0;

		for (k = gx0; k < gx1; k++) {
			if (m[k]) {
				if (first < 0)
					first = k;
				last = k;
			}
		}
		if (first < 0)
			continue;
		rx0 = gx + first;
		rw = last - first + 1;
		tmp.mask = m;
		tmp.h = 1;
		tmp.yoff = 0;
		uwm_row_load(s, rx0, row, rw);
		touched += (unsigned int)ufont_blit_rgb(
			uwm_rowbuf, rw, 1, rw * 2, 16, x - rx0, 0, &tmp, fg,
			0, 0, (unsigned int)rw, 1);
		uwm_row_store(s, rx0, row, rw);
	}
	return touched;
}

void usurf_text(struct usurf *s, int x, int y, const char *str,
		unsigned int fg,
		int cx, int cy, unsigned int cw, unsigned int ch)
{
	unsigned int i = 0;
	struct ufont_metrics m;
	int ascent, pen = 0;

	if (!s || !str)
		return;
	if (!s->font) {
		while (str[i]) {
			usurf_glyph(s, x + (int)i * 8, y,
				    (unsigned char)str[i], fg, 0, 1,
				    FONT_H, cx, cy, cw, ch);
			i++;
		}
		return;
	}
	ufont_metrics(s->font, s->font_px, &m);
	ascent = m.ascent;
	while (str[i]) {
		const struct ufont_glyph *g =
			ufont_glyph(s->font, s->font_px,
				    (unsigned char)str[i]);

		if (g) {
			int gx = x + (pen >> 6);

			if (s->slow_vram && s->bpp == 16)
				usurf_pixels += usurf_text_glyph_staged(
					s, gx, y + ascent, g, fg,
					cx, cy, cw, ch);
			else
				usurf_pixels += (unsigned int)ufont_blit_rgb(
					s->px, (int)s->w, (int)s->h,
					(int)s->pitch, (int)s->bpp,
					gx, y + ascent, g, fg,
					cx, cy, cw, ch);
			pen += g->advance;
		}
		i++;
	}
}

void usurf_cells(struct usurf *s, const unsigned short *cells,
		 unsigned int cols, unsigned int rows,
		 int x0, int y0,
		 int cx, int cy, unsigned int cw, unsigned int ch)
{
	int col0 = (cx - x0) / 8;
	int col1 = (cx + (int)cw - x0 + 7) / 8;
	int row0 = (cy - y0) / 16;
	int row1 = (cy + (int)ch - y0 + 15) / 16;
	int row, col;

	if (col0 < 0) col0 = 0;
	if (row0 < 0) row0 = 0;
	if (col1 > (int)cols) col1 = (int)cols;
	if (row1 > (int)rows) row1 = (int)rows;
	if (col1 <= col0 || row1 <= row0)
		return;

	for (row = row0; row < row1; row++) {
		for (col = col0; col < col1; col++) {
			unsigned short cell = cells[(unsigned int)row * cols +
						    (unsigned int)col];
			unsigned char c = (unsigned char)(cell & 0xFF);
			unsigned char attr = (unsigned char)(cell >> 8);
			unsigned int fg = ((unsigned int)pal_r[attr & 15] << 16) |
				((unsigned int)pal_g[attr & 15] << 8) |
				pal_b[attr & 15];
			unsigned int bg = ((unsigned int)pal_r[(attr >> 4) & 15] << 16) |
				((unsigned int)pal_g[(attr >> 4) & 15] << 8) |
				pal_b[(attr >> 4) & 15];

			usurf_glyph(s, x0 + col * 8, y0 + row * 16, c,
				    fg, bg, 0, 16, cx, cy, cw, ch);
		}
	}
}

void usurf_canvas(struct usurf *s, const struct uwm_canvas *c,
		  int x0, int y0,
		  int cx, int cy, unsigned int cw, unsigned int ch)
{
	int y;
	int sx0 = 0, sy0 = 0;
	int sx1 = (int)c->w, sy1 = (int)c->h;
	unsigned int stride = c->stride ? c->stride : c->w * 2u;

	if (cx > x0)
		sx0 = cx - x0;
	if (cy > y0)
		sy0 = cy - y0;
	if (cx + (int)cw < x0 + sx1)
		sx1 = cx + (int)cw - x0;
	if (cy + (int)ch < y0 + sy1)
		sy1 = cy + (int)ch - y0;
	if (sx1 <= sx0 || sy1 <= sy0)
		return;

	usurf_pixels += (unsigned int)(sx1 - sx0) * (unsigned int)(sy1 - sy0);
	for (y = sy0; y < sy1; y++) {
		const unsigned short *src = (const unsigned short *)
			((const unsigned char *)c->px +
			 (unsigned long)(unsigned int)y * stride) +
			(unsigned int)sx0;
		unsigned int yy = (unsigned int)(y0 + y);
		unsigned int xx = (unsigned int)(x0 + sx0);
		unsigned char *row = s->px + (unsigned long)yy * s->pitch;
		unsigned int n = (unsigned int)(sx1 - sx0);
		unsigned int i;

		if (s->bpp == 32) {
			unsigned int *d = (unsigned int *)row + xx;

			for (i = 0; i < n; i++) {
				unsigned int p = src[i];
				unsigned int r5 = (p >> 11) & 0x1F;
				unsigned int g6 = (p >> 5) & 0x3F;
				unsigned int b5 = p & 0x1F;

				d[i] = 0xFF000000u |
				       (((r5 << 3) | (r5 >> 2)) << 16) |
				       (((g6 << 2) | (g6 >> 4)) << 8) |
				       ((b5 << 3) | (b5 >> 2));
			}
		} else if (s->bpp == 16) {
			unsigned short *d = (unsigned short *)row + xx;

			if (s->slow_vram && n <= UWM_ROW_MAX) {
				struct usurf tail = *s;

				tail.px = (unsigned char *)src;
				tail.w = n;
				tail.h = 1;
				tail.pitch = n * 2u;
				uwm_row_load(&tail, 0, 0, (int)n);
				uwm_row_store(s, (int)xx, (int)yy, n);
			} else if ((((unsigned long)d |
				      (unsigned long)src) & 3u) == 0 &&
				   n >= 2) {
				unsigned int cnt = n >> 1;

				if (n & 1u)
					d[n - 1] = src[n - 1];
				__asm__ volatile ("cld; rep movsl"
						  : "+D"(d), "+S"(src), "+c"(cnt)
						  :
						  : "memory");
			} else {
				unsigned int cnt = n;

				__asm__ volatile ("cld; rep movsw"
						  : "+D"(d), "+S"(src), "+c"(cnt)
						  :
						  : "memory");
			}
		} else {
			unsigned char *d = row + xx * 3;

			for (i = 0; i < n; i++) {
				unsigned int p = src[i];
				unsigned int r5 = (p >> 11) & 0x1F;
				unsigned int g6 = (p >> 5) & 0x3F;
				unsigned int b5 = p & 0x1F;

				d[0] = (unsigned char)((b5 << 3) | (b5 >> 2));
				d[1] = (unsigned char)((g6 << 2) | (g6 >> 4));
				d[2] = (unsigned char)((r5 << 3) | (r5 >> 2));
				d += 3;
			}
		}
	}
}
