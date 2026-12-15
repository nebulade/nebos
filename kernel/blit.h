/* Blit backend: the drawing operations the window manager uses, behind a
 * vtable so a GPU/driver implementation can replace the software one without
 * touching the WM.  Ops paint into the current render target (vga_target());
 * copy() and present() work on the screen.
 *
 * The software table is the only backend today; it is also the fallback for
 * every machine without (or before) a usable accelerator. */
#ifndef BLIT_H
#define BLIT_H

struct surface;
struct gfx_canvas;

/* Backend capabilities.  A backend only accelerates ops it advertises; the
 * WM/kernel keeps calling the same generic ops and unsupported targets or
 * operations fall back to the software implementation. */
#define BLIT_CAP_VRAM_FILL    (1u << 0)
#define BLIT_CAP_VRAM_COPY    (1u << 1)
#define BLIT_CAP_VRAM_SURFACE (1u << 3)
#define BLIT_CAP_VRAM_WINDOWS (1u << 4)

/* Low-level hardware hooks.  The generic wrapper table in blit.c clips,
 * dispatches on the target (a VRAM target runs the engine, anything else the
 * software path) and falls back operation by operation.  A driver only
 * implements these small engine primitives. */
struct blit_hw {
	const char *name;
	unsigned int caps;
	/* Required pitch alignment in bytes for VRAM surfaces (8 if zero). */
	unsigned int pitch_align;
	/* Return the VRAM byte offset (0 = failure); pitch is aligned to
	 * pitch_align. */
	unsigned int (*vram_alloc)(unsigned int w, unsigned int h,
				   unsigned int bpp, unsigned int pitch,
				   unsigned int bytes);
	void (*vram_free)(unsigned int off, unsigned int bytes);
	int (*fill_surface)(const struct surface *t, unsigned int x,
			    unsigned int y, unsigned int w, unsigned int h,
			    unsigned int rgb);
	int (*copy_rect)(const struct surface *dst, unsigned int dx,
			 unsigned int dy, const struct surface *src,
			 unsigned int sx, unsigned int sy,
			 unsigned int w, unsigned int h);
};

struct blit_ops {
	const char *name;
	unsigned int caps;

	/* Solid fill with a packed 0xRRGGBB colour. */
	void (*fill)(unsigned int x, unsigned int y, unsigned int w,
		     unsigned int h, unsigned int rgb);

	/* Overlap-safe rectangle copy inside the target. */
	void (*copy)(unsigned int dx, unsigned int dy, unsigned int sx,
		     unsigned int sy, unsigned int w, unsigned int h);

	/* Blend an ARGB8888 source surface onto the target: uniform alpha for
	 * 255, per-pixel source alpha otherwise.  Used by the layer
	 * compositor. */
	void (*blend)(unsigned int x, unsigned int y, unsigned int w,
		      unsigned int h, const struct surface *src,
		      unsigned int sx, unsigned int sy, unsigned int alpha);

	/* Canvas (RGB565) blit clipped to (cx, cy, cw, ch), scaled to the
	 * target's pixel format. */
	void (*canvas)(const struct gfx_canvas *c, unsigned int x,
		       unsigned int y, unsigned int cx, unsigned int cy,
		       unsigned int cw, unsigned int ch);

	/* Make drawn content visible: copy the pending damage rects (up to
	 * max_bytes, 0 = everything), or flip when the backend has two
	 * buffers. */
	void (*present)(unsigned int max_bytes);

	/* Wait for the next frame and swap (no-op for the single-buffered
	 * software path). */
	void (*flip)(void);
};

extern const struct blit_ops *blit;      /* the active backend */
extern const struct blit_ops blit_software;

/* Pick the active backend from the probed GPU (called once after GPU init and
 * shadow setup).  Software remains the default and the fallback. */
void blit_init(void);

/* Allocate/release an offscreen VRAM surface through the active backend.
 * Returns 0 on success, -1 when no backend supports VRAM surfaces. */
int blit_vram_surface(struct surface *s, unsigned int w, unsigned int h,
		      unsigned int bpp);
void blit_vram_release(struct surface *s);
/* Fill a whole VRAM surface, or copy between two VRAM surfaces (engine
 * first, -1 to let the caller fall back). */
int blit_vram_fill(struct surface *s, unsigned int rgb);
int blit_vram_copy(struct surface *dst, unsigned int dx, unsigned int dy,
		   const struct surface *src, unsigned int sx,
		   unsigned int sy, unsigned int w, unsigned int h);

/* Recovery / A/B toggle: force the software backend, or probe again. */
void blit_select_software(void);

/* Successful engine-backed fill/copy operations so far (diagnostics and the
 * gfxbench self-test, which must not silently pass on a software fallback). */
extern unsigned int blit_hw_done;

/* Accelerated operations on the screen surface (only when it is VRAM and
 * the active backend supports them).  Return 0 on success, -1 to fall back. */
int blit_screen_fill(int x, int y, unsigned int w, unsigned int h,
		     unsigned int rgb);
int blit_screen_copy(int dx, int dy, int sx, int sy,
		     unsigned int w, unsigned int h);
/* Copy a rectangle from the WM draw surface to the display surface (direct
 * VRAM double buffering).  Returns 0 on success. */
int blit_present_rect(int x, int y, unsigned int w, unsigned int h);

#endif
