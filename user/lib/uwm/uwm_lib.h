/* Small userland drawing library for the ring-3 WM: bpp-aware fills, copies,
 * 8x8 glyphs, VGA cell grids, RGB565 canvas blits and the Adwaita icon masks.
 * No kernel dependencies; the WM maps the shadow buffer and calls these
 * functions directly. */
#ifndef UWM_LIB_H
#define UWM_LIB_H

#include "icon_abi.h"
#include "app_icon_abi.h"

struct ufont_face;

/* Icon ids from the same list the ngui tools use; the order is the bundle
 * order.  The WM does not link ngui, so it generates its own ids. */
#define UWM_ICON_ENUM_(e, name, file) UWM_ICON_##e,
enum uwm_icon {
	ICON_LIST(UWM_ICON_ENUM_)
	UWM_ICON_COUNT
};
#undef UWM_ICON_ENUM_

struct usurf {
	unsigned char *px;
	unsigned int w, h, pitch;
	unsigned int bpp;          /* 16, 24 or 32 */
	struct ufont_face *font;   /* NULL = 8x16 bitmap text */
	int font_px;
	int gpu;                   /* screen surface has 2D-engine fill/copy */
	int slow_vram;             /* direct VRAM pixels are uncached: buffer rows */
};

struct uwm_canvas {
	const unsigned short *px;  /* RGB565, stride bytes per row */
	unsigned int w, h;
	unsigned int stride;       /* bytes per row (0 = w * 2) */
};

/* Pixels written by the compositor primitives; the WM uses it for stats. */
extern unsigned int usurf_pixels;

void usurf_init(struct usurf *s, void *px, unsigned int w, unsigned int h,
		unsigned int pitch, unsigned int bpp);
void usurf_fill(struct usurf *s, int x, int y, unsigned int w,
		unsigned int h, unsigned int rgb);
void usurf_copy(struct usurf *s, int dx, int dy, int sx, int sy,
		unsigned int w, unsigned int h);
void usurf_glyph(struct usurf *s, int x, int y, unsigned char c,
		 unsigned int fg, unsigned int bg, int transparent,
		 unsigned int height,
		 int cx, int cy, unsigned int cw, unsigned int ch);
void usurf_text(struct usurf *s, int x, int y, const char *str,
		unsigned int fg,
		int cx, int cy, unsigned int cw, unsigned int ch);
unsigned int usurf_text_width(struct usurf *s, const char *str);
void usurf_font_attach(struct usurf *s, const char *path, int px);
void usurf_cells(struct usurf *s, const unsigned short *cells,
		 unsigned int cols, unsigned int rows,
		 int x0, int y0,
		 int cx, int cy, unsigned int cw, unsigned int ch);
void usurf_canvas(struct usurf *s, const struct uwm_canvas *c,
		  int x0, int y0,
		  int cx, int cy, unsigned int cw, unsigned int ch);
/* Blit one 16x16 Adwaita coverage mask, tinted with `rgb`, blended over the
 * surface.  Returns 0 when the bundle (or that id) is not available. */
int usurf_icon(struct usurf *s, int x, int y, enum uwm_icon icon,
	       unsigned int rgb);
/* Icon blit clipped to (cx,cy,cw,ch), in screen coordinates. */
int usurf_icon_clip(struct usurf *s, int x, int y, enum uwm_icon icon,
		    unsigned int rgb, int cx, int cy,
		    unsigned int cw, unsigned int ch);

/* Draw one full-colour app icon from /ramfs/icons/apps96.icn, scaled to
 * size x size and centred at (x, y).  Returns 0 when the bundle (or that
 * id) is not available, so the caller can fall back to a letter tile. */
int usurf_app_icon(struct usurf *s, int x, int y, int size,
		   enum app_icon icon);

/* One 96x96 premultiplied RGB565+alpha entry of the bundle (APP_ICON_PX),
 * or NULL when the bundle is missing.  The sprite builder below expands it. */
const unsigned char *usurf_app_icon_source(unsigned int icon);

/* ---- Fast dock paths (uwm_blit.c, built -O2) ---------------------------- */

/* Blend one horizontal run of a constant colour at a constant alpha.  The
 * dock panel, the hover label and the popovers repaint the same colour over
 * long rows, so the run becomes a per-channel output table (16 bpp adds two
 * small exact lookup tables) instead of an unpack/blend/pack per pixel.
 * Coordinates are clipped to the surface. */
void uwm_blend_run_const(struct usurf *s, int x, int y, int w,
			 unsigned int r, unsigned int g, unsigned int b,
			 unsigned int alpha);

/* Uncached-VRAM row staging shared by the slow CPU drawing paths. */
#define UWM_ROW_MAX 2048
void uwm_row_load(const struct usurf *s, int x, int y, int w);
void uwm_row_store(struct usurf *s, int x, int y, int w);
extern unsigned short uwm_rowbuf[UWM_ROW_MAX];

/* A cached full-colour app icon, rendered at one size as premultiplied
 * RGBA.  The dock rebuilds a sprite only when the magnification changed
 * that icon's size, so the icons outside the pointer's wave keep their
 * pixels and are just blitted. */
struct uwm_sprite {
	unsigned char *px;      /* premultiplied R,G,B,A, w*h pixels */
	unsigned short *rgb;    /* RGB565 for fully opaque pixels (slow VRAM) */
	unsigned int cap;       /* allocated pixels */
	unsigned short w, h;
	int icon;               /* cached icon id, -1 = empty */
};

/* Set by the WM when the screen is uncached direct VRAM.  Enables the
 * aggressive sprite baking/slow paths for that target only. */
extern int uwm_slow_vram;

/* (Re)build `sp` for `icon` at size x size.  Returns 1 on success and 0 when
 * the bundle is unavailable or the allocation failed, so the caller can
 * fall back to usurf_app_icon(). */
int uwm_sprite_build(struct uwm_sprite *sp, enum app_icon icon, int size);
void uwm_sprite_blit(struct usurf *s, const struct uwm_sprite *sp,
		     int x, int y);

/* A rounded rectangle blended over the surface at `alpha` (0..255), with
 * antialiased corners.  The dock uses it for its translucent panel and the
 * hover label. */
void usurf_fill_round_alpha(struct usurf *s, int x, int y, int w, int h,
			    int radius, unsigned int rgb,
			    unsigned int alpha);
/* Same, additionally clipped to the surface rectangle (cx,cy,cw,ch). */
void usurf_fill_round_alpha_clip(struct usurf *s, int x, int y, int w, int h,
				 int radius, unsigned int rgb,
				 unsigned int alpha,
				 int cx, int cy, unsigned int cw, unsigned int ch);

#endif
