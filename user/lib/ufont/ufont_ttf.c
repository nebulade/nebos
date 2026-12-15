/* Minimal fixed-point TrueType parser and rasterizer.
 *
 * No floats, no hinting, no CFF.  Supports the tables and glyph forms that the
 * Latin-1 Arimo/Liberation subsets use: simple and composite glyphs, cmap
 * format 4, short/long loca, hmtx advances.  Coordinates are scaled to 26.6
 * pixels; coverage is 4x vertical supersampling with exact horizontal spans.
 */
#include "ufont_internal.h"
#include <string.h>

#define TTF_MAX_EDGES 2048

struct ttf_point {
	int x, y;
	unsigned char on;
};

struct ttf_outline {
	int npoints;
	int ncontours;
	unsigned short ends[UFONT_MAX_CONTOURS];
	struct ttf_point points[UFONT_MAX_POINTS];
};

struct ttf_seq_point {
	int x, y;
	unsigned char on;
};

struct ttf_edge {
	int x0, y0, x1, y1;
	signed char dir;
};

static struct ttf_outline comp_outline[4];
static struct ttf_seq_point seq_points[UFONT_MAX_POINTS * 2];
static struct ttf_edge edges[TTF_MAX_EDGES];
static int n_edges;

static unsigned int be16(const unsigned char *p)
{
	return ((unsigned int)p[0] << 8) | p[1];
}

static int sbe16(const unsigned char *p)
{
	return (int)(short)be16(p);
}

static unsigned int be32(const unsigned char *p)
{
	return ((unsigned int)p[0] << 24) | ((unsigned int)p[1] << 16) |
	       ((unsigned int)p[2] << 8) | p[3];
}

static int tag_eq(const unsigned char *p, const char *tag)
{
	return p[0] == (unsigned char)tag[0] &&
	       p[1] == (unsigned char)tag[1] &&
	       p[2] == (unsigned char)tag[2] &&
	       p[3] == (unsigned char)tag[3];
}

static const unsigned char *find_table(const unsigned char *data,
				       unsigned int len, const char *tag,
				       unsigned int *out_len)
{
	unsigned int n, i;
	const unsigned char *dir;

	if (len < 12)
		return 0;
	n = be16(data + 4);
	dir = data + 12;
	if (n > 64 || 12u + n * 16u > len)
		return 0;
	for (i = 0; i < n; i++) {
		const unsigned char *r = dir + i * 16;
		unsigned int off = be32(r + 8);
		unsigned int l = be32(r + 12);

		if (!tag_eq(r, tag))
			continue;
		if (off > len || l > len - off)
			return 0;
		if (out_len)
			*out_len = l;
		return data + off;
	}
	return 0;
}

static int cff_face_init(struct ufont_face *f, const unsigned char *cff,
			 unsigned int len);

int ufont_ttf_load(struct ufont_face *f, const unsigned char *data,
		   unsigned int len)
{
	const unsigned char *head, *maxp, *hhea, *hmtx, *loca, *glyf, *cmap;
	const unsigned char *gpos;
	unsigned int gpos_len = 0;
	unsigned int head_len, maxp_len, hhea_len, hmtx_len, loca_len;
	unsigned int glyf_len, cmap_len, i, nrec;
	unsigned int cmap4_off = 0, cmap12_off = 0;
	int is_cff;

	if (len < 12)
		return -1;
	/* 0x00010000 is TrueType; "true" also appears in older files.  "OTTO"
	 * is a CFF font (the Font Awesome icon faces): no glyf/loca, its
	 * outlines come from the `CFF ` table's Type 2 charstrings. */
	is_cff = data[0] == 'O' && data[1] == 'T' && data[2] == 'T' &&
		 data[3] == 'O';
	if (!is_cff &&
	    !((data[0] == 0 && data[1] == 1 && data[2] == 0 &&
	       data[3] == 0) ||
	      (data[0] == 't' && data[1] == 'r' && data[2] == 'u' &&
	       data[3] == 'e')))
		return -1;
	head = find_table(data, len, "head", &head_len);
	maxp = find_table(data, len, "maxp", &maxp_len);
	hhea = find_table(data, len, "hhea", &hhea_len);
	gpos = find_table(data, len, "GPOS", &gpos_len);
	hmtx = find_table(data, len, "hmtx", &hmtx_len);
	loca = find_table(data, len, "loca", &loca_len);
	glyf = find_table(data, len, "glyf", &glyf_len);
	cmap = find_table(data, len, "cmap", &cmap_len);
	if (!head || !maxp || !hhea || !hmtx || !cmap)
		return -1;
	if (!is_cff && (!loca || !glyf))
		return -1;
	if (head_len < 54 || maxp_len < 6 || hhea_len < 36)
		return -1;
	if (be32(head + 12) != 0x5F0F3CF5u)   /* head.magicNumber */
		return -1;

	for (i = 0; i < 256; i++)
		f->adv_units[i] = 0xFFFFu;
	f->adv_px_size = -1;
	f->data = data;
	f->len = len;
	f->upem = be16(head + 18);
	f->loca_short = sbe16(head + 50) == 0;
	f->num_glyphs = be16(maxp + 4);
	f->ascent = sbe16(hhea + 4);
	f->descent = sbe16(hhea + 6);
	f->line_gap = sbe16(hhea + 8);
	f->num_hmetrics = be16(hhea + 34);
	if (f->upem < 16 || f->upem > 16384 || f->num_glyphs < 1 ||
	    f->num_glyphs > 65535)
		return -1;
	if (f->num_hmetrics < 1 || f->num_hmetrics > f->num_glyphs)
		return -1;
	if (!is_cff &&
	    loca_len < (f->loca_short ?
			(unsigned int)f->num_glyphs * 2u + 2u :
			(unsigned int)f->num_glyphs * 4u + 4u))
		return -1;
	if (hmtx_len < (unsigned int)f->num_hmetrics * 4u)
		return -1;

	/* Pick a format 4 Unicode cmap and/or a format 12 cmap for emoji and
	 * other supplementary-plane codepoints. */
	if (cmap_len < 4)
		return -1;
	nrec = be16(cmap + 2);
	if (nrec > 64 || 4u + nrec * 8u > cmap_len)
		return -1;
	for (i = 0; i < nrec; i++) {
		const unsigned char *r = cmap + 4 + i * 8;
		unsigned int off = be32(r + 4);
		unsigned int plat = be16(r);
		unsigned int enc = be16(r + 2);
		unsigned int fmt;

		if (off + 2 > cmap_len)
			continue;
		fmt = be16(cmap + off);
		if (fmt == 4) {
			if (!cmap4_off ||
			    (plat == 3 && (enc == 0 || enc == 1)))
				cmap4_off = off;
		} else if (fmt == 12) {
			if (!cmap12_off ||
			    (plat == 3 && enc == 10) ||
			    (plat == 0 && enc == 4))
				cmap12_off = off;
		}
	}
	if (!cmap4_off && !cmap12_off)
		return -1;
	if (cmap4_off) {
		if (cmap4_off + 16 > cmap_len ||
		    be16(cmap + cmap4_off + 2) > cmap_len - cmap4_off)
			return -1;
	}
	if (cmap12_off) {
		unsigned int groups;

		if (cmap12_off + 16 > cmap_len ||
		    be32(cmap + cmap12_off + 4) > cmap_len - cmap12_off)
			return -1;
		groups = be32(cmap + cmap12_off + 12);
		if (groups > 65535u ||
		    16u + groups * 12u > cmap_len - cmap12_off)
			return -1;
		f->cmap12 = cmap + cmap12_off;
		f->cmap12_len = be32(cmap + cmap12_off + 4);
		f->cmap12_groups = groups;
	}

	f->loca = loca;
	f->glyf = glyf;
	f->glyf_len = glyf_len;
	f->hmtx = hmtx;
	f->cmap4 = cmap4_off ? cmap + cmap4_off : 0;
	f->cmap4_len = cmap4_off ? be16(cmap + cmap4_off + 2) : 0;
	if (gpos && gpos_len >= 10 && be32(gpos) == 0x00010000u) {
		unsigned int fl = be16(gpos + 6);

		f->gpos = gpos;
		f->gpos_len = gpos_len;
		if (fl + 2 <= gpos_len) {
			unsigned int cnt = be16(gpos + fl);

			if (fl + 2 + cnt * 6u <= gpos_len) {
				for (i = 0; i < cnt; i++) {
					unsigned int rec = fl + 2 + i * 6u;
					unsigned int fo, nlk, j;

					if (gpos[rec] != 'k' ||
					    gpos[rec + 1] != 'e' ||
					    gpos[rec + 2] != 'r' ||
					    gpos[rec + 3] != 'n')
						continue;
					fo = fl + be16(gpos + rec + 4);
					if (fo + 4 > gpos_len)
						continue;
					nlk = be16(gpos + fo + 2);
					for (j = 0; j < nlk &&
					     fo + 4 + j * 2 + 2 <= gpos_len;
					     j++) {
						unsigned int li = be16(gpos + fo + 4 + j * 2);
						unsigned int k;

						for (k = 0; k < f->nkern; k++)
							if (f->kern_lookup[k] == li)
								break;
						if (k == f->nkern &&
						    f->nkern < 8)
							f->kern_lookup[f->nkern++] =
								(unsigned short)li;
					}
				}
			}
		}
	}
	if (is_cff) {
		const unsigned char *cff;
		unsigned int cff_len;

		cff = find_table(data, len, "CFF ", &cff_len);
		if (!cff || cff_face_init(f, cff, cff_len) != 0)
			return -1;
	}
	return 0;
}

