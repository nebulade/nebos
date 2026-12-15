/* Userland text engine: fixed-point TrueType faces, Latin-1/UTF-8 text
 * measurement and antialiased glyph bitmaps.
 *
 * Faces and glyph masks live in one heap arena owned by this module.  The
 * arena is deliberately reset by ngui_font_detach()/ufont_reset() because the
 * browser calls heap_reset() on navigation; no pointer from this module may
 * survive that call. */
#ifndef UFONT_H
#define UFONT_H

#include <stddef.h>

#define UFONT_ARENA_BYTES   (512u * 1024u)
#define UFONT_MAX_FILE      (1024u * 1024u)
#define UFONT_CACHE_SLOTS   512

struct ufont_face;

struct ufont_glyph {
	const unsigned char *mask;  /* alpha, w*h bytes, row-major */
	unsigned short w, h;
	short xoff, yoff;           /* bitmap origin relative to pen/baseline */
	int advance;                /* 26.6 pixels */
};

struct ufont_metrics {
	int ascent;                 /* pixels above the baseline */
	int descent;                /* pixels below the baseline */
	int line_gap;
	int line_height;
};

/* Allocate the shared arena (UFONT_ARENA_BYTES unless
 * ufont_set_arena_bytes() asked for more).  Returns 0 on success. */
int ufont_arena_init(void);
void ufont_reset(void);
/* Arena size for the next ufont_arena_init(); an app that loads web fonts
 * (the browser) raises it before its first face is opened.  0 restores the
 * default.  It does not resize an arena that already exists. */
void ufont_set_arena_bytes(unsigned int bytes);

/* Open a face from memory or from a VFS path.  The path form lives in
 * ufont_file.c and is not linked into the host tests. */
struct ufont_face *ufont_face_open_mem(const void *data, unsigned int len);
struct ufont_face *ufont_face_open_path(const char *path);

/* WOFF 1.0 / WOFF 2.0 support (ufont_woff.c and ufont_woff2.c, both need
 * inflate/Brotli): rebuild the sfnt.  Returns a malloc'ed TrueType image
 * (the caller frees it after ufont_face_open_mem()) or 0. */
int ufont_is_woff(const void *data, unsigned int len);
int ufont_is_woff2(const void *data, unsigned int len);
unsigned char *ufont_woff_decode(const void *data, unsigned int len,
				 unsigned int *out_len);
unsigned char *ufont_woff2_decode(const void *data, unsigned int len,
				  unsigned int *out_len);

void ufont_metrics(const struct ufont_face *face, int px,
		   struct ufont_metrics *out);

/* Width in whole pixels.  n < 0 means NUL-terminated; utf8 selects the
 * decoder (0 = Latin-1 / one byte per codepoint). */
int ufont_text_width(const struct ufont_face *face, int px,
		     const char *s, int n, int utf8);

/* Cached alpha bitmap for one codepoint. */
const struct ufont_glyph *ufont_glyph(const struct ufont_face *face, int px,
				      unsigned int cp);

/* Whether the face has a real glyph for the codepoint, and its advance.
 * Used by the ngui fallback stack before opening/rasterizing a mask. */
int ufont_has_glyph(const struct ufont_face *face, unsigned int cp);
int ufont_advance_cp(const struct ufont_face *face, int px,
		     unsigned int cp);
/* 26.6 kerning adjustment between two codepoints (0 when none). */
int ufont_kerning_cp(const struct ufont_face *face, int px,
		     unsigned int cp1, unsigned int cp2);

/* Decode one UTF-8 codepoint.  Advances *i; returns U+FFFD for invalid
 * sequences.  n < 0 means NUL-terminated. */
unsigned int ufont_utf8_next(const char *s, int *i, int n);

/* Alpha blend one glyph.  The mask is positioned at
 * (x + g->xoff, baseline + g->yoff).  Returns the number of touched pixels. */
int ufont_blit_rgb565(unsigned short *px, int w, int h,
		      int x, int baseline, const struct ufont_glyph *g,
		      unsigned short color,
		      int cx, int cy, int cw, int ch);

int ufont_blit_rgb(void *px, int w, int h, int pitch, int bpp,
		   int x, int baseline, const struct ufont_glyph *g,
		   unsigned int rgb,
		   int cx, int cy, int cw, int ch);

#endif
