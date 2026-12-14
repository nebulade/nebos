/* WOFF2 -> sfnt.
 *
 * A WOFF2 file is one Brotli stream holding every font table's data back to
 * back, behind a compact directory (a flag byte, the original length, and
 * for a transformed table the transformed length).  `glyf`/`loca` are
 * normally stored as seven parallel substreams of triplet-encoded points and
 * must be rebuilt into a real TrueType `glyf` table plus its `loca` offsets;
 * `hmtx` may be stored without its left side bearings, which come from the
 * glyphs' xMin.  Every other table is copied verbatim.  The table directory
 * is sorted by tag, so by the time `hmtx` is rebuilt the `hhea` and `glyf`
 * data it needs has already been seen.
 *
 * This is a C port of the single-font path of Google woff2's woff2_dec.cc
 * (see third_party/brotli/README).  Font collections (flavor `ttcf`) and CFF
 * outlines are refused, as the text engine only reads TrueType `glyf` fonts.
 *
 * Separate from ufont.c/ufont_woff.c so only the browser (and the host
 * tests) link it together with the Brotli decoder. */
#include "ufont.h"
#include <brotli/decode.h>
#include <stdlib.h>
#include <string.h>

#define W2_HDR         48u
#define W2_MAX_TABLES  64u
#define W2_TAG(a, b, c, d) \
	(((unsigned int)(a) << 24) | ((unsigned int)(b) << 16) | \
	 ((unsigned int)(c) << 8) | (unsigned int)(d))

/* Known table tags 0..62, in the order of the WOFF2 specification (the
 * same list as woff2's table_tags.cc). */
static const unsigned int w2_known_tags[63] = {
	W2_TAG('c', 'm', 'a', 'p'), W2_TAG('h', 'e', 'a', 'd'),
	W2_TAG('h', 'h', 'e', 'a'), W2_TAG('h', 'm', 't', 'x'),
	W2_TAG('m', 'a', 'x', 'p'), W2_TAG('n', 'a', 'm', 'e'),
	W2_TAG('O', 'S', '/', '2'), W2_TAG('p', 'o', 's', 't'),
	W2_TAG('c', 'v', 't', ' '), W2_TAG('f', 'p', 'g', 'm'),
	W2_TAG('g', 'l', 'y', 'f'), W2_TAG('l', 'o', 'c', 'a'),
	W2_TAG('p', 'r', 'e', 'p'), W2_TAG('C', 'F', 'F', ' '),
	W2_TAG('V', 'O', 'R', 'G'), W2_TAG('E', 'B', 'D', 'T'),
	W2_TAG('E', 'B', 'L', 'C'), W2_TAG('g', 'a', 's', 'p'),
	W2_TAG('h', 'd', 'm', 'x'), W2_TAG('k', 'e', 'r', 'n'),
	W2_TAG('L', 'T', 'S', 'H'), W2_TAG('P', 'C', 'L', 'T'),
	W2_TAG('V', 'D', 'M', 'X'), W2_TAG('v', 'h', 'e', 'a'),
	W2_TAG('v', 'm', 't', 'x'), W2_TAG('B', 'A', 'S', 'E'),
	W2_TAG('G', 'D', 'E', 'F'), W2_TAG('G', 'P', 'O', 'S'),
	W2_TAG('G', 'S', 'U', 'B'), W2_TAG('E', 'B', 'S', 'C'),
	W2_TAG('J', 'S', 'T', 'F'), W2_TAG('M', 'A', 'T', 'H'),
	W2_TAG('C', 'B', 'D', 'T'), W2_TAG('C', 'B', 'L', 'C'),
	W2_TAG('C', 'O', 'L', 'R'), W2_TAG('C', 'P', 'A', 'L'),
	W2_TAG('S', 'V', 'G', ' '), W2_TAG('s', 'b', 'i', 'x'),
	W2_TAG('a', 'c', 'n', 't'), W2_TAG('a', 'v', 'a', 'r'),
	W2_TAG('b', 'd', 'a', 't'), W2_TAG('b', 'l', 'o', 'c'),
	W2_TAG('b', 's', 'l', 'n'), W2_TAG('c', 'v', 'a', 'r'),
	W2_TAG('f', 'd', 's', 'c'), W2_TAG('f', 'e', 'a', 't'),
	W2_TAG('f', 'm', 't', 'x'), W2_TAG('f', 'v', 'a', 'r'),
	W2_TAG('g', 'v', 'a', 'r'), W2_TAG('h', 's', 't', 'y'),
	W2_TAG('j', 'u', 's', 't'), W2_TAG('l', 'c', 'a', 'r'),
	W2_TAG('m', 'o', 'r', 't'), W2_TAG('m', 'o', 'r', 'x'),
	W2_TAG('o', 'p', 'b', 'd'), W2_TAG('p', 'r', 'o', 'p'),
	W2_TAG('t', 'r', 'a', 'k'), W2_TAG('Z', 'a', 'p', 'f'),
	W2_TAG('S', 'i', 'l', 'f'), W2_TAG('G', 'l', 'a', 't'),
	W2_TAG('G', 'l', 'o', 'c'), W2_TAG('F', 'e', 'a', 't'),
	W2_TAG('S', 'i', 'l', 'l')
};