static int cmap4_lookup(const struct ufont_face *f, unsigned int cp)
{
	const unsigned char *c = f->cmap4;
	unsigned int seg, i, end, start, delta, range;

	if (!c || f->cmap4_len < 16 || cp > 0xFFFFu)
		return 0;
	seg = be16(c + 6) / 2u;
	if (seg == 0 || 16u + seg * 8u > f->cmap4_len)
		return 0;
	for (i = 0; i < seg; i++) {
		end = be16(c + 14 + i * 2);
		if (cp > end)
			continue;
		start = be16(c + 16 + seg * 2 + i * 2);
		if (cp < start)
			return 0;
		delta = be16(c + 16 + seg * 4 + i * 2);
		range = be16(c + 16 + seg * 6 + i * 2);
		if (range == 0)
			return (int)((cp + delta) & 0xFFFFu);
		{
			unsigned int ro = 16u + seg * 6u + i * 2u;
			unsigned int addr = ro + range + (cp - start) * 2u;
			unsigned int g;

			if (addr + 2u > f->cmap4_len)
				return 0;
			g = be16(c + addr);
			if (g)
				g = (g + delta) & 0xFFFFu;
			return (int)g;
		}
	}
	return 0;
}

static int cmap12_lookup(const struct ufont_face *f, unsigned int cp)
{
	const unsigned char *c = f->cmap12;
	unsigned int lo = 0, hi;

	if (!c || f->cmap12_len < 16)
		return 0;
	hi = f->cmap12_groups;
	while (lo < hi) {
		unsigned int mid = lo + (hi - lo) / 2;
		const unsigned char *g = c + 16u + mid * 12u;
		unsigned int start = be32(g);
		unsigned int end = be32(g + 4);
		unsigned int glyph = be32(g + 8);

		if (cp < start) {
			hi = mid;
		} else if (cp > end) {
			lo = mid + 1;
		} else {
			unsigned int id = glyph + (cp - start);

			return id <= 0xFFFFu ? (int)id : 0;
		}
	}
	return 0;
}

int ufont_ttf_glyph_index(const struct ufont_face *f, unsigned int cp)
{
	int g;

	if (!f)
		return 0;
	if (cp <= 0xFFFFu) {
		g = cmap4_lookup(f, cp);
		if (g)
			return g;
	}
	return cmap12_lookup(f, cp);
}

static const unsigned char *glyph_data(const struct ufont_face *f, int glyph,
				       unsigned int *size)
{
	unsigned int a, b;

	if (glyph < 0 || glyph >= f->num_glyphs)
		return 0;
	if (f->loca_short) {
		a = be16(f->loca + glyph * 2u) * 2u;
		b = be16(f->loca + glyph * 2u + 2u) * 2u;
	} else {
		a = be32(f->loca + glyph * 4u);
		b = be32(f->loca + glyph * 4u + 4u);
	}
	if (b <= a || b > f->glyf_len)
		return 0;
	if (size)
		*size = b - a;
	return f->glyf + a;
}

static unsigned int advance_units(const struct ufont_face *f, int glyph)
{
	if (glyph < 0 || glyph >= f->num_glyphs)
		glyph = 0;
	if (glyph >= f->num_hmetrics)
		glyph = f->num_hmetrics - 1;
	return be16(f->hmtx + glyph * 4u);
}

static int scale_advance(const struct ufont_face *f, unsigned int units,
			 int px)
{
	return (int)((units * (unsigned int)px * 64u + (unsigned int)f->upem / 2u)
		     / (unsigned int)f->upem);
}

int ufont_ttf_advance(const struct ufont_face *f, int glyph, int px)
{
	return scale_advance(f, advance_units(f, glyph), px);
}

int ufont_ttf_cp_advance(const struct ufont_face *f, unsigned int cp, int px)
{
	unsigned int units;

	if (!f)
		return 0;
	if (cp < 256u) {
		/* The cache is not part of the face's identity: writing it
		 * through a const face is fine. */
		unsigned short *c = ((struct ufont_face *)f)->adv_units;
		struct ufont_face *m = (struct ufont_face *)f;

		if (m->adv_px_size != px) {
			int i;

			for (i = 0; i < 256; i++)
				m->adv_px[i] = -1;
			m->adv_px_size = px;
		}
		if (m->adv_px[cp] >= 0)
			return m->adv_px[cp];
		units = c[cp];
		if (units == 0xFFFFu) {
			units = advance_units(f, ufont_ttf_glyph_index(f, cp));
			if (units != 0xFFFFu)
				c[cp] = (unsigned short)units;
		}
		m->adv_px[cp] = scale_advance(f, units, px);
		return m->adv_px[cp];
	}
	units = advance_units(f, ufont_ttf_glyph_index(f, cp));
	return scale_advance(f, units, px);
}

/* ---- GPOS pair kerning ---- */

static int gpos_coverage(const struct ufont_face *f, const unsigned char *p,
			 int gid)
{
	const unsigned char *end = f->gpos + f->gpos_len;
	int fmt, cnt, lo, hi;

	if (!p || p < f->gpos || p + 4 > end)
		return -1;
	fmt = be16(p);
	if (fmt == 1) {
		cnt = be16(p + 2);
		if (p + 4 + cnt * 2 > end)
			return -1;
		lo = 0;
		hi = cnt - 1;
		while (lo <= hi) {
			int mid = (lo + hi) >> 1;
			int g = be16(p + 4 + mid * 2);

			if (g == gid)
				return mid;
			if (g < gid)
				lo = mid + 1;
			else
				hi = mid - 1;
		}
		return -1;
	}
	if (fmt == 2) {
		cnt = be16(p + 2);
		if (p + 4 + cnt * 6 > end)
			return -1;
		lo = 0;
		hi = cnt - 1;
		while (lo <= hi) {
			int mid = (lo + hi) >> 1;
			const unsigned char *r = p + 4 + mid * 6;
			int s = be16(r), e = be16(r + 2);

			if (gid < s)
				hi = mid - 1;
			else if (gid > e)
				lo = mid + 1;
			else
				return be16(r + 4) + gid - s;
		}
	}
	return -1;
}

