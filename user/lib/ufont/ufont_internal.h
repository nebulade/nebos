/* Internal interfaces between the ufont cache/metrics layer and the
 * fixed-point TrueType parser/rasterizer.  Not part of the app ABI. */
#ifndef UFONT_INTERNAL_H
#define UFONT_INTERNAL_H

#define UFONT_MAX_FACES   32
#define UFONT_MAX_POINTS  512
#define UFONT_MAX_CONTOURS 32

struct ufont_face {
	unsigned int id;
	const unsigned char *data;
	unsigned int len;

	int upem;
	int num_glyphs;
	int loca_short;
	int num_hmetrics;

	int ascent;        /* font units, hhea */
	int descent;       /* font units, negative */
	int line_gap;      /* font units */

	const unsigned char *loca;
	const unsigned char *glyf;
	unsigned int glyf_len;
	const unsigned char *hmtx;
	const unsigned char *cmap4;
	unsigned int cmap4_len;
	const unsigned char *cmap12;
	unsigned int cmap12_len;
	unsigned int cmap12_groups;

	/* GPOS `kern` lookups (PairPos) for kerning-aware layout. */
	const unsigned char *gpos;
	unsigned int gpos_len;
	unsigned short kern_lookup[8];
	unsigned char nkern;

	/* CFF outlines (OTTO fonts, e.g. the Font Awesome icon WOFF2): the
	 * Type 2 charstrings replace glyf/loca.  Offsets are into `data`. */
	int is_cff;
	const unsigned char *cff;
	unsigned int cff_len;
	unsigned int cff_cs_off;
	unsigned int cff_gsub_off;
	unsigned int cff_lsub_off;

	/* hmtx advance (font units) of codepoints 0..255, filled on first
	 * use; 0xFFFF = not looked up yet.  Text measurement asks for these
	 * millions of times per page, and each lookup was a cmap search. */
	unsigned short adv_units[256];
	/* Scaled 26.6 advances for one pixel size (adv_px_size); -1 means
	 * not computed for this entry.  scale_advance() divides by upem and
	 * -Os emits a hardware DIV, so a measured string used to pay one
	 * divide per character.  256 ints per face (~1 KB) buys the UI's
	 * usual 14 px case a table load instead. */
	int adv_px[256];
	int adv_px_size;
};

/* Parse the sfnt directory and fill the face; 0 on success. */
int ufont_ttf_load(struct ufont_face *f, const unsigned char *data,
		   unsigned int len);

int ufont_ttf_glyph_index(const struct ufont_face *f, unsigned int cp);

/* Advance in 26.6 pixels. */
int ufont_ttf_advance(const struct ufont_face *f, int glyph, int px);

/* ufont_ttf_advance(f, ufont_ttf_glyph_index(f, cp), px), cached for
 * codepoints below 256. */
int ufont_ttf_cp_advance(const struct ufont_face *f, unsigned int cp, int px);

/* Kerning adjustment in 26.6 pixels for a layer of codepoints (0 if the
 * face has no GPOS kern data for the pair). */
int ufont_ttf_kerning_cp(const struct ufont_face *f, unsigned int cp1,
			 unsigned int cp2, int px);

/* Bitmap box relative to the pen origin (x right, y down from baseline).
 * Returns 0 on success; w/h are 0 for an empty glyph. */
int ufont_ttf_bbox(const struct ufont_face *f, int glyph, int px,
		   int *xoff, int *yoff, int *w, int *h);

/* Rasterize into mask[w*h] (zeroed by the caller); 0 on success. */
int ufont_ttf_raster(const struct ufont_face *f, int glyph, int px,
		     int xoff, int yoff, int w, int h, unsigned char *mask);

/* Arena helpers shared with ufont.c. */
void *ufont_arena_alloc(unsigned int bytes, unsigned int align);
void ufont_arena_mark(unsigned int mark);
unsigned int ufont_arena_used(void);

#endif