/* The tags this decoder interprets. */
#define W2_T_GLYF  0x676c7966u
#define W2_T_LOCA  0x6c6f6361u
#define W2_T_HMTX  0x686d7478u
#define W2_T_HEAD  0x68656164u
#define W2_T_HHEA  0x68686561u

#define W2_COMPLEX 0x3fu   /* flag byte tag number of an explicit tag */

/* Simple-glyph point flags, as in glyf. */
#define W2_ON_CURVE  0x01u
#define W2_X_SHORT   0x02u
#define W2_Y_SHORT   0x04u
#define W2_REPEAT    0x08u
#define W2_X_SAME    0x10u
#define W2_Y_SAME    0x20u
#define W2_OVERLAP   0x40u

/* Composite-glyph flags. */
#define W2_ARG_WORDS  0x0001u
#define W2_HAVE_SCALE 0x0008u
#define W2_MORE       0x0020u
#define W2_HAVE_XY    0x0040u
#define W2_HAVE_2X2   0x0080u
#define W2_HAVE_INSTR 0x0100u

struct w2_buf {
	const unsigned char *p;
	unsigned int len, pos;
};

struct w2_out {
	unsigned char *p;
	unsigned int cap, len;
};

struct w2_tab {
	unsigned int tag;
	unsigned int src_off;   /* into the decompressed data */
	unsigned int src_len;   /* transformed length */
	unsigned int dst_off;   /* into the rebuilt sfnt */
	unsigned int dst_len;
	unsigned int checksum;
	unsigned char xform;    /* the table is transformed */
};

struct w2_pt {
	int x, y;
	unsigned char on;
};

static unsigned int be16(const unsigned char *p)
{
	return ((unsigned int)p[0] << 8) | p[1];
}

static unsigned int be32(const unsigned char *p)
{
	return ((unsigned int)p[0] << 24) | ((unsigned int)p[1] << 16) |
	       ((unsigned int)p[2] << 8) | p[3];
}

static void put16(unsigned char *p, unsigned int v)
{
	p[0] = (unsigned char)(v >> 8);
	p[1] = (unsigned char)v;
}

static void put32(unsigned char *p, unsigned int v)
{
	p[0] = (unsigned char)(v >> 24);
	p[1] = (unsigned char)(v >> 16);
	p[2] = (unsigned char)(v >> 8);
	p[3] = (unsigned char)v;
}

/* ---- bounds-checked reader ---- */

static int w2_need(const struct w2_buf *b, unsigned int n)
{
	return n <= b->len - b->pos;
}

static int w2_u8(struct w2_buf *b, unsigned int *v)
{
	if (!w2_need(b, 1))
		return 0;
	*v = b->p[b->pos++];
	return 1;
}

static int w2_u16(struct w2_buf *b, unsigned int *v)
{
	if (!w2_need(b, 2))
		return 0;
	*v = be16(b->p + b->pos);
	b->pos += 2;
	return 1;
}

static int w2_u32(struct w2_buf *b, unsigned int *v)
{
	if (!w2_need(b, 4))
		return 0;
	*v = be32(b->p + b->pos);
	b->pos += 4;
	return 1;
}

static int w2_skip(struct w2_buf *b, unsigned int n)
{
	if (!w2_need(b, n))
		return 0;
	b->pos += n;
	return 1;
}

/* Copy n bytes out of the stream. */
static int w2_take(struct w2_buf *b, unsigned char *dst, unsigned int n)
{
	if (!w2_need(b, n))
		return 0;
	memcpy(dst, b->p + b->pos, n);
	b->pos += n;
	return 1;
}

/* UIntBase128, as used for table and substream lengths. */
static int w2_base128(struct w2_buf *b, unsigned int *out)
{
	unsigned int v = 0, i;

	for (i = 0; i < 5; i++) {
		unsigned int c;

		if (!w2_u8(b, &c))
			return 0;
		if (i == 0 && c == 0x80)     /* leading zeroes are illegal */
			return 0;
		if (v & 0xFE000000u)         /* would overflow 32 bits */
			return 0;
		v = (v << 7) | (c & 0x7fu);
		if (!(c & 0x80u)) {
			*out = v;
			return 1;
		}
	}
	return 0;
}

/* 255UInt16: 253 is followed by a big-endian u16, 255/254 by one byte that
 * is added to 253/506, anything else is the value. */
static int w2_255u16(struct w2_buf *b, unsigned int *out)
{
	unsigned int c;

	if (!w2_u8(b, &c))
		return 0;
	if (c == 253u)
		return w2_u16(b, out);
	if (c == 255u || c == 254u) {
		unsigned int v;

		if (!w2_u8(b, &v))
			return 0;
		*out = v + (c == 255u ? 253u : 506u);
		return 1;
	}
	*out = c;
	return 1;
}