static int gpos_class(const struct ufont_face *f, const unsigned char *p,
		      int gid)
{
	const unsigned char *end = f->gpos + f->gpos_len;
	int fmt, cnt, lo, hi;

	if (!p || p < f->gpos || p + 4 > end)
		return 0;
	fmt = be16(p);
	if (fmt == 1) {
		int start = be16(p + 2), n = be16(p + 4);

		if (gid < start || gid >= start + n)
			return 0;
		if (p + 6 + (gid - start) * 2 + 2 > end)
			return 0;
		return be16(p + 6 + (gid - start) * 2);
	}
	if (fmt == 2) {
		cnt = be16(p + 2);
		if (p + 4 + cnt * 6 > end)
			return 0;
		lo = 0;
		hi = cnt - 1;
		while (lo <= hi) {
			int mid = (lo + hi) >> 1;
			const unsigned char *r = p + 4 + mid * 6;
			int s = be16(r), e = be16(r + 2);

			if (gid < s)
				hi = mid - 1;
			else if (gid > e)
				lo = mid + 1;
			else
				return be16(r + 4);
		}
	}
	return 0;
}

static int gpos_vfields(unsigned int vf)
{
	int n = 0;

	while (vf) {
		n += (int)(vf & 1u);
		vf >>= 1;
	}
	return n;
}

static int gpos_xadvance(const unsigned char *rec, unsigned int vf)
{
	int idx = 0, bit;

	for (bit = 0; bit < 16; bit++) {
		if (!(vf & (1u << bit)))
			continue;
		if (bit == 2)
			return sbe16(rec + idx * 2);
		idx++;
	}
	return 0;
}

/* PairPos subtable; returns 1 when the pair matched (val may be 0). */
static int gpos_pairpos(const struct ufont_face *f, const unsigned char *p,
			int g1, int g2, int *out)
{
	const unsigned char *end = f->gpos + f->gpos_len;
	int fmt, cov_off, vf1, vf2, ci, recsz;

	if (!p || p < f->gpos || p + 10 > end)
		return 0;
	fmt = be16(p);
	cov_off = be16(p + 2);
	vf1 = be16(p + 4);
	vf2 = be16(p + 6);
	recsz = (gpos_vfields((unsigned int)vf1) +
		 gpos_vfields((unsigned int)vf2)) * 2;
	if (fmt == 1) {
		int cnt, lo, hi;

		ci = gpos_coverage(f, p + cov_off, g1);
		if (ci < 0)
			return 0;
		cnt = be16(p + 8);
		if (ci >= cnt || p + 10 + ci * 2 + 2 > end)
			return 0;
		{
			int pso = be16(p + 10 + ci * 2);
			const unsigned char *ps = p + pso;
			int n2, rs = recsz;

			if (!ps || ps < f->gpos || ps + 2 > end)
				return 0;
			n2 = be16(ps);
			if (ps + 2 + n2 * (2 + rs) > end)
				n2 = (int)((end - ps - 2) / (2 + rs));
			lo = 0;
			hi = n2 - 1;
			while (lo <= hi) {
				int mid = (lo + hi) >> 1;
				const unsigned char *rec = ps + 2 +
					mid * (2 + rs);
				int sg = be16(rec);

				if (sg == g2) {
					*out = gpos_xadvance(rec + 2,
							     (unsigned int)vf1);
					return 1;
				}
				if (sg < g2)
					lo = mid + 1;
				else
					hi = mid - 1;
			}
		}
		return 0;
	}
	if (fmt == 2) {
		int cd1, cd2, c1, c2, k1, k2;
		const unsigned char *rec;

		if (p + 16 > end)
			return 0;
		ci = gpos_coverage(f, p + cov_off, g1);
		if (ci < 0)
			return 0;
		cd1 = be16(p + 8);
		cd2 = be16(p + 10);
		c1 = be16(p + 12);
		c2 = be16(p + 14);
		if (!c1 || !c2)
			return 0;
		k1 = gpos_class(f, p + cd1, g1);
		k2 = gpos_class(f, p + cd2, g2);
		if (k1 >= c1 || k2 >= c2)
			return 0;
		rec = p + 16 + ((long)k1 * c2 + k2) * recsz;
		if (rec + recsz > end)
			return 0;
		*out = gpos_xadvance(rec, (unsigned int)vf1);
		return 1;
	}
	return 0;
}

static int gpos_pair_lookup(const struct ufont_face *f, unsigned int li,
			    int g1, int g2, int *out)
{
	const unsigned char *g = f->gpos;
	unsigned int len = f->gpos_len;
	int ll, base, type, scnt, j;

	if (!g || len < 10)
		return 0;
	ll = be16(g + 8);
	if (ll + 2 > (int)len)
		return 0;
	if (li >= be16(g + ll))
		return 0;
	base = ll + be16(g + ll + 2 + li * 2);
	if (base < 0 || base + 6 > (int)len)
		return 0;
	type = be16(g + base);
	if (type != 2 && type != 9)
		return 0;
	scnt = be16(g + base + 4);
	for (j = 0; j < scnt; j++) {
		int st, eff = type, val;

		if (base + 6 + j * 2 + 2 > (int)len)
			break;
		st = base + be16(g + base + 6 + j * 2);
		if (type == 9) {
			if (st + 8 > (int)len || be16(g + st) != 1)
				continue;
			eff = be16(g + st + 2);
			st = st + (int)be32(g + st + 4);
			if (st <= 0 || st >= (int)len)
				continue;
		}
		if (eff != 2)
			continue;
		if (gpos_pairpos(f, g + st, g1, g2, &val)) {
			*out = val;
			return 1;
		}
	}
	return 0;
}

static int scale_units_signed(const struct ufont_face *f, int units, int px)
{
	long long v = (long long)units * px * 64;

	if (v >= 0)
		return (int)((v + f->upem / 2) / f->upem);
	return -(int)((-v + f->upem / 2) / f->upem);
}

int ufont_ttf_kerning_cp(const struct ufont_face *f, unsigned int cp1,
			 unsigned int cp2, int px)
{
	int g1, g2, total = 0, i;

	if (!f || !f->gpos || !f->nkern || px < 4)
		return 0;
	g1 = ufont_ttf_glyph_index(f, cp1);
	g2 = ufont_ttf_glyph_index(f, cp2);
	if (!g1 || !g2)
		return 0;
	for (i = 0; i < f->nkern; i++) {
		int val;

		if (gpos_pair_lookup(f, f->kern_lookup[i], g1, g2, &val))
			total += val;
	}
	return scale_units_signed(f, total, px);
}

static int load_simple(const struct ufont_face *f, const unsigned char *g,
		       unsigned int glen, struct ttf_outline *out)
{
	int ncontours = sbe16(g);
	(void)f;
	int i, j, npoints, flags, repeats;
	unsigned int off;
	unsigned char flag;
	int x, y;

	if (ncontours < 0 || ncontours > UFONT_MAX_CONTOURS)
		return -1;
	if (glen < 12u + (unsigned int)ncontours * 2u)
		return -1;
	out->ncontours = ncontours;
	for (i = 0; i < ncontours; i++)
		out->ends[i] = be16(g + 10 + i * 2);
	npoints = ncontours ? (int)out->ends[ncontours - 1] + 1 : 0;
	if (npoints < 0 || npoints > UFONT_MAX_POINTS)
		return -1;
	off = 10u + (unsigned int)ncontours * 2u;
	if (off + 2u > glen)
		return -1;
	off += 2u + be16(g + off);     /* skip instructions */
	if (off > glen)
		return -1;

	/* Flags, with the repeat bit expanded. */
	{
		unsigned char flags_buf[UFONT_MAX_POINTS];
		int n = 0;

		while (n < npoints) {
			if (off >= glen)
				return -1;
			flag = g[off++];
			flags_buf[n++] = flag;
			if (flag & 0x08) {
				if (off >= glen)
					return -1;
				repeats = g[off++];
				while (repeats-- > 0 && n < npoints)
					flags_buf[n++] = flag;
			}
		}
		for (i = 0; i < npoints; i++) {
			flags = flags_buf[i];
			out->points[i].on = (flags & 0x01) != 0;
			out->points[i].x = 0;
			out->points[i].y = 0;
		}
		/* X deltas. */
		x = 0;
		for (i = 0; i < npoints; i++) {
			flags = flags_buf[i];
			if (flags & 0x02) {
				if (off >= glen)
					return -1;
				j = g[off++];
				x += (flags & 0x10) ? j : -j;
			} else if (!(flags & 0x10)) {
				if (off + 2u > glen)
					return -1;
				x += sbe16(g + off);
				off += 2;
			}
			out->points[i].x = x;
		}
		/* Y deltas. */
		y = 0;
		for (i = 0; i < npoints; i++) {
			flags = flags_buf[i];
			if (flags & 0x04) {
				if (off >= glen)
					return -1;
				j = g[off++];
				y += (flags & 0x20) ? j : -j;
			} else if (!(flags & 0x20)) {
				if (off + 2u > glen)
					return -1;
				y += sbe16(g + off);
				off += 2;
			}
			out->points[i].y = y;
		}
	}
	out->npoints = npoints;
	return 0;
}

/* ---- CFF (Type 2 charstrings) ----
 *
 * Font Awesome's WOFF2 faces are OTTO/CFF fonts (no glyf table), so the icon
 * font could not load.  The charstrings are interpreted into the same
 * quadratic outline the TrueType loader builds: cubics are approximated by
 * recursive quadratics, lines and moves map directly, hints are skipped and
 * subroutines are called with the Type 2 bias. */

struct cff_idx {
	const unsigned char *p;
	unsigned int len;
	unsigned int count;
	unsigned int off_size;
};

struct cff_run {
	const struct ufont_face *f;
	struct ttf_outline *out;
	const struct cff_idx *gsub, *lsub;
	long long x, y;
	int start;           /* first point of the open contour, -1 none */
	int open;
	unsigned int nstems;
	long long stack[48];
	int sp;
	int depth;
};

static unsigned int cff_off(const unsigned char *p, unsigned int os)
{
	unsigned int v = 0, i;

	for (i = 0; i < os; i++)
		v = (v << 8) | p[i];
	return v;
}

static int cff_read_index(const unsigned char *d, unsigned int avail,
			  unsigned int off, struct cff_idx *ix)
{
	const unsigned char *p;
	unsigned int count, os, total, last;

	if (off > avail || avail - off < 2)
		return -1;
	p = d + off;
	count = be16(p);
	if (count == 0) {
		ix->p = p;
		ix->len = 2;
		ix->count = 0;
		ix->off_size = 0;
		return 0;
	}
	if (avail - off < 3)
		return -1;
	os = p[2];
	if (os < 1 || os > 4)
		return -1;
	total = 3u + (count + 1u) * os;
	if (total > avail - off)
		return -1;
	last = cff_off(p + 3u + count * os, os);
	if (last < 1 || last - 1u > avail - off - total)
		return -1;
	ix->p = p;
	ix->len = total + (last - 1u);
	ix->count = count;
	ix->off_size = os;
	return 0;
}

static const unsigned char *cff_entry(const struct cff_idx *ix,
				       unsigned int i, unsigned int *len)
{
	const unsigned char *p;
	unsigned int os, base, a, b;

	if (!ix || !ix->p || i >= ix->count || ix->off_size == 0)
		return 0;
	p = ix->p;
	os = ix->off_size;
	base = 3u + (ix->count + 1u) * os;
	a = cff_off(p + 3u + i * os, os);
	b = cff_off(p + 3u + (i + 1u) * os, os);
	if (a < 1 || b < a || b - 1u > ix->len - base)
		return 0;
	if (len)
		*len = b - a;
	return p + base + a - 1u;
}

/* DICT operand: returns 0 and the value (integer units; reals become 0). */
static int cff_dict_num(const unsigned char *p, unsigned int len,
			unsigned int *ip, int *val)
{
	unsigned int i = *ip;
	unsigned char b0;

	if (i >= len)
		return -1;
	b0 = p[i++];
	if (b0 == 28) {
		if (i + 2 > len)
			return -1;
		*val = (int)(short)(((unsigned int)p[i] << 8) | p[i + 1]);
		i += 2;
	} else if (b0 == 29) {
		if (i + 4 > len)
			return -1;
		*val = (int)be32(p + i);
		i += 4;
	} else if (b0 == 30) {
		int done = 0;

		while (i < len && !done) {
			unsigned char b = p[i++];

			if ((b >> 4) == 0x0F || (b & 0x0F) == 0x0F)
				done = 1;
		}
		*val = 0;
	} else if (b0 >= 32 && b0 <= 246) {
		*val = (int)b0 - 139;
	} else if (b0 >= 247 && b0 <= 250) {
		if (i >= len)
			return -1;
		*val = ((int)b0 - 247) * 256 + (int)p[i++] + 108;
	} else if (b0 >= 251 && b0 <= 254) {
		if (i >= len)
			return -1;
		*val = -(((int)b0 - 251) * 256) - (int)p[i++] - 108;
	} else if (b0 == 255) {
		if (i + 4 > len)
			return -1;
		*val = (int)(short)be16(p + i);
		i += 4;
	} else {
		return -1;
	}
	*ip = i;
	return 0;
}

/* Top DICT: CharStrings (17), Private (18: size then offset); a 12 30 ROS
 * operator marks a CID-keyed font, which this reader does not handle. */
static int cff_top_dict(const unsigned char *p, unsigned int len,
			unsigned int *cs_off, unsigned int *priv_size,
			unsigned int *priv_off, int *is_cid)
{
	unsigned int i = 0;
	int st[48], sp = 0;

	while (i < len) {
		unsigned char b = p[i];

		if (b >= 32 || b == 28 || b == 29 || b == 30 || b == 255) {
			int v;

			if (cff_dict_num(p, len, &i, &v) != 0)
				return -1;
			if (sp < 48)
				st[sp++] = v;
			continue;
		}
		if (b == 12) {
			if (i + 1 >= len)
				return -1;
			if (p[i + 1] == 30)
				*is_cid = 1;
			i += 2;
			sp = 0;
			continue;
		}
		i++;
		if (b == 17 && sp >= 1)
			*cs_off = (unsigned int)st[sp - 1];
		else if (b == 18 && sp >= 2) {
			*priv_size = (unsigned int)st[sp - 2];
			*priv_off = (unsigned int)st[sp - 1];
		}
		sp = 0;
	}
	return 0;
}

/* Private DICT: Subrs (19), relative to the Private DICT's offset. */
static int cff_priv_dict(const unsigned char *p, unsigned int len,
			 unsigned int *subrs_off)
{
	unsigned int i = 0;
	int st[48], sp = 0;

	while (i < len) {
		unsigned char b = p[i];

		if (b >= 32 || b == 28 || b == 29 || b == 30 || b == 255) {
			int v;

			if (cff_dict_num(p, len, &i, &v) != 0)
				return -1;
			if (sp < 48)
				st[sp++] = v;
			continue;
		}
		if (b == 12) {
			if (i + 1 >= len)
				return -1;
			i += 2;
			sp = 0;
			continue;
		}
		i++;
		if (b == 19 && sp >= 1)
			*subrs_off = (unsigned int)st[sp - 1];
		sp = 0;
	}
	return 0;
}