/* ---- writer ---- */

/* Make room for n more bytes, growing the (realloc'ed) buffer if the
 * header's totalSfntSize undercounts the padding or the rebuilt glyf table
 * needs more than its original length.  UFONT_MAX_FILE is the ceiling. */
static int w2_grow(struct w2_out *o, unsigned int n)
{
	unsigned int need = o->len + n;
	unsigned int cap = o->cap ? o->cap : 4096u;
	unsigned char *p;

	if (need < o->len || need > UFONT_MAX_FILE)
		return 0;
	while (cap < need) {
		if (cap > UFONT_MAX_FILE / 2u) {
			cap = UFONT_MAX_FILE;
			break;
		}
		cap *= 2u;
	}
	p = (unsigned char *)realloc(o->p, cap);
	if (!p)
		return 0;
	if (cap > o->cap)
		memset(p + o->cap, 0, cap - o->cap);
	o->p = p;
	o->cap = cap;
	return 1;
}

/* Space for n more bytes without advancing; the caller advances len. */
static unsigned char *w2_space(struct w2_out *o, unsigned int n)
{
	if (n > o->cap - o->len && !w2_grow(o, n))
		return 0;
	return o->p + o->len;
}

static int w2_put(struct w2_out *o, const void *src, unsigned int n)
{
	unsigned char *d = w2_space(o, n);

	if (!d)
		return 0;
	memcpy(d, src, n);
	o->len += n;
	return 1;
}

/* Pad the output to a 4-byte boundary with zeroes. */
static int w2_pad4(struct w2_out *o)
{
	unsigned int n = (4u - (o->len & 3u)) & 3u;
	unsigned char *d = w2_space(o, n);

	if (!d)
		return 0;
	memset(d, 0, n);
	o->len += n;
	return 1;
}

/* sfnt table checksum: the big-endian u32 sum of the 4-byte-aligned data. */
static unsigned int w2_sum(const unsigned char *p, unsigned int n)
{
	unsigned int s = 0, i = 0, k;

	for (; i + 4u <= n; i += 4u)
		s += be32(p + i);
	if (i < n) {
		unsigned int v = 0;

		for (k = 0; k < 4; k++)
			v = (v << 8) | (k < n - i ? p[i + k] : 0u);
		s += v;
	}
	return s;
}

/* ---- glyf reconstruction ---- */

static int w2_with_sign(unsigned int flag, int v)
{
	return (flag & 1u) ? v : -v;
}

/* Decode n triplet-encoded points into out. */
static int w2_triplets(const unsigned char *flags, const unsigned char *in,
		       unsigned int in_size, unsigned int n,
		       struct w2_pt *out, unsigned int *consumed)
{
	unsigned int ti = 0, i;
	int x = 0, y = 0;

	if (n > in_size)
		return 0;
	for (i = 0; i < n; i++) {
		unsigned int flag = flags[i], nb;
		int dx, dy;

		out[i].on = (unsigned char)(!(flag & 0x80u));
		flag &= 0x7fu;
		if (flag < 84u)
			nb = 1;
		else if (flag < 120u)
			nb = 2;
		else if (flag < 124u)
			nb = 3;
		else
			nb = 4;
		if (nb > in_size - ti)
			return 0;
		if (flag < 10u) {
			dx = 0;
			dy = w2_with_sign(flag,
					  (int)((flag & 14u) << 7) + in[ti]);
		} else if (flag < 20u) {
			dx = w2_with_sign(flag,
					  (int)(((flag - 10u) & 14u) << 7) +
					  in[ti]);
			dy = 0;
		} else if (flag < 84u) {
			unsigned int b0 = flag - 20u;
			unsigned int b1 = in[ti];

			dx = w2_with_sign(flag,
					  1 + (int)(b0 & 0x30u) + (int)(b1 >> 4));
			dy = w2_with_sign(flag >> 1,
					  1 + (int)((b0 & 0x0cu) << 2) +
					  (int)(b1 & 0x0fu));
		} else if (flag < 120u) {
			unsigned int b0 = flag - 84u;

			dx = w2_with_sign(flag, 1 + (int)((b0 / 12u) << 8) +
					  in[ti]);
			dy = w2_with_sign(flag >> 1,
					  1 + (int)(((b0 % 12u) >> 2) << 8) +
					  in[ti + 1]);
		} else if (flag < 124u) {
			unsigned int b2 = in[ti + 1];

			dx = w2_with_sign(flag,
					  ((int)in[ti] << 4) + (int)(b2 >> 4));
			dy = w2_with_sign(flag >> 1,
					  (int)((b2 & 0x0fu) << 8) + in[ti + 2]);
		} else {
			dx = w2_with_sign(flag, ((int)in[ti] << 8) + in[ti + 1]);
			dy = w2_with_sign(flag >> 1,
					  ((int)in[ti + 2] << 8) + in[ti + 3]);
		}
		ti += nb;
		x += dx;
		y += dy;
		out[i].x = x;
		out[i].y = y;
	}
	*consumed = ti;
	return 1;
}