static int cff_face_init(struct ufont_face *f, const unsigned char *cff,
			 unsigned int len)
{
	struct cff_idx name, top, str, gsub, cs, lsub;
	unsigned int hdr, off, cs_off = 0, priv_size = 0, priv_off = 0;
	unsigned int subrs_rel = 0;
	int is_cid = 0;

	if (len < 4 || cff[0] != 1)
		return -1;
	hdr = cff[2];
	if (hdr < 4 || hdr > len)
		return -1;
	if (cff_read_index(cff, len, hdr, &name) != 0)
		return -1;
	off = hdr + name.len;
	if (off > len || cff_read_index(cff, len, off, &top) != 0)
		return -1;
	off += top.len;
	if (off > len || cff_read_index(cff, len, off, &str) != 0)
		return -1;
	off += str.len;
	if (off > len || cff_read_index(cff, len, off, &gsub) != 0)
		return -1;
	if (top.count != 1)
		return -1;
	{
		unsigned int dl;
		const unsigned char *td = cff_entry(&top, 0, &dl);

		if (!td || cff_top_dict(td, dl, &cs_off, &priv_size,
					&priv_off, &is_cid) != 0)
			return -1;
	}
	if (is_cid || !cs_off)
		return -1;
	if (cff_read_index(cff, len, cs_off, &cs) != 0 || cs.count < 1)
		return -1;
	f->is_cff = 1;
	f->cff = cff;
	f->cff_len = len;
	f->cff_cs_off = cs_off;
	f->cff_gsub_off = off;
	f->cff_lsub_off = 0;
	if (cs.count < (unsigned int)f->num_glyphs)
		f->num_glyphs = (int)cs.count;
	if (priv_size && priv_off <= len && priv_size <= len - priv_off) {
		if (cff_priv_dict(cff + priv_off, priv_size, &subrs_rel) == 0 &&
		    subrs_rel && priv_off + subrs_rel < len &&
		    cff_read_index(cff, len, priv_off + subrs_rel, &lsub) == 0)
			f->cff_lsub_off = priv_off + subrs_rel;
	}
	return 0;
}

static void cff_add(struct cff_run *r, long long fx, long long fy, int on)
{
	struct ttf_outline *o = r->out;
	long long x = fx >= 0 ? (fx + 32768) >> 16 : -((-fx + 32768) >> 16);
	long long y = fy >= 0 ? (fy + 32768) >> 16 : -((-fy + 32768) >> 16);

	if (!r->open || o->npoints >= UFONT_MAX_POINTS)
		return;
	o->points[o->npoints].x = (int)x;
	o->points[o->npoints].y = (int)y;
	o->points[o->npoints].on = (unsigned char)(on ? 1 : 0);
	o->npoints++;
}

static void cff_close(struct cff_run *r)
{
	struct ttf_outline *o = r->out;

	if (r->open && r->start >= 0 && o->npoints > r->start &&
	    o->ncontours < UFONT_MAX_CONTOURS)
		o->ends[o->ncontours++] = (unsigned short)(o->npoints - 1);
	r->open = 0;
	r->start = -1;
}

static void cff_move(struct cff_run *r, long long nx, long long ny)
{
	struct ttf_outline *o = r->out;

	if (r->open)
		cff_close(r);
	r->x = nx;
	r->y = ny;
	r->start = o->npoints;
	r->open = 1;
	cff_add(r, nx, ny, 1);
}

static void cff_line(struct cff_run *r, long long nx, long long ny)
{
	r->x = nx;
	r->y = ny;
	cff_add(r, nx, ny, 1);
}

/* One cubic from the current point to (x3,y3), as quadratics.  The
 * quadratic control of a cubic is (3(P1+P2) - (P0+P3))/4; subdivide until
 * its midpoint is within ~upem/128 of the cubic's. */
static void cff_cubic(struct cff_run *r, long long x0, long long y0,
		      long long x1, long long y1, long long x2, long long y2,
		      long long x3, long long y3, int depth)
{
	long long qx = (3 * (x1 + x2) - (x0 + x3)) / 4;
	long long qy = (3 * (y1 + y2) - (y0 + y3)) / 4;
	long long mx = (x0 + 3 * x1 + 3 * x2 + x3) / 8;
	long long my = (y0 + 3 * y1 + 3 * y2 + y3) / 8;
	long long qmx = (x0 + 2 * qx + x3) / 4;
	long long qmy = (y0 + 2 * qy + y3) / 4;
	long long tol = ((long long)r->f->upem << 16) / 128;
	long long dx = mx - qmx, dy = my - qmy;

	if (dx < 0)
		dx = -dx;
	if (dy < 0)
		dy = -dy;
	if ((dx <= tol && dy <= tol) || depth >= 5) {
		cff_add(r, qx, qy, 0);
		cff_add(r, x3, y3, 1);
		return;
	}
	{
		long long x01 = (x0 + x1) / 2, y01 = (y0 + y1) / 2;
		long long x12 = (x1 + x2) / 2, y12 = (y1 + y2) / 2;
		long long x23 = (x2 + x3) / 2, y23 = (y2 + y3) / 2;
		long long x012 = (x01 + x12) / 2, y012 = (y01 + y12) / 2;
		long long x123 = (x12 + x23) / 2, y123 = (y12 + y23) / 2;
		long long xm = (x012 + x123) / 2, ym = (y012 + y123) / 2;

		cff_cubic(r, x0, y0, x01, y01, x012, y012, xm, ym,
			  depth + 1);
		cff_cubic(r, xm, ym, x123, y123, x23, y23, x3, y3,
			  depth + 1);
	}
}

static void cff_curve(struct cff_run *r, long long x1, long long y1,
		      long long x2, long long y2, long long x3, long long y3)
{
	long long x0 = r->x, y0 = r->y;

	r->x = x3;
	r->y = y3;
	if (!r->open)
		return;
	cff_cubic(r, x0, y0, x1, y1, x2, y2, x3, y3, 0);
}

static int cff_bias(unsigned int n)
{
	return n < 1240 ? 107 : n < 33900 ? 1131 : 32768;
}

/* Width is the first extra operand of a stem/move/endchar operator. */
static void cff_drop_width(struct cff_run *r)
{
	int i;

	for (i = 1; i < r->sp; i++)
		r->stack[i - 1] = r->stack[i];
	r->sp--;
}

static int cff_exec(struct cff_run *r, const unsigned char *p,
		    unsigned int len, int depth)
{
	unsigned int i = 0;
	int k;

	if (depth > 10)
		return -1;
	while (i < len) {
		unsigned char b = p[i];
		long long v, *st = r->stack;

		if (b >= 32 || b == 28 || b == 255) {
			if (b >= 32 && b <= 246) {
				v = (long long)b - 139;
				i++;
				v <<= 16;
			} else if (b >= 247 && b <= 250) {
				if (i + 1 >= len)
					return -1;
				v = ((long long)b - 247) * 256 + p[i + 1] + 108;
				i += 2;
				v <<= 16;
			} else if (b >= 251 && b <= 254) {
				if (i + 1 >= len)
					return -1;
				v = -(((long long)b - 251) * 256) - p[i + 1] - 108;
				i += 2;
				v <<= 16;
			} else if (b == 28) {
				if (i + 2 >= len)
					return -1;
				v = (long long)(short)(((unsigned int)p[i + 1] << 8) |
						       p[i + 2]);
				i += 3;
				v <<= 16;
			} else {
				if (i + 4 >= len)
					return -1;
				v = (long long)(int)be32(p + i + 1);
				i += 5;
			}
			if (r->sp < 48)
				st[r->sp++] = v;
			continue;
		}
		if (b == 12) {
			unsigned char op2;

			if (i + 1 >= len)
				return -1;
			op2 = p[i + 1];
			i += 2;
			if (op2 == 34 && r->sp >= 7) {
				/* hflex: two cubics in one argument run. */
				int s = r->sp - 7;
				long long x = r->x, y = r->y;

				cff_curve(r, x + st[s], y,
					  x + st[s] + st[s + 1], y + st[s + 2],
					  x + st[s] + st[s + 1] + st[s + 3],
					  y + st[s + 2]);
				x = r->x;
				cff_curve(r, x + st[s + 4], y + st[s + 2],
					  x + st[s + 4] + st[s + 5], y,
					  x + st[s + 4] + st[s + 5] + st[s + 6],
					  y);
			} else if (op2 == 35 && r->sp >= 13) {
				int s = r->sp - 13;
				long long x, y;

				cff_curve(r, r->x + st[s], r->y + st[s + 1],
					  r->x + st[s] + st[s + 2],
					  r->y + st[s + 1] + st[s + 3],
					  r->x + st[s] + st[s + 2] + st[s + 4],
					  r->y + st[s + 1] + st[s + 3] + st[s + 5]);
				x = r->x;
				y = r->y;
				cff_curve(r, x + st[s + 6], y + st[s + 7],
					  x + st[s + 6] + st[s + 8],
					  y + st[s + 7] + st[s + 9],
					  x + st[s + 6] + st[s + 8] + st[s + 10],
					  y + st[s + 7] + st[s + 9] + st[s + 11]);
			}
			r->sp = 0;
			continue;
		}
		i++;
		switch (b) {
		case 1: case 3: case 18: case 23:
			if (r->sp & 1)
				cff_drop_width(r);
			r->nstems += (unsigned int)r->sp / 2u;
			r->sp = 0;
			break;
		case 19: case 20:
			if (r->sp) {
				if (r->sp & 1)
					cff_drop_width(r);
				r->nstems += (unsigned int)r->sp / 2u;
				r->sp = 0;
			}
			i += (r->nstems + 7u) / 8u;
			if (i > len)
				return -1;
			break;
		case 4:
			if (r->sp > 1)
				cff_drop_width(r);
			if (r->sp >= 1)
				cff_move(r, r->x, r->y + st[r->sp - 1]);
			r->sp = 0;
			break;
		case 21:
			if (r->sp > 2)
				cff_drop_width(r);
			if (r->sp >= 2)
				cff_move(r, r->x + st[r->sp - 2],
					 r->y + st[r->sp - 1]);
			r->sp = 0;
			break;
		case 22:
			if (r->sp > 1)
				cff_drop_width(r);
			if (r->sp >= 1)
				cff_move(r, r->x + st[r->sp - 1], r->y);
			r->sp = 0;
			break;
		case 5:
			for (k = 0; k + 1 < r->sp; k += 2)
				cff_line(r, r->x + st[k], r->y + st[k + 1]);
			r->sp = 0;
			break;
		case 6: /* hlineto */
			for (k = 0; k < r->sp; k++) {
				if ((k & 1) == 0)
					cff_line(r, r->x + st[k], r->y);
				else
					cff_line(r, r->x, r->y + st[k]);
			}
			r->sp = 0;
			break;
		case 7: /* vlineto */
			for (k = 0; k < r->sp; k++) {
				if ((k & 1) == 0)
					cff_line(r, r->x, r->y + st[k]);
				else
					cff_line(r, r->x + st[k], r->y);
			}
			r->sp = 0;
			break;
		case 8:
			for (k = 0; k + 5 < r->sp; k += 6)
				cff_curve(r, r->x + st[k], r->y + st[k + 1],
					  r->x + st[k] + st[k + 2],
					  r->y + st[k + 1] + st[k + 3],
					  r->x + st[k] + st[k + 2] + st[k + 4],
					  r->y + st[k + 1] + st[k + 3] + st[k + 5]);
			r->sp = 0;
			break;
		case 10: case 29:
			if (r->sp < 1)
				break;
			{
				long long n = st[--r->sp];
				const struct cff_idx *ix = b == 10 ?
					r->lsub : r->gsub;
				const unsigned char *sp2;
				unsigned int sl;

				if (!ix)
					return -1;
				n += cff_bias(ix->count);
				if (n < 0 || n >= (long long)ix->count)
					return -1;
				sp2 = cff_entry(ix, (unsigned int)n, &sl);
				if (!sp2 || cff_exec(r, sp2, sl, depth + 1) != 0)
					return -1;
			}
			break;
		case 11:
			return 0;
		case 14:
			if (r->sp & 1)
				cff_drop_width(r);
			r->sp = 0;
			return 0;
		case 24:
			k = 0;
			for (; k + 7 < r->sp; k += 6)
				cff_curve(r, r->x + st[k], r->y + st[k + 1],
					  r->x + st[k] + st[k + 2],
					  r->y + st[k + 1] + st[k + 3],
					  r->x + st[k] + st[k + 2] + st[k + 4],
					  r->y + st[k + 1] + st[k + 3] + st[k + 5]);
			if (k + 1 < r->sp)
				cff_line(r, r->x + st[k], r->y + st[k + 1]);
			r->sp = 0;
			break;
		case 25:
			k = 0;
			for (; k + 7 < r->sp; k += 2)
				cff_line(r, r->x + st[k], r->y + st[k + 1]);
			if (k + 5 < r->sp)
				cff_curve(r, r->x + st[k], r->y + st[k + 1],
					  r->x + st[k] + st[k + 2],
					  r->y + st[k + 1] + st[k + 3],
					  r->x + st[k] + st[k + 2] + st[k + 4],
					  r->y + st[k + 1] + st[k + 3] + st[k + 5]);
			r->sp = 0;
			break;
		case 26: { /* vvcurveto: [dx1] dy1 dx2 dy2 dy3 */
			int s = 0;
			long long dx = 0;

			if (r->sp & 1)
				dx = st[s++];
			for (; s + 3 < r->sp; s += 4) {
				cff_curve(r, r->x + dx, r->y + st[s],
					  r->x + dx + st[s + 1],
					  r->y + st[s] + st[s + 2],
					  r->x + dx + st[s + 1],
					  r->y + st[s] + st[s + 2] + st[s + 3]);
				dx = 0;
			}
			r->sp = 0;
			break;
		}
		case 27: { /* hhcurveto: [dy1] dx1 dx2 dy2 dx3 */
			int s = 0;
			long long dy = 0;

			if (r->sp & 1)
				dy = st[s++];
			for (; s + 3 < r->sp; s += 4) {
				cff_curve(r, r->x + st[s], r->y + dy,
					  r->x + st[s] + st[s + 1],
					  r->y + dy + st[s + 2],
					  r->x + st[s] + st[s + 1] + st[s + 3],
					  r->y + dy + st[s + 2]);
				dy = 0;
			}
			r->sp = 0;
			break;
		}
		case 30: case 31: { /* vhcurveto / hvcurveto */
			int s = 0, horiz = b == 31;

			while (s + 3 < r->sp) {
				int last = (r->sp - s == 5);
				long long a0 = st[s], a1 = st[s + 1];
				long long a2 = st[s + 2], a3 = st[s + 3];
				long long ex = 0, ey = 0;

				if (horiz) {
					ex = last ? st[s + 4] : 0;
					cff_curve(r, r->x + a0, r->y,
						  r->x + a0 + a1, r->y + a2,
						  r->x + a0 + a1 + ex,
						  r->y + a2 + a3);
				} else {
					ey = last ? st[s + 4] : 0;
					cff_curve(r, r->x, r->y + a0,
						  r->x + a1, r->y + a0 + a2,
						  r->x + a1 + a3,
						  r->y + a0 + a2 + ey);
				}
				s += last ? 5 : 4;
				horiz = !horiz;
			}
			r->sp = 0;
			break;
		}
		default:
			r->sp = 0;
			break;
		}
	}
	return 0;
}