/* Bounding box of the decoded points, into the glyph's first 10 bytes. */
static void w2_bbox(unsigned int n, const struct w2_pt *pts, unsigned char *dst)
{
	int xmin = 0, ymin = 0, xmax = 0, ymax = 0;
	unsigned int i;

	if (n) {
		xmin = xmax = pts[0].x;
		ymin = ymax = pts[0].y;
	}
	for (i = 1; i < n; i++) {
		if (pts[i].x < xmin)
			xmin = pts[i].x;
		if (pts[i].x > xmax)
			xmax = pts[i].x;
		if (pts[i].y < ymin)
			ymin = pts[i].y;
		if (pts[i].y > ymax)
			ymax = pts[i].y;
	}
	put16(dst + 2, (unsigned int)(short)xmin);
	put16(dst + 4, (unsigned int)(short)ymin);
	put16(dst + 6, (unsigned int)(short)xmax);
	put16(dst + 8, (unsigned int)(short)ymax);
}

/* Store the point data (flags, x deltas, y deltas) after the end points and
 * instructions.  dst_size bounds every write. */
static int w2_store_points(unsigned int n, const struct w2_pt *pts,
			   unsigned int n_contours,
			   unsigned int instr_len, int overlap,
			   unsigned char *dst, unsigned int dst_size,
			   unsigned int *glyph_size)
{
	unsigned int flag_off = 10u + 2u * n_contours + 2u + instr_len;
	int last_flag = -1, repeat = 0;
	int last_x = 0, last_y = 0;
	unsigned int x_bytes = 0, y_bytes = 0, i, xy;
	int x_off, y_off;

	for (i = 0; i < n; i++) {
		const struct w2_pt *pt = &pts[i];
		int flag = pt->on ? (int)W2_ON_CURVE : 0;
		int dx, dy;

		if (overlap && i == 0)
			flag |= W2_OVERLAP;
		dx = pt->x - last_x;
		dy = pt->y - last_y;
		if (dx == 0) {
			flag |= W2_X_SAME;
		} else if (dx > -256 && dx < 256) {
			flag |= W2_X_SHORT | (dx > 0 ? W2_X_SAME : 0);
			x_bytes++;
		} else {
			x_bytes += 2;
		}
		if (dy == 0) {
			flag |= W2_Y_SAME;
		} else if (dy > -256 && dy < 256) {
			flag |= W2_Y_SHORT | (dy > 0 ? W2_Y_SAME : 0);
			y_bytes++;
		} else {
			y_bytes += 2;
		}
		if (flag == last_flag && repeat != 255) {
			dst[flag_off - 1] |= W2_REPEAT;
			repeat++;
		} else {
			if (repeat) {
				if (flag_off >= dst_size)
					return 0;
				dst[flag_off++] = (unsigned char)repeat;
			}
			if (flag_off >= dst_size)
				return 0;
			dst[flag_off++] = (unsigned char)flag;
			repeat = 0;
		}
		last_x = pt->x;
		last_y = pt->y;
		last_flag = flag;
	}
	if (repeat) {
		if (flag_off >= dst_size)
			return 0;
		dst[flag_off++] = (unsigned char)repeat;
	}
	xy = x_bytes + y_bytes;
	if (xy < x_bytes || flag_off + xy < flag_off ||
	    flag_off + xy > dst_size)
		return 0;
	x_off = (int)flag_off;
	y_off = (int)(flag_off + x_bytes);
	last_x = last_y = 0;
	for (i = 0; i < n; i++) {
		int dx = pts[i].x - last_x;
		int dy = pts[i].y - last_y;

		if (dx == 0) {
			/* same as the previous point */
		} else if (dx > -256 && dx < 256) {
			dst[x_off++] = (unsigned char)(dx < 0 ? -dx : dx);
		} else {
			put16(dst + x_off, (unsigned int)(short)dx);
			x_off += 2;
		}
		last_x += dx;
		if (dy == 0) {
			/* same as the previous point */
		} else if (dy > -256 && dy < 256) {
			dst[y_off++] = (unsigned char)(dy < 0 ? -dy : dy);
		} else {
			put16(dst + y_off, (unsigned int)(short)dy);
			y_off += 2;
		}
		last_y += dy;
	}
	*glyph_size = (unsigned int)y_off;
	return 1;
}

/* Size of the composite glyph record at src->pos, without consuming it. */
static int w2_composite_size(const struct w2_buf *src, unsigned int *size,
			     int *have_instr)
{
	struct w2_buf b = *src;
	unsigned int flags = W2_MORE, start = b.pos;
	int instr = 0;

	while (flags & W2_MORE) {
		unsigned int args = 2u;   /* glyph index */

		if (!w2_u16(&b, &flags))
			return 0;
		if (flags & W2_HAVE_INSTR)
			instr = 1;
		args += (flags & W2_ARG_WORDS) ? 4u : 2u;
		if (flags & W2_HAVE_SCALE)
			args += 2u;
		else if (flags & W2_HAVE_XY)
			args += 4u;
		else if (flags & W2_HAVE_2X2)
			args += 8u;
		if (!w2_skip(&b, args))
			return 0;
	}
	*size = b.pos - start;
	*have_instr = instr;
	return 1;
}

struct w2_glyf {
	unsigned int num_glyphs;
	unsigned int index_format;
	unsigned int *loca;     /* num_glyphs + 1 offsets */
	short *x_mins;
};

/* Rebuild the glyf table into out and fill g->loca/g->x_mins.  out must be
 * positioned at the table's start.  Returns 0 on any inconsistency. */
static int w2_glyf_decode(const unsigned char *data, unsigned int len,
			  struct w2_glyf *g, struct w2_out *out)
{
	const unsigned int nsub = 7;
	struct w2_buf file, ncont, npts, flagsb, glyphs, comp, bbox, instr;
	struct w2_buf *sub[7];
	unsigned int sizes[7], version, opt_flags, i, offset;
	unsigned int glyf_start = out->len;
	const unsigned char *overlap_bitmap = 0;
	unsigned int overlap_len = 0, bbox_bitmap_len;
	struct w2_pt *pts = 0;
	unsigned int pts_cap = 0, *ends = 0, ends_cap = 0;
	int rc = 0;

	file.p = data;
	file.len = len;
	file.pos = 0;
	if (!w2_u16(&file, &version) || !w2_u16(&file, &opt_flags) ||
	    !w2_u16(&file, &g->num_glyphs) || !w2_u16(&file, &g->index_format))
		return 0;
	if (version != 0 || g->num_glyphs == 0)
		return 0;
	offset = (2u + nsub) * 4u;
	if (offset > len)
		return 0;
	for (i = 0; i < nsub; i++) {
		if (!w2_u32(&file, &sizes[i]) || sizes[i] > len - offset)
			return 0;
		offset += sizes[i];
	}
	{
		unsigned int pos = (2u + nsub) * 4u;

		for (i = 0; i < nsub; i++) {
			sub[i] = (i == 0) ? &ncont : (i == 1) ? &npts :
				 (i == 2) ? &flagsb : (i == 3) ? &glyphs :
				 (i == 4) ? &comp : (i == 5) ? &bbox : &instr;
			sub[i]->p = data + pos;
			sub[i]->len = sizes[i];
			sub[i]->pos = 0;
			pos += sizes[i];
		}
	}
	if (opt_flags & 1u) {
		overlap_len = (g->num_glyphs + 7u) >> 3;
		overlap_bitmap = data + offset;
		if (overlap_len > len - offset)
			return 0;
	}
	bbox_bitmap_len = ((g->num_glyphs + 31u) >> 5) << 2;
	if (!w2_skip(&bbox, bbox_bitmap_len))
		return 0;

	g->loca = (unsigned int *)malloc((g->num_glyphs + 1u) *
					 sizeof(unsigned int));
	g->x_mins = (short *)calloc(g->num_glyphs, sizeof(short));
	if (!g->loca || !g->x_mins)
		goto done;