static int load_cff_glyph(const struct ufont_face *f, int glyph,
			  struct ttf_outline *out)
{
	struct cff_idx cs, gs, ls;
	const struct cff_idx *gp = 0, *lp = 0;
	const unsigned char *p;
	unsigned int len;
	struct cff_run r;

	out->npoints = 0;
	out->ncontours = 0;
	if (cff_read_index(f->cff, f->cff_len, f->cff_cs_off, &cs) != 0)
		return -1;
	if (glyph < 0 || (unsigned int)glyph >= cs.count)
		return 0;
	p = cff_entry(&cs, (unsigned int)glyph, &len);
	if (!p || len == 0)
		return 0;
	if (f->cff_gsub_off &&
	    cff_read_index(f->cff, f->cff_len, f->cff_gsub_off, &gs) == 0) {
		gp = &gs;
	}
	if (f->cff_lsub_off &&
	    cff_read_index(f->cff, f->cff_len, f->cff_lsub_off, &ls) == 0) {
		lp = &ls;
	}
	memset(&r, 0, sizeof(r));
	r.f = f;
	r.out = out;
	r.gsub = gp;
	r.lsub = lp;
	r.start = -1;
	if (cff_exec(&r, p, len, 0) != 0)
		return -1;
	cff_close(&r);
	return 0;
}

static int load_glyph(const struct ufont_face *f, int glyph,
		      struct ttf_outline *out, int depth);

static int load_composite(const struct ufont_face *f, const unsigned char *g,
			  unsigned int glen, struct ttf_outline *out, int depth)
{
	unsigned int off = 10;
	int any = 0;

	out->npoints = 0;
	out->ncontours = 0;
	if (depth >= 4)
		return -1;
	for (;;) {
		unsigned int flags, comp, args[2];
		int dx, dy, i, a, b, c, d;
		struct ttf_outline *co;

		if (off + 4u > glen)
			return -1;
		flags = be16(g + off);
		comp = be16(g + off + 2);
		off += 4;
		if (flags & 0x0001) {
			if (off + 4u > glen)
				return -1;
			args[0] = (unsigned int)sbe16(g + off);
			args[1] = (unsigned int)sbe16(g + off + 2);
			off += 4;
		} else {
			if (off + 2u > glen)
				return -1;
			args[0] = (unsigned int)(signed char)g[off];
			args[1] = (unsigned int)(signed char)g[off + 1];
			off += 2;
		}
		a = 0x10000; b = 0; c = 0; d = 0x10000;
		if (flags & 0x0008) {
			if (off + 2u > glen)
				return -1;
			a = d = sbe16(g + off) * 4;       /* F2Dot14 -> 16.16 */
			off += 2;
		} else if (flags & 0x0040) {
			if (off + 4u > glen)
				return -1;
			a = sbe16(g + off) * 4;
			d = sbe16(g + off + 2) * 4;
			off += 4;
		} else if (flags & 0x0080) {
			if (off + 8u > glen)
				return -1;
			a = sbe16(g + off) * 4;
			b = sbe16(g + off + 2) * 4;
			c = sbe16(g + off + 4) * 4;
			d = sbe16(g + off + 6) * 4;
			off += 8;
		}
		if (comp >= (unsigned int)f->num_glyphs ||
		    depth + 1 >= 4)
			return -1;
		co = &comp_outline[depth + 1];
		if (load_glyph(f, (int)comp, co, depth + 1) != 0)
			return -1;

		/* Apply the component transform in font units. */
		for (i = 0; i < co->npoints; i++) {
			int x = co->points[i].x;
			int y = co->points[i].y;

			co->points[i].x = (a * x + c * y) >> 16;
			co->points[i].y = (b * x + d * y) >> 16;
		}
		dx = 0;
		dy = 0;
		if (flags & 0x0002) {
			dx = (int)args[0];
			dy = (int)args[1];
			if ((flags & 0x0800) && !(flags & 0x1000)) {
				int tx = (a * dx + c * dy) >> 16;
				int ty = (b * dx + d * dy) >> 16;

				dx = tx;
				dy = ty;
			}
		} else {
			int p1 = (int)args[0];
			int p2 = (int)args[1];

			if (p1 >= 0 && p1 < out->npoints &&
			    p2 >= 0 && p2 < co->npoints) {
				dx = out->points[p1].x - co->points[p2].x;
				dy = out->points[p1].y - co->points[p2].y;
			}
		}
		if (out->npoints + co->npoints > UFONT_MAX_POINTS ||
		    out->ncontours + co->ncontours > UFONT_MAX_CONTOURS)
			return -1;
		for (i = 0; i < co->npoints; i++) {
			out->points[out->npoints + i] = co->points[i];
			out->points[out->npoints + i].x += dx;
			out->points[out->npoints + i].y += dy;
		}
		for (i = 0; i < co->ncontours; i++)
			out->ends[out->ncontours + i] =
				(unsigned short)(co->ends[i] + out->npoints);
		out->npoints += co->npoints;
		out->ncontours += co->ncontours;
		any = 1;
		if (!(flags & 0x0020))
			break;
	}
	return any ? 0 : -1;
}

static int load_glyph(const struct ufont_face *f, int glyph,
		      struct ttf_outline *out, int depth)
{
	const unsigned char *g;
	unsigned int glen;
	int ncontours;

	if (f->is_cff)
		return load_cff_glyph(f, glyph, out);
	g = glyph_data(f, glyph, &glen);
	if (!g)
		return -1;
	if (glen < 10)
		return -1;
	ncontours = sbe16(g);
	if (ncontours >= 0)
		return load_simple(f, g, glen, out);
	return load_composite(f, g, glen, out, depth);
}

static int scale_coord(const struct ufont_face *f, int v, int px)
{
	return (int)(((long)v * (long)px * 64L +
		      (long)f->upem / 2L) / (long)f->upem);
}

static int floor_div64(int v)
{
	return v >= 0 ? v / 64 : -((-v + 63) / 64);
}

static int ceil_div64(int v)
{
	return v >= 0 ? (v + 63) / 64 : -((-v) / 64);
}

int ufont_ttf_bbox(const struct ufont_face *f, int glyph, int px,
		   int *xoff, int *yoff, int *w, int *h)
{
	static struct ttf_outline out;
	int i, minx, miny, maxx, maxy, x0, y0, x1, y1;

	*xoff = 0;
	*yoff = 0;
	*w = 0;
	*h = 0;
	if (load_glyph(f, glyph, &out, 0) != 0 || out.npoints == 0)
		return 0;
	minx = maxx = scale_coord(f, out.points[0].x, px);
	miny = maxy = -scale_coord(f, out.points[0].y, px);
	for (i = 1; i < out.npoints; i++) {
		int x = scale_coord(f, out.points[i].x, px);
		int y = -scale_coord(f, out.points[i].y, px);

		if (x < minx) minx = x;
		if (x > maxx) maxx = x;
		if (y < miny) miny = y;
		if (y > maxy) maxy = y;
	}
	x0 = floor_div64(minx);
	y0 = floor_div64(miny);
	x1 = ceil_div64(maxx);
	y1 = ceil_div64(maxy);
	if (x1 <= x0) x1 = x0 + 1;
	if (y1 <= y0) y1 = y0 + 1;
	*xoff = x0;
	*yoff = y0;
	*w = x1 - x0;
	*h = y1 - y0;
	if (*w > 512 || *h > 512) {
		*w = *h = 0;
		return 0;
	}
	return 0;
}