	for (i = 0; i < g->num_glyphs; i++) {
		unsigned int n_contours, glyph_size = 0;
		int have_bbox = (bbox.p[i >> 3] & (0x80u >> (i & 7u))) != 0;
		unsigned char *gbuf = 0;

		if (!w2_u16(&ncont, &n_contours))
			goto done;
		if (n_contours == 0xFFFFu) {
			unsigned int csize, instr_len = 0, gcap;
			int have_instr;

			/* A composite glyph must carry its bounding box. */
			if (!have_bbox ||
			    !w2_composite_size(&comp, &csize, &have_instr))
				goto done;
			if (have_instr && !w2_255u16(&glyphs, &instr_len))
				goto done;
			gcap = 12u + csize + instr_len;
			gbuf = w2_space(out, gcap);
			if (!gbuf)
				goto done;
			put16(gbuf, n_contours);
			if (!w2_take(&bbox, gbuf + 2, 8) ||
			    !w2_take(&comp, gbuf + 10, csize))
				goto done;
			glyph_size = 10u + csize;
			if (have_instr) {
				put16(gbuf + glyph_size, instr_len);
				glyph_size += 2;
				if (!w2_take(&instr, gbuf + glyph_size,
					     instr_len))
					goto done;
				glyph_size += instr_len;
			}
		} else if (n_contours > 0) {
			unsigned int total = 0, j, instr_len = 0;
			unsigned int used = 0, gcap;
			const unsigned char *flagp, *trip;

			if (n_contours > ends_cap) {
				unsigned int *ne = (unsigned int *)realloc(
					ends, n_contours * sizeof(unsigned int));

				if (!ne)
					goto done;
				ends = ne;
				ends_cap = n_contours;
			}
			for (j = 0; j < n_contours; j++) {
				unsigned int n;

				if (!w2_255u16(&npts, &n) ||
				    total + n < total)
					goto done;
				ends[j] = n;
				total += n;
			}
			if (total > flagsb.len - flagsb.pos)
				goto done;
			flagp = flagsb.p + flagsb.pos;
			trip = glyphs.p + glyphs.pos;
			if (total > pts_cap) {
				struct w2_pt *np = (struct w2_pt *)realloc(
					pts, total * sizeof(struct w2_pt));

				if (!np)
					goto done;
				pts = np;
				pts_cap = total;
			}
			if (!w2_triplets(flagp, trip, glyphs.len - glyphs.pos,
					 total, pts, &used))
				goto done;
			flagsb.pos += total;
			if (!w2_skip(&glyphs, used) ||
			    !w2_255u16(&glyphs, &instr_len))
				goto done;
			gcap = 12u + 2u * n_contours + 5u * total +
			       instr_len;
			gbuf = w2_space(out, gcap);
			if (!gbuf)
				goto done;
			put16(gbuf, n_contours);
			if (have_bbox) {
				if (!w2_take(&bbox, gbuf + 2, 8))
					goto done;
			} else {
				w2_bbox(total, pts, gbuf);
			}
			glyph_size = 10u;
			{
				int end = -1;

				for (j = 0; j < n_contours; j++) {
					end += (int)ends[j];
					if (end >= 65536)
						goto done;
					put16(gbuf + glyph_size,
					      (unsigned int)end);
					glyph_size += 2;
				}
			}
			put16(gbuf + glyph_size, instr_len);
			glyph_size += 2;
			if (!w2_take(&instr, gbuf + glyph_size, instr_len))
				goto done;
			glyph_size += instr_len;
			if (!w2_store_points(total, pts, n_contours, instr_len,
					     overlap_bitmap &&
					     (overlap_bitmap[i >> 3] &
					      (0x80u >> (i & 7u))),
					     gbuf, gcap, &glyph_size))
				goto done;
		} else {
			/* An empty glyph must not carry a bounding box. */
			if (have_bbox)
				goto done;
		}

		g->loca[i] = out->len - glyf_start;
		if (glyph_size) {
			if (n_contours > 0)
				g->x_mins[i] = (short)be16(gbuf + 2);
			out->len += glyph_size;
		}
		if (!w2_pad4(out))
			goto done;
	}
	g->loca[g->num_glyphs] = out->len - glyf_start;
	rc = 1;
done:
	free(pts);
	free(ends);
	return rc;
}

/* Rebuild an untransformed hmtx: flags byte, the advance widths, then the
 * left side bearings that were dropped (taken from the glyphs' xMin). */
static int w2_hmtx_decode(const unsigned char *data, unsigned int len,
			  unsigned int num_glyphs, unsigned int num_hmetrics,
			  const short *x_mins, struct w2_out *out,
			  unsigned int *checksum)
{
	struct w2_buf in;
	unsigned int flags, i, lsb, w, *advances = 0, *lsbs = 0;
	int prop, mono, rc = 0;

	in.p = data;
	in.len = len;
	in.pos = 0;
	if (!w2_u8(&in, &flags) || (flags & 0xFCu))
		return 0;
	prop = (flags & 1u) == 0;
	mono = (flags & 2u) == 0;
	if (prop && mono)      /* nothing was transformed */
		return 0;
	if (num_hmetrics < 1 || num_hmetrics > num_glyphs)
		return 0;
	advances = (unsigned int *)malloc(num_hmetrics * sizeof(unsigned int));
	lsbs = (unsigned int *)malloc(num_glyphs * sizeof(unsigned int));
	if (!advances || !lsbs)
		goto done;
	for (i = 0; i < num_hmetrics; i++)
		if (!w2_u16(&in, &advances[i]))
			goto done;
	for (i = 0; i < num_glyphs; i++) {
		if ((i < num_hmetrics && prop) ||
		    (i >= num_hmetrics && mono)) {
			if (!w2_u16(&in, &lsb))
				goto done;
		} else {
			lsb = (unsigned int)(short)x_mins[i];
		}
		lsbs[i] = lsb & 0xFFFFu;
	}
	w = 2u * num_glyphs + 2u * num_hmetrics;
	if (w > out->cap - out->len)
		goto done;
	for (i = 0; i < num_glyphs; i++) {
		unsigned char *d = out->p + out->len;

		if (i < num_hmetrics) {
			put16(d, advances[i]);
			d += 2;
		}
		put16(d, lsbs[i]);
		out->len += 2;
	}
	*checksum = w2_sum(out->p + out->len - w, w);
	rc = 1;
done:
	free(advances);
	free(lsbs);
	return rc;
}