static void add_edge(int x0, int y0, int x1, int y1)
{
	signed char dir;

	if (y0 == y1 || n_edges >= TTF_MAX_EDGES)
		return;
	dir = 1;
	if (y0 > y1) {
		int t;
		t = x0; x0 = x1; x1 = t;
		t = y0; y0 = y1; y1 = t;
		dir = -1;
	}
	edges[n_edges].x0 = x0;
	edges[n_edges].y0 = y0;
	edges[n_edges].x1 = x1;
	edges[n_edges].y1 = y1;
	edges[n_edges].dir = dir;
	n_edges++;
}

static void flatten_quad(int x0, int y0, int cx, int cy, int x1, int y1,
			 int depth)
{
	long dx = (long)x1 - x0;
	long dy = (long)y1 - y0;
	long cross = dx * ((long)cy - y0) - dy * ((long)cx - x0);
	long lim = (dx < 0 ? -dx : dx) + (dy < 0 ? -dy : dy);

	if (lim < 1)
		lim = 1;
	if (cross < 0)
		cross = -cross;
	if (depth >= 8 || cross <= lim * 2L) {
		add_edge(x0, y0, x1, y1);
		return;
	}
	{
		int q0x = (x0 + cx) / 2, q0y = (y0 + cy) / 2;
		int q1x = (cx + x1) / 2, q1y = (cy + y1) / 2;
		int mx = (q0x + q1x) / 2, my = (q0y + q1y) / 2;

		flatten_quad(x0, y0, q0x, q0y, mx, my, depth + 1);
		flatten_quad(mx, my, q1x, q1y, x1, y1, depth + 1);
	}
}

static void build_edges(const struct ufont_face *f, int px,
			const struct ttf_outline *out)
{
	int c, start = 0;

	n_edges = 0;
	for (c = 0; c < out->ncontours; c++) {
		int end = out->ends[c];
		int count = end - start + 1;
		int first_on = -1, i, n = 0;

		if (count <= 1) {
			start = end + 1;
			continue;
		}
		for (i = 0; i < count; i++)
			if (out->points[start + i].on) {
				first_on = i;
				break;
			}
		if (first_on < 0) {
			/* All off-curve: insert a midpoint between every pair
			 * and start at the midpoint before the first point. */
			for (i = 0; i < count; i++) {
				int a = start + i;
				int b = start + ((i + 1) % count);

				if (n < (int)(sizeof(seq_points) /
					      sizeof(seq_points[0]))) {
					seq_points[n].x =
						(out->points[a].x +
						 out->points[b].x) / 2;
					seq_points[n].y =
						(out->points[a].y +
						 out->points[b].y) / 2;
					seq_points[n].on = 1;
					n++;
				}
				if (n < (int)(sizeof(seq_points) /
					      sizeof(seq_points[0]))) {
					seq_points[n] = (struct ttf_seq_point){
						out->points[b].x,
						out->points[b].y,
						out->points[b].on
					};
					n++;
				}
			}
		} else {
			/* Rotate to the first on-curve point and insert
			 * midpoints between consecutive off-curve points. */
			for (i = 0; i < count; i++) {
				int idx = start + (first_on + i) % count;
				struct ttf_seq_point p;

				p.x = out->points[idx].x;
				p.y = out->points[idx].y;
				p.on = out->points[idx].on;
				if (n > 0 && !seq_points[n - 1].on && !p.on) {
					seq_points[n].x =
						(seq_points[n - 1].x + p.x) / 2;
					seq_points[n].y =
						(seq_points[n - 1].y + p.y) / 2;
					seq_points[n].on = 1;
					n++;
				}
				seq_points[n++] = p;
				if (n >= (int)(sizeof(seq_points) /
					       sizeof(seq_points[0])))
					break;
			}
		}

		for (i = 0; i < n; i++) {
			struct ttf_seq_point a = seq_points[i];
			struct ttf_seq_point b = seq_points[(i + 1) % n];
			int ax = scale_coord(f, a.x, px);
			int ay = -scale_coord(f, a.y, px);
			int bx = scale_coord(f, b.x, px);
			int by = -scale_coord(f, b.y, px);

			if (b.on) {
				add_edge(ax, ay, bx, by);
			} else {
				struct ttf_seq_point d =
					seq_points[(i + 2) % n];
				int cx = bx, cy = by;
				int dx = scale_coord(f, d.x, px);
				int dy = -scale_coord(f, d.y, px);

				flatten_quad(ax, ay, cx, cy, dx, dy, 0);
				i++;    /* the next point is consumed */
			}
		}
		start = end + 1;
	}
}

/* Add horizontal coverage of [xa, xb] (26.6, relative to xoff) to mask. */
static void add_span(unsigned char *mask, int w, int h, int row,
		     int xa, int xb)
{
	int pa, pb, p;
	(void)h;

	if (xa < 0)
		xa = 0;
	if (xb > w * 64)
		xb = w * 64;
	if (xb <= xa)
		return;
	pa = xa / 64;
	pb = (xb + 63) / 64;
	if (pa < 0)
		pa = 0;
	if (pb > w)
		pb = w;
	for (p = pa; p < pb; p++) {
		int l = p * 64;
		int r = (p + 1) * 64;
		int cov;
		int v;

		if (l < xa) l = xa;
		if (r > xb) r = xb;
		cov = r - l;
		if (cov <= 0)
			continue;
		v = mask[row * w + p] + cov;
		if (v > 255)
			v = 255;
		mask[row * w + p] = (unsigned char)v;
	}
}

int ufont_ttf_raster(const struct ufont_face *f, int glyph, int px,
		     int xoff, int yoff, int w, int h, unsigned char *mask)
{
	static struct ttf_outline out;
	int row, sub;

	if (w <= 0 || h <= 0 || !mask)
		return 0;
	if (load_glyph(f, glyph, &out, 0) != 0 || out.npoints == 0)
		return 0;
	build_edges(f, px, &out);
	if (n_edges == 0)
		return 0;

	for (row = 0; row < h; row++) {
		for (sub = 0; sub < 4; sub++) {
			int sy = ((yoff + row) * 64) + sub * 16 + 8;
			static int xs[TTF_MAX_EDGES];
			static signed char dirs[TTF_MAX_EDGES];
			int n = 0, i, j, wind = 0, span = 0, span_x = 0;

			for (i = 0; i < n_edges; i++) {
				const struct ttf_edge *e = &edges[i];
				long dy, num, x;

				if (sy < e->y0 || sy >= e->y1)
					continue;
				dy = (long)e->y1 - e->y0;
				if (dy == 0)
					continue;
				num = (long)(sy - e->y0) *
				      ((long)e->x1 - e->x0);
				x = e->x0 + num / dy;
				if (n < TTF_MAX_EDGES) {
					xs[n] = (int)x;
					dirs[n] = e->dir;
					n++;
				}
			}
			/* Insertion sort by x. */
			for (i = 1; i < n; i++) {
				int xv = xs[i];
				signed char dv = dirs[i];

				j = i - 1;
				while (j >= 0 && xs[j] > xv) {
					xs[j + 1] = xs[j];
					dirs[j + 1] = dirs[j];
					j--;
				}
				xs[j + 1] = xv;
				dirs[j + 1] = dv;
			}
			wind = 0;
			span = 0;
			span_x = 0;
			for (i = 0; i < n; i++) {
				if (wind == 0) {
					span_x = xs[i];
					span = 1;
				}
				wind += dirs[i];
				if (wind == 0 && span) {
					int xa = span_x - (xoff * 64);
					int xb = xs[i] - (xoff * 64);

					if (xb > xa)
						add_span(mask, w, h, row,
							 xa, xb);
					span = 0;
				}
			}
		}
	}
	return 0;
}