unsigned char *ufont_woff2_decode(const void *data, unsigned int len,
				  unsigned int *out_len)
{
	const unsigned char *src = (const unsigned char *)data;
	struct w2_buf dir;
	struct w2_tab tabs[W2_MAX_TABLES];
	unsigned int ntables, flavor, total_sfnt, comp_len, uncomp = 0;
	unsigned int i, dir_size, need;
	unsigned char *plain = 0;
	struct w2_out out;
	struct w2_glyf glyf;
	unsigned int loca_index = 0, num_hmetrics = 0, head_off = 0;
	int have_glyf = 0, have_loca = 0, glyf_xform = 0, loca_xform = 0;
	int head_found = 0;
	size_t got;

	if (out_len)
		*out_len = 0;
	memset(&glyf, 0, sizeof(glyf));
	if (len < W2_HDR || !ufont_is_woff2(src, len) ||
	    be32(src + 8) != len)
		return 0;
	flavor = be32(src + 4);
	if (flavor != 0x00010000u && flavor != 0x74727565u /* "true" */ &&
	    flavor != 0x4f54544fu /* "OTTO" (CFF outlines) */)
		return 0;      /* collections and unknown flavors are unsupported */
	ntables = be16(src + 12);
	total_sfnt = be32(src + 16);
	comp_len = be32(src + 20);
	if (ntables == 0 || ntables > W2_MAX_TABLES)
		return 0;
	dir_size = 12u + ntables * 16u;
	if (total_sfnt < dir_size || total_sfnt > UFONT_MAX_FILE ||
	    comp_len == 0)
		return 0;

	/* Table directory. */
	dir.p = src + W2_HDR;
	dir.len = len - W2_HDR;
	dir.pos = 0;
	for (i = 0; i < ntables; i++) {
		struct w2_tab *t = &tabs[i];
		unsigned int flag, tag, tlen, ver;

		if (!w2_u8(&dir, &flag))
			return 0;
		if ((flag & W2_COMPLEX) == W2_COMPLEX) {
			if (!w2_u32(&dir, &tag))
				return 0;
		} else {
			tag = w2_known_tags[flag & W2_COMPLEX];
		}
		ver = (flag >> 6) & 3u;
		t->tag = tag;
		/* glyf/loca: version 0 means "transformed", 3 means "as is".
		 * Every other table: version 0 means "as is", anything else
		 * names a transform. */
		t->xform = (tag == W2_T_GLYF || tag == W2_T_LOCA) ?
			   (ver == 0) : (ver != 0);
		if (t->xform && tag != W2_T_GLYF && tag != W2_T_LOCA &&
		    tag != W2_T_HMTX)
			return 0;           /* unknown transform */
		if (!w2_base128(&dir, &t->dst_len))
			return 0;
		tlen = t->dst_len;
		if (t->xform) {
			if (!w2_base128(&dir, &tlen))
				return 0;
			if (tag == W2_T_LOCA && tlen)
				return 0;   /* loca's transform is empty */
		}
		if (uncomp + tlen < uncomp || uncomp + tlen > UFONT_MAX_FILE)
			return 0;
		t->src_off = uncomp;
		t->src_len = tlen;
		uncomp += tlen;
		t->dst_off = 0;
		t->checksum = 0;
		/* The directory is sorted by tag except that `loca` follows
		 * `glyf`, so the order is not checked: hmtx's dependency on a
		 * preceding hhea/glyf is enforced where it is rebuilt. */
		if (tag == W2_T_GLYF) {
			have_glyf = 1;
			glyf_xform = t->xform;
		} else if (tag == W2_T_LOCA) {
			have_loca = 1;
			loca_xform = t->xform;
			loca_index = i;
		}
	}
	/* OTTO files carry CFF outlines instead of glyf/loca. */
	if ((flavor == 0x4f54544fu && (have_glyf || have_loca)) ||
	    (flavor != 0x4f54544fu &&
	     (have_glyf != have_loca || glyf_xform != loca_xform)) ||
	    !uncomp || comp_len > len - W2_HDR - dir.pos)
		return 0;

	/* The tables' data is one Brotli stream. */
	plain = (unsigned char *)malloc(uncomp);
	if (!plain)
		return 0;
	{
		BrotliDecoderState *st;
		const unsigned char *next_in = src + W2_HDR + dir.pos;
		size_t avail_in = comp_len;
		unsigned char *next_out = plain;
		size_t avail_out = uncomp;
		BrotliDecoderResult r;

		st = BrotliDecoderCreateInstance(0, 0, 0);
		if (!st) {
			free(plain);
			return 0;
		}
		r = BrotliDecoderDecompressStream(st, &avail_in, &next_in,
						  &avail_out, &next_out, 0);
		BrotliDecoderDestroyInstance(st);
		got = uncomp - avail_out;
		if (r != BROTLI_DECODER_RESULT_SUCCESS || got != uncomp) {
			free(plain);
			return 0;
		}
	}

	/* The encoder's totalSfntSize normally excludes the per-table
	 * padding (Font Awesome's does), so start from the padded sum of the
	 * directory lengths and let w2_space() grow from there. */
	need = dir_size;
	for (i = 0; i < ntables; i++) {
		if (tabs[i].dst_len > UFONT_MAX_FILE ||
		    need + tabs[i].dst_len + 3u < need ||
		    need + tabs[i].dst_len + 3u > UFONT_MAX_FILE)
			goto fail;
		need += (tabs[i].dst_len + 3u) & ~3u;
	}
	if (need < total_sfnt)
		need = total_sfnt;
	out.p = (unsigned char *)calloc(1, need);
	if (!out.p)
		goto fail;
	out.cap = need;
	out.len = dir_size;

	for (i = 0; i < ntables; i++) {
		struct w2_tab *t = &tabs[i];
		const unsigned char *d = plain + t->src_off;

		if (t->tag == W2_T_GLYF && t->xform) {
			struct w2_tab *loca = &tabs[loca_index];
			unsigned int loca_need, k;

			/* glyf and loca are emitted together here; their
			 * directory entries point wherever that landed. */
			t->dst_off = out.len;
			if (!w2_glyf_decode(d, t->src_len, &glyf, &out))
				goto done;
			t->dst_len = out.len - t->dst_off;
			t->checksum = w2_sum(out.p + t->dst_off, t->dst_len);
			loca_need = (glyf.index_format ? 4u : 2u) *
				    (glyf.num_glyphs + 1u);
			if (loca->dst_len != loca_need ||
			    loca_need > out.cap - out.len)
				goto done;
			loca->dst_off = out.len;
			for (k = 0; k <= glyf.num_glyphs; k++) {
				unsigned int v = glyf.loca[k];

				if (glyf.index_format) {
					put32(out.p + out.len, v);
					out.len += 4;
				} else {
					put16(out.p + out.len, v >> 1);
					out.len += 2;
				}
			}
			loca->dst_len = out.len - loca->dst_off;
			loca->checksum = w2_sum(out.p + loca->dst_off,
						loca->dst_len);
			if (!w2_pad4(&out))
				goto done;
			continue;
		}
		if (t->tag == W2_T_LOCA && t->xform) {
			/* Written by the glyf step above. */
			continue;
		}
		if (t->tag == W2_T_HMTX && t->xform) {
			if (!glyf_xform || !num_hmetrics)
				goto done;
			t->dst_off = out.len;
			if (!w2_hmtx_decode(d, t->src_len, glyf.num_glyphs,
					    num_hmetrics, glyf.x_mins, &out,
					    &t->checksum))
				goto done;
			t->dst_len = out.len - t->dst_off;
			if (!w2_pad4(&out))
				goto done;
			continue;
		}
		/* An untransformed table is copied as is.  head's
		 * checkSumAdjustment is zeroed so the sums stay stable. */
		t->dst_off = out.len;
		t->dst_len = t->src_len;
		if (!w2_put(&out, d, t->src_len))
			goto done;
		if (t->tag == W2_T_HEAD) {
			if (t->src_len < 54)
				goto done;
			memset(out.p + t->dst_off + 8, 0, 4);
			head_off = t->dst_off;
			head_found = 1;
		}
		if (t->tag == W2_T_HHEA) {
			if (t->src_len < 36)
				goto done;
			num_hmetrics = be16(out.p + t->dst_off + 34);
		}
		t->checksum = w2_sum(out.p + t->dst_off, t->dst_len);
		if (!w2_pad4(&out))
			goto done;
	}
	if (!head_found)
		goto done;

	/* sfnt offset table and directory, then head.checkSumAdjustment. */
	{
		unsigned int sel = 0, pow2 = 1, sum;

		put32(out.p, flavor);
		put16(out.p + 4, ntables);
		while (pow2 * 2u <= ntables) {
			sel++;
			pow2 *= 2u;
		}
		put16(out.p + 6, pow2 * 16u);           /* searchRange */
		put16(out.p + 8, sel);                  /* entrySelector */
		put16(out.p + 10, ntables * 16u - pow2 * 16u);
		for (i = 0; i < ntables; i++) {
			unsigned char *r = out.p + 12u + i * 16u;

			put32(r, tabs[i].tag);
			put32(r + 4, tabs[i].checksum);
			put32(r + 8, tabs[i].dst_off);
			put32(r + 12, tabs[i].dst_len);
		}
		/* The sum covers the finished file with the adjustment still
		 * zero; every table was padded, so out.len is 4-byte aligned. */
		sum = w2_sum(out.p, out.len);
		put32(out.p + head_off + 8, 0xB1B0AFBAu - sum);
	}

	free(glyf.loca);
	free(glyf.x_mins);
	free(plain);
	if (out_len)
		*out_len = out.len;
	return out.p;
done:
	free(glyf.loca);
	free(glyf.x_mins);
	free(plain);
	free(out.p);
	return 0;
fail:
	free(plain);
	return 0;
}
