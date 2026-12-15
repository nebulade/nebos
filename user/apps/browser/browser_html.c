/* browser_html: see browser_html.h.  A deliberately tolerant parser: bad
 * nesting is repaired, unknown tags are transparent, and the CSS engine only
 * implements the properties in the browser's documented subset. */

#include "browser_html.h"
#include <stdlib.h>
#include <string.h>

/* Character classes for the HTML/CSS scanners: a table lookup the
 * compiler inlines (the browser is -Os, which left these as calls; the
 * selector matcher made hundreds of millions of them on a script-heavy
 * page). */
#define CH_SPACE 1
#define CH_IDENT 2
static const unsigned char ch_class[256] = {
	[' '] = CH_SPACE, ['\t'] = CH_SPACE, ['\n'] = CH_SPACE,
	['\r'] = CH_SPACE, ['\f'] = CH_SPACE,
	['a' ... 'z'] = CH_IDENT, ['A' ... 'Z'] = CH_IDENT,
	['0' ... '9'] = CH_IDENT, ['-'] = CH_IDENT, ['_'] = CH_IDENT,
};

static inline __attribute__((always_inline)) int is_space(char c)
{
	return ch_class[(unsigned char)c] & CH_SPACE;
}

static inline __attribute__((always_inline)) int is_ident(char c)
{
	return ch_class[(unsigned char)c] & CH_IDENT;
}

static void split_cache_clear(void);
static void anc_filter_invalidate(void);

/* ---- storage (one document per process) ----
 *
 * The node/text/attribute arenas are allocated from the ring-3 heap, not
 * static BSS: a large article needs several MB and the process image lives
 * in the 4 MB user window.  heap_reset() on navigation releases them with
 * the rest of the page heap. */
static struct br_rule rule_fallback[BR_RULE_FALLBACK];
static struct br_decl decl_fallback[BR_RULE_FALLBACK * 8];
static char css_store[BR_CSS_SIZE];
static int root_font_px = 16;
/* Distinct background-image URLs per page (app stores give every card an
 * icon through an inline style). */
#define BR_BG_URLS 512
/* Background URLs live in one pool: a data: URL (Infima's menu chevron is
 * an inline SVG) is far longer than a fixed slot. */
#define BR_BG_URL_POOL (128 * 1024)
#define BR_BG_URL_MAX  8191
static const char *bg_urls[BR_BG_URLS];
static char bg_url_pool[BR_BG_URL_POOL];
static unsigned int bg_url_pool_used;
static unsigned int bg_url_count;

/* @font-face definitions, one document at a time.  The URL is resolved by
 * the browser against `base` (the sheet URL, or the page URL for <style>). */
struct br_font_def {
	char family[BR_FACE_FAMILY];
	char url[BR_FACE_URL];
	char url2[BR_FACE_URL];     /* fallback src entry, or "" */
	char base[192];
	unsigned short wmin, wmax;  /* font-weight descriptor (a range for
				     * variable fonts) */
	unsigned char italic;       /* font-style italic/oblique */
	unsigned char family_id;    /* first entry of the same family */
	unsigned char used;         /* a font-family declaration names it */
};
static struct br_font_def font_defs[BR_MAX_FACES];
static int font_face_count;
static char font_base[192];

static void font_reset(void)
{
	memset(font_defs, 0, sizeof(font_defs));
	font_face_count = 0;
	font_base[0] = '\0';
}

void br_set_font_base(const char *base)
{
	unsigned int i = 0;

	if (!base)
		base = "";
	while (base[i] && i + 1 < sizeof(font_base)) {
		font_base[i] = base[i];
		i++;
	}
	font_base[i] = '\0';
}

int br_font_face_count(void)
{
	return font_face_count;
}

const char *br_font_face_url(int id)
{
	if (id < 1 || id > font_face_count)
		return "";
	return font_defs[id - 1].url;
}

const char *br_font_face_url2(int id)
{
	if (id < 1 || id > font_face_count)
		return "";
	return font_defs[id - 1].url2;
}

const char *br_font_face_base(int id)
{
	if (id < 1 || id > font_face_count)
		return "";
	return font_defs[id - 1].base[0] ? font_defs[id - 1].base :
					   font_base;
}

const char *br_font_face_family(int id)
{
	if (id < 1 || id > font_face_count)
		return "";
	return font_defs[id - 1].family;
}

int br_font_face_info(int id, struct br_font_face_info *out)
{
	const struct br_font_def *f;

	if (id < 1 || id > font_face_count || !out)
		return -1;
	f = &font_defs[id - 1];
	out->family_id = f->family_id;
	out->wmin = f->wmin;
	out->wmax = f->wmax;
	out->italic = f->italic;
	out->used = f->used;
	return 0;
}

const char *br_bg_image_url(unsigned int idx)
{
	if (idx >= bg_url_count)
		return "";
	return bg_urls[idx];
}

unsigned int br_root_font_px(void)
{
	return (unsigned int)root_font_px;
}

/* ---- tag table ---- */

struct tag_name {
	const char *name;
	unsigned char tag;
};

static const struct tag_name tag_names[] = {
	{ "html", BR_TAG_HTML }, { "head", BR_TAG_HEAD },
	{ "body", BR_TAG_BODY }, { "title", BR_TAG_TITLE },
	{ "style", BR_TAG_STYLE }, { "script", BR_TAG_SCRIPT },
	{ "meta", BR_TAG_META }, { "link", BR_TAG_LINK },
	{ "base", BR_TAG_BASE }, { "noscript", BR_TAG_NOSCRIPT },
	{ "template", BR_TAG_TEMPLATE },
	{ "p", BR_TAG_P }, { "div", BR_TAG_DIV }, { "span", BR_TAG_SPAN },
	{ "a", BR_TAG_A }, { "b", BR_TAG_B }, { "strong", BR_TAG_STRONG },
	{ "i", BR_TAG_I }, { "em", BR_TAG_EM }, { "u", BR_TAG_U },
	{ "code", BR_TAG_CODE }, { "font", BR_TAG_FONT },
	{ "small", BR_TAG_SMALL }, { "big", BR_TAG_BIG },
	{ "br", BR_TAG_BR }, { "hr", BR_TAG_HR }, { "img", BR_TAG_IMG },
	{ "picture", BR_TAG_PICTURE },
	{ "h1", BR_TAG_H1 }, { "h2", BR_TAG_H2 }, { "h3", BR_TAG_H3 },
	{ "h4", BR_TAG_H4 }, { "h5", BR_TAG_H5 }, { "h6", BR_TAG_H6 },
	{ "ul", BR_TAG_UL }, { "ol", BR_TAG_OL }, { "li", BR_TAG_LI },
	{ "blockquote", BR_TAG_BLOCKQUOTE }, { "pre", BR_TAG_PRE },
	{ "center", BR_TAG_CENTER }, { "table", BR_TAG_TABLE },
	{ "thead", BR_TAG_THEAD }, { "tbody", BR_TAG_TBODY },
	{ "tfoot", BR_TAG_TFOOT }, { "tr", BR_TAG_TR },
	{ "td", BR_TAG_TD }, { "th", BR_TAG_TH },
	{ "caption", BR_TAG_CAPTION }, { "form", BR_TAG_FORM },
	{ "input", BR_TAG_INPUT }, { "button", BR_TAG_BUTTON },
	{ "label", BR_TAG_LABEL }, { "select", BR_TAG_SELECT },
	{ "option", BR_TAG_OPTION }, { "textarea", BR_TAG_TEXTAREA },
	{ "iframe", BR_TAG_IFRAME }, { "svg", BR_TAG_SVG },
	{ "video", BR_TAG_VIDEO }, { "audio", BR_TAG_AUDIO },
	{ "canvas", BR_TAG_CANVAS }, { "object", BR_TAG_OBJECT },
	{ "main", BR_TAG_MAIN }, { "header", BR_TAG_HEADER },
	{ "footer", BR_TAG_FOOTER }, { "nav", BR_TAG_NAV },
	{ "section", BR_TAG_SECTION }, { "article", BR_TAG_ARTICLE },
	{ "aside", BR_TAG_ASIDE }, { "figure", BR_TAG_FIGURE },
	{ "figcaption", BR_TAG_FIGCAPTION }, { "details", BR_TAG_DETAILS },
	{ "summary", BR_TAG_SUMMARY }, { "dl", BR_TAG_DL },
	{ "dt", BR_TAG_DT }, { "dd", BR_TAG_DD },
	{ "address", BR_TAG_ADDRESS }, { "mark", BR_TAG_MARK },
	{ "time", BR_TAG_TIME }, { "abbr", BR_TAG_ABBR },
	{ "cite", BR_TAG_CITE }, { "q", BR_TAG_Q }, { "s", BR_TAG_S },
	{ "strike", BR_TAG_STRIKE }, { "sub", BR_TAG_SUB },
	{ "sup", BR_TAG_SUP }, { "bgsound", BR_TAG_BGSOUND },
	{ "embed", BR_TAG_EMBED }, { "param", BR_TAG_PARAM },
	{ "source", BR_TAG_SOURCE }, { "track", BR_TAG_TRACK },
	{ "wbr", BR_TAG_WBR }, { "area", BR_TAG_AREA },
	{ "col", BR_TAG_COL }, { "colgroup", BR_TAG_COLGROUP },
	{ 0, 0 }
};

const char *br_tag_name(unsigned int tag)
{
	unsigned int i;

	for (i = 0; tag_names[i].name; i++)
		if (tag_names[i].tag == tag)
			return tag_names[i].name;
	return "?";
}

static unsigned int s_len(const char *s);

#define TAG_HASH_SIZE 128

static unsigned char tag_hash_idx[TAG_HASH_SIZE];
static int tag_hash_ready;
/* tag -> its one name (no tag has two), for compound_match(). */
static const char *tag_name_of[BR_TAG_MAX];

static unsigned int tag_hash_key(const char *name, unsigned int len)
{
	unsigned int i, h = 2166136261u;

	for (i = 0; i < len; i++) {
		h ^= (unsigned char)name[i];
		h *= 16777619u;
	}
	return h & (TAG_HASH_SIZE - 1);
}

static void tag_hash_build(void)
{
	unsigned int i;

	for (i = 0; i < TAG_HASH_SIZE; i++)
		tag_hash_idx[i] = 0xFF;
	for (i = 0; tag_names[i].name; i++) {
		unsigned int h = tag_hash_key(tag_names[i].name,
					      s_len(tag_names[i].name));

		while (tag_hash_idx[h] != 0xFF)
			h = (h + 1) & (TAG_HASH_SIZE - 1);
		tag_hash_idx[h] = (unsigned char)i;
		if (tag_names[i].tag < BR_TAG_MAX)
			tag_name_of[tag_names[i].tag] = tag_names[i].name;
	}
	tag_hash_ready = 1;
}

unsigned int br_tag_from_name(const char *name)
{
	char lower[16];
	unsigned int i, len, h;
	unsigned char idx;

	for (i = 0; i < 15 && name[i]; i++) {
		char c = name[i];

		if (c >= 'A' && c <= 'Z')
			c = (char)(c - 'A' + 'a');
		lower[i] = c;
	}
	lower[i] = '\0';
	len = i;
	if (!tag_hash_ready)
		tag_hash_build();
	h = tag_hash_key(lower, len);
	for (;;) {
		idx = tag_hash_idx[h];
		if (idx == 0xFF)
			return BR_TAG_UNKNOWN;
		{
			const char *n = tag_names[idx].name;
			unsigned int j;

			for (j = 0; lower[j] && n[j] == lower[j]; j++)
				;
			if (!lower[j] && !n[j])
				return tag_names[idx].tag;
		}
		h = (h + 1) & (TAG_HASH_SIZE - 1);
	}
}

int br_tag_is_void(unsigned int tag)
{
	switch (tag) {
	case BR_TAG_BR: case BR_TAG_HR: case BR_TAG_IMG:
	case BR_TAG_META: case BR_TAG_LINK: case BR_TAG_BASE:
	case BR_TAG_INPUT: case BR_TAG_EMBED: case BR_TAG_PARAM:
	case BR_TAG_SOURCE: case BR_TAG_TRACK: case BR_TAG_WBR:
	case BR_TAG_AREA: case BR_TAG_COL:
		return 1;
	default:
		return 0;
	}
}

int br_tag_is_block(unsigned int tag)
{
	switch (tag) {
	case BR_TAG_HTML: case BR_TAG_BODY: case BR_TAG_P:
	case BR_TAG_DIV: case BR_TAG_H1: case BR_TAG_H2: case BR_TAG_H3:
	case BR_TAG_H4: case BR_TAG_H5: case BR_TAG_H6:
	case BR_TAG_UL: case BR_TAG_OL: case BR_TAG_LI:
	case BR_TAG_BLOCKQUOTE: case BR_TAG_PRE: case BR_TAG_CENTER:
	case BR_TAG_TABLE: case BR_TAG_THEAD: case BR_TAG_TBODY:
	case BR_TAG_TFOOT: case BR_TAG_TR: case BR_TAG_CAPTION:
	case BR_TAG_FORM: case BR_TAG_MAIN: case BR_TAG_HEADER:
	case BR_TAG_FOOTER: case BR_TAG_NAV: case BR_TAG_SECTION:
	case BR_TAG_ARTICLE: case BR_TAG_ASIDE: case BR_TAG_FIGURE:
	case BR_TAG_FIGCAPTION: case BR_TAG_DETAILS: case BR_TAG_SUMMARY:
	case BR_TAG_PICTURE:
	case BR_TAG_DL: case BR_TAG_DT: case BR_TAG_DD:
	case BR_TAG_ADDRESS: case BR_TAG_HR:
		return 1;
	default:
		return 0;
	}
}

/* ---- string / entity helpers ---- */

static unsigned int s_len(const char *s)
{
	unsigned int n = 0;

	while (s && s[n])
		n++;
	return n;
}

static void s_copy(char *d, const char *s, unsigned int cap)
{
	unsigned int i = 0;

	if (!cap)
		return;
	while (s && s[i] && i + 1 < cap) {
		d[i] = s[i];
		i++;
	}
	d[i] = '\0';
}

static int ci_eq_n(const char *a, const char *b, unsigned int n)
{
	unsigned int i;

	for (i = 0; i < n; i++) {
		char ca = a[i], cb = b[i];

		if (ca >= 'A' && ca <= 'Z')
			ca = (char)(ca - 'A' + 'a');
		if (cb >= 'A' && cb <= 'Z')
			cb = (char)(cb - 'A' + 'a');
		if (ca != cb)
			return 0;
	}
	return 1;
}

#define CURSOR_CSS_(e, css, file) css,
static const char *const css_cursor_names[CURSOR_COUNT] = {
	CURSOR_LIST(CURSOR_CSS_)
};
#undef CURSOR_CSS_

/* CSS `cursor`: the keyword after the last comma (url() images before it
 * are not supported, so the fallback keyword is what counts).  Returns
 * BR_CURSOR_AUTO for auto, the shape + 1 for a known keyword, and -1 for
 * anything else (the declaration is then ignored). */
static int parse_cursor(const char *v, unsigned int n)
{
	unsigned int a = 0, b, i;

	for (i = 0; i < n; i++)
		if (v[i] == ',')
			a = i + 1;
	while (a < n && (v[a] == ' ' || v[a] == '\t' || v[a] == '\n'))
		a++;
	b = a;
	while (b < n && ((v[b] >= 'a' && v[b] <= 'z') ||
			 (v[b] >= 'A' && v[b] <= 'Z') || v[b] == '-'))
		b++;
	if (b == a)
		return -1;
	if (b - a == 4 && ci_eq_n(v + a, "auto", 4))
		return BR_CURSOR_AUTO;
	if (b - a == 4 && ci_eq_n(v + a, "none", 4))
		return CURSOR_DEFAULT + 1;
	for (i = 0; i < CURSOR_COUNT; i++)
		if (strlen(css_cursor_names[i]) == b - a &&
		    ci_eq_n(v + a, css_cursor_names[i], b - a))
			return (int)i + 1;
	return -1;
}

static int find_ci(const char *hay, unsigned int len, const char *needle,
		   unsigned int nlen, unsigned int from)
{
	unsigned int i;

	if (nlen == 0 || from >= len)
		return -1;
	for (i = from; i + nlen <= len; i++)
		if (ci_eq_n(hay + i, needle, nlen))
			return (int)i;
	return -1;
}

static const struct {
	const char *name;
	const char *text;
} entities[] = {
	{ "amp", "&" }, { "lt", "<" }, { "gt", ">" }, { "quot", "\"" },
	{ "apos", "'" }, { "nbsp", " " }, { "copy", "(c)" },
	{ "reg", "(r)" }, { "trade", "(tm)" }, { "hellip", "..." },
	{ "mdash", "-" }, { "ndash", "-" }, { "laquo", "<<" },
	{ "raquo", ">>" }, { "bull", "*" }, { "middot", "." },
	{ "times", "x" }, { "divide", "/" }, { "deg", "o" },
	{ "plusmn", "+-" }, { "euro", "EUR" }, { "pound", "GBP" },
	{ "yen", "JPY" }, { "cent", "c" }, { "sect", "S" },
	{ "para", "P" }, { "frac12", "1/2" }, { "frac14", "1/4" },
	{ "frac34", "3/4" }, { "sup2", "2" }, { "sup3", "3" },
	{ "micro", "u" }, { "alpha", "a" }, { "beta", "b" },
	{ "pi", "p" }, { "larr", "<-" }, { "rarr", "->" },
	{ 0, 0 }
};

static void emit(char *out, unsigned int cap, unsigned int *n, char c)
{
	if (*n + 1 < cap)
		out[(*n)++] = c;
}

/* Append one code point as UTF-8.  Page text is UTF-8 end to end, so icon
 * fonts' private-use code points (Font Awesome's `content: "\f007"`) reach
 * the glyph cache instead of being dropped as non-Latin-1. */
static void emit_cp(char *out, unsigned int cap, unsigned int *n,
		    unsigned int cp)
{
	unsigned int k = 0, j;
	char b[4];

	if (cp < 0x80) {
		b[k++] = (char)cp;
	} else if (cp < 0x800) {
		b[k++] = (char)(0xC0u | (cp >> 6));
		b[k++] = (char)(0x80u | (cp & 0x3Fu));
	} else if (cp < 0x10000u) {
		b[k++] = (char)(0xE0u | (cp >> 12));
		b[k++] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
		b[k++] = (char)(0x80u | (cp & 0x3Fu));
	} else if (cp <= 0x10FFFFu) {
		b[k++] = (char)(0xF0u | (cp >> 18));
		b[k++] = (char)(0x80u | ((cp >> 12) & 0x3Fu));
		b[k++] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
		b[k++] = (char)(0x80u | (cp & 0x3Fu));
	} else {
		b[k++] = '?';
	}
	for (j = 0; j < k; j++)
		emit(out, cap, n, b[j]);
}

static void decode_entity(const char *s, unsigned int len, unsigned int *pos,
			  char *out, unsigned int cap, unsigned int *n)
{
	unsigned int start = *pos + 1, i = start;
	unsigned int code = 0;
	int ok = 0;

	while (i < len && s[i] != ';' && i - start < 12)
		i++;
	if (i >= len || s[i] != ';') {
		/* Not an entity: emit the '&' and advance past it.  Leaving
		 * *pos unchanged here used to spin forever on bare '&'. */
		emit(out, cap, n, '&');
		*pos = start;
		return;
	}
	if (s[start] == '#') {
		unsigned int j = start + 1;

		if (j < i && (s[j] == 'x' || s[j] == 'X')) {
			j++;
			for (; j < i; j++) {
				char c = s[j];
				int d = -1;
				if (c >= '0' && c <= '9') d = c - '0';
				else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
				else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
				if (d < 0) break;
				code = code * 16 + (unsigned int)d;
				ok = 1;
			}
		} else {
			for (; j < i; j++) {
				if (s[j] < '0' || s[j] > '9')
					break;
				code = code * 10 + (unsigned int)(s[j] - '0');
				ok = 1;
			}
		}
	} else {
		unsigned int k;

		for (k = 0; entities[k].name; k++) {
			unsigned int el = s_len(entities[k].name);
			unsigned int j;

			if (el != i - start)
				continue;
			for (j = 0; j < el; j++)
				if (s[start + j] != entities[k].name[j])
					break;
			if (j == el) {
				const char *t = entities[k].text;
				while (*t)
					emit(out, cap, n, *t++);
				*pos = i + 1;
				return;
			}
		}
	}
	if (ok && code) {
		if (code == 0x00A0)
			emit(out, cap, n, ' ');
		else if ((code >= 0x2010 && code <= 0x2015) ||
			 code == 0x2212)          /* hyphens, dashes */
			emit(out, cap, n, '-');
		else if (code == 0x2018 || code == 0x2019)
			emit(out, cap, n, '\'');
		else if (code == 0x201C || code == 0x201D)
			emit(out, cap, n, '"');
		else if (code == 0x2026) {
			emit(out, cap, n, '.'); emit(out, cap, n, '.');
			emit(out, cap, n, '.');
		} else {
			emit_cp(out, cap, n, code);
		}
	} else {
		emit(out, cap, n, '?');
	}
	*pos = i + 1;
}

/* Decode UTF-8 and entities into out.  collapse folds whitespace runs to one
 * space and drops leading spaces.  Returns the output length. */
static unsigned int decode_text(const char *s, unsigned int len, char *out,
				unsigned int cap, int collapse)
{
	unsigned int i = 0, n = 0;

	while (i < len) {
		unsigned char c = (unsigned char)s[i];

		if (c == '&') {
			decode_entity(s, len, &i, out, cap, &n);
			continue;
		}
		if (c < 0x80) {
			i++;
			if (collapse && (c == ' ' || c == '\t' || c == '\n' ||
					 c == '\r' || c == '\f')) {
				if (n > 0 && out[n - 1] == ' ')
					continue;
				emit(out, cap, &n, ' ');
				continue;
			}
			if (!collapse && c == '\t') {
				emit(out, cap, &n, ' ');
				emit(out, cap, &n, ' ');
				emit(out, cap, &n, ' ');
				emit(out, cap, &n, ' ');
				continue;
			}
			emit(out, cap, &n, (char)c);
			continue;
		}
		/* UTF-8 -> Latin-1 where possible (the 8x16 font has those). */
		if ((c & 0xE0) == 0xC0 && i + 1 < len) {
			unsigned int cp = ((c & 0x1F) << 6) |
					  ((unsigned char)s[i + 1] & 0x3F);
			i += 2;
			if (cp == 0xA0)
				cp = ' ';
			else if (cp == 0xB7)
				cp = '-';
			else if (cp == 0xD7)
				cp = 'x';
			else if (cp == 0xB0)
				cp = 'o';
			emit_cp(out, cap, &n, cp);
		} else if ((c & 0xF0) == 0xE0 && i + 2 < len) {
			unsigned int cp = ((c & 0x0F) << 12) |
					  (((unsigned char)s[i + 1] & 0x3F) << 6) |
					  ((unsigned char)s[i + 2] & 0x3F);
			i += 3;
			if ((cp >= 0x2010 && cp <= 0x2015) || cp == 0x2212) {
				emit(out, cap, &n, '-');
			} else if (cp == 0x2018 || cp == 0x2019) {
				emit(out, cap, &n, '\'');
			} else if (cp == 0x201C || cp == 0x201D) {
				emit(out, cap, &n, '"');
			} else if (cp == 0x2026) {
				emit(out, cap, &n, '.'); emit(out, cap, &n, '.');
				emit(out, cap, &n, '.');
			} else if (cp == 0x2192) {
				emit(out, cap, &n, '-'); emit(out, cap, &n, '>');
			} else if (cp == 0x2264) {
				emit(out, cap, &n, '<'); emit(out, cap, &n, '=');
			} else {
				emit_cp(out, cap, &n, cp);
			}
		} else if ((c & 0xF8) == 0xF0 && i + 3 < len) {
			unsigned int cp = ((c & 0x07) << 18) |
					  (((unsigned char)s[i + 1] & 0x3F) << 12) |
					  (((unsigned char)s[i + 2] & 0x3F) << 6) |
					  ((unsigned char)s[i + 3] & 0x3F);

			i += 4;
			emit_cp(out, cap, &n, cp);
		} else {
			i++;
			emit(out, cap, &n, '?');
		}
	}
	out[n] = '\0';
	return n;
}

/* Store an attribute string (entity-decoded) in the attr arena.  0 = no
 * space / empty. */
/* Utility-class pages (Tailwind) carry 300-600 byte class lists; a short
 * cap silently dropped every class past it (arstechnica's header lost its
 * background, alignment and all responsive variants). */
#define BR_CLASS_MAX      2048
#define BR_STYLE_ATTR_MAX 2048

static unsigned int store_attr(struct br_doc *d, const char *s,
			       unsigned int len, unsigned int limit)
{
	unsigned int n;

	if (d->attrs_used + 2 >= BR_ATTR_SIZE)
		return 0;
	if (len > limit)
		len = limit;
	n = decode_text(s, len, d->attrs + d->attrs_used,
			BR_ATTR_SIZE - d->attrs_used, 0);
	if (n == 0)
		return 0;
	{
		unsigned int off = d->attrs_used;
		d->attrs_used += n + 1;
		return off;
	}
}

/* href is stored even when empty: `<a href="">` is a link to the page
 * itself (a hand cursor, a click target; scripts usually cancel the
 * click, like Bootstrap's data-toggle="modal").  Offset 0 would mean "no
 * href", so an empty value gets its own NUL byte. */
static unsigned int store_href(struct br_doc *d, const char *s,
			       unsigned int len)
{
	unsigned int off;

	if (len)
		return store_attr(d, s, len, BR_URL_ATTR_MAX);
	if (d->attrs_used + 2 >= BR_ATTR_SIZE)
		return 0;
	off = d->attrs_used;
	d->attrs[d->attrs_used++] = '\0';
	return off;
}

static const char *attr_ptr(struct br_doc *d, unsigned int off)
{
	return off ? d->attrs + off : "";
}

/* Copy a raw CSS string into the attr arena (no entity decoding). */
static unsigned int store_raw(struct br_doc *d, const char *s,
			      unsigned int len, unsigned int limit)
{
	unsigned int off;

	if (len > limit)
		len = limit;
	if (!len || d->attrs_used + len + 1 > BR_ATTR_SIZE)
		return 0;
	off = d->attrs_used;
	{
		unsigned int i;

		for (i = 0; i < len; i++)
			d->attrs[off + i] = s[i];
	}
	d->attrs[off + len] = '\0';
	d->attrs_used += len + 1;
	return off;
}

#define VAR_HASH_SIZE 1024

static unsigned int var_hash(const char *name, unsigned int len)
{
	unsigned int i, h = 2166136261u;

	for (i = 0; i < len; i++) {
		h ^= (unsigned char)name[i];
		h *= 16777619u;
	}
	return h & (VAR_HASH_SIZE - 1);
}

static unsigned int css_var_find(struct br_doc *d, const char *name,
				 unsigned int nlen)
{
	unsigned int h = var_hash(name, nlen);

	for (;;) {
		unsigned int i = d->var_slot[h];

		if (!i)
			return BR_MAX_VARS;
		i--;
		if (s_len(attr_ptr(d, d->var_name[i])) == nlen) {
			const char *n = attr_ptr(d, d->var_name[i]);
			unsigned int j;

			for (j = 0; j < nlen && n[j] == name[j]; j++)
				;
			if (j == nlen)
				return i;
		}
		h = (h + 1) & (VAR_HASH_SIZE - 1);
	}
}

#define BR_VAR_ROOT     1
#define BR_VAR_CONFLICT 2
#define BR_VAR_SCOPED   4       /* some non-root rule defines it */

/* Custom properties live in one document-wide table (var() is expanded
 * when a sheet is parsed, not per element).  Definitions on :root, html,
 * body or * are the theme and always apply, last one winning.  A definition
 * on any other selector is a local override: it is used while it is the
 * only value seen for that name, and a second, different local value marks
 * the name ambiguous so var() falls back.  Last-wins across components was
 * wrong: Font Awesome sets --fa-width to 100% on .fa-stack-1x and 1.25em on
 * .fa-fw, and every icon became 100% wide. */
static void css_var_set(struct br_doc *d, const char *name,
			unsigned int nlen, const char *val, unsigned int vlen,
			int root)
{
	unsigned int i, noff, voff;

	if (nlen < 3 || name[0] != '-' || name[1] != '-' || !vlen)
		return;
	i = css_var_find(d, name, nlen);
	if (i < BR_MAX_VARS && !root) {
		const char *old = attr_ptr(d, d->var_val[i]);
		unsigned int k = 0;

		d->var_flags[i] |= BR_VAR_SCOPED;
		if (d->var_flags[i] & BR_VAR_ROOT)
			return;
		while (k < vlen && old[k] == val[k])
			k++;
		if (!(k == vlen && old[k] == '\0'))
			d->var_flags[i] |= BR_VAR_CONFLICT;
		return;
	}
	if (i < BR_MAX_VARS) {
		/* Existing definition: keep the name, and overwrite the
		 * value in place when the new one fits.  A root variable
		 * driven by a slider must not append a fresh string to the
		 * attribute arena on every input event. */
		unsigned int olen = s_len(attr_ptr(d, d->var_val[i]));

		if (vlen <= olen) {
			char *dst = d->attrs + d->var_val[i];
			unsigned int k;

			for (k = 0; k < vlen; k++)
				dst[k] = val[k];
			dst[vlen] = '\0';
		} else {
			voff = store_raw(d, val, vlen, BR_BG_URL_MAX);
			if (!voff)
				return;
			d->var_val[i] = voff;
		}
	} else {
		unsigned int h;

		if (d->nvars >= BR_MAX_VARS)
			return;
		noff = store_raw(d, name, nlen, 63);
		voff = store_raw(d, val, vlen, BR_BG_URL_MAX);
		if (!noff || !voff)
			return;
		i = d->nvars++;
		d->var_name[i] = noff;
		h = var_hash(name, nlen);
		while (d->var_slot[h])
			h = (h + 1) & (VAR_HASH_SIZE - 1);
		d->var_slot[h] = (unsigned short)(i + 1);
		d->var_flags[i] = 0;
		d->var_val[i] = voff;
	}
	if (root)
		d->var_flags[i] = (unsigned char)(BR_VAR_ROOT |
				   (d->var_flags[i] & BR_VAR_SCOPED));
	else
		d->var_flags[i] |= BR_VAR_SCOPED;
}

/* 1 when every selector of the list targets the document root (the theme
 * scope for custom properties): :root, html, body, * or :host, optionally
 * with classes/attributes but no combinator. */
static int css_root_selector(const char *s, unsigned int len)
{
	unsigned int i = 0;

	while (i < len) {
		unsigned int st, en;

		while (i < len && (is_space(s[i]) || s[i] == ','))
			i++;
		if (i >= len)
			break;
		st = i;
		while (i < len && s[i] != ',')
			i++;
		en = i;
		while (en > st && is_space(s[en - 1]))
			en--;
		if (!((en - st >= 5 && ci_eq_n(s + st, ":root", 5)) ||
		      (en - st >= 5 && ci_eq_n(s + st, ":host", 5)) ||
		      (en - st >= 4 && ci_eq_n(s + st, "html", 4)) ||
		      (en - st >= 4 && ci_eq_n(s + st, "body", 4)) ||
		      s[st] == '*'))
			return 0;
		for (; st < en; st++)
			if (is_space(s[st]) || s[st] == '>' || s[st] == '+' ||
			    s[st] == '~')
				return 0;
	}
	return 1;
}

/* Find the end of a declaration value: the next ';' outside quotes and
 * parentheses.  The caller passes the position just after the ':'. */
static unsigned int css_value_end(const char *s, unsigned int len,
				  unsigned int i)
{
	int depth = 0;
	char quote = 0;

	while (i < len) {
		char c = s[i];

		if (quote) {
			if (c == quote)
				quote = 0;
			else if (c == '\\' && i + 1 < len)
				i++;
		} else if (c == '"' || c == '\'') {
			quote = c;
		} else if (c == '(') {
			depth++;
		} else if (c == ')' && depth > 0) {
			depth--;
		} else if (c == ';' && depth == 0) {
			break;
		}
		i++;
	}
	return i;
}

/* Theme-variant selectors (html.dark, .skin-theme-clientpref-night) carry a
 * second palette.  We render the light page, so skip their custom-property
 * definitions; otherwise their last-wins values leak into the light rules. */
static int css_dark_selector(const char *s, unsigned int len)
{
	unsigned int i;

	for (i = 0; i + 4 <= len; i++) {
		if ((s[i] == 'n' || s[i] == 'N') &&
		    (s[i + 1] == 'i' || s[i + 1] == 'I') &&
		    (s[i + 2] == 'g' || s[i + 2] == 'G') &&
		    (s[i + 3] == 'h' || s[i + 3] == 'H') &&
		    (s[i + 4] == 't' || s[i + 4] == 'T'))
			return 1;
		if ((s[i] == 'd' || s[i] == 'D') &&
		    (s[i + 1] == 'a' || s[i + 1] == 'A') &&
		    (s[i + 2] == 'r' || s[i + 2] == 'R') &&
		    (s[i + 3] == 'k' || s[i + 3] == 'K'))
			return 1;
		if (i + 12 <= len &&
		    (s[i] == 'c' || s[i] == 'C') &&
		    (s[i + 1] == 'l' || s[i + 1] == 'L') &&
		    (s[i + 2] == 'i' || s[i + 2] == 'I') &&
		    (s[i + 3] == 'e' || s[i + 3] == 'E') &&
		    (s[i + 4] == 'n' || s[i + 4] == 'N') &&
		    (s[i + 5] == 't' || s[i + 5] == 'T') &&
		    (s[i + 6] == 'p' || s[i + 6] == 'P') &&
		    (s[i + 7] == 'r' || s[i + 7] == 'R') &&
		    (s[i + 8] == 'e' || s[i + 8] == 'E') &&
		    (s[i + 9] == 'f' || s[i + 9] == 'F') &&
		    s[i + 10] == '-' &&
		    (s[i + 11] == 'o' || s[i + 11] == 'O') &&
		    (s[i + 12] == 's' || s[i + 12] == 'S'))
			return 1;
	}
	return 0;
}

/* Collect --custom-property definitions from one declaration block. */
static void css_collect_block(struct br_doc *d, const char *s,
			      unsigned int len, int root)
{
	unsigned int i = 0;

	while (i < len) {
		unsigned int pstart, pend, vstart, vend;

		while (i < len && (is_space(s[i]) || s[i] == ';'))
			i++;
		if (i >= len)
			break;
		pstart = i;
		while (i < len && s[i] != ':' && s[i] != ';')
			i++;
		pend = i;
		if (i >= len || s[i] != ':') {
			if (i < len)
				i++;
			continue;
		}
		i++;
		vstart = i;
		i = css_value_end(s, len, i);
		vend = i;
		if (i < len)
			i++;
		while (pstart < pend && is_space(s[pstart]))
			pstart++;
		while (pend > pstart && is_space(s[pend - 1]))
			pend--;
		while (vstart < vend && is_space(s[vstart]))
			vstart++;
		while (vend > vstart && is_space(s[vend - 1]))
			vend--;
		if (vend - vstart >= 10 &&
		    ci_eq_n(s + vend - 10, "!important", 10)) {
			vend -= 10;
			while (vend > vstart && is_space(s[vend - 1]))
				vend--;
		}
		if (pend - pstart >= 3 && s[pstart] == '-' &&
		    s[pstart + 1] == '-')
			css_var_set(d, s + pstart, pend - pstart,
				    s + vstart, vend - vstart, root);
	}
}

const char *br_href(struct br_doc *d, unsigned int node)
{
	return attr_ptr(d, d->nodes[node].href_off);
}

const char *br_src(struct br_doc *d, unsigned int node)
{
	return attr_ptr(d, d->nodes[node].src_off);
}

const char *br_alt(struct br_doc *d, unsigned int node)
{
	return attr_ptr(d, d->nodes[node].alt_off);
}

const char *br_rel(struct br_doc *d, unsigned int node)
{
	return attr_ptr(d, d->nodes[node].rel_off);
}

const char *br_value(struct br_doc *d, unsigned int node)
{
	return attr_ptr(d, d->nodes[node].src_off);
}

const char *br_placeholder(struct br_doc *d, unsigned int node)
{
	return attr_ptr(d, d->nodes[node].alt_off);
}

const char *br_type(struct br_doc *d, unsigned int node)
{
	return attr_ptr(d, d->nodes[node].rel_off);
}

/* ---- document setup / node append ---- */

static void rule_index_reset(struct br_doc *d)
{
	unsigned int i;

	for (i = 0; i < BR_MAX_RULES; i++)
		d->rule_next[i] = 0xFFFF;
	for (i = 0; i < BR_RULE_HASH; i++)
		d->rule_bucket[i] = 0xFFFF;
	for (i = 0; i < BR_TAG_MAX; i++)
		d->rule_tag[i] = 0xFFFF;
	d->rule_any = 0xFFFF;
}

void br_doc_init(struct br_doc *d)
{
	unsigned int i;

	for (i = 0; i < sizeof(*d); i++)
		((unsigned char *)d)[i] = 0;
	rule_index_reset(d);
	d->node_cap = BR_NODES_MIN;
	d->nodes = malloc(d->node_cap * sizeof(*d->nodes));
	d->text = malloc(BR_TEXT_SIZE);
	d->attrs = malloc(BR_ATTR_SIZE);
	if (!d->nodes || !d->text || !d->attrs) {
		free(d->nodes);
		free(d->text);
		free(d->attrs);
		d->nodes = 0;
		d->text = 0;
		d->attrs = 0;
		return;
	}
	d->rules = rule_fallback;
	d->rule_cap = BR_RULE_FALLBACK;
	d->decls = decl_fallback;
	d->decl_cap = BR_RULE_FALLBACK * 8;
	d->ndecls = 0;
	d->attrs_used = 1;      /* offset 0 = "no attribute" */
	d->attrs[0] = '\0';
	split_cache_clear();
	anc_filter_invalidate();
	d->nvars = 0;
	d->nlayers = 0;
	d->root = 0;
	for (unsigned int vi = 0; vi < VAR_HASH_SIZE; vi++)
		d->var_slot[vi] = 0;
	root_font_px = 16;
	bg_url_count = 0;
	bg_url_pool_used = 0;
	font_reset();
}

void br_set_rule_store(struct br_doc *d, struct br_rule *buf,
		       unsigned int cap, struct br_decl *decls,
		       unsigned int decl_cap)
{
	d->ndecls = 0;
	if (!buf || !cap || !decls || !decl_cap) {
		d->rules = rule_fallback;
		d->rule_cap = BR_RULE_FALLBACK;
		d->decls = decl_fallback;
		d->decl_cap = BR_RULE_FALLBACK * 8;
		d->nrules = 0;
		return;
	}
	if (cap > BR_MAX_RULES)
		cap = BR_MAX_RULES;
	d->rules = buf;
	d->rule_cap = cap;
	d->decls = decls;
	d->decl_cap = decl_cap;
	d->nrules = 0;
}

static void doc_reset(struct br_doc *d)
{
	unsigned int i;

	d->nnode = 0;
	d->text_used = 0;
	d->attrs_used = 1;
	d->attrs[0] = '\0';
	split_cache_clear();
	anc_filter_invalidate();
	d->nrules = 0;
	d->ndecls = 0;
	d->ncontent = 0;
	d->npe_rules = 0;
	d->ndirty = 0;
	d->dirty_all = 0;
	d->sel_flags = 0;
	rule_index_reset(d);
	d->title[0] = '\0';
	d->inline_css_len = 0;
	d->nvars = 0;
	d->nlayers = 0;
	d->truncated = 0;
	d->plain = 0;
	d->script_src = 0;
	d->nscripts = 0;
	d->scripts_truncated = 0;
	font_reset();
	for (i = 0; i < d->node_cap; i++) {
		d->nodes[i].type = BR_NODE_ELEM;
		d->nodes[i].tag = BR_TAG_UNKNOWN;
		d->nodes[i].flags = 0;
		/* The cached disabled/open/inert bits must not survive into
		 * the next page: a slot that held a disabled control made
		 * Docusaurus' search field unfocusable after navigating (and
		 * real hardware does not hand out zeroed memory). */
		d->nodes[i].attr_flags = 0;
		d->nodes[i].parent = 0;
		d->nodes[i].first = d->nodes[i].last = 0;
		d->nodes[i].next = 0;
		d->nodes[i].text_off = d->nodes[i].text_len = 0;
		d->nodes[i].href_off = d->nodes[i].class_off = 0;
		d->nodes[i].id_off = d->nodes[i].style_off = 0;
		d->nodes[i].src_off = d->nodes[i].alt_off = 0;
		d->nodes[i].color_off = d->nodes[i].rel_off = 0;
		d->nodes[i].width_attr = d->nodes[i].height_attr = 0;
		d->nodes[i].colspan = d->nodes[i].rowspan = 0;
		d->nodes[i].name_off = 0;
		d->nodes[i].extra_off = d->nodes[i].extra_len = 0;
		d->nodes[i].width_pct = d->nodes[i].height_pct = 0;
		d->nodes[i].svg_x = d->nodes[i].svg_y = 0;
		d->nodes[i].svg_rx = 0;
		d->nodes[i].img_index = -1;
		d->nodes[i].bg_img_index = -1;
		d->nodes[i].style_valid = 0;
		d->nodes[i].pe_state = 0;
	}
}

static void node_zero(struct br_node *n);

static unsigned int node_append(struct br_doc *d, unsigned int parent,
				unsigned char type, unsigned char tag)
{
	unsigned int idx;
	struct br_node *n;

	if (d->nnode >= d->node_cap) {
		d->truncated = 1;
		return 0;
	}
	idx = d->nnode++;
	n = &d->nodes[idx];
	node_zero(n);           /* every field, attr_flags included */
	n->type = type;
	n->tag = tag;
	n->parent = (unsigned short)parent;
	if (d->nodes[parent].last)
		d->nodes[d->nodes[parent].last].next = (unsigned short)idx;
	else
		d->nodes[parent].first = (unsigned short)idx;
	d->nodes[parent].last = (unsigned short)idx;
	return idx;
}

static int tag_is_block(unsigned int t)
{
	switch (t) {
	case BR_TAG_HTML: case BR_TAG_HEAD: case BR_TAG_BODY:
	case BR_TAG_TITLE: case BR_TAG_STYLE: case BR_TAG_SCRIPT:
	case BR_TAG_META: case BR_TAG_LINK: case BR_TAG_BASE:
	case BR_TAG_P: case BR_TAG_DIV: case BR_TAG_HR:
	case BR_TAG_H1: case BR_TAG_H2: case BR_TAG_H3: case BR_TAG_H4:
	case BR_TAG_H5: case BR_TAG_H6: case BR_TAG_UL: case BR_TAG_OL:
	case BR_TAG_LI: case BR_TAG_BLOCKQUOTE: case BR_TAG_PRE:
	case BR_TAG_CENTER: case BR_TAG_TABLE: case BR_TAG_THEAD:
	case BR_TAG_TBODY: case BR_TAG_TFOOT: case BR_TAG_TR: case BR_TAG_TD:
	case BR_TAG_TH: case BR_TAG_CAPTION: case BR_TAG_FORM:
	case BR_TAG_MAIN: case BR_TAG_HEADER: case BR_TAG_FOOTER:
	case BR_TAG_NAV: case BR_TAG_SECTION: case BR_TAG_ARTICLE:
	case BR_TAG_ASIDE: case BR_TAG_FIGURE: case BR_TAG_FIGCAPTION:
	case BR_TAG_DETAILS: case BR_TAG_SUMMARY: case BR_TAG_DL:
	case BR_TAG_DT: case BR_TAG_DD: case BR_TAG_ADDRESS:
	case BR_TAG_TEMPLATE: case BR_TAG_NOSCRIPT: case BR_TAG_OPTION:
	case BR_TAG_COL: case BR_TAG_COLGROUP:
		return 1;
	}
	return 0;
}

/* A whitespace-only run that cannot render: inside table/list/select
 * structure, or right after a block-level element (or as the first child
 * of a block, where it would start the line).  Dropping these keeps big
 * documents (Sphinx pages: ~5000 such runs) inside BR_MAX_NODES; only
 * br_parse()'s second pass for an overfull document does it. */
static int ws_prune;     /* set by br_parse() for an overfull document */

static int ws_ignorable(struct br_doc *d, unsigned int parent)
{
	struct br_node *p = &d->nodes[parent];
	unsigned int last = p->last;

	if (!ws_prune || p->type != BR_NODE_ELEM)
		return 0;
	switch (p->tag) {
	case BR_TAG_HTML: case BR_TAG_HEAD: case BR_TAG_TABLE:
	case BR_TAG_THEAD: case BR_TAG_TBODY: case BR_TAG_TFOOT:
	case BR_TAG_TR: case BR_TAG_UL: case BR_TAG_OL: case BR_TAG_DL:
	case BR_TAG_SELECT: case BR_TAG_COLGROUP:
		return 1;
	}
	if (!last)
		return parent && tag_is_block(p->tag);
	return d->nodes[last].type == BR_NODE_COMMENT ||
	       (d->nodes[last].type == BR_NODE_ELEM &&
		tag_is_block(d->nodes[last].tag));
}

static unsigned int append_text(struct br_doc *d, unsigned int parent,
				const char *s, unsigned int len, int pre)
{
	char *dst;
	unsigned int n;
	unsigned int idx;

	if (len == 0)
		return 0;
	if (!pre) {
		unsigned int k = 0;

		while (k < len && (s[k] == ' ' || s[k] == '\n' ||
				   s[k] == '\t' || s[k] == '\r'))
			k++;
		if (k == len && ws_ignorable(d, parent))
			return 0;
	}
	if (d->text_used + 2 >= BR_TEXT_SIZE) {
		d->truncated = 1;
		return 0;
	}
	dst = d->text + d->text_used;
	n = decode_text(s, len, dst, BR_TEXT_SIZE - d->text_used, !pre);
	if (n == 0) {
		d->text[d->text_used] = '\0';
		return 0;
	}
	idx = node_append(d, parent, BR_NODE_TEXT, 0);
	if (!idx)
		return 0;
	d->nodes[idx].text_off = d->text_used;
	d->nodes[idx].text_len = (unsigned short)n;
	d->nodes[idx].flags = pre ? BR_NODE_PREFORMAT : 0;
	d->text_used += n + 1;
	return idx;
}

/* Raw text child (no entity decoding, whitespace kept): the body of a
 * data-block <script> such as type="application/json", which scripts read
 * through textContent. */
static unsigned int append_raw_text(struct br_doc *d, unsigned int parent,
				    const char *s, unsigned int len)
{
	unsigned int idx, i;

	/* A text node holds 64 KB: longer bodies (Next.js' __NEXT_DATA__ JSON)
	 * become several adjacent text nodes, which textContent joins. */
	while (len > 0xFFFFu) {
		if (!append_raw_text(d, parent, s, 0xFFFFu))
			return 0;
		s += 0xFFFFu;
		len -= 0xFFFFu;
	}
	if (len == 0)
		return 0;
	if (d->text_used + len + 1 >= BR_TEXT_SIZE) {
		d->truncated = 1;
		return 0;
	}
	idx = node_append(d, parent, BR_NODE_TEXT, 0);
	if (!idx)
		return 0;
	for (i = 0; i < len; i++)
		d->text[d->text_used + i] = s[i];
	d->text[d->text_used + len] = '\0';
	d->nodes[idx].text_off = d->text_used;
	d->nodes[idx].text_len = (unsigned short)len;
	d->nodes[idx].flags = BR_NODE_PREFORMAT;
	d->text_used += len + 1;
	return idx;
}

/* ---- runtime DOM helpers (JavaScript bindings) ---- */

static int same_string(const char *a, const char *b)
{
	while (*a && *a == *b) {
		a++;
		b++;
	}
	return *a == *b;
}

static int same_string_n(const char *a, const char *b, unsigned int n)
{
	unsigned int i;

	for (i = 0; i < n; i++)
		if (a[i] != b[i])
			return 0;
	return 1;
}

static int node_detached(struct br_doc *d, unsigned int node)
{
	unsigned int guard = 0;

	while (node && node < d->nnode && guard++ <= d->nnode) {
		if (d->nodes[node].flags & BR_NODE_DETACHED)
			return 1;
		node = d->nodes[node].parent;
	}
	return 0;
}

/* ---- Style invalidation ------------------------------------------------
 *
 * A DOM mutation queues what it changed; the next cascade drops the cached
 * style of only the nodes the change can reach.  Selectors look at a node's
 * ancestors (inheritance and descendant combinators: the node's subtree),
 * its earlier siblings (+, ~ and the forward structural pseudo-classes: the
 * later siblings' subtrees) and, for :last-child/:only-child, its neighbours.
 * :nth-last-*, :last-of-type and :only-of-type reach every sibling, and
 * :has() any ancestor, so a sheet with those widens the scope (:has to the
 * whole document).  This replaced a full reset on every mutation, which
 * made a script-heavy page recascade the whole tree hundreds of times. */
#define DIRTY_ATTR    1   /* attributes of `node` */
#define DIRTY_SUBTREE 2   /* children of `node` replaced */
#define DIRTY_INSERT  3   /* `node` inserted */
#define DIRTY_REMOVED 4   /* a child left `node`; a/b = old prev/next + 1 */

static void dirty_add(struct br_doc *d, unsigned int node, unsigned int a,
		      unsigned int b, unsigned char kind)
{
	struct br_dirty *e;

	anc_filter_invalidate();
	if (d->dirty_all || node >= d->nnode)
		return;
	if (d->ndirty) {
		e = &d->dirty[d->ndirty - 1];
		if (e->node == node && e->kind == kind && e->a == a &&
		    e->b == b)
			return;
	}
	if (d->ndirty >= BR_DIRTY_MAX) {
		d->dirty_all = 1;
		return;
	}
	e = &d->dirty[d->ndirty++];
	e->node = (unsigned short)node;
	e->a = (unsigned short)a;
	e->b = (unsigned short)b;
	e->kind = kind;
}

static void inval_one(struct br_doc *d, unsigned int n)
{
	if (n < d->nnode) {
		d->nodes[n].style_valid = 0;
		d->nodes[n].pe_state = 0;
	}
}

/* `n` and every node below it, iteratively (deep trees). */
static void inval_subtree(struct br_doc *d, unsigned int n)
{
	unsigned int c;

	if (n >= d->nnode)
		return;
	inval_one(d, n);
	c = d->nodes[n].first;
	while (c && c < d->nnode) {
		inval_one(d, c);
		if (d->nodes[c].first) {
			c = d->nodes[c].first;
			continue;
		}
		while (c != n && !d->nodes[c].next) {
			c = d->nodes[c].parent;
			if (c >= d->nnode || (c == 0 && n != 0))
				return;
		}
		if (c == n)
			return;
		c = d->nodes[c].next;
	}
}

static void inval_following(struct br_doc *d, unsigned int n)
{
	unsigned int c;

	if (n >= d->nnode)
		return;
	for (c = d->nodes[n].next; c && c < d->nnode; c = d->nodes[c].next)
		inval_subtree(d, c);
}

static void inval_children(struct br_doc *d, unsigned int p)
{
	unsigned int c;

	if (p >= d->nnode)
		return;
	for (c = d->nodes[p].first; c && c < d->nnode; c = d->nodes[c].next)
		inval_subtree(d, c);
}

static void dirty_flush(struct br_doc *d)
{
	unsigned int i;

	if (d->dirty_all || (d->sel_flags & BR_SELF_HAS)) {
		br_reset_styles(d);
		return;
	}
	for (i = 0; i < d->ndirty; i++) {
		const struct br_dirty *e = &d->dirty[i];
		unsigned int n = e->node, p, c, prev = 0;

		if (n >= d->nnode)
			continue;
		switch (e->kind) {
		case DIRTY_ATTR:
			inval_subtree(d, n);
			if (d->sel_flags & BR_SELF_SIB)
				inval_following(d, n);
			break;
		case DIRTY_SUBTREE:
			inval_subtree(d, n);
			break;
		case DIRTY_INSERT:
			inval_subtree(d, n);
			p = d->nodes[n].parent;
			if (p >= d->nnode)
				break;
			inval_one(d, p);
			if (d->sel_flags & BR_SELF_BACK) {
				inval_children(d, p);
				break;
			}
			for (c = d->nodes[p].first; c && c != n;
			     c = d->nodes[c].next)
				prev = c;
			if (prev)
				inval_subtree(d, prev);
			if (d->sel_flags & BR_SELF_SIB)
				inval_following(d, n);
			break;
		case DIRTY_REMOVED:
			inval_one(d, n);
			if (d->sel_flags & BR_SELF_BACK) {
				inval_children(d, n);
				break;
			}
			if (e->a && e->a - 1u < d->nnode)
				inval_subtree(d, e->a - 1u);
			if (e->b && e->b - 1u < d->nnode) {
				inval_subtree(d, e->b - 1u);
				if (d->sel_flags & BR_SELF_SIB)
					inval_following(d, e->b - 1u);
			}
			break;
		}
	}
	d->ndirty = 0;
}

static int sel_contains(const char *s, unsigned int n, const char *w)
{
	unsigned int i, k;

	for (i = 0; i < n; i++) {
		for (k = 0; w[k] && i + k < n && s[i + k] == w[k]; k++)
			;
		if (!w[k])
			return 1;
	}
	return 0;
}

/* What a selector's match can depend on beyond the node and its ancestors. */
static unsigned char sel_classify(const char *s, unsigned int n)
{
	unsigned char f = 0;
	unsigned int i, br = 0;

	for (i = 0; i < n; i++) {
		if (s[i] == '[')
			br++;
		else if (s[i] == ']' && br)
			br--;
		else if (!br && (s[i] == '+' || s[i] == '~'))
			f |= BR_SELF_SIB;
	}
	if (sel_contains(s, n, ":has("))
		f |= BR_SELF_HAS;
	if (sel_contains(s, n, ":nth-last") ||
	    sel_contains(s, n, ":last-of-type") ||
	    sel_contains(s, n, ":only-of-type"))
		f |= BR_SELF_BACK | BR_SELF_SIB;
	if (sel_contains(s, n, ":nth-") || sel_contains(s, n, ":first-") ||
	    sel_contains(s, n, ":only-child"))
		f |= BR_SELF_SIB;
	return f;
}

int br_node_detached(struct br_doc *d, unsigned int node)
{
	return !d || node >= d->nnode || node_detached(d, node);
}

unsigned int br_find_id(struct br_doc *d, const char *id)
{
	unsigned int i;

	if (!d || !id)
		return 0;
	for (i = 0; i < d->nnode; i++) {
		struct br_node *n = &d->nodes[i];

		if (n->type == BR_NODE_ELEM && n->id_off &&
		    same_string(d->attrs + n->id_off, id) &&
		    !node_detached(d, i))
			return i + 1;
	}
	return 0;
}

static void text_walk(struct br_doc *d, unsigned int node, char *out,
		      unsigned int cap, unsigned int *used)
{
	unsigned int c;

	if (node >= d->nnode)
		return;
	if (d->nodes[node].type == BR_NODE_TEXT) {
		unsigned int len = d->nodes[node].text_len;
		unsigned int off = d->nodes[node].text_off;

		if (*used + len >= cap)
			len = *used + 1 < cap ? cap - *used - 1 : 0;
		for (c = 0; c < len; c++)
			out[*used + c] = d->text[off + c];
		*used += len;
		return;
	}
	for (c = d->nodes[node].first; c; c = d->nodes[c].next)
		text_walk(d, c, out, cap, used);
}

unsigned int br_text_content(struct br_doc *d, unsigned int node,
			     char *out, unsigned int cap)
{
	unsigned int used = 0;

	if (!d || !out || cap == 0 || node >= d->nnode)
		return 0;
	text_walk(d, node, out, cap, &used);
	out[used] = '\0';
	return used;
}

int br_set_text_content(struct br_doc *d, unsigned int node,
			const char *text, unsigned int len)
{
	struct br_node *n;
	unsigned int idx;
	unsigned int i;

	if (!d || node >= d->nnode)
		return -1;

	/* Detach the old subtree; its arena storage is reclaimed on the next
	 * navigation. */
	{
		unsigned int c;

		for (c = d->nodes[node].first; c; c = d->nodes[c].next)
			d->nodes[c].flags |= BR_NODE_DETACHED;
	}
	d->nodes[node].first = d->nodes[node].last = 0;
	d->nodes[node].style_valid = 0;
	d->nodes[node].pe_state = 0;
	dirty_add(d, node, 0, 0, DIRTY_SUBTREE);
	if (len == 0)
		return 0;
	if (d->text_used + len + 1 > BR_TEXT_SIZE) {
		d->truncated = 1;
		return -1;
	}

	idx = node_append(d, node, BR_NODE_TEXT, 0);
	if (!idx)
		return -1;
	for (i = 0; i < len; i++)
		d->text[d->text_used + i] = text[i];
	d->text[d->text_used + len] = '\0';
	n = &d->nodes[idx];
	n->text_off = d->text_used;
	n->text_len = (unsigned short)len;
	n->flags = 0;
	d->text_used += len + 1;
	return 0;
}

/* Replace the value of an existing text or comment node in place, keeping the
 * node handle (and therefore the JS wrapper) valid. */
int br_set_text_node(struct br_doc *d, unsigned int node,
		     const char *text, unsigned int len)
{
	struct br_node *n;
	unsigned int i;

	if (!d || node >= d->nnode)
		return -1;
	n = &d->nodes[node];
	if (n->type != BR_NODE_TEXT && n->type != BR_NODE_COMMENT)
		return -1;
	/* :empty of the parent can change. */
	if (!(n->flags & BR_NODE_DETACHED))
		dirty_add(d, n->parent, 0, 0, DIRTY_SUBTREE);
	if (d->text_used + len + 1 > BR_TEXT_SIZE) {
		d->truncated = 1;
		return -1;
	}
	for (i = 0; i < len; i++)
		d->text[d->text_used + i] = text[i];
	d->text[d->text_used + len] = '\0';
	n->text_off = d->text_used;
	n->text_len = (unsigned short)len;
	d->text_used += len + 1;
	return 0;
}

/* ---- runtime DOM construction and mutation ---- */

static unsigned int text_len(const char *s)
{
	unsigned int n = 0;

	while (s && s[n])
		n++;
	return n;
}

static void node_zero(struct br_node *n)
{
	unsigned int i;

	for (i = 0; i < sizeof(*n); i++)
		((unsigned char *)n)[i] = 0;
	n->img_index = -1;
	n->bg_img_index = -1;
}

static void node_unlink(struct br_doc *d, unsigned int handle)
{
	unsigned int node, parent, c, prev = 0;

	if (!d || handle == 0 || handle > d->nnode)
		return;
	node = handle - 1;
	parent = d->nodes[node].parent;
	if (parent >= d->nnode) {
		d->nodes[node].parent = 0;
		d->nodes[node].next = 0;
		return;
	}
	c = d->nodes[parent].first;
	while (c && c != node) {
		prev = c;
		c = d->nodes[c].next;
	}
	if (c == node) {
		if (!(d->nodes[node].flags & BR_NODE_DETACHED))
			dirty_add(d, parent, prev && prev != node ? prev + 1 : 0,
				  d->nodes[node].next ?
				  d->nodes[node].next + 1u : 0, DIRTY_REMOVED);
		if (prev)
			d->nodes[prev].next = d->nodes[node].next;
		else
			d->nodes[parent].first = d->nodes[node].next;
		if (d->nodes[parent].last == node)
			d->nodes[parent].last = (unsigned short)prev;
	}
	d->nodes[node].parent = 0;
	d->nodes[node].next = 0;
	d->nodes[node].flags |= BR_NODE_DETACHED;
}

static void parse_attrs(struct br_doc *d, struct br_node *n,
			const char *s, unsigned int len);

static unsigned int find_tag_end(const char *s, unsigned int i,
				 unsigned int len)
{
	char quote = 0;

	while (i < len) {
		char c = s[i];

		if (quote) {
			if (c == quote)
				quote = 0;
		} else if (c == '"' || c == '\'') {
			quote = c;
		} else if (c == '>') {
			return i;
		}
		i++;
	}
	return len;
}

/* Text inserted at runtime keeps the whitespace of its context: highlight.js
 * rewrites the <pre><code> block through innerHTML, and the new text nodes
 * had no PREFORMAT flag, so every line break and indent collapsed. */
static int pre_context(struct br_doc *d, unsigned int parent)
{
	unsigned int p;
	int depth = 0;

	for (p = parent; p && p < d->nnode && depth < 64;
	     p = d->nodes[p].parent, depth++)
		if (d->nodes[p].type == BR_NODE_ELEM &&
		    d->nodes[p].tag == BR_TAG_PRE)
			return 1;
	return 0;
}

/* A subtree built while detached (highlight.js creates each <span>, fills
 * its text, then inserts it) only learns its context when it is linked. */
static void mark_pre_subtree(struct br_doc *d, unsigned int node)
{
	unsigned int c;

	if (node == 0 || node > d->nnode)
		return;
	if (d->nodes[node - 1].type == BR_NODE_TEXT) {
		d->nodes[node - 1].flags |= BR_NODE_PREFORMAT;
		return;
	}
	for (c = d->nodes[node - 1].first; c; c = d->nodes[c].next)
		mark_pre_subtree(d, c + 1);
}

int br_set_inner_html(struct br_doc *d, unsigned int node,
		      const char *html, unsigned int len)
{
	unsigned int stack[64];
	unsigned int sp = 1, i = 0;

	if (!d || node >= d->nnode)
		return -1;
	stack[0] = node;
	{
		unsigned int c;

		for (c = d->nodes[node].first; c; c = d->nodes[c].next)
			d->nodes[c].flags |= BR_NODE_DETACHED;
	}
	d->nodes[node].first = d->nodes[node].last = 0;
	d->nodes[node].style_valid = 0;
	d->nodes[node].pe_state = 0;
	dirty_add(d, node, 0, 0, DIRTY_SUBTREE);

	while (i < len) {
		if (html[i] != '<') {
			unsigned int start = i, end;

			while (i < len && html[i] != '<')
				i++;
			end = i;
			if (end > start) {
				/* Entities decoded like the page parser does
				 * (createTextNode stays literal). */
				char *tb = (char *)malloc(end - start + 1);
				unsigned int tl = 0, h = 0;

				if (tb) {
					/* Keep the raw whitespace: the node may
					 * be built detached and attached to a
					 * <pre> later; the layout collapses it
					 * for ordinary text. */
					tl = decode_text(html + start, end - start,
							 tb, end - start + 1, 0);
					h = br_create_text(d, tb, tl);
					free(tb);
				}
				if (h)
					br_append_child(d, stack[sp - 1], h);
			}
			continue;
		}
		if (i + 3 < len && html[i + 1] == '!' && html[i + 2] == '-' &&
		    html[i + 3] == '-') {
			int p = find_ci(html, len, "-->", 3, i + 4);
			unsigned int end = p >= 0 ? (unsigned int)p : len;
			unsigned int h = br_create_comment(d, html + i + 4,
							   end > i + 4 ?
							   end - i - 4 : 0);

			if (h)
				br_append_child(d, stack[sp - 1], h);
			i = p >= 0 ? (unsigned int)p + 3 : len;
			continue;
		}
		if (html[i + 1] == '/') {
			unsigned int p = find_tag_end(html, i + 2, len);

			i = p < len ? p + 1 : len;
			if (sp > 1)
				sp--;
			continue;
		}
		if (html[i + 1] == '!' || html[i + 1] == '?') {
			unsigned int p = find_tag_end(html, i + 2, len);
			i = p < len ? p + 1 : len;
			continue;
		}
		{
			unsigned int p = find_tag_end(html, i + 1, len);
			unsigned int ns = i + 1, ne, as, ae;
			unsigned int h, k;
			char name[32];
			int selfclose = 0;

			while (ns < p && is_space(html[ns]))
				ns++;
			ne = ns;
			while (ne < p && !is_space(html[ne]) && html[ne] != '/')
				ne++;
			as = ne;
			ae = p;
			if (ae > as && html[ae - 1] == '/') {
				selfclose = 1;
				ae--;
			}
			if (ne == ns) {
				i = p < len ? p + 1 : len;
				continue;
			}
			if (ne - ns >= sizeof(name)) {
				i = p < len ? p + 1 : len;
				continue;
			}
			for (k = 0; k < ne - ns; k++)
				name[k] = html[ns + k];
			name[ne - ns] = '\0';
			h = br_create_element(d, name, ne - ns);
			if (!h) {
				i = p < len ? p + 1 : len;
				continue;
			}
			if (ae > as)
				parse_attrs(d, &d->nodes[h - 1], html + as,
					    ae - as);
			br_append_child(d, stack[sp - 1], h);
			{
				unsigned int tag = d->nodes[h - 1].tag;

				/* Raw text: a <script>/<style> body runs to its
				 * end tag verbatim (Google Tag Manager parses
				 * '<script>if(-1<x)...</script>' through a div's
				 * innerHTML and copies the text out). */
				if (!selfclose && (tag == BR_TAG_SCRIPT ||
						   tag == BR_TAG_STYLE)) {
					const char *et = tag == BR_TAG_SCRIPT ?
						"</script" : "</style";
					unsigned int el = tag == BR_TAG_SCRIPT ?
						8 : 7;
					unsigned int bs = p < len ? p + 1 : len;
					int q = find_ci(html, len, et, el, bs);
					unsigned int be = q >= 0 ?
						(unsigned int)q : len;

					if (be > bs) {
						unsigned int th = br_create_text(
							d, html + bs, be - bs);

						if (th)
							br_append_child(d, h - 1, th);
					}
					i = q >= 0 ? find_tag_end(html,
						(unsigned int)q + el, len) + 1 :
					    len;
					if (i > len)
						i = len;
					continue;
				}
				if (!selfclose && !br_tag_is_void(tag) &&
				    sp < sizeof(stack) / sizeof(stack[0]))
					stack[sp++] = h - 1;
			}
			i = p < len ? p + 1 : len;
		}
	}
	return 0;
}

unsigned int br_find_tag(struct br_doc *d, unsigned int tag)
{
	unsigned int i;

	if (!d)
		return 0;
	for (i = 0; i < d->nnode; i++)
		if (d->nodes[i].type == BR_NODE_ELEM &&
		    d->nodes[i].tag == (unsigned char)tag &&
		    !node_detached(d, i))
			return i + 1;
	return 0;
}

/* Grow the per-page node arena up to the hard cap.  The parser sizes it
 * from the markup; a script-heavy page (tagesschau's menu, SPA routes) can
 * create more nodes later, and br_create_element() used to return 0 once
 * that estimate was used up (the page then threw "setAttribute of null"
 * from createElementNS). */
static int br_grow_nodes(struct br_doc *d)
{
	struct br_node *nn;
	unsigned int want;

	if (!d || d->node_cap >= BR_MAX_NODES)
		return 0;
	want = d->node_cap ? d->node_cap * 2 : BR_NODES_MIN;
	if (want > BR_MAX_NODES)
		want = BR_MAX_NODES;
	nn = malloc(want * sizeof(*nn));
	if (!nn) {
		d->truncated = 1;
		return 0;
	}
	if (d->nodes && d->nnode)
		memcpy(nn, d->nodes, d->nnode * sizeof(*nn));
	free(d->nodes);
	d->nodes = nn;
	d->node_cap = want;
	return 1;
}

unsigned int br_create_element(struct br_doc *d, const char *name,
			       unsigned int len)
{
	struct br_node *n;
	unsigned int idx;

	if (!d || !name)
		return 0;
	if (d->nnode >= d->node_cap) {
		if (!br_grow_nodes(d)) {
			d->truncated = 1;
			return 0;
		}
	}
	idx = d->nnode++;
	n = &d->nodes[idx];
	node_zero(n);
	n->type = BR_NODE_ELEM;
	n->flags = BR_NODE_DETACHED;
	n->tag = (unsigned char)br_tag_from_name(name);
	if (n->tag == BR_TAG_UNKNOWN && len)
		n->name_off = store_attr(d, name, len, 63);
	return idx + 1;
}

unsigned int br_create_text(struct br_doc *d, const char *text,
			    unsigned int len)
{
	struct br_node *n;
	unsigned int idx, i;

	if (!d)
		return 0;
	if (d->nnode >= d->node_cap) {
		if (!br_grow_nodes(d)) {
			d->truncated = 1;
			return 0;
		}
	}
	if (d->text_used + len + 1 > BR_TEXT_SIZE) {
		d->truncated = 1;
		return 0;
	}
	idx = d->nnode++;
	n = &d->nodes[idx];
	node_zero(n);
	n->type = BR_NODE_TEXT;
	n->flags = BR_NODE_DETACHED;
	n->text_off = d->text_used;
	n->text_len = (unsigned short)len;
	for (i = 0; i < len; i++)
		d->text[d->text_used + i] = text[i];
	d->text[d->text_used + len] = '\0';
	d->text_used += len + 1;
	return idx + 1;
}

unsigned int br_create_comment(struct br_doc *d, const char *text,
			       unsigned int len)
{
	unsigned int h = br_create_text(d, text, len);

	if (h)
		d->nodes[h - 1].type = BR_NODE_COMMENT;
	return h;
}

unsigned int br_create_fragment(struct br_doc *d)
{
	struct br_node *n;
	unsigned int idx;

	if (!d)
		return 0;
	if (d->nnode >= d->node_cap) {
		if (!br_grow_nodes(d)) {
			d->truncated = 1;
			return 0;
		}
	}
	idx = d->nnode++;
	n = &d->nodes[idx];
	node_zero(n);
	n->type = BR_NODE_FRAGMENT;
	n->flags = BR_NODE_DETACHED;
	return idx + 1;
}

int br_append_child(struct br_doc *d, unsigned int parent,
		    unsigned int child)
{
	unsigned int p;

	if (!d || parent >= d->nnode || child == 0 || child > d->nnode ||
	    parent == child - 1)
		return -1;
	if (d->nodes[child - 1].type == BR_NODE_FRAGMENT) {
		/* Appending a fragment inserts its children, not the fragment. */
		unsigned int c = d->nodes[child - 1].first;

		while (c) {
			unsigned int next = d->nodes[c].next;

			br_append_child(d, parent, c + 1);
			c = next;
		}
		return 0;
	}
	for (p = parent; p && p < d->nnode; p = d->nodes[p].parent)
		if (p == child - 1)
			return -1;

	node_unlink(d, child);
	d->nodes[child - 1].flags &= (unsigned char)~BR_NODE_DETACHED;
	if (d->nodes[child - 1].type == BR_NODE_TEXT) {
		if (pre_context(d, parent))
			d->nodes[child - 1].flags |= BR_NODE_PREFORMAT;
		else
			d->nodes[child - 1].flags &=
				(unsigned char)~BR_NODE_PREFORMAT;
	}
	d->nodes[child - 1].parent = (unsigned short)parent;
	d->nodes[child - 1].next = 0;
	if (d->nodes[parent].last)
		d->nodes[d->nodes[parent].last].next = (unsigned short)(child - 1);
	else
		d->nodes[parent].first = (unsigned short)(child - 1);
	d->nodes[parent].last = (unsigned short)(child - 1);
	if (pre_context(d, parent))
		mark_pre_subtree(d, child);
	dirty_add(d, child - 1, 0, 0, DIRTY_INSERT);
	return 0;
}

int br_insert_before(struct br_doc *d, unsigned int parent,
		     unsigned int child, unsigned int before)
{
	unsigned int prev = 0, c;

	if (before == 0)
		return br_append_child(d, parent, child);
	if (!d || parent >= d->nnode || child == 0 || child > d->nnode ||
	    before > d->nnode || parent == child - 1)
		return -1;
	if (d->nodes[before - 1].parent != parent)
		return -1;
	if (d->nodes[child - 1].type == BR_NODE_FRAGMENT) {
		unsigned int c = d->nodes[child - 1].first;

		while (c) {
			unsigned int next = d->nodes[c].next;

			br_insert_before(d, parent, c + 1, before);
			c = next;
		}
		return 0;
	}
	{
		unsigned int p;

		for (p = parent; p && p < d->nnode; p = d->nodes[p].parent)
			if (p == child - 1)
				return -1;
	}
	node_unlink(d, child);
	d->nodes[child - 1].flags &= (unsigned char)~BR_NODE_DETACHED;
	if (d->nodes[child - 1].type == BR_NODE_TEXT) {
		if (pre_context(d, parent))
			d->nodes[child - 1].flags |= BR_NODE_PREFORMAT;
		else
			d->nodes[child - 1].flags &=
				(unsigned char)~BR_NODE_PREFORMAT;
	}
	c = d->nodes[parent].first;
	while (c && c != before - 1) {
		prev = c;
		c = d->nodes[c].next;
	}
	if (c != before - 1)
		return -1;
	d->nodes[child - 1].parent = (unsigned short)parent;
	d->nodes[child - 1].next = (unsigned short)(before - 1);
	if (prev)
		d->nodes[prev].next = (unsigned short)(child - 1);
	else
		d->nodes[parent].first = (unsigned short)(child - 1);
	if (pre_context(d, parent))
		mark_pre_subtree(d, child);
	dirty_add(d, child - 1, 0, 0, DIRTY_INSERT);
	return 0;
}

int br_remove_child(struct br_doc *d, unsigned int parent,
		    unsigned int child)
{
	if (!d || child == 0 || child > d->nnode ||
	    d->nodes[child - 1].parent != parent)
		return -1;
	node_unlink(d, child);
	return 0;
}

unsigned int br_find_child(struct br_doc *d, unsigned int parent,
			   unsigned int child)
{
	unsigned int c;

	if (!d || parent >= d->nnode || child == 0 || child > d->nnode)
		return 0;
	for (c = d->nodes[parent].first; c; c = d->nodes[c].next)
		if (c == child - 1)
			return child;
	return 0;
}

const char *br_find_attr(struct br_doc *d, unsigned int node,
			 const char *name)
{
	struct br_node *n;
	const char *p, *end, *found = 0;

	if (!d || node >= d->nnode || !name)
		return 0;
	n = &d->nodes[node];
	p = d->attrs + n->extra_off;
	end = p + n->extra_len;
	while (p + 1 < end) {
		const char *an = p;
		const char *av;

		p += text_len(p) + 1;
		if (p >= end)
			break;
		av = p;
		p += text_len(p) + 1;
		if (same_string(an, name))
			found = av;
	}
	if (found)
		return found;
	if (same_string(name, "id") && n->id_off)
		return d->attrs + n->id_off;
	if (same_string(name, "class") && n->class_off)
		return d->attrs + n->class_off;
	if (same_string(name, "style") && n->style_off)
		return d->attrs + n->style_off;
	if (same_string(name, "href") && n->href_off)
		return d->attrs + n->href_off;
	if (same_string(name, "src") && n->src_off)
		return d->attrs + n->src_off;
	if (same_string(name, "alt") && n->alt_off)
		return d->attrs + n->alt_off;
	if (same_string(name, "rel") && n->rel_off)
		return d->attrs + n->rel_off;
	return 0;
}

static void attr_note_known(struct br_doc *d, struct br_node *n,
			    const char *name, const char *value,
			    unsigned int len)
{
	int control = n->tag == BR_TAG_INPUT || n->tag == BR_TAG_BUTTON ||
		      n->tag == BR_TAG_SELECT || n->tag == BR_TAG_TEXTAREA;

	/* Form controls keep type/value/placeholder in the rel/src/alt slots,
	 * exactly like parse_attrs(); script-built inputs (Vue sets
	 * type="password" after createElement) must land there too. */
	if (control && same_string(name, "type")) {
		n->rel_off = len ? store_attr(d, value, len, 40) : 0;
		return;
	}
	if (control && same_string(name, "value")) {
		n->src_off = len ? store_attr(d, value, len, 220) : 0;
		return;
	}
	if ((n->tag == BR_TAG_INPUT || n->tag == BR_TAG_TEXTAREA) &&
	    same_string(name, "placeholder")) {
		n->alt_off = len ? store_attr(d, value, len, 120) : 0;
		return;
	}
	if (same_string(name, "id"))
		n->id_off = len ? store_attr(d, value, len, 64) : 0;
	else if (same_string(name, "class"))
		n->class_off = len ? store_attr(d, value, len,
						       BR_CLASS_MAX) : 0;
	else if (same_string(name, "style"))
		n->style_off = len ? store_attr(d, value, len,
						       BR_STYLE_ATTR_MAX) : 0;
	else if (same_string(name, "href"))
		n->href_off = store_href(d, value, len);
	else if (same_string(name, "src"))
		n->src_off = len ? store_attr(d, value, len, BR_URL_ATTR_MAX) : 0;
	else if (same_string(name, "alt"))
		n->alt_off = len ? store_attr(d, value, len, 120) : 0;
	else if (same_string(name, "rel"))
		n->rel_off = len ? store_attr(d, value, len, 64) : 0;
}

int br_set_attr(struct br_doc *d, unsigned int node, const char *name,
		const char *value, unsigned int len)
{
	struct br_node *n;
	unsigned int start, nl, need;
	const char *p, *old, *oldend;

	if (!d || node >= d->nnode || !name)
		return -1;
	n = &d->nodes[node];
	nl = text_len(name);
	need = nl + 1 + len + 1;
	start = d->attrs_used;
	old = d->attrs + n->extra_off;
	oldend = old + n->extra_len;
	if (start + n->extra_len + need > BR_ATTR_SIZE) {
		d->truncated = 1;
		return -1;
	}
	p = old;
	while (p + 1 < oldend) {
		const char *an = p;
		const char *av;
		unsigned int anl, avl, k;

		anl = text_len(an);
		p += anl + 1;
		if (p >= oldend)
			break;
		av = p;
		avl = text_len(av);
		p += avl + 1;
		if (same_string(an, name))
			continue;
		for (k = 0; k < anl; k++)
			d->attrs[d->attrs_used++] = an[k];
		d->attrs[d->attrs_used++] = '\0';
		for (k = 0; k < avl; k++)
			d->attrs[d->attrs_used++] = av[k];
		d->attrs[d->attrs_used++] = '\0';
	}
	{
		unsigned int k;

		for (k = 0; k < nl; k++)
			d->attrs[d->attrs_used++] = name[k];
		d->attrs[d->attrs_used++] = '\0';
		for (k = 0; k < len; k++)
			d->attrs[d->attrs_used++] = value[k];
		d->attrs[d->attrs_used++] = '\0';
	}
	n = &d->nodes[node];
	n->extra_off = start;
	n->extra_len = (unsigned short)(d->attrs_used - start);
	n->style_valid = 0;
	n->pe_state = 0;
	dirty_add(d, node, 0, 0, DIRTY_ATTR);
	attr_note_known(d, n, name, value, len);
	/* A script that sets a style/class (Angular's ng-style) or a new src
	 * after the first image scan re-arms the node for the loader; -2
	 * ("nothing to load") would otherwise be final. */
	if ((same_string(name, "style") || same_string(name, "class")) &&
	    n->bg_img_index == -2)
		n->bg_img_index = -1;
	if (same_string(name, "src") && n->img_index == -2)
		n->img_index = -1;
	return 0;
}

static void clear_attr_flag(struct br_node *n, const char *name);

int br_remove_attr(struct br_doc *d, unsigned int node, const char *name)
{
	struct br_node *n;
	unsigned int start;
	const char *p, *oldend;
	int found = 0;

	if (!d || node >= d->nnode || !name)
		return -1;
	n = &d->nodes[node];
	start = d->attrs_used;
	p = d->attrs + n->extra_off;
	oldend = p + n->extra_len;
	if (start + n->extra_len > BR_ATTR_SIZE)
		return -1;
	while (p + 1 < oldend) {
		const char *an = p;
		const char *av;
		unsigned int anl, avl, k;

		anl = text_len(an);
		p += anl + 1;
		if (p >= oldend)
			break;
		av = p;
		avl = text_len(av);
		p += avl + 1;
		if (same_string(an, name)) {
			found = 1;
			continue;
		}
		for (k = 0; k < anl; k++)
			d->attrs[d->attrs_used++] = an[k];
		d->attrs[d->attrs_used++] = '\0';
		for (k = 0; k < avl; k++)
			d->attrs[d->attrs_used++] = av[k];
		d->attrs[d->attrs_used++] = '\0';
	}
	n = &d->nodes[node];
	n->extra_off = start;
	n->extra_len = (unsigned short)(d->attrs_used - start);
	n->style_valid = 0;
	n->pe_state = 0;
	dirty_add(d, node, 0, 0, DIRTY_ATTR);
	attr_note_known(d, n, name, "", 0);
	if (found)
		clear_attr_flag(n, name);
	return found ? 0 : -1;
}

unsigned int br_clone_node(struct br_doc *d, unsigned int node, int deep)
{
	struct br_node *src;
	unsigned int h;
	const char *name;

	if (!d || node == 0 || node > d->nnode)
		return 0;
	src = &d->nodes[node - 1];
	if (src->type == BR_NODE_TEXT)
		return br_create_text(d, d->text + src->text_off, src->text_len);
	if (src->type == BR_NODE_COMMENT)
		return br_create_comment(d, d->text + src->text_off,
					 src->text_len);
	if (src->type == BR_NODE_FRAGMENT)
		h = br_create_fragment(d);
	else {
		if (src->tag == BR_TAG_UNKNOWN && src->name_off)
			name = d->attrs + src->name_off;
		else
			name = br_tag_name(src->tag);
		h = br_create_element(d, name, text_len(name));
	}
	if (!h)
		return 0;
	{
		const char *p = d->attrs + src->extra_off;
		const char *end = p + src->extra_len;

		while (p + 1 < end) {
			const char *an = p;
			const char *av;
			unsigned int anl, avl;

			anl = text_len(an);
			p += anl + 1;
			if (p >= end)
				break;
			av = p;
			avl = text_len(av);
			p += avl + 1;
			/* h is a 1-based handle; br_set_attr takes the
			 * node index (the old call stamped the copy's
			 * attributes onto the previous node). */
			br_set_attr(d, h - 1, an, av, avl);
		}
	}
	if (deep) {
		unsigned int c;

		for (c = src->first; c; c = d->nodes[c].next) {
			unsigned int ch = br_clone_node(d, c + 1, 1);

			if (ch)
				br_append_child(d, h - 1, ch);
		}
	}
	return h;
}

static int sel_match(struct br_doc *d, unsigned int node, const char *s,
		     unsigned int len);
static int sel_list_next(const char *s, unsigned int len, unsigned int *pos,
			 unsigned int *st, unsigned int *en);

/* querySelector(All) and Element.matches use the cascade's selector engine
 * (sel_match(), below). */
static int match_selector(struct br_doc *d, unsigned int node,
			  const char *sel, unsigned int len)
{
	while (len > 0 && sel[0] == ' ') {
		sel++;
		len--;
	}
	while (len > 0 && sel[len - 1] == ' ')
		len--;
	return len && sel_match(d, node, sel, len);
}

int br_matches(struct br_doc *d, unsigned int node, const char *selector)
{
	unsigned int len;

	if (!d || !selector || node == 0 || node > d->nnode)
		return 0;
	len = text_len(selector);
	while (len > 0 && selector[0] == ' ') {
		selector++;
		len--;
	}
	while (len > 0 && selector[len - 1] == ' ')
		len--;
	{
		unsigned int pos = 0, st, en;

		while (sel_list_next(selector, len, &pos, &st, &en))
			if (match_selector(d, node - 1, selector + st, en - st))
				return 1;
	}
	return 0;
}

/* ---- attribute parsing ---- */


static int str_eq(const char *a, const char *b);

static unsigned int parse_uint(const char *s, unsigned int len)
{
	unsigned int i = 0, v = 0;

	while (i < len && is_space(s[i]))
		i++;
	while (i < len && s[i] >= '0' && s[i] <= '9') {
		v = v * 10 + (unsigned int)(s[i] - '0');
		if (v > 4096)
			v = 4096;
		i++;
	}
	return v;
}

static int contains_ci_len(const char *s, unsigned int len,
			   const char *needle);

static int parse_svg_viewbox(const char *s, unsigned int len,
			     unsigned short *w, unsigned short *h)
{
	unsigned int i = 0, v[4], n = 0;

	while (i < len && n < 4) {
		unsigned int x = 0;
		int any = 0;

		while (i < len && (is_space(s[i]) || s[i] == ','))
			i++;
		while (i < len && s[i] >= '0' && s[i] <= '9') {
			x = x * 10 + (unsigned int)(s[i] - '0');
			i++;
			any = 1;
		}
		/* viewBox values are commonly fractional ("0 0 340.16
		 * 340.16").  Consume the fraction so it is not mistaken for
		 * the next number; the integer part is enough for the aspect
		 * ratio used by the renderer. */
		if (i < len && s[i] == '.') {
			i++;
			while (i < len && s[i] >= '0' && s[i] <= '9')
				i++;
		}
		if (!any) {
			if (i < len)
				i++;
			continue;
		}
		v[n++] = x;
	}
	if (n < 4)
		return 0;
	*w = (unsigned short)(v[2] > 4096 ? 4096 : v[2]);
	*h = (unsigned short)(v[3] > 4096 ? 4096 : v[3]);
	return *w && *h;
}

/* The inverse of note_attr_flag() for a removed attribute.  The cached
 * bit used to outlive the attribute: `input.disabled = false` removed
 * `disabled` but left BR_ATTR_DISABLED set, so a field a script disabled
 * once (Docusaurus' search box while its index loads) never took focus
 * again. */
static void clear_attr_flag(struct br_node *n, const char *name)
{
	if (str_eq(name, "data-collapse-target"))
		n->attr_flags &= (unsigned char)~BR_ATTR_COLLAPSE_TARGET;
	else if (str_eq(name, "data-collapse-trigger"))
		n->attr_flags &= (unsigned char)~BR_ATTR_COLLAPSE_TRIGGER;
	else if (str_eq(name, "is-open"))
		n->attr_flags &= (unsigned char)~BR_ATTR_IS_OPEN;
	else if (str_eq(name, "disabled"))
		n->attr_flags &= (unsigned char)~BR_ATTR_DISABLED;
	else if (str_eq(name, "open"))
		n->attr_flags &= (unsigned char)~BR_ATTR_OPEN;
	else if (str_eq(name, "inert"))
		n->attr_flags &= (unsigned char)~BR_ATTR_INERT;
}

static void note_attr_flag(struct br_node *n, const char *name)
{
	if (str_eq(name, "data-collapse-target"))
		n->attr_flags |= BR_ATTR_COLLAPSE_TARGET;
	else if (str_eq(name, "data-collapse-trigger"))
		n->attr_flags |= BR_ATTR_COLLAPSE_TRIGGER;
	else if (str_eq(name, "is-open"))
		n->attr_flags |= BR_ATTR_IS_OPEN;
	else if (str_eq(name, "disabled"))
		n->attr_flags |= BR_ATTR_DISABLED;
	else if (str_eq(name, "open"))
		n->attr_flags |= BR_ATTR_OPEN;
	else if (str_eq(name, "inert"))
		n->attr_flags |= BR_ATTR_INERT;
}

/* Store a packed name/value list for getAttribute()/selectors.  This is a
 * second pass so the block stays contiguous even though the known attributes
 * above also use the shared attr arena. */
/* Attribute value copy with the markup entities decoded (&amp; &lt; &gt;
 * &quot; &#39; &apos; and ASCII numeric references); other bytes are kept
 * as they are, so URLs and JSON in attributes survive.  Returns the bytes
 * written. */
static unsigned int attr_unescape(const char *s, unsigned int len, char *out)
{
	static const struct { const char *e; char c; } ents[] = {
		{ "&amp;", '&' }, { "&lt;", '<' }, { "&gt;", '>' },
		{ "&quot;", '"' }, { "&apos;", '\'' }, { "&#39;", '\'' },
		{ 0, 0 }
	};
	unsigned int i = 0, n = 0;

	while (i < len) {
		int k, done = 0;

		if (s[i] == '&') {
			for (k = 0; ents[k].e; k++) {
				unsigned int el = (unsigned int)strlen(ents[k].e);

				if (i + el <= len && !memcmp(s + i, ents[k].e, el)) {
					out[n++] = ents[k].c;
					i += el;
					done = 1;
					break;
				}
			}
			if (!done && i + 3 < len && s[i + 1] == '#') {
				unsigned int j = i + 2, v = 0;
				int hex = s[j] == 'x' || s[j] == 'X';

				if (hex)
					j++;
				while (j < len && j < i + 10 &&
				       ((s[j] >= '0' && s[j] <= '9') ||
					(hex && ((s[j] >= 'a' && s[j] <= 'f') ||
						 (s[j] >= 'A' && s[j] <= 'F'))))) {
					char c = s[j++];

					v = v * (hex ? 16 : 10) +
					    (unsigned int)(c <= '9' ? c - '0' :
					     (c | 0x20) - 'a' + 10);
				}
				if (j < len && s[j] == ';' && v > 0 && v < 128) {
					out[n++] = (char)v;
					i = j + 1;
					done = 1;
				}
			}
		}
		if (!done)
			out[n++] = s[i++];
	}
	return n;
}

static void parse_attrs_generic(struct br_doc *d, struct br_node *n,
				const char *s, unsigned int len)
{
	unsigned int i = 0;
	unsigned int start = d->attrs_used;

	while (i < len) {
		char name[64];
		unsigned int nl = 0, vstart, vlen;
		char quote = 0;

		while (i < len && is_space(s[i]))
			i++;
		if (i >= len || s[i] == '/')
			break;
		while (i < len && !is_space(s[i]) && s[i] != '=' && s[i] != '>') {
			char c = s[i++];
			if (c >= 'A' && c <= 'Z')
				c = (char)(c - 'A' + 'a');
			if (nl + 1 < sizeof(name))
				name[nl++] = c;
		}
		name[nl] = '\0';
		while (i < len && is_space(s[i]))
			i++;
		if (i < len && s[i] == '=') {
			i++;
			while (i < len && is_space(s[i]))
				i++;
			if (i < len && (s[i] == '"' || s[i] == '\'')) {
				quote = s[i++];
				vstart = i;
				while (i < len && s[i] != quote)
					i++;
				vlen = i - vstart;
				if (i < len)
					i++;
			} else {
				vstart = i;
				while (i < len && !is_space(s[i]) && s[i] != '>')
					i++;
				vlen = i - vstart;
			}
		} else {
			/* Boolean attribute: expose it with an empty value. */
			vstart = 0;
			vlen = 0;
		}
		if (!nl)
			continue;
		if (d->attrs_used + nl + 1 + vlen + 1 > BR_ATTR_SIZE) {
			d->truncated = 1;
			break;
		}
		{
			unsigned int k;

			for (k = 0; k < nl; k++)
				d->attrs[d->attrs_used++] = name[k];
			d->attrs[d->attrs_used++] = '\0';
			d->attrs_used += attr_unescape(s + vstart, vlen,
						d->attrs + d->attrs_used);
			d->attrs[d->attrs_used++] = '\0';
		}
	}
	if (d->attrs_used > start) {
		n->extra_off = start;
		n->extra_len = (unsigned short)(d->attrs_used - start);
	}
}

/* Parse attributes from `s` (between the tag name and '>'). */
static void parse_attrs(struct br_doc *d, struct br_node *n,
			const char *s, unsigned int len)
{
	unsigned int i = 0;

	while (i < len) {
		char name[64];
		unsigned int nl = 0, vstart, vlen;
		char quote = 0;

		while (i < len && is_space(s[i]))
			i++;
		if (i >= len || s[i] == '/')
			break;
		while (i < len && !is_space(s[i]) && s[i] != '=' && s[i] != '>') {
			char c = s[i++];
			if (c >= 'A' && c <= 'Z')
				c = (char)(c - 'A' + 'a');
			if (nl + 1 < sizeof(name))
				name[nl++] = c;
		}
		name[nl] = '\0';
		while (i < len && is_space(s[i]))
			i++;
		if (i >= len || s[i] != '=') {
			if (str_eq(name, "hidden"))
				n->flags |= BR_NODE_HIDDEN;
			note_attr_flag(n, name);
			continue;
		}
		i++;
		while (i < len && is_space(s[i]))
			i++;
		if (i < len && (s[i] == '"' || s[i] == '\'')) {
			quote = s[i++];
			vstart = i;
			while (i < len && s[i] != quote)
				i++;
			vlen = i - vstart;
			if (i < len)
				i++;
		} else {
			vstart = i;
			while (i < len && !is_space(s[i]) && s[i] != '>')
				i++;
			vlen = i - vstart;
		}
		if (!nl)
			continue;
		if (str_eq(name, "hidden")) {
			n->flags |= BR_NODE_HIDDEN;
			continue;
		}
		note_attr_flag(n, name);
		if (str_eq(name, "href"))
			n->href_off = store_href(d, s + vstart, vlen);
		else if (str_eq(name, "class"))
			n->class_off = store_attr(d, s + vstart, vlen,
						  BR_CLASS_MAX);
		else if (str_eq(name, "id"))
			n->id_off = store_attr(d, s + vstart, vlen, 64);
		else if (str_eq(name, "style"))
			n->style_off = store_attr(d, s + vstart, vlen,
						  BR_STYLE_ATTR_MAX);
		else if (str_eq(name, "src"))
			n->src_off = store_attr(d, s + vstart, vlen,
						BR_URL_ATTR_MAX);
		else if (str_eq(name, "alt"))
			n->alt_off = store_attr(d, s + vstart, vlen, 120);
		else if (str_eq(name, "color"))
			n->color_off = store_attr(d, s + vstart, vlen, 32);
		else if (str_eq(name, "rel"))
			n->rel_off = store_attr(d, s + vstart, vlen, 64);
		else if (str_eq(name, "value"))
			n->src_off = store_attr(d, s + vstart, vlen, 220);
		else if (str_eq(name, "placeholder") &&
			 (n->tag == BR_TAG_INPUT || n->tag == BR_TAG_TEXTAREA))
			n->alt_off = store_attr(d, s + vstart, vlen, 120);
		else if (str_eq(name, "type") &&
			 (n->tag == BR_TAG_INPUT || n->tag == BR_TAG_BUTTON ||
			  n->tag == BR_TAG_SELECT || n->tag == BR_TAG_TEXTAREA))
			n->rel_off = store_attr(d, s + vstart, vlen, 40);
		else if (str_eq(name, "width")) {
			n->width_attr = (unsigned short)parse_uint(s + vstart, vlen);
			if (vlen && s[vstart + vlen - 1] == '%')
				n->width_pct = 1;
		} else if (str_eq(name, "height")) {
			n->height_attr = (unsigned short)parse_uint(s + vstart, vlen);
			if (vlen && s[vstart + vlen - 1] == '%')
				n->height_pct = 1;
		} else if (str_eq(name, "colspan")) {
			unsigned int v = parse_uint(s + vstart, vlen);

			if (v < 1)
				v = 1;
			if (v > 16)
				v = 16;
			n->colspan = (unsigned char)v;
		} else if (str_eq(name, "rowspan")) {
			unsigned int v = parse_uint(s + vstart, vlen);

			if (v < 1)
				v = 1;
			if (v > 16)
				v = 16;
			n->rowspan = (unsigned char)v;
		} else if (str_eq(name, "x") || str_eq(name, "x1")) {
			n->svg_x = (signed short)parse_uint(s + vstart, vlen);
		} else if (str_eq(name, "y") || str_eq(name, "y1")) {
			n->svg_y = (signed short)parse_uint(s + vstart, vlen);
		} else if (str_eq(name, "x2")) {
			n->width_attr = (unsigned short)parse_uint(s + vstart, vlen);
		} else if (str_eq(name, "y2")) {
			n->height_attr = (unsigned short)parse_uint(s + vstart, vlen);
		} else if (str_eq(name, "rx")) {
			n->svg_rx = (unsigned char)parse_uint(s + vstart, vlen);
		} else if (str_eq(name, "d")) {
			n->src_off = store_attr(d, s + vstart, vlen, 300);
		} else if (str_eq(name, "viewbox")) {
			unsigned short vw = 0, vh = 0;

			if (parse_svg_viewbox(s + vstart, vlen, &vw, &vh)) {
				n->width_attr = vw;
				n->height_attr = vh;
				n->flags |= BR_NODE_VIEWBOX;
			}
		} else if (str_eq(name, "text-anchor")) {
			if (contains_ci_len(s + vstart, vlen, "middle"))
				n->attr_flags |= BR_ATTR_ANCHOR_MIDDLE;
			else if (contains_ci_len(s + vstart, vlen, "end"))
				n->attr_flags |= BR_ATTR_ANCHOR_END;
		}
	}
	parse_attrs_generic(d, n, s, len);
}

static int str_eq(const char *a, const char *b)
{
	unsigned int i = 0;

	while (a[i] && b[i] && a[i] == b[i])
		i++;
	return a[i] == '\0' && b[i] == '\0';
}

/* ---- CSS ---- */

static int parse_color(const char *s, unsigned int len, unsigned short *out);

int br_parse_color(const char *s, unsigned int len, unsigned short *out)
{
	return parse_color(s, len, out);
}

/* SVG paint value -> BR_PAINT_* (0 when unrecognised). */
static int paint_mode(const char *s, unsigned int len, unsigned short *c)
{
	while (len && is_space(*s)) {
		s++;
		len--;
	}
	while (len && is_space(s[len - 1]))
		len--;
	if (!len)
		return 0;
	if (len == 4 && ci_eq_n(s, "none", 4))
		return BR_PAINT_NONE;
	if (len == 12 && ci_eq_n(s, "currentcolor", 12))
		return BR_PAINT_CURRENT;
	if (len > 4 && ci_eq_n(s, "url(", 4))
		return BR_PAINT_URL;
	if (len == 11 && ci_eq_n(s, "transparent", 11))
		return BR_PAINT_NONE;
	if (parse_color(s, len, c))
		return BR_PAINT_COLOR;
	return 0;
}

/* A plain SVG length ("1.5", "2px") in 1/16 units; -1 when not a number. */
static int svg_len16(const char *s, unsigned int len)
{
	unsigned int i = 0;
	int v = 0, frac = 0, digits = 0;

	while (i < len && is_space(s[i]))
		i++;
	while (i < len && s[i] >= '0' && s[i] <= '9') {
		if (v < 4000)
			v = v * 10 + (s[i] - '0');
		i++;
		digits++;
	}
	if (i < len && s[i] == '.') {
		int scale = 1;

		i++;
		while (i < len && s[i] >= '0' && s[i] <= '9') {
			if (scale < 10000) {
				frac = frac * 10 + (s[i] - '0');
				scale *= 10;
			}
			i++;
			digits++;
		}
		frac = frac * 16 / scale;
	}
	if (!digits)
		return -1;
	return v * 16 + frac;
}

/* Inside an <svg> subtree (including the <svg> element itself). */
static int in_svg(const struct br_doc *d, unsigned int node)
{
	unsigned int k;

	for (k = 0; node && node < d->nnode && k < 64; k++) {
		if (d->nodes[node].tag == BR_TAG_SVG)
			return 1;
		node = d->nodes[node].parent;
	}
	return 0;
}

enum {
	PROP_COLOR, PROP_COLOR_INHERIT, PROP_BG, PROP_BG_ALPHA, PROP_BG_NONE, PROP_ALIGN_SELF, PROP_BG_IMAGE,
	PROP_BG_REPEAT,
	PROP_BG_POS_X_KIND, PROP_BG_POS_X, PROP_BG_POS_Y_KIND, PROP_BG_POS_Y,
	PROP_BG_SIZE_KIND, PROP_BG_SIZE_W, PROP_BG_SIZE_H,
	PROP_FONT_PX, PROP_FONT_UNIT,
	PROP_BOLD, PROP_ITALIC, PROP_MONO, PROP_FONT_FACE,
	PROP_FONT_FAMILY_INHERIT, PROP_FONT_INHERIT,
	PROP_ALIGN, PROP_UNDERLINE, PROP_STRIKE, PROP_OVERLINE,
	PROP_DISPLAY, PROP_MT, PROP_MR, PROP_MB, PROP_ML,
	PROP_PT, PROP_PR, PROP_PB, PROP_PL,
	PROP_MT_U, PROP_MR_U, PROP_MB_U, PROP_ML_U,
	PROP_PT_U, PROP_PR_U, PROP_PB_U, PROP_PL_U,
	PROP_BORDER_W, PROP_BORDER_COLOR,
	PROP_BW_T, PROP_BW_R, PROP_BW_B, PROP_BW_L,
	PROP_BC_T, PROP_BC_R, PROP_BC_B, PROP_BC_L,
	PROP_BS_T, PROP_BS_R, PROP_BS_B, PROP_BS_L,
	PROP_BT_T, PROP_BT_R, PROP_BT_B, PROP_BT_L,
	PROP_RADIUS_TL, PROP_RADIUS_TR, PROP_RADIUS_BR, PROP_RADIUS_BL,
	PROP_RADIUS_PCT_TL, PROP_RADIUS_PCT_TR, PROP_RADIUS_PCT_BR,
	PROP_RADIUS_PCT_BL,
	PROP_LIST_NONE, PROP_LIST_STYLE, PROP_NOWRAP,
	PROP_WIDTH, PROP_WIDTH_KIND, PROP_MAXW, PROP_MAXW_KIND,
	PROP_WIDTH_CALC_PCT, PROP_WIDTH_CALC_PX,
	PROP_MINW, PROP_MINW_KIND, PROP_BOX_SIZING, PROP_ML_AUTO, PROP_MR_AUTO,
	PROP_HEIGHT, PROP_HEIGHT_KIND, PROP_MINH, PROP_MINH_KIND,
	PROP_MAXH, PROP_MAXH_KIND, PROP_LH_PCT, PROP_LH_PX, PROP_UPPER,
	PROP_HEIGHT_CALC_PCT, PROP_HEIGHT_CALC_PX,
	PROP_MINH_CALC_PCT, PROP_MINH_CALC_PX,
	PROP_MAXH_CALC_PCT, PROP_MAXH_CALC_PX,
	PROP_MINW_CALC_PCT, PROP_MINW_CALC_PX,
	PROP_MAXW_CALC_PCT, PROP_MAXW_CALC_PX,
	PROP_MT_CPX, PROP_MR_CPX, PROP_MB_CPX, PROP_ML_CPX,
	PROP_PT_CPX, PROP_PR_CPX, PROP_PB_CPX, PROP_PL_CPX,
	PROP_FLOAT, PROP_CLEAR, PROP_FLEX_GROW, PROP_FLEX_SHRINK, PROP_FLEX_COL,
	PROP_FLEX_WRAP,
	PROP_JUSTIFY, PROP_ALIGN_ITEMS,
	PROP_GRID_NCOLS, PROP_GRID_GAP, PROP_GRID_SLOT, PROP_GRID_AUTO,
	PROP_POS, PROP_LEFT, PROP_TOP, PROP_LEFT_SET, PROP_TOP_SET,
	PROP_RIGHT, PROP_BOTTOM, PROP_RIGHT_SET, PROP_BOTTOM_SET,
	PROP_LEFT_PCT, PROP_TOP_PCT, PROP_RIGHT_PCT, PROP_BOTTOM_PCT,
	PROP_ZINDEX, PROP_ZSET,
	PROP_TRANSFORM_X, PROP_TRANSFORM_Y, PROP_TRANSFORM_SET,
	PROP_TRANSFORM_PAINT, PROP_SCALE_X, PROP_SCALE_Y, PROP_ROTATE,
	PROP_ORIGIN_X_KIND, PROP_ORIGIN_X, PROP_ORIGIN_Y_KIND, PROP_ORIGIN_Y,
	PROP_VIS_HIDDEN, PROP_OPACITY_HIDDEN, PROP_OVERFLOW_HIDDEN,
	PROP_OVERFLOW_SCROLL,
	PROP_FILL_MODE, PROP_FILL, PROP_STROKE_MODE, PROP_STROKE,
	PROP_STROKE_W, PROP_FILL_RULE, PROP_CONTENT,
	PROP_ASPECT_W, PROP_ASPECT_H, PROP_CURSOR,
	PROP_TX_PCT, PROP_TY_PCT, PROP_TR_MASK, PROP_TR_MS, PROP_TR_EASE,
	PROP_PE_NONE,
	PROP_G_COLS, PROP_G_ROWS, PROP_G_AREAS, PROP_G_COL, PROP_G_ROW,
	PROP_G_AREA, PROP_G_RGAP, PROP_G_FLOW,
	PROP_ACCENT,
	PROP_SHADOW_SET, PROP_SHADOW_X, PROP_SHADOW_Y, PROP_SHADOW_BLUR,
	PROP_SHADOW_SPREAD, PROP_SHADOW_C, PROP_SHADOW_A,
	PROP_COUNT
};

struct color_name {
	const char *name;
	unsigned short rgb;
};

static const struct color_name color_names[] = {
	{ "black", 0x0000 }, { "white", 0xFFFF }, { "red", 0xF800 },
	{ "lime", 0x07E0 }, { "green", 0x0400 }, { "blue", 0x001F },
	{ "yellow", 0xFFE0 }, { "cyan", 0x07FF }, { "aqua", 0x07FF },
	{ "magenta", 0xF81F }, { "fuchsia", 0xF81F }, { "gray", 0x8410 },
	{ "grey", 0x8410 }, { "silver", 0xC618 }, { "maroon", 0x8000 },
	{ "olive", 0x8400 }, { "navy", 0x0010 }, { "purple", 0x8010 },
	{ "teal", 0x0410 }, { "orange", 0xFD20 }, { "brown", 0xA145 },
	{ "pink", 0xFE19 }, { "gold", 0xFEA0 }, { "lightgray", 0xD69A },
	{ "lightgrey", 0xD69A }, { "darkgray", 0x528A },
	{ "darkgrey", 0x528A }, { 0, 0 }
};

static int hexval(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

static int named_color(const char *s, unsigned int len, unsigned short *out)
{
	unsigned int i;

	for (i = 0; color_names[i].name; i++) {
		unsigned int j, n = s_len(color_names[i].name);

		if (n != len)
			continue;
		for (j = 0; j < n; j++) {
			char c = s[j];
			if (c >= 'A' && c <= 'Z')
				c = (char)(c - 'A' + 'a');
			if (c != color_names[i].name[j])
				break;
		}
		if (j == n) {
			*out = color_names[i].rgb;
			return 1;
		}
	}
	return 0;
}

/* HSL colour (`hsl(285, 50%, 42%)`, `hsla(...)`, optional slash alpha).
 * Pankow derives deterministic avatar colours with hsl(); without this
 * they parsed as no background and rendered as invisible white initials. */
static int parse_hsl_rgb(const char *s, unsigned int len,
			 unsigned int *or_, unsigned int *og,
			 unsigned int *ob, unsigned int *oa)
{
	unsigned int i = 0, k = 0;
	unsigned int v[3] = {0, 0, 0}, a = 255;

	while (i < len && is_space(s[i]))
		i++;
	if (i + 5 <= len && ci_eq_n(s + i, "hsla(", 5))
		i += 5;
	else if (i + 4 <= len && ci_eq_n(s + i, "hsl(", 4))
		i += 4;
	else
		return 0;
	while (k < 3) {
		unsigned int num = 0;
		int neg = 0, digits = 0;

		while (i < len && (is_space(s[i]) || s[i] == ','))
			i++;
		if (i < len && (s[i] == '-' || s[i] == '+')) {
			neg = s[i] == '-';
			i++;
		}
		while (i < len && s[i] >= '0' && s[i] <= '9') {
			if (num < 100000)
				num = num * 10 + (unsigned int)(s[i] - '0');
			digits = 1;
			i++;
		}
		if (i < len && s[i] == '.') {
			i++;
			while (i < len && s[i] >= '0' && s[i] <= '9') {
				digits = 1;
				i++;
			}
		}
		if (!digits)
			return 0;
		while (i < len && is_space(s[i]))
			i++;
		if (k == 0 && i + 3 <= len && ci_eq_n(s + i, "deg", 3))
			i += 3;
		if (i < len && s[i] == '%')
			i++;
		v[k++] = neg ? 0 : num;
	}
	while (i < len && (is_space(s[i]) || s[i] == ',' || s[i] == '/'))
		i++;
	if (i < len && ((s[i] >= '0' && s[i] <= '9') ||
			(s[i] == '.' && i + 1 < len &&
			 s[i + 1] >= '0' && s[i + 1] <= '9'))) {
		unsigned int whole = 0, frac = 0, scale = 1;
		int pct = 0;

		while (i < len && s[i] >= '0' && s[i] <= '9') {
			whole = whole * 10 + (unsigned int)(s[i] - '0');
			i++;
		}
		if (i < len && s[i] == '.') {
			i++;
			while (i < len && s[i] >= '0' && s[i] <= '9') {
				if (scale < 1000) {
					frac = frac * 10 +
						(unsigned int)(s[i] - '0');
					scale *= 10;
				}
				i++;
			}
		}
		while (i < len && is_space(s[i]))
			i++;
		if (i < len && s[i] == '%')
			pct = 1;
		if (pct)
			a = whole > 100 ? 255 : whole * 255 / 100;
		else if (whole >= 1)
			a = 255;
		else
			a = frac * 255 / scale;
	}
	{
		int h = (int)(v[0] % 360u);
		int sat = (int)(v[1] > 100 ? 100 : v[1]);
		int l = (int)(v[2] > 100 ? 100 : v[2]);
		int c, seg, rem, x, m, r1, g1, b1, rr, gg, bb;

		c = (100 - (2 * l - 100 < 0 ? 100 - 2 * l : 2 * l - 100))
		    * sat / 100;
		seg = h / 60;
		rem = h % 60;
		x = c * (60 - (rem < 30 ? 30 - rem : rem - 30)) / 60;
		switch (seg) {
		case 0: r1 = c; g1 = x; b1 = 0; break;
		case 1: r1 = x; g1 = c; b1 = 0; break;
		case 2: r1 = 0; g1 = c; b1 = x; break;
		case 3: r1 = 0; g1 = x; b1 = c; break;
		case 4: r1 = x; g1 = 0; b1 = c; break;
		default: r1 = c; g1 = 0; b1 = x; break;
		}
		m = l - c / 2;
		rr = (r1 + m) * 255 / 100;
		gg = (g1 + m) * 255 / 100;
		bb = (b1 + m) * 255 / 100;
		if (rr < 0) rr = 0;
		if (rr > 255) rr = 255;
		if (gg < 0) gg = 0;
		if (gg > 255) gg = 255;
		if (bb < 0) bb = 0;
		if (bb > 255) bb = 255;
		*or_ = (unsigned int)rr;
		*og = (unsigned int)gg;
		*ob = (unsigned int)bb;
		*oa = a > 255 ? 255 : a;
		return 1;
	}
}
/* Parse #rgb/#rrggbb/rgb()/rgba()/a named colour.  Alpha is composited
 * over white; the render target is a white page. */
static int parse_color(const char *s, unsigned int len, unsigned short *out)
{
	unsigned int i = 0;

	while (i < len && is_space(s[i]))
		i++;
	if (i < len && s[i] == '#') {
		int d[8], nd = 0;
		unsigned int r, g, b, a = 255;

		i++;
		while (i < len && nd < 8 && hexval(s[i]) >= 0)
			d[nd++] = hexval(s[i++]);
		if (nd == 4 || nd == 8) {
			/* #rgba / #rrggbbaa: Minified CSS writes a translucent
			 * colour this way (Cubby's 10% black panel is
			 * #0000001a), and reading only the first six digits
			 * painted it opaque. */
			if (nd == 4) {
				r = (unsigned int)(d[0] * 17);
				g = (unsigned int)(d[1] * 17);
				b = (unsigned int)(d[2] * 17);
				a = (unsigned int)(d[3] * 17);
			} else {
				r = (unsigned int)(d[0] * 16 + d[1]);
				g = (unsigned int)(d[2] * 16 + d[3]);
				b = (unsigned int)(d[4] * 16 + d[5]);
				a = (unsigned int)(d[6] * 16 + d[7]);
			}
			if (a < 255) {
				r = (r * a + 255u * (255u - a)) / 255u;
				g = (g * a + 255u * (255u - a)) / 255u;
				b = (b * a + 255u * (255u - a)) / 255u;
			}
			*out = (unsigned short)(((r >> 3) << 11) |
						((g >> 2) << 5) | (b >> 3));
			return 1;
		}
		if (nd == 3) {
			r = (unsigned int)d[0];
			g = (unsigned int)d[1];
			b = (unsigned int)d[2];
			*out = (unsigned short)(((r * 17 >> 3) << 11) |
						((g * 17 >> 2) << 5) |
						(b * 17 >> 3));
			return 1;
		}
		if (nd >= 6) {
			r = (unsigned int)(d[0] * 16 + d[1]);
			g = (unsigned int)(d[2] * 16 + d[3]);
			b = (unsigned int)(d[4] * 16 + d[5]);
			*out = (unsigned short)(((r >> 3) << 11) |
						((g >> 2) << 5) | (b >> 3));
			return 1;
		}
		return 0;
	}
	{
		unsigned int hr, hg, hb, ha;

		if (parse_hsl_rgb(s, len, &hr, &hg, &hb, &ha)) {
			if (ha < 255) {
				hr = (hr * ha + 255u * (255u - ha)) / 255u;
				hg = (hg * ha + 255u * (255u - ha)) / 255u;
				hb = (hb * ha + 255u * (255u - ha)) / 255u;
			}
			*out = (unsigned short)(((hr >> 3) << 11) |
						((hg >> 2) << 5) | (hb >> 3));
			return 1;
		}
	}
	if (i + 3 <= len && ci_eq_n(s + i, "rgb", 3)) {
		unsigned int v[3], k = 0, a = 255;

		while (i < len && s[i] != '(')
			i++;
		if (i >= len)
			return 0;
		i++;
		while (k < 3 && i < len) {
			unsigned int x = 0;
			int percent = 0;

			while (i < len && (is_space(s[i]) || s[i] == ','))
				i++;
			if (i >= len || s[i] < '0' || s[i] > '9')
				return 0;
			while (i < len && s[i] >= '0' && s[i] <= '9') {
				x = x * 10 + (unsigned int)(s[i] - '0');
				i++;
			}
			if (i < len && s[i] == '%') {
				percent = 1;
				i++;
			}
			if (percent)
				x = x * 255 / 100;
			if (x > 255)
				x = 255;
			v[k++] = x;
		}
		/* Optional alpha in both syntaxes:
		 *   rgba(1, 2, 3, 0.5), rgb(1 2 3 / 50%) */
		{
			unsigned int whole = 0, frac = 0, scale = 1;
			int percent = 0;

			while (i < len && (is_space(s[i]) || s[i] == ','))
				i++;
			if (i < len && s[i] == '/') {
				i++;
				while (i < len && is_space(s[i]))
					i++;
			}
			/* Minified CSS drops the leading zero: rgba(0,0,0,.05)
			 * used to read as opaque black. */
			if (i < len && ((s[i] >= '0' && s[i] <= '9') ||
					(s[i] == '.' && i + 1 < len &&
					 s[i + 1] >= '0' && s[i + 1] <= '9'))) {
				while (i < len && s[i] >= '0' && s[i] <= '9') {
					whole = whole * 10 +
						(unsigned int)(s[i] - '0');
					i++;
				}
				if (i < len && s[i] == '.') {
					i++;
					while (i < len && s[i] >= '0' &&
					       s[i] <= '9') {
						if (scale < 1000) {
							frac = frac * 10 +
								(unsigned int)(s[i] - '0');
							scale *= 10;
						}
						i++;
					}
				}
				while (i < len && is_space(s[i]))
					i++;
				if (i < len && s[i] == '%')
					percent = 1;
				if (percent)
					a = whole > 100 ? 255 :
					    whole * 255 / 100;
				else if (whole >= 1)
					a = 255;
				else
					a = frac * 255 / scale;
			}
		}
		if (k == 3) {
			unsigned int r = v[0], g = v[1], b = v[2];

			if (a < 255) {
				r = (r * a + 255u * (255u - a)) / 255u;
				g = (g * a + 255u * (255u - a)) / 255u;
				b = (b * a + 255u * (255u - a)) / 255u;
			}
			*out = (unsigned short)(((r >> 3) << 11) |
						((g >> 2) << 5) | (b >> 3));
			return 1;
		}
		return 0;
	}
	{
		unsigned int j = i;

		while (i < len && !is_space(s[i]))
			i++;
		return named_color(s + j, i - j, out);
	}
}

/* Fully transparent colours have no RGB565 representation.  They are common
 * as pre-allocated borders ("border:.1rem solid #0000") that become visible
 * only on hover; painting them black would draw an outline around every
 * pill and card. */
static int color_is_transparent(const char *s, unsigned int len)
{
	unsigned int i = 0, n = 0;
	int last = 0, prev = 0, d;

	while (i < len && is_space(s[i]))
		i++;
	if (i + 11 <= len && ci_eq_n(s + i, "transparent", 11))
		return 1;
	if (i >= len || s[i] != '#')
		return 0;
	i++;
	while (i < len && hexval(s[i]) >= 0) {
		d = hexval(s[i]);
		prev = last;
		last = d;
		n++;
		i++;
	}
	while (i < len && is_space(s[i]))
		i++;
	if (i != len)
		return 0;
	if (n == 4)
		return last == 0;
	if (n == 8)
		return prev == 0 && last == 0;
	return 0;
}

static int register_bg_url(const char *s, unsigned int len)
{
	char tmp[BR_BG_URL_MAX + 1];
	unsigned int i, n = 0;
	char q = 0;

	while (len && is_space(*s)) {
		s++;
		len--;
	}
	while (len && is_space(s[len - 1]))
		len--;
	if (len >= 2 && (s[0] == '"' || s[0] == '\'') &&
	    s[len - 1] == s[0]) {
		q = s[0];
		s++;
		len -= 2;
	}
	/* A quoted URL is a CSS string: `\"` inside a data: SVG is a quote. */
	for (i = 0; i < len && n < BR_BG_URL_MAX; i++) {
		if (q && s[i] == '\\' && i + 1 < len) {
			i++;
			if (s[i] == '\n')
				continue;
		}
		tmp[n++] = s[i];
	}
	tmp[n] = '\0';
	if (!n)
		return 0;
	for (i = 0; i < bg_url_count; i++)
		if (!strcmp(bg_urls[i], tmp))
			return (int)i + 1;
	if (bg_url_count >= BR_BG_URLS ||
	    bg_url_pool_used + n + 1 > BR_BG_URL_POOL)
		return 0;
	memcpy(bg_url_pool + bg_url_pool_used, tmp, n + 1);
	bg_urls[bg_url_count] = bg_url_pool + bg_url_pool_used;
	bg_url_pool_used += n + 1;
	return (int)(++bg_url_count);
}

/* Length values for margins/padding: px, ignore percentages/units. */
static unsigned int viewport_w;

static int parse_len(const char *s, unsigned int len, unsigned int *pos)
{
	unsigned int i = *pos;
	int sign = 1;
	long v = 0;            /* hundredths of a unit before conversion */
	int digits = 0, frac = 0, unit = 0;

	while (i < len && is_space(s[i]))
		i++;
	if (i < len && (s[i] == '-' || s[i] == '+')) {
		if (s[i] == '-')
			sign = -1;
		i++;
	}
	while (i < len && s[i] >= '0' && s[i] <= '9') {
		v = v * 10 + (s[i] - '0');
		digits = 1;
		i++;
	}
	if (i < len && s[i] == '.') {
		i++;
		/* Minified CSS writes ".5rem" without a leading zero. */
		while (i < len && s[i] >= '0' && s[i] <= '9') {
			if (frac < 2) {
				v = v * 10 + (s[i] - '0');
				frac++;
				digits = 1;
			}
			i++;
		}
	}
	while (frac < 2) {
		v *= 10;
		frac++;
	}
	while (frac > 2) {
		v /= 10;
		frac--;
	}
	if (i < len && s[i] == '%')
		unit = 2;
	else if (i + 2 < len && s[i] == 'r' && s[i + 1] == 'e' &&
		 s[i + 2] == 'm')
		unit = 1;
	else if (i + 1 < len && s[i] == 'e' && s[i + 1] == 'm')
		unit = 3;
	while (i < len && (s[i] == 'p' || s[i] == 'x' || s[i] == '%' ||
			   s[i] == 'e' || s[i] == 'm' || s[i] == 'r' ||
			   s[i] == 'a' || s[i] == 'd'))
		i++;
	*pos = i;
	if (!digits)
		return 0;
	if (unit == 1)
		v *= root_font_px;
	else if (unit == 3)
		v *= root_font_px;
	else if (unit == 2)
		v = v * (long)viewport_w / 100;
	v /= 100;
	v *= sign;
	if (v < -2048)
		v = -2048;
	if (v > 2048)
		v = 2048;
	return (int)v;
}

/* Margin values may be the CSS keyword "auto".  parse_len() deliberately
 * treats it as a zero-length token; margins need to keep it so block layout
 * can centre a box with a definite width. */
#define CSS_LEN_AUTO (-32768)

/* A box length with its unit preserved for layout-time resolution:
 * 0 px, 1 %, 2 em, 3 rem, 4 auto.  The raw value is hundredths for %/em/
 * rem and whole pixels for px. */
static int parse_css_len(const char *s, unsigned int len,
			 unsigned int *pos, int *unit)
{
	unsigned int i = *pos;
	int sign = 1;
	long v = 0;
	int digits = 0, frac = 0;

	*unit = 0;
	while (i < len && is_space(s[i]))
		i++;
	if (i < len && (s[i] == '-' || s[i] == '+')) {
		if (s[i] == '-')
			sign = -1;
		i++;
	}
	while (i < len && s[i] >= '0' && s[i] <= '9') {
		v = v * 10 + (s[i] - '0');
		digits = 1;
		i++;
	}
	if (i < len && s[i] == '.') {
		i++;
		/* Leading-dot fractions are common in minified CSS
		 * (".5rem", ".3rem"). */
		while (i < len && s[i] >= '0' && s[i] <= '9') {
			if (frac < 2) {
				v = v * 10 + (s[i] - '0');
				frac++;
				digits = 1;
			}
			i++;
		}
	}
	while (frac < 2) {
		v *= 10;
		frac++;
	}
	if (!digits) {
		*pos = i;
		return 0;
	}
	if (i < len && s[i] == '%') {
		*unit = 1;
	} else if (i + 2 < len && s[i] == 'r' && s[i + 1] == 'e' &&
		   s[i + 2] == 'm') {
		*unit = 3;
		i += 3;
	} else if (i + 1 < len && s[i] == 'e' && s[i + 1] == 'm') {
		*unit = 2;
		i += 2;
	} else {
		v /= 100;
	}
	while (i < len && (s[i] == 'p' || s[i] == 'x' || s[i] == '%' ||
			   s[i] == 'e' || s[i] == 'm' || s[i] == 'r' ||
			   s[i] == 'a' || s[i] == 'd'))
		i++;
	*pos = i;
	v *= sign;
	if (v < -32768)
		v = -32768;
	if (v > 32767)
		v = 32767;
	return (int)v;
}

static int parse_margin_len(const char *s, unsigned int len,
			    unsigned int *pos, int *unit)
{
	unsigned int i = *pos;

	while (i < len && is_space(s[i]))
		i++;
	if (i + 4 <= len && ci_eq_n(s + i, "auto", 4) &&
	    (i + 4 == len || is_space(s[i + 4]) || s[i + 4] == ';')) {
		*pos = i + 4;
		*unit = 4;
		return CSS_LEN_AUTO;
	}
	return parse_css_len(s, len, pos, unit);
}

static int parse_calc(const char *s, unsigned int len, int *pct, int *px);

/* calc(P% +/- Npx) for a margin/padding token; *pos advances past ')'. */
static int parse_margin_calc(const char *s, unsigned int len,
			     unsigned int *pos, int *pct, int *px)
{
	unsigned int i = *pos, j;

	if (i + 5 > len || !ci_eq_n(s + i, "calc(", 5))
		return 0;
	i += 5;
	j = i;
	while (j < len && s[j] != ')')
		j++;
	if (j >= len)
		return 0;
	if (!parse_calc(s + i, j - i, pct, px))
		return 0;
	*pos = j + 1;
	return 1;
}

/* calc(P% +/- Npx) for the common width/margin forms. */
static int parse_calc(const char *s, unsigned int len, int *pct, int *px)
{
	unsigned int i = 0;
	int sign = 1;
	int have = 0;

	*pct = 0;
	*px = 0;
	while (i < len) {
		unsigned int j;
		long whole = 0, frac = 0, scale = 1;
		int digits = 0;

		while (i < len && is_space(s[i]))
			i++;
		if (i >= len)
			break;
		if (s[i] == '+' || s[i] == '-') {
			sign = s[i] == '-' ? -1 : 1;
			i++;
			continue;
		}
		if (s[i] < '0' || s[i] > '9') {
			if (s[i] == '.') {
				/* fall through to the number parser */
			} else {
				i++;
				continue;
			}
		}
		j = i;
		while (j < len && s[j] >= '0' && s[j] <= '9') {
			whole = whole * 10 + (s[j] - '0');
			digits = 1;
			j++;
		}
		if (j < len && s[j] == '.') {
			j++;
			while (j < len && s[j] >= '0' && s[j] <= '9') {
				frac = frac * 10 + (s[j] - '0');
				scale *= 10;
				j++;
			}
		}
		if (!digits) {
			i = j + 1;
			continue;
		}
		while (j < len && is_space(s[j]))
			j++;
		if (j < len && s[j] == '%') {
			*pct = sign * (int)(whole + (scale > 1 ?
						  frac * 100 / scale : 0));
			have = 1;
			j++;
		} else if (j + 1 < len && s[j] == 'p' && s[j + 1] == 'x') {
			*px = sign * (int)whole;
			have = 1;
			j += 2;
		}
		i = j;
		while (i < len && !is_space(s[i]))
			i++;
		sign = 1;
	}
	return have;
}

/* width/height: kind 0 = auto/none, 1 = px, 2 = percent. */
static int parse_size(const char *s, unsigned int len, unsigned short *val,
		      unsigned char *kind)
{
	unsigned int i = 0;
	unsigned long v = 0;
	int digits = 0, frac = 0, pct = 0, rem = 0, vw = 0, bad_unit = 0;

	*val = 0;
	*kind = 0;
	while (i < len && is_space(s[i]))
		i++;
	if (i + 4 <= len && ci_eq_n(s + i, "auto", 4))
		return 0;
	if (i + 4 <= len && ci_eq_n(s + i, "none", 4))
		return 0;
	while (i < len && s[i] >= '0' && s[i] <= '9') {
		v = v * 10 + (unsigned int)(s[i] - '0');
		digits = 1;
		i++;
	}
	if (i < len && s[i] == '.') {
		i++;
		while (i < len && s[i] >= '0' && s[i] <= '9') {
			if (frac < 2) {
				v = v * 10 + (unsigned int)(s[i] - '0');
				frac++;
				digits = 1;
			}
			i++;
		}
	}
	while (frac < 2) {
		v *= 10;
		frac++;
	}
	while (frac > 2) {
		v /= 10;
		frac--;
	}
	if (!digits)
		return 0;
	while (i < len && is_space(s[i]))
		i++;
	if (i < len && s[i] == '%')
		pct = 1;
	else if (i + 2 < len && s[i] == 'r' && s[i + 1] == 'e' &&
		 s[i + 2] == 'm')
		rem = 1;
	else if (i + 1 < len && s[i] == 'e' && s[i + 1] == 'm')
		rem = 2;
	else if (i + 1 < len && s[i] == 'v' && s[i + 1] == 'w')
		vw = 1;
	else if (i + 1 < len && s[i] == 'p' && s[i + 1] == 'x')
		; /* px: already the default scale */
	else if (i < len && (is_ident(s[i]) || s[i] == '#'))
		bad_unit = 1;
	if (bad_unit)
		return 0;
	if (rem == 1 || rem == 2) {
		if (v > 65535)
			v = 65535;
		*val = (unsigned short)v;
		*kind = rem == 1 ? 5 : 4;
		return 1;
	}
	v /= 100;
	if (vw)
		v = v * viewport_w / 100;
	if (pct) {
		if (v > 100)
			v = 100;
		*kind = 2;
	} else {
		if (v > 2048)
			v = 2048;
		*kind = 1;
	}
	*val = (unsigned short)v;
	return 1;
}

/* min(a, b) / max(a, b) / clamp(lo, val, hi) of lengths, resolved at parse
 * time against the viewport width (the parser ignores window resizes for
 * media queries the same way).  Pankow's dialog uses
 * `min-width: min(95%, 450px)`. */
static int parse_minmax_size(const char *s, unsigned int len, int base,
			     unsigned short *val, unsigned char *kind)
{
	unsigned int i = 0, argstart, depth = 0, nargs = 0;
	int is_min = 0, is_max = 0, is_clamp = 0;
	int vals[4], nv = 0;

	while (i < len && is_space(s[i]))
		i++;
	if (i + 4 <= len && ci_eq_n(s + i, "min(", 4)) {
		is_min = 1;
		i += 4;
	} else if (i + 4 <= len && ci_eq_n(s + i, "max(", 4)) {
		is_max = 1;
		i += 4;
	} else if (i + 6 <= len && ci_eq_n(s + i, "clamp(", 6)) {
		is_clamp = 1;
		i += 6;
	} else {
		return 0;
	}
	argstart = i;
	while (i <= len && depth < 4) {
		if (i == len || (depth == 0 && (s[i] == ')' || s[i] == ','))) {
			unsigned short v;
			unsigned char k;
			unsigned int j = argstart;

			while (j < i && is_space(s[j]))
				j++;
			if (!parse_size(s + j, i - j, &v, &k))
				return 0;
			if (nv >= 4)
				return 0;
			if (k == 2)
				vals[nv++] = (int)v * base / 100;
			else if (k == 4 || k == 5)
				vals[nv++] = (int)v * 16;
			else if (k == 1)
				vals[nv++] = (int)v;
			else
				return 0;
			nargs++;
			if (i < len && s[i] == ',') {
				i++;
				argstart = i;
				continue;
			}
			break;
		}
		if (s[i] == '(')
			depth++;
		else if (s[i] == ')') {
			if (depth == 0)
				break;
			depth--;
		}
		i++;
	}
	if (i >= len || s[i] != ')')
		return 0;
	if ((is_min || is_max) && nargs != 2)
		return 0;
	if (is_clamp && nargs != 3)
		return 0;
	{
		int r;

		if (is_min)
			r = vals[0] < vals[1] ? vals[0] : vals[1];
		else if (is_max)
			r = vals[0] > vals[1] ? vals[0] : vals[1];
		else {
			r = vals[1];
			if (r < vals[0])
				r = vals[0];
			if (r > vals[2])
				r = vals[2];
		}
		if (r < 0)
			r = 0;
		if (r > 65535)
			r = 65535;
		*val = (unsigned short)r;
		*kind = 1;
	}
	return 1;
}

static int parse_font_px(const char *s, unsigned int len)
{
	unsigned int i = 0;
	int whole = 0, frac = 0, fscale = 1, digits = 0;
	int v1000, px;
	int is_px = 1, is_rem = 0, is_pct = 0;

	while (i < len && is_space(s[i]))
		i++;
	if (i + 5 <= len && ci_eq_n(s + i, "large", 5))
		return 24;
	if (i + 7 <= len && ci_eq_n(s + i, "x-large", 7))
		return 32;
	if (i + 5 <= len && ci_eq_n(s + i, "small", 5))
		return 14;
	while (i < len && s[i] >= '0' && s[i] <= '9') {
		whole = whole * 10 + (s[i] - '0');
		digits = 1;
		i++;
	}
	if (i < len && s[i] == '.') {
		i++;
		while (i < len && s[i] >= '0' && s[i] <= '9') {
			if (fscale < 1000) {
				frac = frac * 10 + (s[i] - '0');
				fscale *= 10;
			}
			digits = 1;
			i++;
		}
	}
	if (!digits)
		return 0;
	while (i < len && is_space(s[i]))
		i++;
	if (i + 3 <= len && ci_eq_n(s + i, "rem", 3)) {
		is_rem = 1;
		is_px = 0;
	} else if (i + 2 <= len && ci_eq_n(s + i, "em", 2)) {
		is_rem = 1;
		is_px = 0;
	} else if (i < len && s[i] == '%') {
		is_pct = 1;
		is_px = 0;
	}
	v1000 = whole * 1000 + frac * 1000 / fscale;
	if (is_rem)
		px = v1000 * root_font_px / 1000;
	else if (is_pct)
		px = v1000 * root_font_px / 100000;
	else if (is_px)
		px = v1000 / 1000;
	else
		px = v1000 / 1000;
	if (px < 8)
		px = 8;
	if (px > 72)
		px = 72;
	return px;
}

/* font-size keeping the unit so em/% resolve against the parent face. */
static int parse_font_size(const char *s, unsigned int len,
			   unsigned short *raw, unsigned char *unit)
{
	unsigned int i = 0;
	int whole = 0, frac = 0, scale = 1, digits = 0;
	int v100;

	*raw = 0;
	*unit = 0;
	while (i < len && is_space(s[i]))
		i++;
	if (i + 5 <= len && ci_eq_n(s + i, "large", 5)) {
		*raw = 24;
		*unit = 1;
		return 1;
	}
	if (i + 7 <= len && ci_eq_n(s + i, "x-large", 7)) {
		*raw = 32;
		*unit = 1;
		return 1;
	}
	if (i + 5 <= len && ci_eq_n(s + i, "small", 5)) {
		*raw = 14;
		*unit = 1;
		return 1;
	}
	while (i < len && s[i] >= '0' && s[i] <= '9') {
		whole = whole * 10 + (s[i] - '0');
		digits = 1;
		i++;
	}
	if (i < len && s[i] == '.') {
		i++;
		while (i < len && s[i] >= '0' && s[i] <= '9') {
			frac = frac * 10 + (s[i] - '0');
			scale *= 10;
			i++;
		}
	}
	if (!digits && !frac)
		return 0;
	v100 = whole * 100 + (scale > 1 ? frac * 100 / scale : 0);
	while (i < len && is_space(s[i]))
		i++;
	if (i + 3 <= len && ci_eq_n(s + i, "rem", 3)) {
		*raw = (unsigned short)v100;
		*unit = 3;
	} else if (i + 2 <= len && ci_eq_n(s + i, "em", 2)) {
		*raw = (unsigned short)v100;
		*unit = 2;
	} else if (i + 2 <= len && ci_eq_n(s + i, "pt", 2)) {
		/* 1pt = 4/3 px: Hacker News sets 10pt/7pt, which used to be
		 * read as 10/7 px. */
		*raw = (unsigned short)((v100 * 4 / 3 + 50) / 100);
		*unit = 1;
	} else if (i < len && s[i] == '%') {
		/* Keep hundredths: 62.5% is a common root size and truncating
		 * it to 62% makes every rem 1px too small. */
		*raw = (unsigned short)v100;
		*unit = 4;
	} else {
		*raw = (unsigned short)(v100 / 100);
		*unit = 1;
	}
	return 1;
}

static int parse_line_height(const char *s, unsigned int len,
			     unsigned short *px, unsigned char *pct)
{
	unsigned int i = 0;
	int whole = 0, frac = 0, fscale = 1, digits = 0;
	int v1000;
	int is_px = 0, is_pct = 0;

	*px = 0;
	*pct = 0;
	while (i < len && is_space(s[i]))
		i++;
	if (i + 6 <= len && ci_eq_n(s + i, "normal", 6))
		return 0;
	while (i < len && s[i] >= '0' && s[i] <= '9') {
		whole = whole * 10 + (s[i] - '0');
		digits = 1;
		i++;
	}
	if (i < len && s[i] == '.') {
		i++;
		while (i < len && s[i] >= '0' && s[i] <= '9' && fscale < 1000) {
			frac = frac * 10 + (s[i] - '0');
			fscale *= 10;
			digits = 1;
			i++;
		}
	}
	if (!digits)
		return 0;
	while (i < len && is_space(s[i]))
		i++;
	if (i + 2 <= len && ci_eq_n(s + i, "px", 2))
		is_px = 1;
	else if (i < len && s[i] == '%')
		is_pct = 1;
	v1000 = whole * 1000 + frac * 1000 / fscale;
	/* rem is an absolute length (the root font is known by the time
	 * rules are parsed, as for font-size); em behaves like a multiplier. */
	if (i + 3 <= len && ci_eq_n(s + i, "rem", 3)) {
		v1000 = v1000 * root_font_px;
		is_px = 1;
	}
	if (is_px) {
		int v = v1000 / 1000;

		if (v < 8)
			v = 8;
		if (v > 160)
			v = 160;
		*px = (unsigned short)v;
	} else {
		int v = v1000 / 10;     /* unitless multiplier -> percent */

		if (is_pct)
			v = v1000 / 1000;
		if (v < 50)
			v = 50;
		if (v > 255)            /* stored in an unsigned char */
			v = 255;
		*pct = (unsigned char)v;
	}
	return 1;
}

static int contains_ci_len(const char *s, unsigned int len, const char *needle)
{
	unsigned int i, j, n = s_len(needle);

	for (i = 0; i + n <= len; i++) {
		for (j = 0; j < n; j++) {
			char a = s[i + j];
			if (a >= 'A' && a <= 'Z')
				a = (char)(a - 'A' + 'a');
			if (a != needle[j])
				break;
		}
		if (j == n)
			return 1;
	}
	return 0;
}

/* Pull a colour out of a border/background shorthand. */
/* Background shorthands can hold several layers before the final solid
 * colour.  The colour is conventionally the last token (e.g. a stack of
 * gradients followed by var(--bg)), so take the rightmost colour rather
 * than the first gradient stop. */
static int find_color_last(const char *s, unsigned int len, unsigned short *c)
{
	int last = -1;
	unsigned int i;

	for (i = 0; i < len; i++) {
		if (s[i] == '#')
			last = (int)i;
		else if ((s[i] == 'r' || s[i] == 'R') &&
			 i + 3 <= len && ci_eq_n(s + i, "rgb", 3))
			last = (int)i;
	}
	if (last >= 0)
		return parse_color(s + last, len - (unsigned int)last, c);
	while (i > 0) {
		unsigned int st, e;

		while (i > 0 && (is_space(s[i - 1]) || s[i - 1] == ',' ||
				 s[i - 1] == ')' || s[i - 1] == '('))
			i--;
		e = i;
		while (i > 0 && !is_space(s[i - 1]) && s[i - 1] != ',' &&
		       s[i - 1] != ')' && s[i - 1] != '(')
			i--;
		st = i;
		if (e > st && parse_color(s + st, e - st, c))
			return 1;
	}
	return 0;
}

static int parse_display(const char *s, unsigned int len)
{
	unsigned int i;

	while (len && is_space(s[0])) { s++; len--; }
	for (i = 0; i < len && !is_space(s[i]) && s[i] != ';'; i++)
		;
	if (i == 4 && ci_eq_n(s, "none", 4))
		return BR_DISPLAY_NONE;
	if (i == 5 && ci_eq_n(s, "block", 5))
		return BR_DISPLAY_BLOCK;
	if (i == 6 && ci_eq_n(s, "inline", 6))
		return BR_DISPLAY_INLINE;
	if (i == 12 && ci_eq_n(s, "inline-block", 12))
		return BR_DISPLAY_INLINE_BLOCK;
	if (i == 9 && ci_eq_n(s, "list-item", 9))
		return BR_DISPLAY_BLOCK;
	if (i == 9 && ci_eq_n(s, "flow-root", 9))
		return BR_DISPLAY_BLOCK;
	if (i == 12 && ci_eq_n(s, "inline-table", 12))
		return BR_DISPLAY_INLINE_BLOCK;
	/* table-row, table-row-group, table-caption, ...: the table code
	 * works from the tags, so these are blocks here. */
	if (i > 6 && ci_eq_n(s, "table-", 6))
		return BR_DISPLAY_BLOCK;
	if (i == 4 && ci_eq_n(s, "flex", 4))
		return BR_DISPLAY_FLEX;
	if (i == 11 && ci_eq_n(s, "inline-flex", 11))
		return BR_DISPLAY_FLEX | BR_DISPLAY_INLINE_FLAG;
	/* Legacy -webkit-box is the line-clamp idiom; render it as a normal
	 * block instead of an inline box. */
	if (i == 11 && ci_eq_n(s, "-webkit-box", 11))
		return BR_DISPLAY_BLOCK;
	if (i == 8 && ci_eq_n(s, "-moz-box", 8))
		return BR_DISPLAY_BLOCK;
	if (i == 11 && ci_eq_n(s, "-ms-flexbox", 11))
		return BR_DISPLAY_FLEX;
	if (i == 5 && ci_eq_n(s, "table", 5))
		return BR_DISPLAY_BLOCK;
	if (i == 10 && ci_eq_n(s, "table-cell", 10))
		return BR_DISPLAY_BLOCK;
	if (i == 4 && ci_eq_n(s, "grid", 4))
		return BR_DISPLAY_GRID;
	if (i == 11 && ci_eq_n(s, "inline-grid", 11))
		return BR_DISPLAY_GRID | BR_DISPLAY_INLINE_FLAG;
	if ((i == 4 && ci_eq_n(s, "ruby", 4)) ||
	    (i > 5 && ci_eq_n(s, "ruby-", 5)))
		return BR_DISPLAY_INLINE;
	/* contents, inherit, unknown keywords: not a value we apply; the
	 * declaration is dropped so the cascade keeps its display. */
	return -1;
}

static void decl_add(struct br_decl *out, unsigned int *nout,
		     unsigned char prop, int val, int important)
{
	if (*nout >= BR_DECLS)
		return;
	out[*nout].prop = prop;
	out[*nout].val = (short)val;
	out[*nout].important = (unsigned char)(important != 0);
	(*nout)++;
}

/* One whitespace-separated token.  Returns 0 at the end of the value. */
static int next_token(const char *s, unsigned int len, unsigned int *pos,
		      unsigned int *start, unsigned int *end)
{
	unsigned int i = *pos;

	while (i < len && is_space(s[i]))
		i++;
	if (i >= len)
		return 0;
	*start = i;
	while (i < len && !is_space(s[i]))
		i++;
	*end = i;
	*pos = i;
	return 1;
}

static int bg_number(const char *s, unsigned int len, signed short *val,
		      unsigned char *kind)
{
	unsigned int i = 0;
	long v = 0;
	int neg = 0, digits = 0, pct = 0;

	if (i < len && (s[i] == '-' || s[i] == '+')) {
		neg = s[i] == '-';
		i++;
	}
	while (i < len && s[i] >= '0' && s[i] <= '9') {
		v = v * 10 + (s[i] - '0');
		digits = 1;
		i++;
	}
	if (i < len && s[i] == '.') {
		i++;
		while (i < len && s[i] >= '0' && s[i] <= '9') {
			digits = 1;
			i++;
		}
	}
	if (!digits)
		return 0;
	if (i < len && s[i] == '%') {
		pct = 1;
		i++;
	} else if (i + 2 <= len && ci_eq_n(s + i, "px", 2)) {
		i += 2;
	}
	if (i != len)
		return 0;
	if (neg)
		v = -v;
	if (v < -4096)
		v = -4096;
	if (v > 4096)
		v = 4096;
	*val = (signed short)v;
	*kind = (unsigned char)(pct ? 1 : 0);
	return 1;
}

static int bg_keyword(const char *s, unsigned int len, signed short *val,
		      int *vertical)
{
	*vertical = 0;
	if (len == 4 && ci_eq_n(s, "left", 4)) {
		*val = 0;
		return 1;
	}
	if (len == 5 && ci_eq_n(s, "right", 5)) {
		*val = 100;
		return 1;
	}
	if (len == 3 && ci_eq_n(s, "top", 3)) {
		*val = 0;
		*vertical = 1;
		return 1;
	}
	if (len == 6 && ci_eq_n(s, "bottom", 6)) {
		*val = 100;
		*vertical = 1;
		return 1;
	}
	if (len == 6 && ci_eq_n(s, "center", 6)) {
		*val = 50;
		return 1;
	}
	return 0;
}

static void add_bg_position(struct br_decl *out, unsigned int *nout,
			    const char *s, unsigned int len, int important)
{
	unsigned int pos = 0, ts, te;
	signed short val[2] = { 50, 50 };
	unsigned char kind[2] = { 1, 1 };
	int vert[2] = { 0, 0 }, n = 0;

	while (n < 2 && next_token(s, len, &pos, &ts, &te)) {
		signed short v;
		int is_vert;

		if (bg_keyword(s + ts, te - ts, &v, &is_vert)) {
			val[n] = v;
			kind[n] = 1;
			vert[n] = is_vert;
		} else if (bg_number(s + ts, te - ts, &v, &kind[n])) {
			val[n] = v;
			vert[n] = 0;
		} else {
			n++;
			continue;
		}
		n++;
	}
	if (n == 1) {
		if (vert[0]) {
			decl_add(out, nout, PROP_BG_POS_X_KIND, 1, important);
			decl_add(out, nout, PROP_BG_POS_X, 50, important);
			decl_add(out, nout, PROP_BG_POS_Y_KIND, kind[0],
				 important);
			decl_add(out, nout, PROP_BG_POS_Y, val[0], important);
		} else {
			decl_add(out, nout, PROP_BG_POS_X_KIND, kind[0],
				 important);
			decl_add(out, nout, PROP_BG_POS_X, val[0], important);
			decl_add(out, nout, PROP_BG_POS_Y_KIND, 1, important);
			decl_add(out, nout, PROP_BG_POS_Y, 50, important);
		}
		return;
	}
	if (n >= 2) {
		int x = vert[0] && !vert[1] ? 1 : 0;
		int y = 1 - x;

		decl_add(out, nout, PROP_BG_POS_X_KIND, kind[x], important);
		decl_add(out, nout, PROP_BG_POS_X, val[x], important);
		decl_add(out, nout, PROP_BG_POS_Y_KIND, kind[y], important);
		decl_add(out, nout, PROP_BG_POS_Y, val[y], important);
	}
}

static void add_bg_size(struct br_decl *out, unsigned int *nout,
			const char *s, unsigned int len, int important)
{
	unsigned int pos = 0, ts, te;
	signed short w = 0, h = 0;
	unsigned char kw = 0, kh = 0;
	int n = 0;

	while (n < 2 && next_token(s, len, &pos, &ts, &te)) {
		if (n == 0 && te - ts == 5 && ci_eq_n(s + ts, "cover", 5)) {
			decl_add(out, nout, PROP_BG_SIZE_KIND, 3, important);
			return;
		}
		if (n == 0 && te - ts == 7 &&
		    ci_eq_n(s + ts, "contain", 7)) {
			decl_add(out, nout, PROP_BG_SIZE_KIND, 4, important);
			return;
		}
		if (te - ts == 4 && ci_eq_n(s + ts, "auto", 4)) {
			n++;
			continue;
		}
		{
			signed short v;
			unsigned char k;

			if (bg_number(s + ts, te - ts, &v, &k)) {
				if (n == 0) {
					w = v;
					kw = k;
				} else {
					h = v;
					kh = k;
				}
			}
		}
		n++;
	}
	decl_add(out, nout, PROP_BG_SIZE_KIND, kw ? 2 : (n ? 1 : 0), important);
	decl_add(out, nout, PROP_BG_SIZE_W, w, important);
	decl_add(out, nout, PROP_BG_SIZE_H, h, important);
	(void)kh;
}

/* Parse the `position / size` part of the background shorthand.  The image
 * URL may contain slashes, so only a slash outside url(...)/quotes counts. */
static void add_bg_shorthand_extra(struct br_decl *out, unsigned int *nout,
				   const char *v, unsigned int len,
				   int important)
{
	unsigned int i, slash = 0, depth = 0, p, first, count;
	char q = 0;
	signed short nv;
	int vert;
	unsigned char kind;

	for (i = 0; i < len; i++) {
		char c = v[i];

		if (q) {
			if (c == q)
				q = 0;
			continue;
		}
		if (c == '\'' || c == '"') {
			q = c;
			continue;
		}
		if (c == '(') {
			depth++;
			continue;
		}
		if (c == ')') {
			if (depth)
				depth--;
			continue;
		}
		if (c == '/' && !depth) {
			slash = i;
			break;
		}
	}
	if (!slash)
		return;

	/* Up to two position tokens immediately before the slash. */
	p = slash;
	first = slash;
	count = 0;
	while (count < 2) {
		unsigned int e;

		while (p > 0 && is_space(v[p - 1]))
			p--;
		e = p;
		while (p > 0 && !is_space(v[p - 1]))
			p--;
		if (e == p)
			break;
		if (bg_keyword(v + p, e - p, &nv, &vert) ||
		    bg_number(v + p, e - p, &nv, &kind)) {
			first = p;
			count++;
		} else {
			break;
		}
	}
	if (count)
		add_bg_position(out, nout, v + first, slash - first,
				important);

	/* Up to two size tokens after the slash. */
	p = slash + 1;
	while (p < len && is_space(v[p]))
		p++;
	first = p;
	count = 0;
	while (count < 2) {
		unsigned int ts = p;

		while (p < len && !is_space(v[p]))
			p++;
		if (p == ts)
			break;
		if ((ts + 5 <= p && ci_eq_n(v + ts, "cover", 5)) ||
		    (ts + 7 <= p && ci_eq_n(v + ts, "contain", 7)) ||
		    (ts + 4 <= p && ci_eq_n(v + ts, "auto", 4)) ||
		    bg_number(v + ts, p - ts, &nv, &kind)) {
			count++;
			while (p < len && is_space(v[p]))
				p++;
		} else {
			break;
		}
	}
	if (count)
		add_bg_size(out, nout, v + first, p - first, important);
}

static int parse_fixed_100(const char *s, unsigned int len,
			   unsigned int *pos, signed short *out)
{
	unsigned int i = *pos;
	long whole = 0, frac = 0;
	int neg = 0, digits = 0, fd = 0;

	while (i < len && is_space(s[i]))
		i++;
	if (i < len && (s[i] == '-' || s[i] == '+')) {
		neg = s[i] == '-';
		i++;
	}
	while (i < len && s[i] >= '0' && s[i] <= '9') {
		whole = whole * 10 + (s[i] - '0');
		if (whole > 327)
			whole = 327;
		digits = 1;
		i++;
	}
	if (i < len && s[i] == '.') {
		i++;
		while (i < len && s[i] >= '0' && s[i] <= '9') {
			if (fd < 2) {
				frac = frac * 10 + (s[i] - '0');
				fd++;
				digits = 1;
			}
			i++;
		}
	}
	if (!digits)
		return 0;
	while (fd++ < 2)
		frac *= 10;
	*out = (signed short)((whole * 100 + frac) * (neg ? -1 : 1));
	*pos = i;
	return 1;
}

/* One translate() argument: px (or rem/em/vw through parse_len), or a
 * percentage of the element's own box, which only layout can resolve. */
static int translate_arg(const char *v, unsigned int vl, unsigned int *off,
			 int *pct)
{
	unsigned int q = *off;
	signed short h100;

	*pct = 0;
	while (q < vl && is_space(v[q]))
		q++;
	if (parse_fixed_100(v, vl, &q, &h100) && q < vl && v[q] == '%') {
		*off = q + 1;
		*pct = 1;
		return h100 / 100;
	}
	return parse_len(v, vl, off);
}

/* "0.3s" / ".15s" / "300ms" -> milliseconds; -1 when not a time. */
static int parse_time_ms(const char *s, unsigned int len, unsigned int *pos)
{
	unsigned int i = *pos;
	long v = 0, scale = 1000;
	int digits = 0;

	while (i < len && is_space(s[i]))
		i++;
	while (i < len && s[i] >= '0' && s[i] <= '9') {
		v = v * 10 + (s[i] - '0');
		digits = 1;
		i++;
	}
	if (i < len && s[i] == '.') {
		i++;
		while (i < len && s[i] >= '0' && s[i] <= '9') {
			if (scale > 1) {
				v = v * 10 + (s[i] - '0');
				scale /= 10;
			}
			digits = 1;
			i++;
		}
	}
	if (!digits)
		return -1;
	if (i + 1 < len && s[i] == 'm' && s[i + 1] == 's') {
		*pos = i + 2;
		v = v * scale / 1000;
	} else if (i < len && s[i] == 's') {
		*pos = i + 1;
		v = v * scale;
	} else {
		return -1;
	}
	if (v > 10000)
		v = 10000;
	return (int)v;
}

static int ease_code(const char *s, unsigned int n)
{
	if (contains_ci_len(s, n, "ease-in-out"))
		return BR_EASE_IN_OUT;
	if (contains_ci_len(s, n, "ease-out"))
		return BR_EASE_OUT;
	if (contains_ci_len(s, n, "ease-in"))
		return BR_EASE_IN;
	if (contains_ci_len(s, n, "linear"))
		return BR_EASE_LINEAR;
	if (contains_ci_len(s, n, "cubic-bezier"))
		return BR_EASE_OUT;
	return BR_EASE_EASE;
}

static int tr_prop_mask(const char *s, unsigned int n)
{
	int m = 0;

	if (contains_ci_len(s, n, "all"))
		m |= BR_TR_OPACITY | BR_TR_TRANSFORM;
	if (contains_ci_len(s, n, "opacity"))
		m |= BR_TR_OPACITY;
	if (contains_ci_len(s, n, "transform"))
		m |= BR_TR_TRANSFORM;
	return m;
}

/* `transition` (shorthand, comma list) and its longhands, reduced to the
 * set of animated properties the engine supports (opacity, transform),
 * one duration (the longest listed) and the first easing.  A shorthand
 * item without a property name means `all`. */
static void add_transition(struct br_decl *out, unsigned int *nout,
			   const char *prop,
			   const char *v, unsigned int vl, int important)
{
	unsigned int i = 0;
	int mask = 0, ms = 0, ease = -1;

	if (str_eq(prop, "transition-property")) {
		decl_add(out, nout, PROP_TR_MASK, tr_prop_mask(v, vl),
			 important);
		return;
	}
	if (str_eq(prop, "transition-timing-function")) {
		decl_add(out, nout, PROP_TR_EASE, ease_code(v, vl), important);
		return;
	}
	while (i < vl) {
		unsigned int a = i, e, q;
		int t, item_ms = -1;

		while (i < vl && v[i] != ',') {
			if (v[i] == '(')
				while (i < vl && v[i] != ')')
					i++;
			i++;
		}
		e = i < vl ? i : vl;
		for (q = a; q < e; q++) {
			unsigned int p = q;

			if ((q == a || is_space(v[q - 1])) &&
			    (t = parse_time_ms(v, e, &p)) >= 0) {
				if (item_ms < 0)
					item_ms = t;    /* the second time is the delay */
				q = p;
			}
		}
		if (str_eq(prop, "transition-duration")) {
			if (item_ms > ms)
				ms = item_ms;
		} else if (item_ms > 0) {
			int m = tr_prop_mask(v + a, e - a);

			if (!m && !contains_ci_len(v + a, e - a, "none"))
				m = BR_TR_OPACITY | BR_TR_TRANSFORM;
			if (m) {
				mask |= m;
				if (item_ms > ms)
					ms = item_ms;
				if (ease < 0)
					ease = ease_code(v + a, e - a);
			}
		}
		i = e + 1;
	}
	if (str_eq(prop, "transition-duration")) {
		decl_add(out, nout, PROP_TR_MS, ms, important);
		return;
	}
	decl_add(out, nout, PROP_TR_MASK, mask, important);
	decl_add(out, nout, PROP_TR_MS, ms, important);
	decl_add(out, nout, PROP_TR_EASE, ease < 0 ? BR_EASE_EASE : ease,
		 important);
}

static int find_fn(const char *v, unsigned int len, const char *name,
		   unsigned int *arg)
{
	unsigned int n = s_len(name), i;

	for (i = 0; i + n <= len; i++) {
		unsigned int j;

		if (!ci_eq_n(v + i, name, n))
			continue;
		j = i + n;
		while (j < len && is_space(v[j]))
			j++;
		if (j < len && v[j] == '(') {
			*arg = j + 1;
			return 1;
		}
	}
	return 0;
}

static void add_transform_origin(struct br_decl *out, unsigned int *nout,
				 const char *s, unsigned int len,
				 int important)
{
	unsigned int pos = 0, ts, te;
	signed short val[2] = { 50, 50 };
	unsigned char kind[2] = { 1, 1 };
	int vert[2] = { 0, 0 }, n = 0;

	while (n < 2 && next_token(s, len, &pos, &ts, &te)) {
		signed short v;
		int is_vert;

		if (bg_keyword(s + ts, te - ts, &v, &is_vert)) {
			val[n] = v;
			kind[n] = 1;
			vert[n] = is_vert;
		} else if (bg_number(s + ts, te - ts, &v, &kind[n])) {
			val[n] = v;
			vert[n] = 0;
		} else {
			n++;
			continue;
		}
		n++;
	}
	if (n == 1) {
		if (vert[0]) {
			decl_add(out, nout, PROP_ORIGIN_X_KIND, 1, important);
			decl_add(out, nout, PROP_ORIGIN_X, 50, important);
			decl_add(out, nout, PROP_ORIGIN_Y_KIND, kind[0],
				 important);
			decl_add(out, nout, PROP_ORIGIN_Y, val[0], important);
		} else {
			decl_add(out, nout, PROP_ORIGIN_X_KIND, kind[0],
				 important);
			decl_add(out, nout, PROP_ORIGIN_X, val[0], important);
			decl_add(out, nout, PROP_ORIGIN_Y_KIND, 1, important);
			decl_add(out, nout, PROP_ORIGIN_Y, 50, important);
		}
		return;
	}
	if (n >= 2) {
		int x = vert[0] && !vert[1] ? 1 : 0;
		int y = 1 - x;

		decl_add(out, nout, PROP_ORIGIN_X_KIND, kind[x], important);
		decl_add(out, nout, PROP_ORIGIN_X, val[x], important);
		decl_add(out, nout, PROP_ORIGIN_Y_KIND, kind[y], important);
		decl_add(out, nout, PROP_ORIGIN_Y, val[y], important);
	}
}

/* Copy a background value with every url(...) body blanked (kept as
 * `url()`), for the keyword and colour scans of the shorthand. */
static unsigned int bg_blank_urls(const char *s, unsigned int len, char *out,
				  unsigned int cap)
{
	unsigned int i = 0, n = 0;

	while (i < len && n + 1 < cap) {
		if (i + 4 <= len && ci_eq_n(s + i, "url(", 4)) {
			char q = 0;

			memcpy(out + n, "url(", 4);
			n += 4;
			i += 4;
			while (i < len) {
				if (q) {
					if (s[i] == '\\' && i + 1 < len)
						i++;
					else if (s[i] == q)
						q = 0;
				} else if (s[i] == '"' || s[i] == '\'') {
					q = s[i];
				} else if (s[i] == ')') {
					break;
				}
				i++;
			}
			continue;       /* the ')' is copied below */
		}
		out[n++] = s[i++];
	}
	out[n] = '\0';
	return n;
}

static void add_bg_image_decl(struct br_decl *out, unsigned int *nout,
			      const char *v, unsigned int vl, int important)
{
	unsigned int i;

	for (i = 0; i + 4 <= vl; i++) {
		if (ci_eq_n(v + i, "url(", 4)) {
			unsigned int st = i + 4, en = st;
			char q = 0;
			int idx;

			/* `)` inside a quoted data: URL (an SVG's
			 * rgba(...)) does not end it. */
			while (en < vl) {
				if (q) {
					if (v[en] == '\\' && en + 1 < vl)
						en++;
					else if (v[en] == q)
						q = 0;
				} else if (v[en] == '"' || v[en] == '\'') {
					q = v[en];
				} else if (v[en] == ')') {
					break;
				}
				en++;
			}
			idx = register_bg_url(v + st, en - st);
			if (idx)
				decl_add(out, nout, PROP_BG_IMAGE, idx,
					 important);
			return;
		}
	}
}

static int parse_len_token(const char *s, unsigned int len, int *out)
{
	unsigned int pos = 0, i;
	int v, neg = 0, half = 0;

	if (!len)
		return 0;
	if (!(s[0] >= '0' && s[0] <= '9') && s[0] != '.' && s[0] != '-')
		return 0;
	for (i = 0; i < len; i++) {
		if (s[i] == '-')
			neg = 1;
		if (s[i] == '.' && i + 1 < len && s[i + 1] >= '5' &&
		    s[i + 1] <= '9')
			half = 1;
	}
	v = parse_len(s, len, &pos);
	if (pos == 0)
		return 0;
	/* Border widths only: 1.5px rounds to 2 rather than truncating to
	 * 1 (the Pankow spinner ring is 1.5px). */
	if (half)
		v += neg ? -1 : 1;
	*out = v;
	return 1;
}

static void expand_four(int v[4], int n)
{
	if (n == 1) {
		v[1] = v[2] = v[3] = v[0];
	} else if (n == 2) {
		v[2] = v[0];
		v[3] = v[1];
	} else if (n == 3) {
		v[3] = v[1];
	}
}


/* Custom properties defined in the declaration block being expanded.  A
 * component that sets a variable and uses it in the same rule (Infima's
 * `.col--3 { --ifm-col-width: calc(3/12*100%); flex: 0 0
 * var(--ifm-col-width) }`) means its own value: the element matching the
 * rule gets it.  The document-wide table cannot know that, because
 * `.col` and `.col--N` give the name a dozen different values. */
static int css_env_active;  /* css_local holds an element's variables */
#define CSS_LOCAL_VARS 48
static unsigned int css_skip_nested(const char *s, unsigned int len,
				    unsigned int i);
struct css_var_def {
	const char *name, *val;
	unsigned short nlen, vlen;
};
static struct css_var_def css_local[CSS_LOCAL_VARS];
static unsigned int css_nlocal;

/* The element's own scoped variables, collected from its normal rules for
 * a ::before/::after style pass: Font Awesome's `.fa-bars { --fa: "\f0c9" }`
 * is on the element, while the glyph comes from
 * `:is(.fa-solid):before { content: var(--fa) }`. */
static struct css_var_def css_pe_env[CSS_LOCAL_VARS];
static unsigned int css_npe_env;

static int css_local_find(const char *name, unsigned int nlen)
{
	unsigned int k;

	for (k = 0; k < css_nlocal; k++)
		if (css_local[k].nlen == nlen &&
		    !memcmp(css_local[k].name, name, nlen))
			return (int)k;
	return -1;
}

static int css_local_find_before(const char *name, unsigned int nlen,
				 unsigned int end)
{
	unsigned int k;

	for (k = 0; k < end; k++)
		if (css_local[k].nlen == nlen &&
		    !memcmp(css_local[k].name, name, nlen))
			return (int)k;
	return -1;
}

static void css_local_append(const char *s, unsigned int len);

/* Collect the top-level `--name: value` declarations of a block. */
static void css_local_collect(const char *s, unsigned int len)
{
	css_nlocal = 0;
	css_local_append(s, len);
}

static void css_local_append(const char *s, unsigned int len)
{
	unsigned int i = 0;

	while (i < len) {
		unsigned int ns, ne, vs, ve;

		while (i < len && (is_space(s[i]) || s[i] == ';'))
			i++;
		ns = i;
		while (i < len && s[i] != ':' && s[i] != ';' && s[i] != '{')
			i++;
		if (i >= len || s[i] != ':') {
			if (i < len && s[i] == '{')
				i = css_skip_nested(s, len, i + 1);
			continue;
		}
		ne = i;
		while (ne > ns && is_space(s[ne - 1]))
			ne--;
		vs = i + 1;
		ve = css_value_end(s, len, vs);
		i = ve;
		while (vs < ve && is_space(s[vs]))
			vs++;
		while (ve > vs && is_space(s[ve - 1]))
			ve--;
		if (ve - vs >= 10 && ci_eq_n(s + ve - 10, "!important", 10))
			ve -= 10;
		if (ne - ns < 3 || s[ns] != '-' || s[ns + 1] != '-' ||
		    ve <= vs || css_nlocal >= CSS_LOCAL_VARS)
			continue;
		css_local[css_nlocal].name = s + ns;
		css_local[css_nlocal].nlen = (unsigned short)(ne - ns);
		css_local[css_nlocal].val = s + vs;
		css_local[css_nlocal].vlen = (unsigned short)(ve - vs);
		css_nlocal++;
	}
}

/* Expand var(--name[, fallback]) references.  Returns the expanded length;
 * the input is copied verbatim when it contains no var(). */
static unsigned int css_expand_vars(struct br_doc *d, const char *s,
				    unsigned int len, char *out,
				    unsigned int cap, int depth)
{
	unsigned int i = 0, n = 0;

	if (depth > 8)
		return 0;
	while (i < len && n + 1 < cap) {
		unsigned int p, inner, close, comma, nlen, fstart;
		char quote;
		int parens, glue;

		if (!(i + 4 <= len && ci_eq_n(s + i, "var(", 4))) {
			out[n++] = s[i++];
			continue;
		}
		p = i + 4;
		quote = 0;
		parens = 1;
		while (p < len && parens) {
			char c = s[p];

			if (quote) {
				if (c == quote)
					quote = 0;
				else if (c == '\\' && p + 1 < len)
					p++;
			} else if (c == '"' || c == '\'') {
				quote = c;
			} else if (c == '(') {
				parens++;
			} else if (c == ')') {
				parens--;
			}
			p++;
		}
		if (parens) {
			out[n++] = s[i++];
			continue;
		}
		close = p - 1;
		inner = i + 4;
		/* var() substitutes tokens: minified Infima writes
		 * `font:var(--w)var(--size)/var(--lh)var(--family)`, which
		 * must not become the one token `700.875rem`.  Separate the
		 * value from a glued neighbour on both sides. */
		if (n && n + 1 < cap && !is_space(out[n - 1]) &&
		    out[n - 1] != '(' && out[n - 1] != ',' &&
		    out[n - 1] != ':' && out[n - 1] != '/')
			out[n++] = ' ';
		glue = p < len && !is_space(s[p]) && s[p] != ')' &&
		       s[p] != ',' && s[p] != ';' && s[p] != '/' &&
		       s[p] != '!' && s[p] != '}';
		while (inner < close && is_space(s[inner]))
			inner++;
		comma = inner;
		parens = 0;
		quote = 0;
		while (comma < close) {
			char c = s[comma];

			if (quote) {
				if (c == quote)
					quote = 0;
			} else if (c == '"' || c == '\'') {
				quote = c;
			} else if (c == '(') {
				parens++;
			} else if (c == ')' && parens > 0) {
				parens--;
			} else if (c == ',' && parens == 0) {
				break;
			}
			comma++;
		}
		nlen = comma - inner;
		while (nlen && is_space(s[inner + nlen - 1]))
			nlen--;
		fstart = comma < close ? comma + 1 : close;
		while (fstart < close && is_space(s[fstart]))
			fstart++;
		if (nlen >= 3 && s[inner] == '-' && s[inner + 1] == '-') {
			unsigned int vi = css_var_find(d, s + inner, nlen);
			int li = css_local_find(s + inner, nlen);

			if (li >= 0 && css_local[li].val + css_local[li].vlen !=
				       s + close + 1) {
				/* (not the definition's own value) */
				n += css_expand_vars(d, css_local[li].val,
						     css_local[li].vlen,
						     out + n, cap - n,
						     depth + 1);
				i = p;
				if (glue && n + 1 < cap)
					out[n++] = ' ';
				continue;
			}
			if (vi < BR_MAX_VARS &&
			    ((d->var_flags[vi] & BR_VAR_CONFLICT) ||
			     ((d->var_flags[vi] & BR_VAR_SCOPED) &&
			      !(d->var_flags[vi] & BR_VAR_ROOT))))
				vi = BR_MAX_VARS;
			if (vi < BR_MAX_VARS) {
				const char *v = attr_ptr(d, d->var_val[vi]);
				unsigned int vn = css_expand_vars(d, v, s_len(v),
								  out + n,
								  cap - n, depth + 1);
				n += vn;
			} else if (fstart < close) {
				unsigned int vn = css_expand_vars(d, s + fstart,
								  close - fstart,
								  out + n, cap - n,
								  depth + 1);
				n += vn;
			}
		} else if (fstart < close) {
			unsigned int vn = css_expand_vars(d, s + fstart,
							  close - fstart,
							  out + n, cap - n,
							  depth + 1);
			n += vn;
		}
		i = p;
		if (glue && n + 1 < cap)
			out[n++] = ' ';
	}
	out[n] = '\0';
	return n;
}


static unsigned int grid_skip_sep(const char *s, unsigned int len,
				  unsigned int i)
{
	while (i < len && (is_space(s[i]) || s[i] == ','))
		i++;
	return i;
}

/* Parse one grid track (px, %, rem/em, fr, auto, or the second minmax()
 * argument).  Returns 1 on success. */
static int parse_grid_track(const char *s, unsigned int len,
			    unsigned int *pp, unsigned short *val,
			    unsigned char *kind)
{
	unsigned int i = grid_skip_sep(s, len, *pp);
	unsigned int whole = 0, frac = 0, scale = 1;
	int any = 0;

	if (i + 7 <= len && ci_eq_n(s + i, "minmax(", 7)) {
		unsigned int j = i + 7;

		while (j < len && s[j] != ',')
			j++;
		if (j >= len)
			return 0;
		i = j + 1;
		while (i < len && is_space(s[i]))
			i++;
	}
	if (i + 7 <= len && ci_eq_n(s + i, "repeat(", 7)) {
		int depth = 1;

		i += 7;
		while (i < len && depth) {
			if (s[i] == '(')
				depth++;
			else if (s[i] == ')')
				depth--;
			i++;
		}
		*pp = i;
		return 0;
	}
	while (i < len && s[i] >= '0' && s[i] <= '9') {
		whole = whole * 10 + (unsigned int)(s[i] - '0');
		i++;
		any = 1;
	}
	if (i < len && s[i] == '.') {
		i++;
		while (i < len && s[i] >= '0' && s[i] <= '9') {
			if (scale < 1000) {
				frac = frac * 10 + (unsigned int)(s[i] - '0');
				scale *= 10;
			}
			i++;
			any = 1;
		}
	}
	if (!any) {
		if (i + 4 <= len && ci_eq_n(s + i, "auto", 4)) {
			*val = 1;
			*kind = 3;
			*pp = i + 4;
			return 1;
		}
		return 0;
	}
	if (i + 2 <= len && ci_eq_n(s + i, "fr", 2)) {
		*val = (unsigned short)(whole ? whole : 1);
		*kind = 3;
		i += 2;
	} else if (i < len && s[i] == '%') {
		*val = (unsigned short)(whole > 1000 ? 1000 : whole);
		*kind = 2;
		i++;
	} else if (i + 3 <= len && ci_eq_n(s + i, "rem", 3)) {
		*val = (unsigned short)(whole * 16 + frac * 16 / scale);
		*kind = 1;
		i += 3;
	} else if (i + 2 <= len && ci_eq_n(s + i, "em", 2)) {
		*val = (unsigned short)(whole * 16 + frac * 16 / scale);
		*kind = 1;
		i += 2;
	} else {
		*val = (unsigned short)(whole > 1000 ? 1000 : whole);
		*kind = 1;
		if (i + 2 <= len && ci_eq_n(s + i, "px", 2))
			i += 2;
	}
	while (i < len && s[i] != ')' && !is_space(s[i]) && s[i] != ',')
		i++;
	*pp = i;
	return 1;
}

/* N of "repeat(N, 1fr)" / "repeat(N, minmax(0, 1fr))", or of N >= 3
 * space-separated "1fr" tracks; 0 for anything else (fixed or mixed tracks
 * keep the two-column path). */
static int grid_repeat_count(const char *s, unsigned int len)
{
	unsigned int i = 0;
	int n = 0;

	while (i < len && is_space(s[i]))
		i++;
	if (i + 7 <= len && ci_eq_n(s + i, "repeat(", 7)) {
		i += 7;
		while (i < len && is_space(s[i]))
			i++;
		while (i < len && s[i] >= '0' && s[i] <= '9') {
			n = n * 10 + (s[i] - '0');
			i++;
		}
		if (n < 1 || n > 12)
			return 0;
		while (i < len && (is_space(s[i]) || s[i] == ','))
			i++;
		if (i + 3 <= len && ci_eq_n(s + i, "1fr", 3))
			return n;
		if (i + 7 <= len && ci_eq_n(s + i, "minmax(", 7)) {
			i += 7;
			while (i < len && is_space(s[i]))
				i++;
			if (i < len && s[i] == '0') {
				i++;
				while (i < len && (is_space(s[i]) ||
						   s[i] == ',' || s[i] == 'p' ||
						   s[i] == 'x'))
					i++;
				if (i + 3 <= len && ci_eq_n(s + i, "1fr", 3))
					return n;
			}
		}
		return 0;
	}
	/* "1fr 1fr 1fr" */
	for (;;) {
		while (i < len && is_space(s[i]))
			i++;
		if (i >= len)
			break;
		if (i + 3 <= len && ci_eq_n(s + i, "1fr", 3) &&
		    (i + 3 == len || is_space(s[i + 3]))) {
			n++;
			i += 3;
		} else {
			return 0;
		}
	}
	return n >= 3 ? n : 0;
}

static int parse_grid_cols(const char *s, unsigned int len,
			   unsigned short val[2], unsigned char kind[2])
{
	unsigned int pos = 0;
	int n = 0;

	while (n < 2) {
		unsigned int before = pos;

		if (!parse_grid_track(s, len, &pos, &val[n], &kind[n]))
			break;
		n++;
		if (pos <= before)
			break;
		while (pos < len && is_space(s[pos]))
			pos++;
		if (pos >= len)
			break;
	}
	return n;
}

/* Raw property values (grid templates/placements) for the layout engine.
 * Index 0 means none; an identical recent value is reused, since a sheet
 * repeats the same template under many selectors. */
static unsigned int rawv_store(struct br_doc *d, const char *s,
			       unsigned int len)
{
	unsigned int i, off, lo;

	while (len && is_space(*s)) {
		s++;
		len--;
	}
	while (len && is_space(s[len - 1]))
		len--;
	if (!len || len > 1000)
		return 0;
	lo = d->nrawv > 64 ? d->nrawv - 64 : 1;
	for (i = d->nrawv; i >= lo && i > 0; i--) {
		const char *v = d->attrs + d->rawv_off[i];

		if (!strncmp(v, s, len) && v[len] == '\0')
			return i;
	}
	if (d->nrawv + 1 >= BR_MAX_RAWV)
		return 0;
	off = store_attr(d, s, len, 1000);
	if (!off)
		return 0;
	d->rawv_off[++d->nrawv] = off;
	return d->nrawv;
}

const char *br_rawv(const struct br_doc *d, unsigned int idx)
{
	if (!idx || idx > d->nrawv)
		return "";
	return d->attrs + d->rawv_off[idx];
}

static int parse_grid_slot(const char *s, unsigned int len)
{
	if (contains_ci_len(s, len, "footer") ||
	    contains_ci_len(s, len, "header") ||
	    contains_ci_len(s, len, "sitenotice") ||
	    contains_ci_len(s, len, "navbar"))
		return 1;
	if (contains_ci_len(s, len, "columnstart") ||
	    contains_ci_len(s, len, "sidebar") ||
	    contains_ci_len(s, len, "left") ||
	    contains_ci_len(s, len, "start"))
		return 2;
	if (contains_ci_len(s, len, "pagecontent") ||
	    contains_ci_len(s, len, "content") ||
	    contains_ci_len(s, len, "main") ||
	    contains_ci_len(s, len, "right") ||
	    contains_ci_len(s, len, "end"))
		return 3;
	return 0;
}

static int css_has_var(const char *s, unsigned int len)
{
	unsigned int i;

	for (i = 0; i + 4 <= len; i++)
		if ((s[i] == 'v' || s[i] == 'V') &&
		    ci_eq_n(s + i, "var(", 4))
			return 1;
	return 0;
}

static unsigned int css_skip_comment(const char *s, unsigned int len,
				     unsigned int i)
{
	i += 2;
	while (i + 1 < len && !(s[i] == '*' && s[i + 1] == '/'))
		i++;
	if (i + 1 < len)
		i += 2;
	else
		i = len;
	return i;
}

static unsigned int css_skip_string(const char *s, unsigned int len,
				    unsigned int i)
{
	char q = s[i++];

	while (i < len && s[i] != q) {
		if (s[i] == '\\' && i + 1 < len)
			i++;
		i++;
	}
	if (i < len)
		i++;
	return i;
}

/* Find the '}' that closes a declaration block.  i points just past the
 * opening '{'.  Comments and quoted strings are skipped: a brace inside
 * one must not unbalance the scan (nd-aktuell's CSS comments contain
 * selectors such as "Highlight-Stories {" without a closing brace). */
static unsigned int css_block_end(const char *s, unsigned int len,
				  unsigned int i)
{
	int depth = 0;

	while (i < len) {
		char c = s[i];

		if (c == '/' && i + 1 < len && s[i + 1] == '*') {
			i = css_skip_comment(s, len, i);
			continue;
		}
		if (c == '"' || c == '\'') {
			i = css_skip_string(s, len, i);
			continue;
		}
		if (c == '{') {
			depth++;
		} else if (c == '}') {
			if (depth == 0)
				return i;
			depth--;
		}
		i++;
	}
	return len;
}

/* Skip a block whose opening '{' has already been consumed. */
static unsigned int css_skip_nested(const char *s, unsigned int len,
				    unsigned int i)
{
	int depth = 1;

	while (i < len && depth) {
		char c = s[i];

		if (c == '/' && i + 1 < len && s[i + 1] == '*') {
			i = css_skip_comment(s, len, i);
			continue;
		}
		if (c == '"' || c == '\'') {
			i = css_skip_string(s, len, i);
			continue;
		}
		if (c == '{')
			depth++;
		else if (c == '}')
			depth--;
		i++;
	}
	return i;
}

/* ---- @font-face ------------------------------------------------------- */

static void font_trim(const char **sp, unsigned int *len)
{
	const char *s = *sp;
	unsigned int n = *len;

	while (n && is_space(*s)) {
		s++;
		n--;
	}
	while (n && is_space(s[n - 1]))
		n--;
	if (n >= 2 && (s[0] == '"' || s[0] == '\'') && s[n - 1] == s[0]) {
		s++;
		n -= 2;
	}
	*sp = s;
	*len = n;
}

static int font_name_eq(const char *a, const char *b, unsigned int blen)
{
	unsigned int k;

	if (s_len(a) != blen)
		return 0;
	for (k = 0; k < blen; k++) {
		char x = a[k], y = b[k];

		if (x >= 'A' && x <= 'Z')
			x = (char)(x - 'A' + 'a');
		if (y >= 'A' && y <= 'Z')
			y = (char)(y - 'A' + 'a');
		if (x != y)
			return 0;
	}
	return 1;
}

static void font_copy(char *dst, unsigned int cap, const char *src,
		      unsigned int n)
{
	unsigned int k;

	for (k = 0; k < n && src[k] && k + 1 < cap; k++)
		dst[k] = src[k];
	dst[k] = '\0';
}

/* Register one @font-face.  Every (family, weight range, style) is its own
 * entry; a later rule with the same triple replaces the URL, as the CSS
 * font-face collection does.  family_id is the 1-based id of the family's
 * first entry, which is what font-family declarations store. */
static void font_add(const char *family, unsigned int flen,
		     const char *url, const char *url2, unsigned int ulen,
		     unsigned int wmin, unsigned int wmax, int italic)
{
	unsigned int i;
	int fam = 0;
	struct br_font_def *f;

	font_trim(&family, &flen);
	font_trim(&url, &ulen);
	if (!flen || !ulen || flen >= BR_FACE_FAMILY || ulen >= BR_FACE_URL)
		return;
	for (i = 0; i < (unsigned int)font_face_count; i++) {
		f = &font_defs[i];
		if (!font_name_eq(f->family, family, flen))
			continue;
		if (!fam)
			fam = f->family_id;
		if (f->wmin != wmin || f->wmax != wmax ||
		    f->italic != (unsigned char)italic)
			continue;
		font_copy(f->url, sizeof(f->url), url, ulen);
		font_copy(f->url2, sizeof(f->url2), url2, s_len(url2));
		font_copy(f->base, sizeof(f->base), font_base, s_len(font_base));
		return;
	}
	if (font_face_count >= BR_MAX_FACES)
		return;
	f = &font_defs[font_face_count];
	font_copy(f->family, sizeof(f->family), family, flen);
	font_copy(f->url, sizeof(f->url), url, ulen);
	font_copy(f->url2, sizeof(f->url2), url2, s_len(url2));
	font_copy(f->base, sizeof(f->base), font_base, s_len(font_base));
	f->wmin = (unsigned short)wmin;
	f->wmax = (unsigned short)wmax;
	f->italic = (unsigned char)italic;
	f->used = 0;
	font_face_count++;
	f->family_id = (unsigned char)(fam ? fam : font_face_count);
	/* A family that a font-family declaration already resolved (an
	 * earlier @font-face of it) stays wanted for its new variants. */
	if (fam && font_defs[fam - 1].used)
		f->used = 1;
}

/* Look up the first name in a font-family list that has an @font-face and
 * mark that family as used, so the browser only downloads faces the page
 * refers to. */
static int font_family_id(const char *s, unsigned int len)
{
	unsigned int i = 0;

	while (i < len) {
		unsigned int start, end, q;

		while (i < len && (is_space(s[i]) || s[i] == ','))
			i++;
		if (i >= len)
			break;
		if (s[i] == '"' || s[i] == '\'') {
			char quote = s[i++];

			start = i;
			while (i < len && s[i] != quote)
				i++;
			end = i;
			if (i < len)
				i++;
		} else {
			start = i;
			while (i < len && s[i] != ',')
				i++;
			end = i;
			while (end > start && is_space(s[end - 1]))
				end--;
		}
		if (end <= start)
			continue;
		for (q = 0; q < (unsigned int)font_face_count; q++) {
			int fam;
			unsigned int k;

			if (!font_name_eq(font_defs[q].family, s + start,
					  end - start))
				continue;
			fam = font_defs[q].family_id;
			for (k = 0; k < (unsigned int)font_face_count; k++)
				if (font_defs[k].family_id == fam)
					font_defs[k].used = 1;
			return fam;
		}
	}
	return 0;
}

/* font-weight descriptor: `normal`, `bold`, a number, or a variable font's
 * `100 900` range. */
static void font_parse_weight(const char *s, unsigned int len,
			      unsigned int *wmin, unsigned int *wmax)
{
	unsigned int i = 0, n = 0, w[2] = { 400, 400 };

	while (i < len && n < 2) {
		unsigned int v = 0, st;

		while (i < len && is_space(s[i]))
			i++;
		st = i;
		while (i < len && !is_space(s[i]))
			i++;
		if (i == st)
			break;
		if (i - st == 4 && ci_eq_n(s + st, "bold", 4)) {
			v = 700;
		} else if (i - st == 6 && ci_eq_n(s + st, "bolder", 6)) {
			v = 700;
		} else if (i - st == 7 && ci_eq_n(s + st, "lighter", 7)) {
			v = 300;
		} else if (s[st] >= '0' && s[st] <= '9') {
			unsigned int k;

			for (k = st; k < i && s[k] >= '0' && s[k] <= '9'; k++)
				v = v * 10 + (unsigned int)(s[k] - '0');
		} else {
			v = 400;
		}
		if (v < 1)
			v = 1;
		if (v > 1000)
			v = 1000;
		w[n++] = v;
	}
	if (n == 1)
		w[1] = w[0];
	if (w[0] > w[1]) {
		unsigned int t = w[0];

		w[0] = w[1];
		w[1] = t;
	}
	*wmin = w[0];
	*wmax = w[1];
}

static int font_hex(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

/* Whether a unicode-range list covers basic Latin.  Google Fonts splits a
 * family into per-script subsets with the same family/weight/style; only
 * the one holding ASCII is useful here (the text path is Latin-1). */
static int font_range_has_latin(const char *s, unsigned int len)
{
	unsigned int i = 0;

	while (i < len) {
		unsigned int lo = 0, hi, digits = 0, wild = 0;

		while (i < len && (is_space(s[i]) || s[i] == ','))
			i++;
		if (i + 2 > len || (s[i] != 'U' && s[i] != 'u') ||
		    s[i + 1] != '+') {
			while (i < len && s[i] != ',')
				i++;
			continue;
		}
		i += 2;
		while (i < len && digits < 6 &&
		       (font_hex(s[i]) >= 0 || s[i] == '?')) {
			if (s[i] == '?') {
				lo <<= 4;
				wild++;
			} else {
				lo = (lo << 4) | (unsigned int)font_hex(s[i]);
			}
			digits++;
			i++;
		}
		hi = lo | ((1u << (wild * 4)) - 1u);
		if (!wild && i < len && s[i] == '-') {
			hi = 0;
			i++;
			while (i < len && font_hex(s[i]) >= 0) {
				hi = (hi << 4) | (unsigned int)font_hex(s[i]);
				i++;
			}
		}
		if (digits && lo <= 'a' && hi >= 'a')
			return 1;
		while (i < len && s[i] != ',')
			i++;
	}
	return 0;
}

/* Pick the first two `src` entries the text engine can load: a
 * TrueType/OpenType file, WOFF 1.0 or WOFF 2.0, by its format() hint or,
 * without one, by its extension.  The first is preferred and the second is
 * the fallback when the first cannot be fetched or decoded.  local() names,
 * EOT, SVG fonts and data: URLs (they do not fit BR_FACE_URL) are skipped. */
static int font_pick_src(const char *s, unsigned int len, char *url,
			 char *url2, unsigned int cap, unsigned int *ulen)
{
	unsigned int i = 0, got = 0;

	url[0] = '\0';
	url2[0] = '\0';
	while (i < len && got < 2) {
		unsigned int is_ = i, ie, us = 0, ue = 0, q, depth = 0;
		int quote = 0, ok;
		const char *up;
		unsigned int un;

		/* One comma-separated item, commas inside url()/quotes kept. */
		while (i < len) {
			char c = s[i];

			if (quote) {
				if (c == quote)
					quote = 0;
			} else if (c == '"' || c == '\'') {
				quote = c;
			} else if (c == '(') {
				depth++;
			} else if (c == ')') {
				if (depth)
					depth--;
			} else if (c == ',' && !depth) {
				break;
			}
			i++;
		}
		ie = i;
		i++;
		for (q = is_; q + 4 <= ie; q++)
			if (ci_eq_n(s + q, "url(", 4))
				break;
		if (q + 4 > ie)
			continue;
		us = q + 4;
		for (ue = us; ue < ie && s[ue] != ')'; ue++)
			if (s[ue] == '"' || s[ue] == '\'') {
				char qc = s[ue++];

				while (ue < ie && s[ue] != qc)
					ue++;
			}
		up = s + us;
		un = ue - us;
		font_trim(&up, &un);
		if (!un || un >= cap || (un >= 5 && ci_eq_n(up, "data:", 5)))
			continue;
		ok = 1;
		if (contains_ci_len(s + ue, ie - ue, "format(")) {
			const char *fp = s + ue;
			unsigned int fn = ie - ue;

			ok = (contains_ci_len(fp, fn, "truetype") ||
			      contains_ci_len(fp, fn, "opentype") ||
			      contains_ci_len(fp, fn, "woff2") ||
			      contains_ci_len(fp, fn, "woff")) &&
			     !contains_ci_len(fp, fn, "embedded");
		} else {
			unsigned int e = 0;

			while (e < un && up[e] != '?' && up[e] != '#')
				e++;
			if ((e >= 4 && ci_eq_n(up + e - 4, ".eot", 4)) ||
			    (e >= 4 && ci_eq_n(up + e - 4, ".svg", 4)))
				ok = 0;
		}
		if (!ok)
			continue;
		{
			char *dst = got ? url2 : url;

			for (q = 0; q < un; q++)
				dst[q] = up[q];
			dst[un] = '\0';
			if (!got)
				*ulen = un;
			got++;
		}
	}
	return got > 0;
}

/* Pre-scan a stylesheet for @font-face blocks.  The main rule parser skips
 * at-rules, so faces must be registered before any font-family declaration
 * in the same sheet is resolved. */
static void scan_font_faces(const char *s, unsigned int len)
{
	unsigned int i = 0;

	while (i + 10 <= len) {
		unsigned int j, end;
		char family[BR_FACE_FAMILY], url[BR_FACE_URL];
		char url2[BR_FACE_URL];
		unsigned int flen = 0, ulen = 0, p;
		unsigned int wmin = 400, wmax = 400;
		int have_family = 0, have_url = 0, italic = 0, latin = 1;

		url2[0] = '\0';

		if (s[i] != '@' || !ci_eq_n(s + i, "@font-face", 10)) {
			i++;
			continue;
		}
		j = i + 10;
		while (j < len && s[j] != '{' && s[j] != ';')
			j++;
		if (j >= len || s[j] == ';') {
			i = j + 1;
			continue;
		}
		end = css_skip_nested(s, len, j + 1);
		p = j + 1;
		while (p < end) {
			unsigned int ds, de, vs, ve, quote = 0;

			while (p < end && (is_space(s[p]) || s[p] == ';'))
				p++;
			if (p >= end)
				break;
			ds = p;
			while (p < end && s[p] != ':' && s[p] != ';' &&
			       s[p] != '}')
				p++;
			de = p;
			if (p >= end || s[p] != ':') {
				while (p < end && s[p] != ';')
					p++;
				continue;
			}
			p++;
			vs = p;
			/* A quoted URL may contain ';' (data: URLs do). */
			while (p < end && (quote || (s[p] != ';' &&
						     s[p] != '}'))) {
				if (quote && s[p] == (char)quote)
					quote = 0;
				else if (!quote && (s[p] == '"' || s[p] == '\''))
					quote = (unsigned char)s[p];
				p++;
			}
			ve = p;
			while (ds < de && is_space(s[ds]))
				ds++;
			while (de > ds && is_space(s[de - 1]))
				de--;
			while (vs < ve && is_space(s[vs]))
				vs++;
			while (ve > vs && is_space(s[ve - 1]))
				ve--;
			if (de - ds == 11 &&
			    ci_eq_n(s + ds, "font-family", 11)) {
				const char *fp = s + vs;
				unsigned int fn = ve - vs;

				font_trim(&fp, &fn);
				if (fn && fn < sizeof(family)) {
					unsigned int k;

					for (k = 0; k < fn; k++)
						family[k] = fp[k];
					family[fn] = '\0';
					flen = fn;
					have_family = 1;
				}
			} else if (de - ds == 3 &&
				   ci_eq_n(s + ds, "src", 3)) {
				/* A later src (the old IE `src: eot;` hack
				 * is followed by the real list) wins when
				 * it has a usable entry. */
				if (font_pick_src(s + vs, ve - vs, url,
						  url2, sizeof(url), &ulen))
					have_url = 1;
			} else if (de - ds == 11 &&
				   ci_eq_n(s + ds, "font-weight", 11)) {
				font_parse_weight(s + vs, ve - vs, &wmin,
						  &wmax);
			} else if (de - ds == 10 &&
				   ci_eq_n(s + ds, "font-style", 10)) {
				italic = contains_ci_len(s + vs, ve - vs,
							 "italic") ||
					 contains_ci_len(s + vs, ve - vs,
							 "oblique");
			} else if (de - ds == 13 &&
				   ci_eq_n(s + ds, "unicode-range", 13)) {
				latin = font_range_has_latin(s + vs, ve - vs);
			}
		}
		if (have_family && have_url && latin)
			font_add(family, flen, url, url2, ulen, wmin, wmax,
				 italic);
		i = end;
	}
}

/* One border-radius length.  Unlike parse_size(), percentages keep their
 * kind: the drawer scales them to the box, not the viewport. */
static int parse_radius_value(const char *s, unsigned int len,
			      unsigned int *pos, unsigned short *val,
			      unsigned char *kind)
{
	unsigned int i = *pos;
	unsigned long v = 0;
	int digits = 0, fdigits = 0, frac = 0, pct = 0, rem = 0;

	while (i < len && is_space(s[i]))
		i++;
	while (i < len && s[i] >= '0' && s[i] <= '9') {
		v = v * 10 + (unsigned int)(s[i] - '0');
		digits = 1;
		i++;
	}
	if (i < len && s[i] == '.') {
		i++;
		while (i < len && s[i] >= '0' && s[i] <= '9') {
			fdigits = 1;
			if (frac < 2) {
				v = v * 10 + (unsigned int)(s[i] - '0');
				frac++;
			}
			i++;
		}
	}
	while (frac < 2) {
		v *= 10;
		frac++;
	}
	while (i < len && is_space(s[i]))
		i++;
	if (i < len && s[i] == '%') {
		pct = 1;
		i++;
	} else if (i + 2 < len && s[i] == 'r' && s[i + 1] == 'e' &&
		   s[i + 2] == 'm') {
		rem = 1;
		i += 3;
	} else if (i + 1 < len && s[i] == 'e' && s[i + 1] == 'm') {
		rem = 2;
		i += 2;
	} else if (i + 1 < len && s[i] == 'p' && s[i + 1] == 'x') {
		i += 2;
	} else if (i < len && is_ident(s[i])) {
		return 0;
	}
	if (!digits && !fdigits)
		return 0;
	if (rem == 1)
		v *= root_font_px;
	else if (rem == 2)
		v *= root_font_px;
	v /= 100;
	if (v > 2048)
		v = 2048;
	*val = (unsigned short)v;
	*kind = pct ? 2 : 1;
	*pos = i;
	return 1;
}

/* font: [style] [variant] [weight] size[/line-height] family */
static void add_font_shorthand(struct br_decl *out, unsigned int *nout,
			       const char *v, unsigned int len, int important)
{
	unsigned int pos = 0, ts, te;

	if (len == 7 && ci_eq_n(v, "inherit", 7)) {
		decl_add(out, nout, PROP_FONT_INHERIT, 1, important);
		return;
	}
	unsigned short size_raw = 0;
	unsigned char size_unit = 0;
	int have_size = 0;
	int bold = 0, italic = 0;
	int lh_px = 0, lh_pct = 0, mono = 0, face;
	unsigned int fam_at = len;

	while (next_token(v, len, &pos, &ts, &te)) {
		unsigned int tl = te - ts;
		unsigned int slash = 0;

		if (tl == 4 && ci_eq_n(v + ts, "bold", 4)) {
			bold = 1;
			continue;
		}
		if (tl == 6 && ci_eq_n(v + ts, "normal", 6))
			continue;
		if (tl == 6 && ci_eq_n(v + ts, "italic", 6)) {
			italic = 1;
			continue;
		}
		if (tl == 7 && ci_eq_n(v + ts, "oblique", 7)) {
			italic = 1;
			continue;
		}
		if (tl == 10 && ci_eq_n(v + ts, "small-caps", 10))
			continue;
		for (slash = 0; slash < tl; slash++)
			if (v[ts + slash] == '/')
				break;
		if (slash == tl) {
			unsigned int q;
			int weight = 0;

			for (q = 0; q < tl; q++) {
				if (v[ts + q] < '0' || v[ts + q] > '9')
					break;
				weight = weight * 10 + (v[ts + q] - '0');
			}
			if (q == tl && weight >= 100 && weight <= 900) {
				bold = weight >= 600 ? 1 :
				       weight >= 500 ? 2 : 0;
				continue;
			}
		}
		{
			unsigned short raw;
			unsigned char unit;

			if (!parse_font_size(v + ts, slash < tl ? slash : tl,
					    &raw, &unit))
				continue;
			size_raw = raw;
			size_unit = unit;
		}
		if (!have_size)
			fam_at = te;    /* the family list follows the size */
		have_size = 1;
		if (slash < tl) {
			unsigned int lstart = ts + slash + 1;
			unsigned short lhp = 0;
			unsigned char lhpct = 0;

			if (!parse_line_height(v + lstart, te - lstart,
					       &lhp, &lhpct)) {
				lh_px = 0;
				lh_pct = 0;
			} else {
				lh_px = lhp;
				lh_pct = lhpct;
			}
		}
	}
	if (!have_size)
		return;
	mono = contains_ci_len(v, len, "mono");
	face = font_family_id(v + fam_at, len - fam_at);
	decl_add(out, nout, PROP_FONT_PX, size_raw, important);
	decl_add(out, nout, PROP_FONT_UNIT, size_unit, important);
	decl_add(out, nout, PROP_BOLD, bold, important);
	decl_add(out, nout, PROP_ITALIC, italic, important);
	decl_add(out, nout, PROP_MONO, mono, important);
	decl_add(out, nout, PROP_FONT_FACE, face, important);
	decl_add(out, nout, PROP_LH_PX, lh_px, important);
	decl_add(out, nout, PROP_LH_PCT, lh_pct, important);
}

static int css_collect_only;

/* Cascade layer of the rules being parsed: 0 = unlayered, else the 1-based
 * index into d->layer_hash.  css_layer_name is the dotted path of the
 * enclosing @layer blocks, so a nested `@layer b` inside `@layer a` is the
 * layer "a.b".  Layers are ranked flat by first appearance; a parent
 * layer's own rules therefore lose to its sublayers (the spec says the
 * reverse), which no page we render depends on. */
static unsigned char css_cur_layer;
static char css_layer_name[128];
static unsigned int css_anon_layers;

static unsigned int layer_name_hash(const char *s, unsigned int len)
{
	unsigned int h = 2166136261u, i;

	for (i = 0; i < len; i++) {
		h ^= (unsigned char)s[i];
		h *= 16777619u;
	}
	return h ? h : 1;
}

/* Register (or look up) the layer `name` nested under the current path and
 * return its 1-based rank; 0 when the table is full (rules then cascade as
 * unlayered, the old behaviour).  `name` empty means an anonymous layer. */
static unsigned char css_layer_register(struct br_doc *d, const char *name,
					unsigned int nlen, char *path,
					unsigned int cap)
{
	unsigned int pl = s_len(css_layer_name), i, h;
	char anon[16];

	while (nlen && is_space(*name)) { name++; nlen--; }
	while (nlen && is_space(name[nlen - 1])) nlen--;
	if (!nlen) {
		/* An anonymous layer is unique; it can never be reopened.
		 * The collect-only (custom property) pass does not need a
		 * rank, so it must not burn a table slot. */
		unsigned int n = ++css_anon_layers, k = 0;
		char rev[10];

		if (css_collect_only)
			return 0;
		anon[0] = '#';
		while (n && k < sizeof(rev)) {
			rev[k++] = (char)('0' + n % 10);
			n /= 10;
		}
		for (i = 0; i < k; i++)
			anon[1 + i] = rev[k - 1 - i];
		name = anon;
		nlen = k + 1;
	}
	if (pl + 1 + nlen >= cap)
		return 0;
	memcpy(path, css_layer_name, pl);
	if (pl)
		path[pl++] = '.';
	memcpy(path + pl, name, nlen);
	path[pl + nlen] = '\0';
	h = layer_name_hash(path, pl + nlen);
	for (i = 0; i < d->nlayers; i++)
		if (d->layer_hash[i] == h)
			return (unsigned char)(i + 1);
	if (d->nlayers >= BR_MAX_LAYERS)
		return 0;
	d->layer_hash[d->nlayers++] = h;
	return (unsigned char)d->nlayers;
}

/* @supports: the engine cannot answer feature queries, so the block
 * applies unless it is negated (`not (...)` usually guards a fallback for
 * old browsers) or asks for selector() support. */
static int supports_matches(const char *s, unsigned int len)
{
	while (len && is_space(*s)) { s++; len--; }
	if (len >= 3 && ci_eq_n(s, "not", 3) &&
	    (len == 3 || is_space(s[3]) || s[3] == '('))
		return 0;
	if (contains_ci_len(s, len, "selector("))
		return 0;
	return 1;
}

/* Append one code point of generated content as Latin-1.  Typography the
 * fonts lack gets an ASCII stand-in; private-use code points (icon fonts)
 * and anything else outside Latin-1 are dropped. */
static void content_put(char *out, unsigned int *n, unsigned int cap,
			unsigned int cp)
{
	const char *sub = 0;

	if ((cp >= 0x2010 && cp <= 0x2015) || cp == 0x2212)
		sub = "-";
	else if (cp == 0x2018 || cp == 0x2019 || cp == 0x201A)
		sub = "'";
	else if (cp == 0x201C || cp == 0x201D || cp == 0x201E)
		sub = "\"";
	else if (cp == 0x2022 || cp == 0x00B7 || cp == 0x2027 || cp == 0x25CF)
		sub = "\xC2\xB7";
	else if (cp == 0x2026)
		sub = "...";
	else if (cp == 0x203A || cp == 0x2192 || cp == 0x276F || cp == 0x25B8)
		sub = ">";
	else if (cp == 0x2039 || cp == 0x2190 || cp == 0x276E)
		sub = "<";
	else if (cp == 0x2009 || cp == 0x200A || cp == 0x2002 ||
		 cp == 0x2003 || cp == 0x202F)
		sub = " ";
	else if (cp == 0x2715 || cp == 0x2716 || cp == 0x2717)
		sub = "\xC3\x97";
	else if (cp == 0x2713 || cp == 0x2714)
		sub = "v";
	if (sub) {
		while (*sub && *n + 1 < cap)
			out[(*n)++] = *sub++;
		return;
	}
	if (cp >= 0x20 && cp != 0x7F)
		emit_cp(out, cap, n, cp);
	else if (cp == '\n' && *n + 1 < cap)
		out[(*n)++] = ' ';
}

/* content: "a" attr(x) "b" | open-quote | close-quote | none.  Returns the
 * content index + 1, or 0 for none/empty (counters and url() are not
 * generated). */
static int parse_content(struct br_doc *d, const char *s, unsigned int len)
{
	char out[160];
	unsigned int i = 0, n = 0, off;

	while (i < len) {
		char c = s[i];

		if (c == '"' || c == '\'') {
			char q = c;

			i++;
			while (i < len && s[i] != q) {
				unsigned int cp;

				if (s[i] == '\\' && i + 1 < len) {
					unsigned int h = 0, k = 0;

					i++;
					while (k < 6 && i < len &&
					       ((s[i] >= '0' && s[i] <= '9') ||
						((s[i] | 32) >= 'a' &&
						 (s[i] | 32) <= 'f'))) {
						char x = (char)(s[i] | 32);

						h = h * 16 + (unsigned int)(x <= '9' ?
							x - '0' : x - 'a' + 10);
						i++;
						k++;
					}
					if (k) {
						if (i < len && s[i] == ' ')
							i++;
						cp = h;
					} else {
						cp = (unsigned char)s[i++];
					}
				} else if ((unsigned char)s[i] >= 0xC0) {
					unsigned char b = (unsigned char)s[i++];
					int more = b >= 0xF0 ? 3 : b >= 0xE0 ? 2 : 1;

					cp = b & (0x3F >> more);
					while (more-- && i < len &&
					       ((unsigned char)s[i] & 0xC0) == 0x80)
						cp = (cp << 6) | (s[i++] & 0x3F);
				} else {
					cp = (unsigned char)s[i++];
				}
				content_put(out, &n, sizeof(out), cp);
			}
			i++;
		} else if (i + 5 <= len && ci_eq_n(s + i, "attr(", 5)) {
			unsigned int st = i + 5, e = st;

			while (e < len && s[e] != ')')
				e++;
			while (st < e && is_space(s[st]))
				st++;
			if (n + (e - st) + 3 < sizeof(out) && e > st) {
				out[n++] = '\001';
				while (st < e && !is_space(s[st]))
					out[n++] = s[st++];
				out[n++] = '\002';
			}
			i = e + 1;
		} else if (i + 10 <= len && (ci_eq_n(s + i, "open-quote", 10) ||
					    ci_eq_n(s + i, "close-quot", 10))) {
			content_put(out, &n, sizeof(out), '"');
			i += 10;
		} else if (c == '(') {
			unsigned int depth = 0;

			/* counter(), url(), ...: skip the arguments */
			for (; i < len; i++) {
				if (s[i] == '(')
					depth++;
				else if (s[i] == ')' && --depth == 0)
					break;
			}
			i++;
		} else {
			i++;
		}
	}
	if (!n) {
		/* `content: ""` still creates the box: icon
		 * pseudo-elements are empty strings with a size and a
		 * background image. */
		for (i = 0; i < len; i++)
			if (s[i] == '"' || s[i] == '\'')
				return BR_CONTENT_EMPTY;
		return 0;
	}
	if (d->ncontent >= BR_MAX_CONTENT)
		return 0;
	off = store_raw(d, out, n, sizeof(out));
	if (!off)
		return 0;
	d->content_off[d->ncontent++] = off;
	return d->ncontent;
}

/* ---- calc() folding ---------------------------------------------------
 *
 * The property parsers understand plain lengths and `calc(P% +/- Npx)`.
 * Frameworks build their scales from arithmetic on custom properties
 * (Infima: `--ifm-leading: calc(var(--ifm-leading-desktop) * 1rem)`,
 * `--ifm-col-width: calc(3 / 12 * 100%)`), so once var() is expanded every
 * calc() in a declaration block is folded into that canonical form:
 * a linear combination of %, px (rem/em at the root font size, vw against
 * the viewport) and unitless numbers, with *, / and nested parentheses.
 * Anything else (vh, var() left unresolved, mixed number + length) leaves
 * the calc() text unchanged.  Values are hundredths. */
static unsigned int viewport_w;    /* defined with the media code */

struct calc_val {
	long px, pct, num;
	unsigned char kind;     /* 1 px, 2 pct, 4 unitless number */
};

static int calc_sum(const char *s, unsigned int len, unsigned int *i,
		    struct calc_val *v, int depth);

static void calc_space(const char *s, unsigned int len, unsigned int *i)
{
	while (*i < len && is_space(s[*i]))
		(*i)++;
}

static int calc_unary(const char *s, unsigned int len, unsigned int *i,
		      struct calc_val *v, int depth)
{
	long whole = 0, frac = 0, scale = 1, n;
	int sign = 1, digits = 0;

	calc_space(s, len, i);
	/* min()/max()/clamp() of same-unit arguments (fluid type:
	 * clamp(2rem, 5vw, 4rem)). */
	{
		int fn = 0;

		if (*i + 4 <= len && ci_eq_n(s + *i, "min(", 4))
			fn = 1;
		else if (*i + 4 <= len && ci_eq_n(s + *i, "max(", 4))
			fn = 2;
		else if (*i + 6 <= len && ci_eq_n(s + *i, "clamp(", 6))
			fn = 3;
		if (fn) {
			struct calc_val a[3];
			int na = 0, k;

			*i += fn == 3 ? 6 : 4;
			if (depth > 8)
				return 0;
			for (;;) {
				struct calc_val t;

				if (!calc_sum(s, len, i, &t, depth + 1))
					return 0;
				if (na < 3)
					a[na] = t;
				na++;
				calc_space(s, len, i);
				if (*i < len && s[*i] == ',') {
					(*i)++;
					continue;
				}
				break;
			}
			if (*i >= len || s[*i] != ')' || na > 3 ||
			    (fn == 3 && na != 3))
				return 0;
			(*i)++;
			for (k = 0; k < na; k++)
				if (a[k].kind != a[0].kind ||
				    (a[k].kind != 1 && a[k].kind != 2 &&
				     a[k].kind != 4))
					return 0;
			*v = a[0];
#define CV(x) ((x).kind == 1 ? (x).px : (x).kind == 2 ? (x).pct : (x).num)
			if (fn == 3) {
				*v = a[1];
				if (CV(*v) > CV(a[2]))
					*v = a[2];
				if (CV(*v) < CV(a[0]))
					*v = a[0];
			} else {
				for (k = 1; k < na; k++)
					if (fn == 1 ? CV(a[k]) < CV(*v) :
						      CV(a[k]) > CV(*v))
						*v = a[k];
			}
#undef CV
			return 1;
		}
	}
	if (*i < len && (s[*i] == '(' ||
			 (*i + 5 <= len && ci_eq_n(s + *i, "calc(", 5)))) {
		*i += s[*i] == '(' ? 1 : 5;
		if (depth > 8 || !calc_sum(s, len, i, v, depth + 1))
			return 0;
		calc_space(s, len, i);
		if (*i >= len || s[*i] != ')')
			return 0;
		(*i)++;
		return 1;
	}
	if (*i < len && (s[*i] == '-' || s[*i] == '+')) {
		sign = s[*i] == '-' ? -1 : 1;
		(*i)++;
	}
	while (*i < len && s[*i] >= '0' && s[*i] <= '9') {
		whole = whole * 10 + (s[*i] - '0');
		digits = 1;
		(*i)++;
		if (whole > 1000000)
			return 0;
	}
	if (*i < len && s[*i] == '.') {
		(*i)++;
		while (*i < len && s[*i] >= '0' && s[*i] <= '9') {
			if (scale < 10000) {
				frac = frac * 10 + (s[*i] - '0');
				scale *= 10;
			}
			digits = 1;
			(*i)++;
		}
	}
	if (!digits)
		return 0;
	n = sign * (whole * 100 + frac * 100 / scale);
	v->px = v->pct = v->num = 0;
	if (*i < len && s[*i] == '%') {
		(*i)++;
		v->pct = n;
		v->kind = 2;
	} else if (*i + 3 <= len && ci_eq_n(s + *i, "rem", 3)) {
		*i += 3;
		v->px = n * root_font_px;
		v->kind = 1;
	} else if (*i + 2 <= len && ci_eq_n(s + *i, "em", 2)) {
		*i += 2;
		v->px = n * root_font_px;
		v->kind = 1;
	} else if (*i + 2 <= len && ci_eq_n(s + *i, "px", 2)) {
		*i += 2;
		v->px = n;
		v->kind = 1;
	} else if (*i + 2 <= len && ci_eq_n(s + *i, "vw", 2)) {
		*i += 2;
		v->px = n * (long)viewport_w / 100;
		v->kind = 1;
	} else if (*i < len && (is_ident(s[*i]) || s[*i] == '%')) {
		return 0;               /* vh, deg, fr, ch, ... */
	} else {
		v->num = n;
		v->kind = 4;
	}
	return 1;
}

static int calc_product(const char *s, unsigned int len, unsigned int *i,
			struct calc_val *v, int depth)
{
	if (!calc_unary(s, len, i, v, depth))
		return 0;
	for (;;) {
		struct calc_val r;
		char op;

		calc_space(s, len, i);
		if (*i >= len || (s[*i] != '*' && s[*i] != '/'))
			return 1;
		op = s[(*i)++];
		if (!calc_unary(s, len, i, &r, depth))
			return 0;
		if (op == '/') {
			if (r.kind != 4 || !r.num)
				return 0;
			v->px = v->px * 100 / r.num;
			v->pct = v->pct * 100 / r.num;
			v->num = v->num * 100 / r.num;
		} else if (r.kind == 4) {
			v->px = v->px * r.num / 100;
			v->pct = v->pct * r.num / 100;
			v->num = v->num * r.num / 100;
		} else if (v->kind == 4) {
			long k = v->num;

			*v = r;
			v->px = v->px * k / 100;
			v->pct = v->pct * k / 100;
		} else {
			return 0;       /* length * length */
		}
	}
}

static int calc_sum(const char *s, unsigned int len, unsigned int *i,
		    struct calc_val *v, int depth)
{
	if (!calc_product(s, len, i, v, depth))
		return 0;
	for (;;) {
		struct calc_val r;
		int neg;

		calc_space(s, len, i);
		if (*i >= len || (s[*i] != '+' && s[*i] != '-'))
			return 1;
		neg = s[(*i)++] == '-';
		if (!calc_product(s, len, i, &r, depth))
			return 0;
		if ((v->kind == 4) != (r.kind == 4))
			return 0;       /* number + length */
		v->px += neg ? -r.px : r.px;
		v->pct += neg ? -r.pct : r.pct;
		v->num += neg ? -r.num : r.num;
		v->kind |= r.kind;
	}
}

/* Hundredths -> "12", "-0.5", "33.33". */
static unsigned int calc_fmt(char *o, unsigned int cap, long v)
{
	char tmp[24];
	unsigned int n = 0, k = 0;
	unsigned long a = v < 0 ? (unsigned long)-v : (unsigned long)v;
	unsigned long w = a / 100, f = a % 100;

	if (v < 0)
		tmp[n++] = '-';
	{
		char rev[12];
		unsigned int r = 0;

		do {
			rev[r++] = (char)('0' + w % 10);
			w /= 10;
		} while (w && r < sizeof(rev));
		while (r)
			tmp[n++] = rev[--r];
	}
	if (f) {
		tmp[n++] = '.';
		tmp[n++] = (char)('0' + f / 10);
		if (f % 10)
			tmp[n++] = (char)('0' + f % 10);
	}
	for (k = 0; k < n && k < cap; k++)
		o[k] = tmp[k];
	return k;
}

/* Copy s to out with every foldable calc() replaced; returns the length,
 * or 0 when nothing was folded (the caller keeps the original). */
static unsigned int css_fold_calc(const char *s, unsigned int len, char *out,
				  unsigned int cap)
{
	unsigned int i = 0, n = 0;
	int changed = 0;

	while (i < len && n + 40 < cap) {
		struct calc_val v;
		unsigned int j = i;

		int fn = (i + 5 <= len && ci_eq_n(s + i, "calc(", 5)) ||
			 (i + 4 <= len && (ci_eq_n(s + i, "min(", 4) ||
					   ci_eq_n(s + i, "max(", 4))) ||
			 (i + 6 <= len && ci_eq_n(s + i, "clamp(", 6));

		if (!fn || (i > 0 && (is_ident(s[i - 1]) || s[i - 1] == '-'))) {
			out[n++] = s[i++];
			continue;
		}
		if (!calc_unary(s, len, &j, &v, 0)) {
			out[n++] = s[i++];
			continue;
		}
		/* Minified CSS glues tokens to the function's parentheses
		 * (`padding:var(--a)var(--b)` expands to `calc(..)calc(..)`);
		 * a folded `10px16px` would be one token. */
		if (n && !is_space(out[n - 1]) && out[n - 1] != ':' &&
		    out[n - 1] != '(' && out[n - 1] != ',')
			out[n++] = ' ';
		if (v.kind == 4) {
			n += calc_fmt(out + n, cap - n, v.num);
		} else if (!(v.kind & 2) || (!v.pct && v.px)) {
			n += calc_fmt(out + n, cap - n, (v.px + (v.px < 0 ?
							       -50 : 50)) /
						 100 * 100);
			out[n++] = 'p';
			out[n++] = 'x';
		} else if (!v.px) {
			n += calc_fmt(out + n, cap - n, v.pct);
			out[n++] = '%';
		} else {
			long px = (v.px < 0 ? -v.px + 50 : v.px + 50) / 100;

			memcpy(out + n, "calc(", 5);
			n += 5;
			n += calc_fmt(out + n, cap - n, v.pct);
			memcpy(out + n, v.px < 0 ? "% - " : "% + ", 4);
			n += 4;
			n += calc_fmt(out + n, cap - n, px * 100);
			memcpy(out + n, "px)", 3);
			n += 3;
		}
		i = j;
		changed = 1;
		if (i < len && !is_space(s[i]) && s[i] != ';' && s[i] != ')' &&
		    s[i] != ',' && s[i] != '!' && s[i] != '}')
			out[n++] = ' ';
	}
	if (!changed || i < len)
		return 0;
	out[n] = '\0';
	return n;
}

static int css_has_calc(const char *s, unsigned int len)
{
	unsigned int i;

	for (i = 0; i + 4 <= len; i++) {
		if ((s[i] == 'c' || s[i] == 'C') && i + 5 <= len &&
		    ci_eq_n(s + i, "calc(", 5))
			return 1;
		if ((s[i] == 'c' || s[i] == 'C') && i + 6 <= len &&
		    ci_eq_n(s + i, "clamp(", 6))
			return 1;
		if ((s[i] == 'm' || s[i] == 'M') &&
		    (ci_eq_n(s + i, "min(", 4) || ci_eq_n(s + i, "max(", 4)))
			return 1;
	}
	return 0;
}

/* ---- box-shadow -------------------------------------------------------
 * Pragmatic support: comma-separated layers are folded into one effective
 * shadow (summed alpha, alpha-weighted offset, largest blur/spread), which
 * renders the 1-3 layer menu/card shadows as a soft drop shadow. */
static int shadow_length(const char *s, unsigned int len,
			 unsigned int *pos, int *out)
{
	unsigned int i = *pos, j;
	int neg = 0, v = 0, any = 0;

	while (i < len && is_space(s[i]))
		i++;
	if (i < len && (s[i] == '-' || s[i] == '+')) {
		neg = s[i] == '-';
		i++;
	}
	while (i < len && s[i] >= '0' && s[i] <= '9') {
		v = v * 10 + (s[i] - '0');
		any = 1;
		i++;
	}
	if (!any)
		return 0;
	j = i;
	while (j < len && is_space(s[j]))
		j++;
	if (j + 2 <= len && ci_eq_n(s + j, "px", 2))
		i = j + 2;
	else if (j < len && s[j] == '%') {
		v = v * 255 / 100;
		i = j + 1;
	}
	*out = neg ? -v : v;
	*pos = i;
	return 1;
}

static int shadow_color(const char *s, unsigned int len,
			unsigned short *out, unsigned char *out_a)
{
	unsigned int i = 0;
	unsigned int r = 0, g = 0, b = 0, a = 255;
	unsigned int v[3] = {0, 0, 0}, nv = 0;

	while (i < len && is_space(s[i]))
		i++;
	if (i < len && s[i] == '#') {
		int d[8], nd = 0;

		i++;
		while (i < len && nd < 8 && hexval(s[i]) >= 0)
			d[nd++] = hexval(s[i++]);
		if (nd == 3 || nd == 4) {
			r = (unsigned int)(d[0] * 17);
			g = (unsigned int)(d[1] * 17);
			b = (unsigned int)(d[2] * 17);
			if (nd == 4)
				a = (unsigned int)(d[3] * 17);
		} else if (nd >= 6) {
			r = (unsigned int)(d[0] * 16 + d[1]);
			g = (unsigned int)(d[2] * 16 + d[3]);
			b = (unsigned int)(d[4] * 16 + d[5]);
			if (nd == 8)
				a = (unsigned int)(d[6] * 16 + d[7]);
		} else {
			return 0;
		}
		*out = (unsigned short)(((r >> 3) << 11) |
					((g >> 2) << 5) | (b >> 3));
		*out_a = (unsigned char)(a > 255 ? 255 : a);
		return 1;
	}
	{
		unsigned int hr, hg, hb, ha;

		if (parse_hsl_rgb(s, len, &hr, &hg, &hb, &ha)) {
			*out = (unsigned short)(((hr >> 3) << 11) |
						((hg >> 2) << 5) | (hb >> 3));
			*out_a = (unsigned char)ha;
			return 1;
		}
	}
	if (i + 3 <= len && ci_eq_n(s + i, "rgb", 3)) {
		while (i < len && s[i] != '(')
			i++;
		if (i >= len)
			return 0;
		i++;
		while (nv < 3 && i < len) {
			unsigned int x = 0;
			int any = 0;

			while (i < len && (is_space(s[i]) || s[i] == ','))
				i++;
			while (i < len && s[i] >= '0' && s[i] <= '9') {
				x = x * 10 + (s[i] - '0');
				any = 1;
				i++;
			}
			if (!any)
				break;
			if (i < len && s[i] == '%') {
				x = x * 255 / 100;
				i++;
			}
			v[nv++] = x > 255 ? 255 : x;
		}
		if (nv < 3)
			return 0;
		r = v[0];
		g = v[1];
		b = v[2];
		/* Optional alpha after a comma or slash. */
		{
			unsigned int j = i;

			while (j < len && (is_space(s[j]) || s[j] == ',' ||
					   s[j] == '/'))
				j++;
			if (j < len && ((s[j] >= '0' && s[j] <= '9') ||
					(s[j] == '.' && j + 1 < len &&
					 s[j + 1] >= '0' && s[j + 1] <= '9'))) {
				int whole = 0, frac = 0, fs = 1;
				int pct = 0;

				while (j < len && s[j] >= '0' && s[j] <= '9') {
					whole = whole * 10 + (s[j] - '0');
					j++;
				}
				if (j < len && s[j] == '.') {
					j++;
					while (j < len && s[j] >= '0' &&
					       s[j] <= '9' && fs < 10000) {
						frac = frac * 10 + (s[j] - '0');
						fs *= 10;
						j++;
					}
				}
				while (j < len && is_space(s[j]))
					j++;
				if (j < len && s[j] == '%')
					pct = 1;
				if (pct) {
					int p = whole * 10 + (fs > 1 ?
						frac * 10 / fs : 0);

					a = (unsigned int)(p * 255 / 1000);
				} else {
					a = (unsigned int)(whole * 255 +
						(fs > 1 ? frac * 255 / fs : 0));
				}
				if (a > 255)
					a = 255;
			}
		}
		*out = (unsigned short)(((r >> 3) << 11) |
					((g >> 2) << 5) | (b >> 3));
		*out_a = (unsigned char)a;
		return 1;
	}
	if (len >= 11 && ci_eq_n(s, "transparent", 11)) {
		*out = 0;
		*out_a = 0;
		return 1;
	}
	{
		unsigned short c;

		if (parse_color(s, len, &c)) {
			*out = c;
			*out_a = 255;
			return 1;
		}
	}
	return 0;
}

static void add_box_shadow_decl(const char *s, unsigned int len,
				struct br_decl *out, unsigned int *nout,
				int important)
{
	unsigned int start = 0;
	int any = 0, sum_a = 0, sum_x = 0, sum_y = 0;
	int max_blur = 0, max_spread = -1000000;
	int best_a = -1;
	unsigned short best_c = 0;

	while (start <= len) {
		unsigned int end = start, depth = 0, p;
		int has = 0, inset = 0, nv = 0;
		int vals[4] = {0, 0, 0, 0};
		unsigned short c = 0;
		unsigned char ca = 255;
		int have_c = 0;

		while (end < len) {
			char ch = s[end];

			if (ch == '(')
				depth++;
			else if (ch == ')' && depth)
				depth--;
			else if (ch == ',' && depth == 0)
				break;
			end++;
		}
		while (start < end && is_space(s[start]))
			start++;
		p = start;
		while (p < end) {
			unsigned int ts;

			while (p < end && is_space(s[p]))
				p++;
			if (p >= end)
				break;
			ts = p;
			if (s[p] == '#') {
				while (p < end && !is_space(s[p]))
					p++;
			} else if (s[p] == '(') {
				int dep = 0;

				while (p < end) {
					if (s[p] == '(')
						dep++;
					else if (s[p] == ')') {
						dep--;
						if (dep == 0) {
							p++;
							break;
						}
					}
					p++;
				}
			} else {
				while (p < end && !is_space(s[p])) {
					if (s[p] == '(') {
						int dep = 0;

						while (p < end) {
							if (s[p] == '(')
								dep++;
							else if (s[p] == ')') {
								dep--;
								if (dep == 0) {
									p++;
									break;
								}
							}
							p++;
						}
					} else {
						p++;
					}
				}
			}
			if (p - ts == 5 && ci_eq_n(s + ts, "inset", 5)) {
				inset = 1;
				continue;
			}
			if (s[ts] == '#' || (p - ts >= 3 &&
					     ci_eq_n(s + ts, "rgb", 3)) ||
			    (s[ts] >= 'a' && s[ts] <= 'z') ||
			    (s[ts] >= 'A' && s[ts] <= 'Z')) {
				unsigned short cc;
				unsigned char aa;

				if (shadow_color(s + ts, p - ts, &cc, &aa)) {
					c = cc;
					ca = aa;
					have_c = 1;
					has = 1;
				}
				continue;
			}
			if ((s[ts] >= '0' && s[ts] <= '9') || s[ts] == '.' ||
			    s[ts] == '-' || s[ts] == '+') {
				unsigned int q = ts;
				int v;

				if (shadow_length(s, p, &q, &v)) {
					if (nv < 4)
						vals[nv] = v;
					nv++;
					has = 1;
				}
				continue;
			}
		}
		if (has && !inset) {
			int x = nv >= 1 ? vals[0] : 0;
			int y = nv >= 2 ? vals[1] : 0;
			int bl = nv >= 3 ? vals[2] : 0;
			int sp = nv >= 4 ? vals[3] : 0;

			if (bl < 0)
				bl = 0;
			if (bl > 255)
				bl = 255;
			if (!have_c) {
				c = 0;
				ca = 255;
			}
			sum_a += ca;
			sum_x += x * ca;
			sum_y += y * ca;
			if (bl > max_blur)
				max_blur = bl;
			if (sp > max_spread)
				max_spread = sp;
			if ((int)ca > best_a) {
				best_a = (int)ca;
				best_c = c;
			}
			any = 1;
		}
		if (end >= len)
			break;
		start = end + 1;
	}
	if (!any) {
		if (len >= 4 && ci_eq_n(s, "none", 4))
			decl_add(out, nout, PROP_SHADOW_SET, 0, important);
		return;
	}
	if (sum_a > 255)
		sum_a = 255;
	if (max_spread == -1000000)
		max_spread = 0;
	decl_add(out, nout, PROP_SHADOW_SET, 1, important);
	decl_add(out, nout, PROP_SHADOW_X,
		 (short)(sum_a ? sum_x / sum_a : 0), important);
	decl_add(out, nout, PROP_SHADOW_Y,
		 (short)(sum_a ? sum_y / sum_a : 0), important);
	decl_add(out, nout, PROP_SHADOW_BLUR, (short)max_blur, important);
	decl_add(out, nout, PROP_SHADOW_SPREAD, (short)max_spread, important);
	decl_add(out, nout, PROP_SHADOW_C, (short)best_c, important);
	decl_add(out, nout, PROP_SHADOW_A, (short)sum_a, important);
}

static void parse_decls(struct br_doc *d, const char *s,
			unsigned int len, struct br_decl *out,
			unsigned int *nout)
{
	static char expanded[4096];
	static char folded[4096];

	if (css_has_var(s, len)) {
		unsigned int elen;

		if (!css_env_active)
			css_local_collect(s, len);
		elen = css_expand_vars(d, s, len, expanded, sizeof(expanded),
				       0);
		if (!css_env_active)
			css_nlocal = 0;
		if (elen) {
			s = expanded;
			len = elen;
		}
	}
	/* light-dark(<light>, <dark>): this browser is always light. */
	if (contains_ci_len(s, len, "light-dark(")) {
		static char ld[4096];
		unsigned int i2 = 0, n2 = 0;

		while (i2 < len && n2 + 1 < sizeof(ld)) {
			if (i2 + 11 <= len && ci_eq_n(s + i2, "light-dark(", 11) &&
			    (i2 == 0 || !is_ident(s[i2 - 1]))) {
				unsigned int j = i2 + 11, depth = 0, a0;

				while (j < len && is_space(s[j]))
					j++;
				a0 = j;
				while (j < len && !(depth == 0 &&
					(s[j] == ',' || s[j] == ')'))) {
					if (s[j] == '(')
						depth++;
					else if (s[j] == ')')
						depth--;
					j++;
				}
				while (a0 < j && n2 + 1 < sizeof(ld))
					ld[n2++] = s[a0++];
				/* skip the dark argument and the ')' */
				depth = 0;
				while (j < len && !(depth == 0 && s[j] == ')')) {
					if (s[j] == '(')
						depth++;
					else if (s[j] == ')')
						depth--;
					j++;
				}
				i2 = j < len ? j + 1 : len;
				continue;
			}
			ld[n2++] = s[i2++];
		}
		if (i2 >= len) {
			memcpy(expanded, ld, n2);
			s = expanded;
			len = n2;
		}
	}
	if (css_has_calc(s, len)) {
		unsigned int flen = css_fold_calc(s, len, folded,
						  sizeof(folded));

		if (flen) {
			s = folded;
			len = flen;
		}
	}
	unsigned int i = 0;

	*nout = 0;
	while (i < len && *nout < BR_DECLS) {
		unsigned int pstart, pend, vstart, vend, k;
		char prop[24];
		int important = 0;

		while (i < len && (is_space(s[i]) || s[i] == ';'))
			i++;
		if (i >= len)
			break;
		/* A nested at-rule (@media/@supports) inside the declaration
		 * block carries its own selector context; skip it rather than
		 * reading its prelude as a declaration. */
		if (s[i] == '@') {
			while (i < len && s[i] != '{' && s[i] != ';')
				i++;
			if (i < len && s[i] == '{')
				i = css_skip_nested(s, len, i + 1);
			else if (i < len)
				i++;
			continue;
		}
		pstart = i;
		while (i < len && s[i] != ':' && s[i] != ';' && s[i] != '{')
			i++;
		if (i < len && s[i] == '{') {
			/* Nested style rule: skip its block. */
			i = css_skip_nested(s, len, i + 1);
			continue;
		}
		pend = i;
		if (i >= len || s[i] != ':')
			continue;
		i++;
		vstart = i;
		/* `;` inside a string or url() (data:image/svg+xml;utf8,...)
		 * does not end the value. */
		i = css_value_end(s, len, i);
		vend = i;
		while (pstart < pend && is_space(s[pstart]))
			pstart++;
		while (pend > pstart && is_space(s[pend - 1]))
			pend--;
		while (vstart < vend && is_space(s[vstart]))
			vstart++;
		while (vend > vstart && is_space(s[vend - 1]))
			vend--;
		if (vend - vstart >= 10 &&
		    ci_eq_n(s + vend - 10, "!important", 10)) {
			important = 1;
			vend -= 10;
			while (vend > vstart && is_space(s[vend - 1]))
				vend--;
		}
		for (k = 0; k < sizeof(prop) - 1 && pstart + k < pend; k++) {
			char c = s[pstart + k];
			if (c >= 'A' && c <= 'Z')
				c = (char)(c - 'A' + 'a');
			prop[k] = c;
		}
		prop[k] = '\0';
		if (str_eq(prop, "color")) {
			unsigned short c;
			if (vend - vstart == 7 &&
			    ci_eq_n(s + vstart, "inherit", 7))
				decl_add(out, nout, PROP_COLOR_INHERIT, 1,
					 important);
			else if (parse_color(s + vstart, vend - vstart, &c))
				decl_add(out, nout, PROP_COLOR, c, important);
		} else if (str_eq(prop, "accent-color")) {
			unsigned short c;
			if (parse_color(s + vstart, vend - vstart, &c))
				decl_add(out, nout, PROP_ACCENT, c, important);
		} else if (str_eq(prop, "box-shadow")) {
			add_box_shadow_decl(s + vstart, vend - vstart, out,
					    nout, important);
		} else if (str_eq(prop, "fill") || str_eq(prop, "stroke")) {
			/* SVG paint only: an HTML element's fill never paints
			 * its background (tagesschau sets fill on buttons). */
			int is_fill = prop[0] == 'f';
			unsigned short c;
			int mode = paint_mode(s + vstart, vend - vstart, &c);

			if (mode) {
				decl_add(out, nout, is_fill ? PROP_FILL_MODE :
					 PROP_STROKE_MODE, mode, important);
				if (mode == BR_PAINT_COLOR)
					decl_add(out, nout, is_fill ? PROP_FILL :
						 PROP_STROKE, (short)c,
						 important);
			}
		} else if (str_eq(prop, "stroke-width")) {
			int sw = svg_len16(s + vstart, vend - vstart);

			if (sw >= 0)
				decl_add(out, nout, PROP_STROKE_W, sw,
					 important);
		} else if (str_eq(prop, "fill-rule")) {
			decl_add(out, nout, PROP_FILL_RULE,
				 contains_ci_len(s + vstart, vend - vstart,
						 "evenodd") ? 1 : 0,
				 important);
		} else if (str_eq(prop, "text-anchor")) {
			int a = BR_ALIGN_LEFT;

			if (contains_ci_len(s + vstart, vend - vstart, "middle"))
				a = BR_ALIGN_CENTER;
			else if (contains_ci_len(s + vstart, vend - vstart,
						 "end"))
				a = BR_ALIGN_RIGHT;
			decl_add(out, nout, PROP_ALIGN, a, important);
		} else if (str_eq(prop, "background-image")) {
			add_bg_image_decl(out, nout, s + vstart,
					  vend - vstart, important);
		} else if (str_eq(prop, "background-repeat")) {
			int r = 0;

			if (contains_ci_len(s + vstart, vend - vstart,
					    "no-repeat"))
				r = 1;
			else if (contains_ci_len(s + vstart, vend - vstart,
						 "repeat-x"))
				r = 2;
			else if (contains_ci_len(s + vstart, vend - vstart,
						 "repeat-y"))
				r = 3;
			decl_add(out, nout, PROP_BG_REPEAT, r, important);
		} else if (str_eq(prop, "background-position")) {
			add_bg_position(out, nout, s + vstart, vend - vstart,
					important);
		} else if (str_eq(prop, "background-size")) {
			add_bg_size(out, nout, s + vstart, vend - vstart,
				    important);
		} else if (str_eq(prop, "background-color") ||
			   str_eq(prop, "background")) {
			unsigned short c;
			int is_bg = str_eq(prop, "background");

			static char bgv[1024];
			const char *vs = s + vstart;
			unsigned int vl = vend - vstart;

			if (is_bg) {
				add_bg_image_decl(out, nout, s + vstart,
						  vend - vstart, important);
				/* Keywords and colours are read with url()
				 * contents blanked: a data: SVG carries its
				 * own fill="rgba(...)". */
				vl = bg_blank_urls(vs, vl, bgv, sizeof(bgv));
				vs = bgv;
				add_bg_shorthand_extra(out, nout,
						       vs, vl,
						       important);
				if (contains_ci_len(vs, vl,
						    "no-repeat"))
					decl_add(out, nout, PROP_BG_REPEAT, 1,
						 important);
				else if (contains_ci_len(vs, vl,
							 "repeat-x"))
					decl_add(out, nout, PROP_BG_REPEAT, 2,
						 important);
				else if (contains_ci_len(vs, vl,
							 "repeat-y"))
					decl_add(out, nout, PROP_BG_REPEAT, 3,
						 important);
			}
			/* `transparent`/`none` are real values: they must
			 * beat a lower-specificity colour (and tell form
			 * controls the author styled them). */
			if (color_is_transparent(vs, vl) ||
			    (vl == 4 &&
			     ci_eq_n(vs, "none", 4)))
				decl_add(out, nout, PROP_BG_NONE, 1, important);
			else if (contains_ci_len(vs, vl, "color-mix(") &&
				 contains_ci_len(vs, vl, "transparent")) {
				/* color-mix(in srgb, <colour>, transparent N%): the
				 * Pankow disabled switch knob.  Keep the colour and
				 * take (100 - N)% as the alpha. */
				unsigned int q = 0, pct = 0, ts, te;
				unsigned short mc = 0;
				unsigned char ma = 255;
				int gotc = 0;

				while (q < vl && vs[q] != ',')
					q++;
				if (q < vl) {
					q++;
					while (q < vl && is_space(vs[q]))
						q++;
					ts = q;
					while (q < vl && vs[q] != ',' &&
					       vs[q] != ')')
						q++;
					te = q;
					while (te > ts && is_space(vs[te - 1]))
						te--;
					gotc = parse_color(vs + ts, te - ts, &mc);
				}
				q = 0;
				while (q + 11 < vl &&
				       !ci_eq_n(vs + q, "transparent", 11))
					q++;
				q += 11;
				while (q < vl && (is_space(vs[q]) || vs[q] == '/'))
					q++;
				while (q < vl && vs[q] >= '0' && vs[q] <= '9') {
					pct = pct * 10 + (unsigned int)(vs[q] - '0');
					q++;
				}
				if (gotc) {
					if (pct > 100)
						pct = 100;
					ma = (unsigned char)((100 - pct) * 255 / 100);
					decl_add(out, nout, PROP_BG, mc, important);
					decl_add(out, nout, PROP_BG_ALPHA, ma,
						 important);
				}
			} else {
				unsigned char ca = 255;

				if (shadow_color(vs, vl, &c, &ca)) {
					decl_add(out, nout, PROP_BG, c, important);
					decl_add(out, nout, PROP_BG_ALPHA, ca,
						 important);
				} else if (is_bg &&
					   find_color_last(vs, vl, &c)) {
					decl_add(out, nout, PROP_BG, c, important);
					decl_add(out, nout, PROP_BG_ALPHA, 255,
						 important);
				} else if (is_bg)
					decl_add(out, nout, PROP_BG_NONE, 1, important);
			}

		} else if (str_eq(prop, "font-size")) {
			unsigned short raw;
			unsigned char unit;

			if (parse_font_size(s + vstart, vend - vstart,
					    &raw, &unit)) {
				decl_add(out, nout, PROP_FONT_PX, raw,
					 important);
				decl_add(out, nout, PROP_FONT_UNIT, unit,
					 important);
			}
		} else if (str_eq(prop, "font-weight")) {
			int bold = 0;
			unsigned int j;

			if (vend - vstart >= 4 &&
			    (ci_eq_n(s + vstart, "bold", 4) ||
			     (vend - vstart >= 6 &&
			      ci_eq_n(s + vstart, "bolder", 6))))
				bold = 1;
			else {
				int w = 0;
				for (j = vstart; j < vend; j++)
					if (s[j] >= '0' && s[j] <= '9')
						w = w * 10 + (s[j] - '0');
				/* 0 regular, 2 medium (500), 1 bold (700):
				 * face matching picks a real 500 face when the
				 * family has one and otherwise falls back to 400. */
				if (w >= 600)
					bold = 1;
				else if (w >= 500)
					bold = 2;
			}
			decl_add(out, nout, PROP_BOLD, bold, important);
		} else if (str_eq(prop, "font-style")) {
			int italic = (vend - vstart >= 6 &&
				      ci_eq_n(s + vstart, "italic", 6));

			decl_add(out, nout, PROP_ITALIC, italic, important);
		} else if (str_eq(prop, "font-family")) {
			unsigned int j;
			int mono = 0;
			int face;

			/* CSS-wide inherit keeps the parent's resolved face
			 * (Pankow's `button.pankow-button`, inputs): treating
			 * it as an unknown family reset controls to the
			 * built-in bitmap/sans face. */
			if (vend - vstart == 7 &&
			    ci_eq_n(s + vstart, "inherit", 7)) {
				decl_add(out, nout,
					 PROP_FONT_FAMILY_INHERIT, 1,
					 important);
				continue;
			}
			face = font_family_id(s + vstart, vend - vstart);
			for (j = vstart; j + 4 <= vend; j++)
				if (ci_eq_n(s + j, "mono", 4))
					mono = 1;
			decl_add(out, nout, PROP_FONT_FACE, face, important);
			decl_add(out, nout, PROP_MONO, mono, important);
		} else if (str_eq(prop, "font")) {
			/* "500 3.6rem / 1.2 serif": the size/line-height
			 * slash may have spaces around it (Svelte's tokens). */
			char fv[512];
			unsigned int fi, fn = 0;

			for (fi = vstart; fi < vend && fn + 1 < sizeof(fv); fi++) {
				if (is_space(s[fi])) {
					unsigned int nx = fi;

					while (nx < vend && is_space(s[nx]))
						nx++;
					if ((nx < vend && s[nx] == '/') ||
					    (fn && fv[fn - 1] == '/')) {
						fi = nx - 1;
						continue;
					}
				}
				fv[fn++] = s[fi];
			}
			add_font_shorthand(out, nout, fv, fn, important);
		} else if (str_eq(prop, "text-align")) {
			int a = BR_ALIGN_LEFT;
			if (vend - vstart >= 6 &&
			    ci_eq_n(s + vstart, "center", 6))
				a = BR_ALIGN_CENTER;
			else if (vend - vstart >= 5 &&
				 ci_eq_n(s + vstart, "right", 5))
				a = BR_ALIGN_RIGHT;
			decl_add(out, nout, PROP_ALIGN, a, important);
		} else if (str_eq(prop, "text-decoration")) {
			int u = 0, stv = 0, ov = 0;

			if (contains_ci_len(s + vstart, vend - vstart,
					    "underline"))
				u = 1;
			if (contains_ci_len(s + vstart, vend - vstart,
					    "line-through"))
				stv = 1;
			if (contains_ci_len(s + vstart, vend - vstart,
					    "overline"))
				ov = 1;
			decl_add(out, nout, PROP_UNDERLINE, u, important);
			decl_add(out, nout, PROP_STRIKE, stv, important);
			decl_add(out, nout, PROP_OVERLINE, ov, important);
		} else if (str_eq(prop, "pointer-events")) {
			decl_add(out, nout, PROP_PE_NONE,
				 vend - vstart >= 4 &&
				 ci_eq_n(s + vstart, "none", 4), important);
		} else if (str_eq(prop, "cursor")) {
			int c = parse_cursor(s + vstart, vend - vstart);

			if (c >= 0)
				decl_add(out, nout, PROP_CURSOR, c, important);
		} else if (str_eq(prop, "text-transform")) {
			int u = (vend - vstart >= 9 &&
				 ci_eq_n(s + vstart, "uppercase", 9));
			decl_add(out, nout, PROP_UPPER, u, important);
		} else if (str_eq(prop, "white-space")) {
			int nw = contains_ci_len(s + vstart, vend - vstart,
						 "nowrap") ||
				 contains_ci_len(s + vstart, vend - vstart,
						 "pre");

			decl_add(out, nout, PROP_NOWRAP, nw, important);
		} else if (str_eq(prop, "display")) {
			int dv = parse_display(s + vstart, vend - vstart);

			if (dv >= 0)
				decl_add(out, nout, PROP_DISPLAY, dv, important);
		} else if (str_eq(prop, "visibility")) {
			int h = contains_ci_len(s + vstart, vend - vstart,
						"hidden") ||
				contains_ci_len(s + vstart, vend - vstart,
						"collapse");
			decl_add(out, nout, PROP_VIS_HIDDEN, h, important);
		} else if (str_eq(prop, "opacity")) {
			/* Stored as transparency (255 - alpha), so a missing
			 * declaration means opaque.  `0`, `.5`, `0.9`, `50%`;
			 * anything unparsable (inherit, var leftovers) is 1. */
			unsigned int q = vstart;
			signed short h100;
			int a = 255;

			if (parse_fixed_100(s, vend, &q, &h100)) {
				int pct = q < vend && s[q] == '%';
				long v = pct ? h100 / 100 : h100;

				if (v < 0)
					v = 0;
				if (v > 100)
					v = 100;
				a = (int)(v * 255 / 100);
			}
			decl_add(out, nout, PROP_OPACITY_HIDDEN, 255 - a,
				 important);
		} else if (str_eq(prop, "overflow") ||
			   str_eq(prop, "overflow-x") ||
			   str_eq(prop, "overflow-y")) {
			int h = contains_ci_len(s + vstart, vend - vstart,
						"hidden") ||
				contains_ci_len(s + vstart, vend - vstart,
						"clip");
			int sc = 0;

			/* `overflow-y: auto|scroll` (or the shorthand) makes
			 * the box a vertical scroll container; horizontal
			 * scrolling is not implemented, so overflow-x alone
			 * only clips. */
			if (!str_eq(prop, "overflow-x"))
				sc = contains_ci_len(s + vstart, vend - vstart,
						     "auto") ||
				     contains_ci_len(s + vstart, vend - vstart,
						     "scroll");
			decl_add(out, nout, PROP_OVERFLOW_HIDDEN, h || sc,
				 important);
			decl_add(out, nout, PROP_OVERFLOW_SCROLL, sc,
				 important);
		} else if (str_eq(prop, "float")) {
			int f = 0;

			if (vend - vstart >= 4 &&
			    ci_eq_n(s + vstart, "left", 4))
				f = 1;
			else if (vend - vstart >= 5 &&
				 ci_eq_n(s + vstart, "right", 5))
				f = 2;
			decl_add(out, nout, PROP_FLOAT, f, important);
		} else if (str_eq(prop, "clear")) {
			int c = 0;

			if (contains_ci_len(s + vstart, vend - vstart, "both"))
				c = 3;
			else if (contains_ci_len(s + vstart, vend - vstart,
						 "left"))
				c = 1;
			else if (contains_ci_len(s + vstart, vend - vstart,
						 "right"))
				c = 2;
			decl_add(out, nout, PROP_CLEAR, c, important);
		} else if (str_eq(prop, "flex-shrink")) {
			unsigned int q = vstart;
			int sh = 1;

			while (q < vend && (s[q] == ' ' || s[q] == '\t'))
				q++;
			if (q < vend && s[q] >= '0' && s[q] <= '9') {
				sh = 0;
				while (q < vend && s[q] >= '0' && s[q] <= '9')
					sh = sh * 10 + (s[q++] - '0');
			} else if (vend - q >= 4 &&
				   ci_eq_n(s + q, "none", 4)) {
				sh = 0;
			}
			if (sh > 100)
				sh = 100;
			decl_add(out, nout, PROP_FLEX_SHRINK, sh, important);
		} else if (str_eq(prop, "flex-grow") ||
			   str_eq(prop, "flex")) {
			unsigned int q = vstart;
			int g = 0, sh = 1;

			while (q < vend && (s[q] == ' ' || s[q] == '\t'))
				q++;
			if (str_eq(prop, "flex") && vend - q >= 4 &&
			    ci_eq_n(s + q, "auto", 4))
				g = 1;          /* flex: auto = 1 1 auto */
			if (str_eq(prop, "flex") && vend - q >= 4 &&
			    ci_eq_n(s + q, "none", 4))
				sh = 0;         /* flex: none = 0 0 auto */
			while (q < vend && s[q] >= '0' && s[q] <= '9') {
				g = g * 10 + (s[q] - '0');
				q++;
			}
			if (g > 100)
				g = 100;
			decl_add(out, nout, PROP_FLEX_GROW, g, important);
			if (str_eq(prop, "flex")) {
				/* flex: <grow> [<shrink>] [<basis>]: a definite
				 * basis is the item's main size, which our flex
				 * row reads from width (Infima's grid:
				 * `.col--3 { flex: 0 0 25% }`).  Skip the rest
				 * of the grow number, then any unitless shrink. */
				unsigned int t;

				while (q < vend && (s[q] == '.' ||
						    (s[q] >= '0' && s[q] <= '9')))
					q++;
				for (t = 0; t < 2 && q < vend; t++) {
					unsigned int st, e, k2;
					unsigned short bv;
					unsigned char bk;

					while (q < vend && is_space(s[q]))
						q++;
					st = q;
					while (q < vend && !is_space(s[q]))
						q++;
					e = q;
					for (k2 = st; k2 < e; k2++)
						if (!(s[k2] == '.' ||
						      (s[k2] >= '0' &&
						       s[k2] <= '9')))
							break;
					if (k2 == e) {
						/* flex-shrink */
						unsigned int z = st;
						int sv = 0;

						while (z < e && s[z] >= '0' &&
						       s[z] <= '9')
							sv = sv * 10 + (s[z++] - '0');
						if (sv > 100)
							sv = 100;
						sh = sv;
						continue;
					}
					if (parse_size(s + st, e - st, &bv,
						       &bk) && bk && bv) {
						decl_add(out, nout, PROP_WIDTH,
							 bv, important);
						decl_add(out, nout,
							 PROP_WIDTH_KIND, bk,
							 important);
					}
					break;
				}
				decl_add(out, nout, PROP_FLEX_SHRINK, sh,
					 important);
			}
		} else if (str_eq(prop, "flex-basis")) {
			unsigned short bv;
			unsigned char bk;

			if (parse_size(s + vstart, vend - vstart, &bv, &bk) &&
			    bk && bv) {
				decl_add(out, nout, PROP_WIDTH, bv, important);
				decl_add(out, nout, PROP_WIDTH_KIND, bk,
					 important);
			}
		} else if (str_eq(prop, "flex-direction") ||
			   str_eq(prop, "flex-flow")) {
			/* 1 column, 2 row-reverse (column-reverse is laid
			 * out as a column). */
			int dir = contains_ci_len(s + vstart, vend - vstart,
						  "column") ? 1 :
				  contains_ci_len(s + vstart, vend - vstart,
						  "row-reverse") ? 2 : 0;

			if (str_eq(prop, "flex-direction") || dir ||
			    contains_ci_len(s + vstart, vend - vstart, "row"))
				decl_add(out, nout, PROP_FLEX_COL, dir,
					 important);
			if (str_eq(prop, "flex-flow")) {
				const char *v = s + vstart;
				unsigned int vl = vend - vstart;

				if (contains_ci_len(v, vl, "nowrap"))
					decl_add(out, nout, PROP_FLEX_WRAP, 2,
						 important);
				else if (contains_ci_len(v, vl, "wrap"))
					decl_add(out, nout, PROP_FLEX_WRAP, 1,
						 important);
			}
		} else if (str_eq(prop, "flex-wrap")) {
			int wrap = 0;

			if (contains_ci_len(s + vstart, vend - vstart, "nowrap"))
				wrap = 2;
			else if (contains_ci_len(s + vstart, vend - vstart,
						 "wrap"))
				wrap = 1;
			decl_add(out, nout, PROP_FLEX_WRAP, wrap, important);
		} else if (str_eq(prop, "justify-content")) {
			int j = 0;

			if (contains_ci_len(s + vstart, vend - vstart,
					    "space-between"))
				j = 3;
			else if (contains_ci_len(s + vstart, vend - vstart,
						 "space-around"))
				j = 4;
			else if (contains_ci_len(s + vstart, vend - vstart,
						 "space-evenly"))
				j = 5;
			else if (contains_ci_len(s + vstart, vend - vstart,
						 "center"))
				j = 1;
			else if (contains_ci_len(s + vstart, vend - vstart,
						 "flex-end") ||
				 contains_ci_len(s + vstart, vend - vstart,
						 "end"))
				j = 2;
			decl_add(out, nout, PROP_JUSTIFY, j, important);
		} else if (str_eq(prop, "align-self")) {
			/* 0 auto (the container's align-items), else
			 * align-items + 1. */
			int a = 1;

			if (contains_ci_len(s + vstart, vend - vstart, "auto"))
				a = 0;
			else if (contains_ci_len(s + vstart, vend - vstart,
						 "center"))
				a = 2;
			else if (contains_ci_len(s + vstart, vend - vstart,
						 "flex-end") ||
				 contains_ci_len(s + vstart, vend - vstart,
						 "end"))
				a = 3;
			else if (contains_ci_len(s + vstart, vend - vstart,
						 "start") ||
				 contains_ci_len(s + vstart, vend - vstart,
						 "baseline"))
				a = 4;
			decl_add(out, nout, PROP_ALIGN_SELF, a, important);
		} else if (str_eq(prop, "align-items")) {
			int a = 0;

			if (contains_ci_len(s + vstart, vend - vstart, "center"))
				a = 1;
			else if (contains_ci_len(s + vstart, vend - vstart,
						 "flex-end") ||
				 contains_ci_len(s + vstart, vend - vstart,
						 "end"))
				a = 2;
			else if (contains_ci_len(s + vstart, vend - vstart,
						 "start") ||
				 contains_ci_len(s + vstart, vend - vstart,
						 "baseline"))
				a = 3;          /* not stretched */
			decl_add(out, nout, PROP_ALIGN_ITEMS, a, important);
		} else if (str_eq(prop, "position")) {
			int p = 0;

			if (contains_ci_len(s + vstart, vend - vstart,
					    "absolute"))
				p = 1;
			else if (contains_ci_len(s + vstart, vend - vstart,
						 "fixed"))
				p = 2;
			else if (contains_ci_len(s + vstart, vend - vstart,
						 "relative"))
				p = 3;
			else if (contains_ci_len(s + vstart, vend - vstart,
						 "sticky"))
				p = 4;
			decl_add(out, nout, PROP_POS, p, important);
		} else if (str_eq(prop, "left") || str_eq(prop, "top") ||
			   str_eq(prop, "right") || str_eq(prop, "bottom")) {
			int which = str_eq(prop, "left") ? 0 :
				    str_eq(prop, "top") ? 1 :
				    str_eq(prop, "right") ? 2 : 3;
			unsigned int pos = 0;

			if (!(vend - vstart >= 4 &&
			      ci_eq_n(s + vstart, "auto", 4))) {
				const char *vt = s + vstart;
				unsigned int vl = vend - vstart, q = 0, qp;
				signed short h100;
				int v, pct = 0;

				/* Keep percentages as hundredths of a percent:
				 * top/left/bottom/right resolve against the
				 * containing block in layout, not the viewport
				 * width at parse time (SaveIndicator's
				 * top:50% used to land 50vw down the page). */
				if (parse_fixed_100(vt, vl, &q, &h100)) {
					qp = q;
					while (qp < vl && is_space(vt[qp]))
						qp++;
					if (qp < vl && vt[qp] == '%') {
						v = h100;
						pct = 1;
						pos = qp + 1;
					}
				}
				if (!pct) {
					pos = 0;
					v = parse_len(vt, vl, &pos);
				}

				/* `unset`/`initial` leave pos at 0; they must clear
				 * the offset, not set it to zero.  Pankow's menu
				 * sets `bottom: unset`, which otherwise pinned the
				 * auto-height fixed popup to the viewport bottom. */
				if (pos == 0)
					continue;
				if (v > 32000)
					v = 32000;
				else if (v < -32000)
					v = -32000;
				decl_add(out, nout,
					 (unsigned char)(which == 0 ? PROP_LEFT :
							 which == 1 ? PROP_TOP :
							 which == 2 ? PROP_RIGHT :
								      PROP_BOTTOM),
					 v, important);
				decl_add(out, nout,
					 (unsigned char)(which == 0 ? PROP_LEFT_SET :
							 which == 1 ? PROP_TOP_SET :
							 which == 2 ? PROP_RIGHT_SET :
								      PROP_BOTTOM_SET),
					 1, important);
				decl_add(out, nout,
					 (unsigned char)(which == 0 ? PROP_LEFT_PCT :
							 which == 1 ? PROP_TOP_PCT :
							 which == 2 ? PROP_RIGHT_PCT :
								      PROP_BOTTOM_PCT),
					 pct, important);
			}
		} else if (str_eq(prop, "z-index")) {
			unsigned int q = vstart;
			int sign = 1;
			int v = 0;
			int any = 0;

			if (q < vend && s[q] == '-') {
				sign = -1;
				q++;
			}
			while (q < vend && s[q] >= '0' && s[q] <= '9') {
				v = v * 10 + (s[q] - '0');
				any = 1;
				q++;
			}
			if (any) {
				v *= sign;
				if (v > 32000)
					v = 32000;
				else if (v < -32000)
					v = -32000;
				decl_add(out, nout, PROP_ZINDEX, v, important);
				decl_add(out, nout, PROP_ZSET, 1, important);
			} else if (vend - vstart >= 4 &&
				   ci_eq_n(s + vstart, "auto", 4)) {
				decl_add(out, nout, PROP_ZSET, 0, important);
			}
		} else if (str_eq(prop, "transform")) {
			const char *v = s + vstart;
			unsigned int vl = vend - vstart;
			int tx = 0, ty = 0, txp = 0, typ = 0;
			int is_x = contains_ci_len(v, vl, "translatex");
			int is_y = contains_ci_len(v, vl, "translatey");
			unsigned int off = 0, arg;

			if (contains_ci_len(v, vl, "translate")) {
				while (off < vl && v[off] != '(')
					off++;
				if (off < vl)
					off++;
				if (!is_y)
					tx = translate_arg(v, vl, &off, &txp);
				if (!is_x) {
					while (off < vl &&
					       (is_space(v[off]) || v[off] == ','))
						off++;
					ty = translate_arg(v, vl, &off, &typ);
				}
				decl_add(out, nout, PROP_TX_PCT, txp, important);
				decl_add(out, nout, PROP_TY_PCT, typ, important);
				decl_add(out, nout, PROP_TRANSFORM_X, tx,
					 important);
				decl_add(out, nout, PROP_TRANSFORM_Y, ty,
					 important);
				decl_add(out, nout, PROP_TRANSFORM_SET, 1,
					 important);
			}
			if (find_fn(v, vl, "scale", &arg)) {
				unsigned int q = arg;
				signed short sx = 100, sy = 100;

				if (parse_fixed_100(v, vl, &q, &sx)) {
					unsigned int r = q;

					while (r < vl &&
					       (is_space(v[r]) || v[r] == ','))
						r++;
					if (!parse_fixed_100(v, vl, &r, &sy))
						sy = sx;
					decl_add(out, nout, PROP_SCALE_X, sx,
						 important);
					decl_add(out, nout, PROP_SCALE_Y, sy,
						 important);
					decl_add(out, nout,
						 PROP_TRANSFORM_PAINT, 1,
						 important);
					decl_add(out, nout,
						 PROP_TRANSFORM_SET, 1,
						 important);
				}
			}
			if (find_fn(v, vl, "rotate", &arg)) {
				unsigned int q = arg;
				signed short deg;

				if (parse_fixed_100(v, vl, &q, &deg)) {
					decl_add(out, nout, PROP_ROTATE, deg,
						 important);
					decl_add(out, nout,
						 PROP_TRANSFORM_PAINT, 1,
						 important);
					decl_add(out, nout,
						 PROP_TRANSFORM_SET, 1,
						 important);
				}
			}
		} else if (str_eq(prop, "transition") ||
			   str_eq(prop, "transition-property") ||
			   str_eq(prop, "transition-duration") ||
			   str_eq(prop, "transition-timing-function")) {
			add_transition(out, nout, prop, s + vstart,
				       vend - vstart, important);
		} else if (str_eq(prop, "transform-origin")) {
			add_transform_origin(out, nout, s + vstart,
					     vend - vstart, important);
		} else if (str_eq(prop, "grid-template-columns")) {
			decl_add(out, nout, PROP_G_COLS,
				 (short)rawv_store(d, s + vstart, vend - vstart),
				 important);
		} else if (str_eq(prop, "grid-template-rows")) {
			decl_add(out, nout, PROP_G_ROWS,
				 (short)rawv_store(d, s + vstart, vend - vstart),
				 important);
		} else if (str_eq(prop, "grid-template-areas")) {
			decl_add(out, nout, PROP_G_AREAS,
				 (short)rawv_store(d, s + vstart, vend - vstart),
				 important);
		} else if (str_eq(prop, "grid-template") ||
			   str_eq(prop, "grid")) {
			/* <rows> / <cols>, or "a b" <row-size> ... / <cols>:
			 * the quoted strings are the areas, the rest before
			 * the slash the row sizes.  grid: auto-flow forms are
			 * not supported. */
			const char *v = s + vstart;
			unsigned int vl = vend - vstart, q, slash = vl, an = 0,
				     rn = 0;
			char areas[600], rows[200];
			int inq = 0;

			for (q = 0; q < vl; q++) {
				if (v[q] == '"' || v[q] == '\'')
					inq = !inq;
				if (!inq && v[q] == '/') {
					slash = q;
					break;
				}
			}
			if (!contains_ci_len(v, vl, "auto-flow")) {
				inq = 0;
				for (q = 0; q < slash; q++) {
					char c = v[q];

					if (c == '"' || c == '\'') {
						if (an + 2 < sizeof(areas))
							areas[an++] = '"';
						inq = !inq;
						continue;
					}
					if (inq) {
						if (an + 2 < sizeof(areas))
							areas[an++] = c;
					} else if (rn + 2 < sizeof(rows)) {
						rows[rn++] = c;
					}
				}
				decl_add(out, nout, PROP_G_AREAS,
					 (short)rawv_store(d, areas, an), important);
				decl_add(out, nout, PROP_G_ROWS,
					 (short)rawv_store(d, rows, rn), important);
				decl_add(out, nout, PROP_G_COLS,
					 slash < vl ? (short)rawv_store(d,
						v + slash + 1, vl - slash - 1) : 0,
					 important);
			}
		} else if (str_eq(prop, "grid-column") ||
			   str_eq(prop, "grid-column-start")) {
			decl_add(out, nout, PROP_G_COL,
				 (short)rawv_store(d, s + vstart, vend - vstart),
				 important);
		} else if (str_eq(prop, "grid-row") ||
			   str_eq(prop, "grid-row-start")) {
			decl_add(out, nout, PROP_G_ROW,
				 (short)rawv_store(d, s + vstart, vend - vstart),
				 important);
		} else if (str_eq(prop, "grid-auto-flow")) {
			decl_add(out, nout, PROP_G_FLOW,
				 contains_ci_len(s + vstart, vend - vstart,
						 "column") ? 1 : 0, important);
		} else if (str_eq(prop, "grid-area")) {
			decl_add(out, nout, PROP_G_AREA,
				 (short)rawv_store(d, s + vstart, vend - vstart),
				 important);
		} else if (str_eq(prop, "gap") || str_eq(prop, "grid-gap") ||
			   str_eq(prop, "column-gap") ||
			   str_eq(prop, "grid-column-gap") ||
			   str_eq(prop, "row-gap") ||
			   str_eq(prop, "grid-row-gap")) {
			/* gap: <row> [<column>]; flex rows and grid columns
			 * use the column gap, stacking the row gap. */
			unsigned int gp = vstart;
			unsigned short gv = 0, gv2;
			unsigned char gk = 1, gk2 = 1;
			int is_row = str_eq(prop, "row-gap") ||
				     str_eq(prop, "grid-row-gap");
			int is_col = str_eq(prop, "column-gap") ||
				     str_eq(prop, "grid-column-gap");

			if (parse_grid_track(s, vend, &gp, &gv, &gk) && gk == 1) {
				if (gv > 120)
					gv = 120;
				gv2 = gv;
				if (!is_row && !is_col &&
				    parse_grid_track(s, vend, &gp, &gv2, &gk2)) {
					if (gk2 != 1)
						gv2 = gv;
					else if (gv2 > 120)
						gv2 = 120;
				}
				if (!is_col)
					decl_add(out, nout, PROP_G_RGAP, gv,
						 important);
				if (!is_row)
					decl_add(out, nout, PROP_GRID_GAP,
						 is_col ? gv : gv2, important);
			}
		} else if (str_eq(prop, "width") ||
			   str_eq(prop, "max-width") ||
			   str_eq(prop, "min-width") ||
			   str_eq(prop, "height") ||
			   str_eq(prop, "max-height") ||
			   str_eq(prop, "min-height")) {
			unsigned short v;
			unsigned char kind;
			int ok;

			if (vend - vstart >= 5 &&
			    ci_eq_n(s + vstart, "calc(", 5)) {
				int pct, px;

				if (parse_calc(s + vstart + 5,
					       vend - vstart - 5, &pct, &px)) {
					if (str_eq(prop, "width")) {
						decl_add(out, nout, PROP_WIDTH,
							 0, important);
						decl_add(out, nout,
							 PROP_WIDTH_KIND, 3,
							 important);
						decl_add(out, nout,
							 PROP_WIDTH_CALC_PCT,
							 pct, important);
						decl_add(out, nout,
							 PROP_WIDTH_CALC_PX,
							 px, important);
					} else if (str_eq(prop, "max-width")) {
						decl_add(out, nout, PROP_MAXW,
							 0, important);
						decl_add(out, nout,
							 PROP_MAXW_KIND, 3,
							 important);
						decl_add(out, nout,
							 PROP_MAXW_CALC_PCT,
							 pct, important);
						decl_add(out, nout,
							 PROP_MAXW_CALC_PX,
							 px, important);
					} else if (str_eq(prop, "min-width")) {
						decl_add(out, nout, PROP_MINW,
							 0, important);
						decl_add(out, nout,
							 PROP_MINW_KIND, 3,
							 important);
						decl_add(out, nout,
							 PROP_MINW_CALC_PCT,
							 pct, important);
						decl_add(out, nout,
							 PROP_MINW_CALC_PX,
							 px, important);
					} else if (str_eq(prop, "height")) {
						decl_add(out, nout, PROP_HEIGHT,
							 0, important);
						decl_add(out, nout,
							 PROP_HEIGHT_KIND, 3,
							 important);
						decl_add(out, nout,
							 PROP_HEIGHT_CALC_PCT,
							 pct, important);
						decl_add(out, nout,
							 PROP_HEIGHT_CALC_PX,
							 px, important);
					} else if (str_eq(prop, "max-height")) {
						decl_add(out, nout, PROP_MAXH,
							 0, important);
						decl_add(out, nout,
							 PROP_MAXH_KIND, 3,
							 important);
						decl_add(out, nout,
							 PROP_MAXH_CALC_PCT,
							 pct, important);
						decl_add(out, nout,
							 PROP_MAXH_CALC_PX,
							 px, important);
					} else {
						decl_add(out, nout, PROP_MINH,
							 0, important);
						decl_add(out, nout,
							 PROP_MINH_KIND, 3,
							 important);
						decl_add(out, nout,
							 PROP_MINH_CALC_PCT,
							 pct, important);
						decl_add(out, nout,
							 PROP_MINH_CALC_PX,
							 px, important);
					}
				}
				continue;
			}
			ok = parse_size(s + vstart, vend - vstart, &v, &kind);
			if (!ok && (str_eq(prop, "width") ||
				    str_eq(prop, "min-width") ||
				    str_eq(prop, "max-width")))
				ok = parse_minmax_size(s + vstart,
						       vend - vstart,
						       (int)viewport_w, &v,
						       &kind);
			if (ok) {
				if (str_eq(prop, "width")) {
					decl_add(out, nout, PROP_WIDTH, v, important);
					decl_add(out, nout, PROP_WIDTH_KIND, kind,
						 important);
				} else if (str_eq(prop, "max-width")) {
					decl_add(out, nout, PROP_MAXW, v, important);
					decl_add(out, nout, PROP_MAXW_KIND, kind,
						 important);
				} else if (str_eq(prop, "min-width")) {
					decl_add(out, nout, PROP_MINW, v, important);
					decl_add(out, nout, PROP_MINW_KIND, kind,
						 important);
				} else if (str_eq(prop, "max-height")) {
					decl_add(out, nout, PROP_MAXH, v, important);
					decl_add(out, nout, PROP_MAXH_KIND, kind,
						 important);
				} else if (str_eq(prop, "min-height")) {
					decl_add(out, nout, PROP_MINH, v, important);
					decl_add(out, nout, PROP_MINH_KIND, kind,
						 important);
				} else {
					decl_add(out, nout, PROP_HEIGHT, v, important);
					decl_add(out, nout, PROP_HEIGHT_KIND, kind,
						 important);
				}
			}
		} else if (str_eq(prop, "content")) {
			decl_add(out, nout, PROP_CONTENT,
				 css_collect_only ? 0 :
				 parse_content(d, s + vstart, vend - vstart),
				 important);
		} else if (str_eq(prop, "aspect-ratio")) {
			/* "16/9", "16 / 9", "1.5" (hundredths), "auto": the
			 * preferred height of an auto-height box. */
			unsigned int q = vstart;
			unsigned int a[2] = { 0, 1 }, k;

			for (k = 0; k < 2; k++) {
				unsigned int whole = 0, frac = 0, sc = 1;

				while (q < vend && is_space(s[q]))
					q++;
				if (q >= vend || ((s[q] < '0' || s[q] > '9') &&
						  s[q] != '.'))
					break;
				while (q < vend && s[q] >= '0' && s[q] <= '9')
					whole = whole * 10 +
						(unsigned int)(s[q++] - '0');
				if (q < vend && s[q] == '.') {
					q++;
					while (q < vend && s[q] >= '0' &&
					       s[q] <= '9') {
						if (sc < 100) {
							frac = frac * 10 +
							    (unsigned int)(s[q] - '0');
							sc *= 10;
						}
						q++;
					}
				}
				a[k] = whole * 100 + frac * (100 / sc);
				while (q < vend && is_space(s[q]))
					q++;
				if (k == 0 && (q >= vend || s[q] != '/')) {
					a[1] = 100;
					break;
				}
				q++;
			}
			if (a[0] > 32000 || a[1] > 32000 || !a[1])
				a[0] = a[1] = 0;
			decl_add(out, nout, PROP_ASPECT_W, (int)a[0], important);
			decl_add(out, nout, PROP_ASPECT_H, (int)a[1], important);
		} else if (str_eq(prop, "box-sizing")) {
			int bb = (vend - vstart >= 10 &&
				  ci_eq_n(s + vstart, "border-box", 10));

			decl_add(out, nout, PROP_BOX_SIZING, bb, important);
		} else if (str_eq(prop, "line-height")) {
			unsigned short px;
			unsigned char pct;

			if (parse_line_height(s + vstart, vend - vstart, &px, &pct)) {
				if (px) {
					decl_add(out, nout, PROP_LH_PX, px, important);
					decl_add(out, nout, PROP_LH_PCT, 0, important);
				} else {
					decl_add(out, nout, PROP_LH_PX, 0, important);
					decl_add(out, nout, PROP_LH_PCT, pct, important);
				}
			}
		} else if (str_eq(prop, "list-style") ||
			   str_eq(prop, "list-style-type")) {
			int ls = BR_LIST_AUTO;

			if (contains_ci_len(s + vstart, vend - vstart,
					    "none"))
				ls = BR_LIST_NONE;
			else if (contains_ci_len(s + vstart, vend - vstart,
						 "circle"))
				ls = BR_LIST_CIRCLE;
			else if (contains_ci_len(s + vstart, vend - vstart,
						 "square"))
				ls = BR_LIST_SQUARE;
			else if (contains_ci_len(s + vstart, vend - vstart,
						 "lower-alpha") ||
				 contains_ci_len(s + vstart, vend - vstart,
						 "lower-latin"))
				ls = BR_LIST_LOWER_ALPHA;
			else if (contains_ci_len(s + vstart, vend - vstart,
						 "upper-alpha") ||
				 contains_ci_len(s + vstart, vend - vstart,
						 "upper-latin"))
				ls = BR_LIST_UPPER_ALPHA;
			else if (contains_ci_len(s + vstart, vend - vstart,
						 "lower-roman"))
				ls = BR_LIST_LOWER_ROMAN;
			else if (contains_ci_len(s + vstart, vend - vstart,
						 "upper-roman"))
				ls = BR_LIST_UPPER_ROMAN;
			else if (contains_ci_len(s + vstart, vend - vstart,
						 "decimal"))
				ls = BR_LIST_DECIMAL;
			else if (contains_ci_len(s + vstart, vend - vstart,
						 "disc"))
				ls = BR_LIST_DISC;
			decl_add(out, nout, PROP_LIST_NONE,
				 ls == BR_LIST_NONE, important);
			decl_add(out, nout, PROP_LIST_STYLE, ls, important);
		} else if (str_eq(prop, "border-radius") ||
			   str_eq(prop, "border-top-left-radius") ||
			   str_eq(prop, "border-top-right-radius") ||
			   str_eq(prop, "border-bottom-right-radius") ||
			   str_eq(prop, "border-bottom-left-radius")) {
			unsigned short v[4];
			unsigned char k[4];
			unsigned int pos = 0;
			int n = 0;

			while (pos < vend - vstart && n < 4) {
				while (pos < vend - vstart &&
				       is_space(s[vstart + pos]))
					pos++;
				if (pos >= vend - vstart ||
				    s[vstart + pos] == '/')
					break;
				if (!parse_radius_value(s + vstart,
							vend - vstart, &pos,
							&v[n], &k[n]))
					break;
				n++;
			}
			if (n) {
				unsigned short r[4];
				unsigned char rk[4];
				int i;

				if (n == 1) {
					for (i = 0; i < 4; i++) {
						r[i] = v[0];
						rk[i] = k[0];
					}
				} else if (n == 2) {
					r[0] = r[2] = v[0];
					r[1] = r[3] = v[1];
					rk[0] = rk[2] = k[0];
					rk[1] = rk[3] = k[1];
				} else if (n == 3) {
					r[0] = v[0];
					r[1] = r[3] = v[1];
					r[2] = v[2];
					rk[0] = k[0];
					rk[1] = rk[3] = k[1];
					rk[2] = k[2];
				} else {
					for (i = 0; i < 4; i++) {
						r[i] = v[i];
						rk[i] = k[i];
					}
				}
				for (i = 0; i < 4; i++)
					if (rk[i] == 2) {
						if (r[i] > 100)
							r[i] = 100;
					} else if (r[i] > 255) {
						r[i] = 255;
					}
				if (str_eq(prop, "border-top-left-radius")) {
					decl_add(out, nout, rk[0] == 2 ?
						 PROP_RADIUS_PCT_TL :
						 PROP_RADIUS_TL,
						 (short)r[0], important);
				} else if (str_eq(prop,
						  "border-top-right-radius")) {
					decl_add(out, nout, rk[0] == 2 ?
						 PROP_RADIUS_PCT_TR :
						 PROP_RADIUS_TR,
						 (short)r[0], important);
				} else if (str_eq(prop,
						  "border-bottom-right-radius")) {
					decl_add(out, nout, rk[0] == 2 ?
						 PROP_RADIUS_PCT_BR :
						 PROP_RADIUS_BR,
						 (short)r[0], important);
				} else if (str_eq(prop,
						  "border-bottom-left-radius")) {
					decl_add(out, nout, rk[0] == 2 ?
						 PROP_RADIUS_PCT_BL :
						 PROP_RADIUS_BL,
						 (short)r[0], important);
				} else {
					decl_add(out, nout, rk[0] == 2 ?
						 PROP_RADIUS_PCT_TL :
						 PROP_RADIUS_TL,
						 (short)r[0], important);
					decl_add(out, nout, rk[1] == 2 ?
						 PROP_RADIUS_PCT_TR :
						 PROP_RADIUS_TR,
						 (short)r[1], important);
					decl_add(out, nout, rk[2] == 2 ?
						 PROP_RADIUS_PCT_BR :
						 PROP_RADIUS_BR,
						 (short)r[2], important);
					decl_add(out, nout, rk[3] == 2 ?
						 PROP_RADIUS_PCT_BL :
						 PROP_RADIUS_BL,
						 (short)r[3], important);
				}
			}
		} else if (str_eq(prop, "border") ||
			   str_eq(prop, "border-top") ||
			   str_eq(prop, "border-right") ||
			   str_eq(prop, "border-bottom") ||
			   str_eq(prop, "border-left") ||
			   str_eq(prop, "border-color") ||
			   str_eq(prop, "border-width") ||
			   str_eq(prop, "border-style") ||
			   str_eq(prop, "border-top-width") ||
			   str_eq(prop, "border-right-width") ||
			   str_eq(prop, "border-bottom-width") ||
			   str_eq(prop, "border-left-width") ||
			   str_eq(prop, "border-top-color") ||
			   str_eq(prop, "border-right-color") ||
			   str_eq(prop, "border-bottom-color") ||
			   str_eq(prop, "border-left-color") ||
			   str_eq(prop, "border-top-style") ||
			   str_eq(prop, "border-right-style") ||
			   str_eq(prop, "border-bottom-style") ||
			   str_eq(prop, "border-left-style")) {
			const char *v = s + vstart;
			unsigned int vl = vend - vstart;
			unsigned int pos = 0, ts, te;
			int widths[4], colors[4], styles[4], trans[4];
			int nw = 0, nc = 0, ns = 0;
			int side = -1;
			int is_wl = str_eq(prop, "border-width");
			int is_cl = str_eq(prop, "border-color");
			int is_sl = str_eq(prop, "border-style");
			int i;

			if (str_eq(prop, "border-top")) side = 0;
			else if (str_eq(prop, "border-right")) side = 1;
			else if (str_eq(prop, "border-bottom")) side = 2;
			else if (str_eq(prop, "border-left")) side = 3;
			else if (str_eq(prop, "border-top-width")) {
				side = 0; is_wl = 2;
			} else if (str_eq(prop, "border-right-width")) {
				side = 1; is_wl = 2;
			} else if (str_eq(prop, "border-bottom-width")) {
				side = 2; is_wl = 2;
			} else if (str_eq(prop, "border-left-width")) {
				side = 3; is_wl = 2;
			} else if (str_eq(prop, "border-top-color")) {
				side = 0; is_cl = 2;
			} else if (str_eq(prop, "border-right-color")) {
				side = 1; is_cl = 2;
			} else if (str_eq(prop, "border-bottom-color")) {
				side = 2; is_cl = 2;
			} else if (str_eq(prop, "border-left-color")) {
				side = 3; is_cl = 2;
			} else if (str_eq(prop, "border-top-style")) {
				side = 0; is_sl = 2;
			} else if (str_eq(prop, "border-right-style")) {
				side = 1; is_sl = 2;
			} else if (str_eq(prop, "border-bottom-style")) {
				side = 2; is_sl = 2;
			} else if (str_eq(prop, "border-left-style")) {
				side = 3; is_sl = 2;
			}

			if (is_wl) {
				while (nw < 4 && next_token(v, vl, &pos,
							    &ts, &te)) {
					int x;

					if (!parse_len_token(v + ts, te - ts,
							     &x))
						break;
					widths[nw++] = x;
				}
				if (nw) {
					if (is_wl == 1)
						expand_four(widths, nw);
					if (side >= 0 && is_wl == 2) {
						decl_add(out, nout,
							 PROP_BW_T + side,
							 widths[0], important);
					} else {
						for (i = 0; i < 4; i++)
							decl_add(out, nout,
								 PROP_BW_T + i,
								 widths[i],
								 important);
					}
				}
			} else if (is_cl) {
				unsigned short c;
				int t;

				while (nc < 4 && next_token(v, vl, &pos,
							    &ts, &te)) {
					t = color_is_transparent(v + ts,
								 te - ts);
					if (!t && !parse_color(v + ts,
							       te - ts, &c))
						break;
					colors[nc] = t ? 0 : c;
					trans[nc] = t;
					nc++;
				}
				if (nc) {
					if (is_cl == 1) {
						expand_four(colors, nc);
						expand_four(trans, nc);
					}
					if (side >= 0 && is_cl == 2) {
						decl_add(out, nout,
							 PROP_BC_T + side,
							 colors[0], important);
						decl_add(out, nout,
							 PROP_BT_T + side,
							 trans[0], important);
					} else {
						for (i = 0; i < 4; i++) {
							decl_add(out, nout,
								 PROP_BC_T + i,
								 colors[i],
								 important);
							decl_add(out, nout,
								 PROP_BT_T + i,
								 trans[i],
								 important);
						}
					}
				}
			} else if (is_sl) {
				while (ns < 4 && next_token(v, vl, &pos,
							    &ts, &te)) {
					int stv;

					if ((te - ts == 4 &&
					     ci_eq_n(v + ts, "none", 4)) ||
					    (te - ts == 6 &&
					     ci_eq_n(v + ts, "hidden", 6)))
						stv = 0;
					else if (te - ts == 6 &&
						 ci_eq_n(v + ts,
							 "dashed", 6))
						stv = 2;
					else if (te - ts == 6 &&
						 ci_eq_n(v + ts,
							 "dotted", 6))
						stv = 3;
					else
						stv = 1;
					styles[ns++] = stv;
				}
				if (ns) {
					if (is_sl == 1)
						expand_four(styles, ns);
					if (is_sl == 2 && side >= 0) {
						if (!styles[0])
							decl_add(out, nout,
								 PROP_BW_T + side,
								 0, important);
						else
							decl_add(out, nout,
								 PROP_BS_T + side,
								 styles[0] - 1,
								 important);
					} else {
						for (i = 0; i < 4; i++) {
							if (!styles[i])
								decl_add(out, nout,
									 PROP_BW_T + i,
									 0,
									 important);
							else
								decl_add(out, nout,
									 PROP_BS_T + i,
									 styles[i] - 1,
									 important);
						}
					}
				}
			} else {
				int bw = -1, bc = -1, style_none = 0;
				int bstyle = -1, btrans = 0;

				while (next_token(v, vl, &pos, &ts, &te)) {
					unsigned short c;
					int x;

					if ((te - ts == 4 &&
					     ci_eq_n(v + ts, "none", 4)) ||
					    (te - ts == 6 &&
					     ci_eq_n(v + ts, "hidden", 6))) {
						style_none = 1;
					} else if (te - ts == 6 &&
						   ci_eq_n(v + ts, "dashed", 6)) {
						bstyle = BR_BORDER_DASHED;
					} else if (te - ts == 6 &&
						   ci_eq_n(v + ts, "dotted", 6)) {
						bstyle = BR_BORDER_DOTTED;
					} else if (te - ts == 5 &&
						   ci_eq_n(v + ts, "solid", 5)) {
						bstyle = BR_BORDER_SOLID;
					} else if (parse_len_token(v + ts,
								   te - ts, &x)) {
						bw = x;
					} else if (color_is_transparent(v + ts,
									te - ts)) {
						bc = 0;
						btrans = 1;
					} else if (parse_color(v + ts,
							       te - ts, &c)) {
						bc = c;
						btrans = 0;
					}
				}
				if (style_none)
					bw = 0;
				if (bc >= 0 && bw < 0)
					bw = 1;
				if (side < 0) {
					if (bw >= 0)
						decl_add(out, nout,
							 PROP_BORDER_W, bw,
							 important);
					if (bc >= 0)
						decl_add(out, nout,
							 PROP_BORDER_COLOR, bc,
							 important);
					if (bc >= 0)
						for (i = 0; i < 4; i++)
							decl_add(out, nout,
								 PROP_BT_T + i,
								 btrans,
								 important);
					if (bstyle >= 0)
						for (i = 0; i < 4; i++)
							decl_add(out, nout,
								 PROP_BS_T + i,
								 bstyle,
								 important);
				} else {
					if (bw >= 0)
						decl_add(out, nout,
							 PROP_BW_T + side, bw,
							 important);
					if (bc >= 0)
						decl_add(out, nout,
							 PROP_BC_T + side, bc,
							 important);
					if (bc >= 0)
						decl_add(out, nout,
							 PROP_BT_T + side,
							 btrans, important);
					if (bstyle >= 0)
						decl_add(out, nout,
							 PROP_BS_T + side,
							 bstyle, important);
				}
			}
		} else if (str_eq(prop, "margin") || str_eq(prop, "padding")) {
			int vals[4], units[4], cpx[4] = { 0, 0, 0, 0 }, nv = 0;
			unsigned int pos = 0;
			int is_pad = prop[0] == 'p';
			unsigned char base = is_pad ? PROP_PT : PROP_MT;

			while (pos < vend - vstart && nv < 4) {
				units[nv] = 0;
				if (parse_margin_calc(s + vstart,
						      vend - vstart, &pos,
						      &vals[nv], &cpx[nv])) {
					units[nv] = 5;
				} else {
					vals[nv] = parse_margin_len(
						s + vstart, vend - vstart,
						&pos, &units[nv]);
				}
				nv++;
				while (pos < vend - vstart &&
				       is_space(s[vstart + pos]))
					pos++;
			}
			if (nv == 1) {
				vals[1] = vals[2] = vals[3] = vals[0];
				units[1] = units[2] = units[3] = units[0];
				cpx[1] = cpx[2] = cpx[3] = cpx[0];
			} else if (nv == 2) {
				vals[2] = vals[0];
				vals[3] = vals[1];
				units[2] = units[0];
				units[3] = units[1];
				cpx[2] = cpx[0];
				cpx[3] = cpx[1];
			} else if (nv == 3) {
				vals[3] = vals[1];
				units[3] = units[1];
				cpx[3] = cpx[1];
			}
			/* A negative padding makes the declaration invalid. */
			if (is_pad) {
				int k;

				for (k = 0; k < nv; k++)
					if ((units[k] != 5 && vals[k] < 0) ||
					    (units[k] == 5 && vals[k] <= 0 &&
					     cpx[k] < 0))
						nv = 0;
			}
			if (nv > 0) {
				int k;

				for (k = 0; k < 4; k++) {
					int v = vals[k];
					int u = units[k];
					int au = u == 4;

					if (au)
						v = 0;
					if (is_pad && au)
						u = 0;
					decl_add(out, nout,
						 (unsigned char)(base + k), v,
						 important);
					decl_add(out, nout,
						 (unsigned char)
						 ((is_pad ? PROP_PT_U :
							   PROP_MT_U) + k),
						 u, important);
					if (u == 5)
						decl_add(out, nout,
							 (unsigned char)
							 ((is_pad ? PROP_PT_CPX :
							   PROP_MT_CPX) + k),
							 cpx[k], important);
					if (!is_pad && (k == 1 || k == 3))
						decl_add(out, nout,
							 k == 1 ? PROP_MR_AUTO :
								  PROP_ML_AUTO,
							 au, important);
				}
			}
		} else if (str_eq(prop, "margin-top") ||
			   str_eq(prop, "margin-right") ||
			   str_eq(prop, "margin-bottom") ||
			   str_eq(prop, "margin-left") ||
			   str_eq(prop, "padding-top") ||
			   str_eq(prop, "padding-right") ||
			   str_eq(prop, "padding-bottom") ||
			   str_eq(prop, "padding-left")) {
			unsigned int pos = 0;
			int unit = 0;
			int v = 0, cpx = 0;
			unsigned char p = PROP_MT;
			const char *side;
			int au;

			if (parse_margin_calc(s + vstart, vend - vstart,
					      &pos, &v, &cpx))
				unit = 5;
			else
				v = parse_margin_len(s + vstart,
						     vend - vstart, &pos,
						     &unit);
			au = unit == 4;

			if (au)
				v = 0;
			if (prop[0] == 'p') {
				p = PROP_PT;
				if (au)
					unit = 0;
				/* negative padding: invalid, keep the cascade */
				if ((unit != 5 && v < 0) ||
				    (unit == 5 && v <= 0 && cpx < 0))
					continue;
			}
			side = prop + (prop[0] == 'p' ? 8 : 7);
			if (str_eq(side, "right"))
				p = (unsigned char)(p + 1);
			else if (str_eq(side, "bottom"))
				p = (unsigned char)(p + 2);
			else if (str_eq(side, "left"))
				p = (unsigned char)(p + 3);
			decl_add(out, nout, p, v, important);
			decl_add(out, nout,
				 (unsigned char)((prop[0] == 'p' ?
						  PROP_PT_U : PROP_MT_U) +
						 (p - (prop[0] == 'p' ?
						       PROP_PT : PROP_MT))),
				 unit, important);
			if (unit == 5)
				decl_add(out, nout,
					 (unsigned char)((prop[0] == 'p' ?
						PROP_PT_CPX : PROP_MT_CPX) +
						(p - (prop[0] == 'p' ?
						      PROP_PT : PROP_MT))),
					 cpx, important);
			if (str_eq(side, "right"))
				decl_add(out, nout, PROP_MR_AUTO, au, important);
			else if (str_eq(side, "left"))
				decl_add(out, nout, PROP_ML_AUTO, au, important);
		}
	}
}

/* Skip @media/@font-face/@keyframes/@import without descending into their
 * nested blocks.  This is the mobile/base rules path: media enhancements are
 * deliberately ignored for now. */
static unsigned int skip_at_rule(const char *s, unsigned int len,
				 unsigned int i)
{
	unsigned int j = i;

	while (j < len && s[j] != '{' && s[j] != ';')
		j++;
	if (j >= len)
		return len;
	if (s[j] == ';')
		return j + 1;
	j++;
	return css_skip_nested(s, len, j);
}

static unsigned int viewport_w = 1024;
static unsigned short theme_text = 0x0000;
static unsigned short theme_bg = 0xFFFF;
static unsigned short theme_panel = 0xEF5D;
static unsigned short theme_link = 0x001B;
static int theme_light = 1;

void br_set_theme(unsigned short text, unsigned short bg,
		  unsigned short panel, unsigned short link)
{
	theme_text = text;
	theme_bg = bg;
	theme_panel = panel;
	theme_link = link;
	theme_light = bg == 0xFFFF;
}


void br_set_viewport(unsigned int width)
{
	viewport_w = width ? width : 1024;
}

static unsigned int media_len_px(const char *s, unsigned int len)
{
	unsigned int i = 0, whole = 0, frac = 0, scale = 1, v;
	int em = 0;

	while (i < len && is_space(s[i]))
		i++;
	while (i < len && s[i] >= '0' && s[i] <= '9') {
		whole = whole * 10 + (unsigned int)(s[i] - '0');
		i++;
	}
	if (i < len && s[i] == '.') {
		i++;
		/* Consume every fractional digit even when there are more
		 * than the three we keep: leaving the tail behind made the
		 * unit check miss "em" (74.9375em became 74px). */
		while (i < len && s[i] >= '0' && s[i] <= '9') {
			if (scale < 1000) {
				frac = frac * 10 + (unsigned int)(s[i] - '0');
				scale *= 10;
			}
			i++;
		}
	}
	while (i < len && is_space(s[i]))
		i++;
	if (i + 2 <= len && ci_eq_n(s + i, "em", 2)) {
		em = 1;
		i += 2;
	} else if (i + 3 <= len && ci_eq_n(s + i, "rem", 3)) {
		em = 1;
		i += 3;
	} else if (i + 2 <= len && ci_eq_n(s + i, "px", 2)) {
		i += 2;
	}
	v = whole * 100 + (scale > 1 ? frac * 100 / scale : 0);
	if (em)
		return v * 16 / 100;
	return v / 100;
}

/* One parenthesised media feature: min-width/max-width and the modern
 * (width <= 600px) form.  Unknown features are treated as true. */
static int media_feature_matches(const char *s, unsigned int len)
{
	unsigned int i;

	while (len && is_space(*s)) { s++; len--; }
	while (len && is_space(s[len - 1])) len--;
	if (contains_ci_len(s, len, "prefers-color-scheme")) {
		/* There is no user-selectable colour scheme.  Ignore both
		 * variants so a page's base palette is used; sites whose base
		 * is dark (like the project docs) then stay dark instead of
		 * flipping to their light media override. */
		return 0;
	}
	{
		/* Environment features with a known answer: a mouse-driven
		 * screen with normal contrast and no forced colours.  Google
		 * puts `border:1px solid CanvasText` on its buttons inside
		 * `(forced-colors:active)`. */
		static const struct { const char *name, *yes; } env[] = {
			{ "forced-colors", "none" },
			{ "-ms-high-contrast", "" },
			{ "prefers-contrast", "no-preference" },
			{ "inverted-colors", "none" },
			{ "any-hover", "hover" },
			{ "hover", "hover" },
			{ "any-pointer", "fine" },
			{ "pointer", "fine" },
			{ "prefers-reduced-motion", "no-preference" },
			{ "prefers-reduced-transparency", "no-preference" },
			{ "display-mode", "browser" },
		};
		unsigned int k;

		for (k = 0; k < sizeof(env) / sizeof(env[0]); k++) {
			unsigned int nl = s_len(env[k].name), j;

			if (len < nl || !ci_eq_n(s, env[k].name, nl) ||
			    (len > nl && s[nl] != ':' && !is_space(s[nl])))
				continue;
			for (j = nl; j < len && s[j] != ':'; j++)
				;
			if (j >= len)           /* boolean form: (hover) */
				return env[k].yes[0] &&
				       !ci_eq_n(env[k].yes, "none", 4);
			j++;
			while (j < len && is_space(s[j]))
				j++;
			return env[k].yes[0] && len - j == s_len(env[k].yes) &&
			       ci_eq_n(s + j, env[k].yes, len - j);
		}
	}
	if (len >= 9 && ci_eq_n(s, "min-width", 9)) {
		for (i = 9; i < len && s[i] != ':'; i++)
			;
		if (i < len)
			return viewport_w >= media_len_px(s + i + 1,
							  len - i - 1);
		return 1;
	}
	if (len >= 9 && ci_eq_n(s, "max-width", 9)) {
		for (i = 9; i < len && s[i] != ':'; i++)
			;
		if (i < len)
			return viewport_w <= media_len_px(s + i + 1,
							  len - i - 1);
		return 1;
	}
	for (i = 0; i < len; i++) {
		if (s[i] == '<' || s[i] == '>') {
			int max = s[i] == '<';
			unsigned int v = media_len_px(s + i + 1, len - i - 1);

			if (i + 1 < len && s[i + 1] == '=')
				v = media_len_px(s + i + 2, len - i - 2);
			return max ? viewport_w <= v : viewport_w >= v;
		}
	}
	return 1;
}

static int media_query_matches(const char *s, unsigned int len)
{
	unsigned int i;

	if (contains_ci_len(s, len, "print") &&
	    !contains_ci_len(s, len, "screen"))
		return 0;
	if (contains_ci_len(s, len, "not "))
		return 0;
	for (i = 0; i < len; i++) {
		if (s[i] == '(') {
			unsigned int st = ++i;

			while (i < len && s[i] != ')')
				i++;
			if (!media_feature_matches(s + st, i - st))
				return 0;
		}
	}
	return 1;
}

static int media_list_matches(const char *s, unsigned int len)
{
	unsigned int i = 0;

	while (i < len) {
		unsigned int st = i;

		while (i < len && s[i] != ',')
			i++;
		if (media_query_matches(s + st, i - st))
			return 1;
		i++;
	}
	return 0;
}

int br_media_matches(const char *query)
{
	return media_list_matches(query, s_len(query));
}

static unsigned int rule_hash32(const char *s, unsigned int len)
{
	unsigned int h = 2166136261u, i;

	for (i = 0; i < len; i++) {
		char c = s[i];

		if (c >= 'A' && c <= 'Z')
			c = (char)(c - 'A' + 'a');
		h ^= (unsigned char)c;
		h *= 16777619u;
	}
	return h;
}


/* Index a parsed rule by the most selective component of its rightmost
 * compound selector.  br_style_for() then only visits rules that can
 * possibly match a node instead of scanning every rule. */
static unsigned int sel_skip_group(const char *s, unsigned int i,
				   unsigned int len);
static unsigned int sel_ident(const char *s, unsigned int i, unsigned int len,
			      char *out, unsigned int cap, unsigned int *olen);

/* Bucket key of a rule whose key compound names an unknown tag: salted,
 * so `kbd` and `.kbd` file under different keys. */
static unsigned int rule_tag_hash(const char *name, unsigned int len)
{
	unsigned int h = rule_hash32(name, len) ^ 0x5bd1e995u;

	return h ? h : 1;
}

/* Bucket key of a rule filed under the attribute its key compound tests. */
static unsigned int rule_attr_hash(unsigned int attr_key)
{
	unsigned int h = attr_key ^ 0x27d4eb2du;

	return h ? h : 1;
}

/* The attribute name `[name...]` tests, read exactly as compound_match()
 * reads it; s points just past '['.  0 when there is none. */
static unsigned int sel_attr_key(const char *s, unsigned int len)
{
	unsigned int j = 0, k = 0;

	while (j < len && is_space(s[j]))
		j++;
	while (j < len && (is_ident(s[j]) || s[j] == ':') && k + 1 < 32) {
		j++;
		k++;
	}
	if (!k)
		return 0;
	return rule_hash32(s + j - k, k) | 1u;
}

static void rule_index_add(struct br_doc *d, unsigned int idx,
			   const char *key, unsigned int len)
{
	/* Unescaped names: Tailwind's ".md\:flex" must be filed under
	 * "md:flex", the class the element carries, not under "md". */
	char cname[96], iname[96];
	unsigned int i, clen = 0, ilen = 0;
	unsigned short *head;

	d->rules[idx].key_hash = 0;
	d->rules[idx].attr_key = 0;

	for (i = 0; i < len; i++) {
		if (key[i] == '\\') {
			i++;
			continue;
		}
		if (key[i] == '[' && !d->rules[idx].attr_key)
			d->rules[idx].attr_key = sel_attr_key(key + i + 1,
							     len - i - 1);
		if (key[i] == '(' || key[i] == '[') {
			/* :not(.x) / [href="a.b"] must not pick a bucket */
			i = sel_skip_group(key, i, len) - 1;
			continue;
		}
		if (key[i] == '.' || key[i] == '#') {
			char tmp[96];
			unsigned int n, e;

			e = sel_ident(key, i + 1, len, tmp, sizeof(tmp), &n);
			if (n && n + 1 < sizeof(tmp)) {
				if (key[i] == '#') {
					memcpy(iname, tmp, n);
					ilen = n;
				} else {
					memcpy(cname, tmp, n);
					clen = n;
				}
			}
			i = e - 1;
		}
	}
	if (ilen) {
		d->rules[idx].key_hash = rule_hash32(iname, ilen);
		head = &d->rule_bucket[d->rules[idx].key_hash % BR_RULE_HASH];
	} else if (clen) {
		d->rules[idx].key_hash = rule_hash32(cname, clen);
		head = &d->rule_bucket[d->rules[idx].key_hash % BR_RULE_HASH];
	} else if (len == 5 && ci_eq_n(key, ":root", 5))
		head = &d->rule_tag[BR_TAG_HTML];
	else if (len && is_ident(key[0])) {
		char name[32];
		unsigned int n, e, tag;

		/* The same name compound_match() compares. */
		e = sel_ident(key, 0, len, name, sizeof(name), &n);
		name[n < sizeof(name) ? n : sizeof(name) - 1] = '\0';
		tag = br_tag_from_name(name);
		if (tag != BR_TAG_UNKNOWN && tag < BR_TAG_MAX) {
			head = &d->rule_tag[tag];
		} else if (n + 1 < sizeof(name) && (e >= len ||
						      key[e] != '|')) {
			/* A custom element (or a tag with no constant, kbd):
			 * only an element with that raw name can match. */
			d->rules[idx].key_hash = rule_tag_hash(name, n);
			head = &d->rule_bucket[d->rules[idx].key_hash %
					       BR_RULE_HASH];
		} else {
			head = &d->rule_any;
		}
	} else {
		head = &d->rule_any;
	}
	if (head == &d->rule_any && d->rules[idx].attr_key) {
		/* `[data-x]`, `[role=button]`: only elements that carry the
		 * attribute visit this bucket (rule_collect). */
		d->rules[idx].key_hash = rule_attr_hash(d->rules[idx].attr_key);
		head = &d->rule_bucket[d->rules[idx].key_hash % BR_RULE_HASH];
	}
	d->rule_next[idx] = *head;
	*head = (unsigned short)idx;
}

#define SEL_PARTS 16

struct sel_part {
	unsigned short st, en;
	char comb;              /* combinator to the left: 0, ' ', '>', '+', '~' */
};

static unsigned int selector_specificity(const char *s, unsigned int len);
static int css_selector_supported(const char *s, unsigned int len);
static int sel_split(const char *s, unsigned int len, struct sel_part *p);
static void rule_anc_keys(struct br_rule *r, const char *sel,
			  const struct sel_part *p, int np);
static int sel_list_next(const char *s, unsigned int len, unsigned int *pos,
			 unsigned int *st, unsigned int *en);

static int css_collect_only;

/* Strip a trailing ::before/::after (or the legacy single-colon forms)
 * from a selector.  Returns 1/2 for before/after, 0 for none and -1 for a
 * selector with any other pseudo-element. */
static int css_pseudo_element(char *sel, unsigned int *len)
{
	static const struct {
		const char *s;
		unsigned char l, pe;
	} pe[] = {
		{ "::before", 8, 1 }, { "::after", 7, 2 },
		{ ":before", 7, 1 }, { ":after", 6, 2 },
	};
	unsigned int k, n = *len;

	for (k = 0; k < sizeof(pe) / sizeof(pe[0]); k++) {
		unsigned int l = pe[k].l;

		if (n >= l && ci_eq_n(sel + n - l, pe[k].s, l)) {
			if (pe[k].s[1] != ':' && n > l && sel[n - l - 1] == ':')
				continue;   /* matched the tail of "::x" */
			n -= l;
			if (!n || sel[n - 1] == ' ' || sel[n - 1] == '>' ||
			    sel[n - 1] == '+' || sel[n - 1] == '~')
				sel[n++] = '*';
			sel[n] = '\0';
			*len = n;
			return pe[k].pe;
		}
	}
	for (k = 0; k + 1 < n; k++)
		if (sel[k] == ':' && sel[k + 1] == ':')
			return -1;
	return 0;
}

/* Does a declaration block use or define a custom property whose value
 * depends on the element (defined by some non-root rule)?  Such rules are
 * re-expanded per element at cascade time. */
static unsigned char css_block_scope(struct br_doc *d, const char *s,
				     unsigned int len)
{
	unsigned char f = 0;
	unsigned int i, k;

	for (i = 0; i + 6 < len; i++) {
		unsigned int st, e, vi;

		if (!(s[i] == 'v' && ci_eq_n(s + i, "var(", 4)))
			continue;
		st = i + 4;
		while (st < len && is_space(s[st]))
			st++;
		e = st;
		while (e < len && s[e] != ',' && s[e] != ')' &&
		       !is_space(s[e]))
			e++;
		vi = css_var_find(d, s + st, e - st);
		if (vi < BR_MAX_VARS &&
		    (d->var_flags[vi] & (BR_VAR_SCOPED | BR_VAR_CONFLICT))) {
			f |= BR_RULE_USES_SCOPED;
			break;
		}
	}
	css_local_collect(s, len);
	for (k = 0; k < css_nlocal; k++) {
		unsigned int vi = css_var_find(d, css_local[k].name,
					       css_local[k].nlen);

		if (vi < BR_MAX_VARS &&
		    (d->var_flags[vi] & (BR_VAR_SCOPED | BR_VAR_CONFLICT)))
			f |= BR_RULE_DEFINES_SCOPED;
	}
	css_nlocal = 0;
	return f;
}

static void parse_css(struct br_doc *d, const char *s, unsigned int len)
{
	unsigned int i = 0;

	while (i < len && d->nrules < d->rule_cap) {
		unsigned int sstart, send, bstart, bend;
		struct br_decl decls[BR_DECLS];
		unsigned int nd, scope_off = 0;
		unsigned char scope_flags = 0;

		while (i < len && is_space(s[i]))
			i++;
		if (i + 1 < len && s[i] == '/' && s[i + 1] == '*') {
			i += 2;
			while (i + 1 < len && !(s[i] == '*' && s[i + 1] == '/'))
				i++;
			i += 2;
			continue;
		}
		if (i >= len || s[i] == '}')
			break;
		if (s[i] == '@') {
			if (i + 6 <= len && ci_eq_n(s + i, "@media", 6)) {
				unsigned int q = i + 6;

				while (q < len && s[q] != '{')
					q++;
				if (q < len &&
				    media_list_matches(s + i + 6,
						       q - (i + 6))) {
					unsigned int b = q + 1;
					unsigned int e = css_skip_nested(s, len, b);

					if (e > b)
						parse_css(d, s + b,
							  (e - 1) - b);
					i = e;
				} else {
					i = skip_at_rule(s, len, i);
				}
				continue;
			}
			if (i + 6 <= len && ci_eq_n(s + i, "@layer", 6) &&
			    (i + 6 == len || is_space(s[i + 6]) ||
			     s[i + 6] == '{' || s[i + 6] == ';')) {
				unsigned int q = i + 6, nst = q;

				while (q < len && s[q] != '{' && s[q] != ';')
					q++;
				if (q >= len) {
					i = len;
					continue;
				}
				if (s[q] == ';') {
					/* `@layer a, b;` only fixes the order. */
					unsigned int st = nst;
					char path[128];

					while (st < q) {
						unsigned int en = st;

						while (en < q && s[en] != ',')
							en++;
						if (en > st)
							css_layer_register(d, s + st,
									   en - st,
									   path,
									   sizeof(path));
						st = en + 1;
					}
					i = q + 1;
					continue;
				}
				{
					unsigned int b = q + 1;
					unsigned int e = css_skip_nested(s, len, b);
					unsigned char saved = css_cur_layer;
					char saved_name[128], path[128];
					unsigned char rank;

					memcpy(saved_name, css_layer_name,
					       sizeof(saved_name));
					rank = css_layer_register(d, s + nst, q - nst,
								  path,
								  sizeof(path));
					if (rank) {
						css_cur_layer = rank;
						memcpy(css_layer_name, path,
						       sizeof(css_layer_name));
					}
					if (e > b)
						parse_css(d, s + b, (e - 1) - b);
					css_cur_layer = saved;
					memcpy(css_layer_name, saved_name,
					       sizeof(css_layer_name));
					i = e;
				}
				continue;
			}
			if (i + 9 <= len && ci_eq_n(s + i, "@supports", 9)) {
				unsigned int q = i + 9;

				while (q < len && s[q] != '{' && s[q] != ';')
					q++;
				if (q < len && s[q] == '{' &&
				    supports_matches(s + i + 9, q - (i + 9))) {
					unsigned int b = q + 1;
					unsigned int e = css_skip_nested(s, len, b);

					if (e > b)
						parse_css(d, s + b, (e - 1) - b);
					i = e;
				} else {
					i = skip_at_rule(s, len, i);
				}
				continue;
			}
			i = skip_at_rule(s, len, i);
			continue;
		}
		sstart = i;
		while (i < len && s[i] != '{')
			i++;
		if (i >= len)
			break;
		send = i;
		i++;
		bstart = i;
		/* CSS nesting puts @media (and &-rules) inside a rule.  Scan
		 * to the matching close brace; stopping at the first '}' left
		 * the parser out of sync and dropped the rest of the sheet
		 * (nd-aktuell lost its desktop rules that way). */
		bend = css_block_end(s, len, i);
		i = bend < len ? bend + 1 : len;
		while (sstart < send && is_space(s[sstart]))
			sstart++;
		while (send > sstart && is_space(s[send - 1]))
			send--;
		if (sstart == send)
			continue;
		if (!css_dark_selector(s + sstart, send - sstart))
			css_collect_block(d, s + bstart, bend - bstart,
					  css_root_selector(s + sstart,
							    send - sstart));
		if (css_collect_only)
			continue;
		parse_decls(d, s + bstart, bend - bstart, decls, &nd);
		{
			unsigned char sc = bend - bstart <= 4000 ?
				css_block_scope(d, s + bstart, bend - bstart) :
				0;

			scope_flags = 0;
			scope_off = 0;
			if (bend - bstart <= 4000 &&
			    (sc || css_has_var(s + bstart,
					       bend - bstart))) {
				scope_off = store_raw(d, s + bstart,
						      bend - bstart,
						      bend - bstart);
				if (scope_off)
					scope_flags = sc;
			}
		}
		if (!nd && !(scope_flags & BR_RULE_DEFINES_SCOPED))
			continue;
		/* Split a comma-separated selector list into separate rules.
		 * A selector the engine cannot match is dropped; the others
		 * in the list still apply. */
		{
			const char *list = s + sstart;
			unsigned int ll = send - sstart, pos = 0, st, en;
			unsigned int doff = 0xFFFFFFFFu;

			if (d->ndecls + nd > d->decl_cap)
				continue;
			while (d->nrules < d->rule_cap &&
			       sel_list_next(list, ll, &pos, &st, &en)) {
				struct sel_part parts[SEL_PARTS];
				struct br_rule *r;
				char sel[160];
				unsigned int k, off;
				int np, pe;

				for (k = 0; k < sizeof(sel) - 1 && st + k < en;
				     k++)
					sel[k] = is_space(list[st + k]) ? ' ' :
						 list[st + k];
				if (st + k < en)
					continue;       /* too long */
				sel[k] = '\0';
				pe = css_pseudo_element(sel, &k);
				if (pe < 0 || !css_selector_supported(sel, k))
					continue;
				np = sel_split(sel, k, parts);
				off = store_attr(d, sel, k, 159);
				if (np <= 0 || !off)
					continue;
				r = &d->rules[d->nrules++];
				d->sel_flags |= sel_classify(sel, k);
				rule_anc_keys(r, sel, parts, np);
				r->sel_off = off;
				r->key_off = store_attr(d, sel + parts[np - 1].st,
							parts[np - 1].en -
							parts[np - 1].st, 159);
				r->spec = (unsigned short)selector_specificity(sel, k);
				r->single = np == 1;
				r->pe = (unsigned char)pe;
				r->layer = css_cur_layer;
				r->var_scope = scope_flags;
				r->raw_off = scope_off;
				r->raw_len = (unsigned short)(bend - bstart);
				if (pe)
					d->npe_rules++;
				r->nd = (unsigned char)nd;
				/* The selector list's rules share one copy. */
				if (doff == 0xFFFFFFFFu) {
					doff = d->ndecls;
					for (k = 0; k < nd; k++)
						d->decls[doff + k] = decls[k];
					d->ndecls += nd;
				}
				r->d_off = doff;
				r->pe_content = 0;
				if (pe) {
					r->pe_content = (unsigned char)
						((scope_flags &
						  BR_RULE_USES_SCOPED) != 0);
					for (k = 0; k < nd; k++)
						if (decls[k].prop ==
						    PROP_CONTENT)
							r->pe_content = 1;
				}
				rule_index_add(d, d->nrules - 1,
					       attr_ptr(d, r->key_off),
					       s_len(attr_ptr(d, r->key_off)));
			}
		}
	}
}

/* Sites often set html { font-size: 62.5% } and then size everything in
 * rem.  Detect that root size before parsing the sheet so a rem resolves to
 * the same pixels a real browser would use. */
static void detect_root_font(const char *s, unsigned int len)
{
	unsigned int i;

	for (i = 0; i + 4 < len; i++) {
		unsigned int j, end, body, sel, q, h;
		int v = 0, digits = 0, pct = 0, px = 0, frac = 0;
		int exact;

		if (!(s[i] == 'h' && s[i + 1] == 't' && s[i + 2] == 'm' &&
		      s[i + 3] == 'l'))
			continue;
		h = i + 4;
		while (h < len && is_space(s[h]))
			h++;
		if (h < len && s[h] != '{' && s[h] != ',' &&
		    s[h] != '.' && s[h] != ':' && s[h] != '[')
			continue;
		sel = i;
		while (sel && s[sel - 1] != '}' && s[sel - 1] != '{' &&
		       s[sel - 1] != ';' && s[sel - 1] != ',')
			sel--;
		q = sel;
		while (q < i && is_space(s[q]))
			q++;
		exact = (q == i);
		if (!exact && h < len && s[h] != ',' && s[h] != '.')
			continue;
		j = h;
		if (j >= len || s[j] != '{')
			continue;
		while (j < len && s[j] != '{')
			j++;
		if (j >= len)
			break;
		end = j + 1;
		body = end;
		while (end < len && s[end] != '}')
			end++;
		for (; j + 9 < end; j++) {
			if (!(s[j] == 'f' && s[j + 1] == 'o' && s[j + 2] == 'n' &&
			      s[j + 3] == 't' && s[j + 4] == '-' &&
			      s[j + 5] == 's' && s[j + 6] == 'i' &&
			      s[j + 7] == 'z' && s[j + 8] == 'e'))
				continue;
			j += 9;
			while (j < end && s[j] != ':')
				j++;
			if (j >= end)
				break;
			j++;
			while (j < end && is_space(s[j]))
				j++;
			while (j < end && s[j] >= '0' && s[j] <= '9') {
				v = v * 10 + (s[j] - '0');
				digits = 1;
				j++;
			}
			if (j < end && s[j] == '.') {
				j++;
				while (j < end && s[j] >= '0' && s[j] <= '9') {
					v = v * 10 + (s[j] - '0');
					frac++;
					j++;
				}
			}
			while (frac < 2) {
				v *= 10;
				frac++;
			}
			while (frac > 2) {
				v /= 10;
				frac--;
			}
			if (!digits)
				break;
			if (j < end && s[j] == '%')
				pct = 1;
			else if (j + 1 < end && s[j] == 'p' && s[j + 1] == 'x')
				px = 1;
			if (pct)
				v = (v * 16 + 5000) / 10000;
			else if (px)
				v /= 100;
			else
				v = v * 16 / 100;
			if (exact && v >= 8 && v <= 24)
				root_font_px = v;
			if (exact)
				return;
		}
		/* html { font: 10px/1 Verdana } also sets the root size. */
		for (j = body; j + 5 <= end; j++) {
			unsigned int p, ts, te;

			if (!ci_eq_n(s + j, "font:", 5))
				continue;
			p = j + 5;
			while (next_token(s, end, &p, &ts, &te)) {
				int fv = parse_font_px(s + ts, te - ts);

				if (fv >= 8 && fv <= 24) {
					if (exact)
						root_font_px = fv;
					break;
				}
			}
			if (exact)
				return;
			break;
		}
	}
}

void br_parse_css_text(struct br_doc *d, const char *css, unsigned int len)
{
	scan_font_faces(css, len);
	detect_root_font(css, len);
	css_collect_only = 1;
	parse_css(d, css, len);
	css_collect_only = 0;
	parse_css(d, css, len);
}

void br_parse_inline_css(struct br_doc *d)
{
	if (d->inline_css_len) {
		scan_font_faces(css_store, d->inline_css_len);
		detect_root_font(css_store, d->inline_css_len);
		css_collect_only = 1;
		parse_css(d, css_store, d->inline_css_len);
		css_collect_only = 0;
		parse_css(d, css_store, d->inline_css_len);
	}
	d->inline_css_len = 0;
}

void br_reset_styles(struct br_doc *d)
{
	unsigned int i;

	d->ndirty = 0;
	d->dirty_all = 0;
	for (i = 0; i < d->nnode; i++) {
		d->nodes[i].style_valid = 0;
		d->nodes[i].pe_state = 0;
	}
}

/* Does a raw declaration block contain var(--name ...)? */
static int css_block_uses_var(const char *s, unsigned int len,
			      const char *name, unsigned int nlen)
{
	unsigned int i;

	for (i = 0; i + 4 < len; i++) {
		unsigned int p;

		if (!ci_eq_n(s + i, "var(", 4))
			continue;
		p = i + 4;
		while (p < len && is_space(s[p]))
			p++;
		if (p + nlen <= len &&
		    !memcmp(s + p, name, nlen)) {
			p += nlen;
			if (p >= len || s[p] == ',' || s[p] == ')' ||
			    is_space(s[p]))
				return 1;
		}
	}
	return 0;
}

/* Re-expand every stored rule block that references a custom property just
 * changed on the root inline style.  Declarations are rewritten in place
 * when the new expansion still fits the old slice (the common case; e.g.
 * border-radius keeps one declaration), otherwise a new slice is appended. */
static void css_refresh_rules_for_var(struct br_doc *d, const char *name,
				      unsigned int nlen)
{
	unsigned int i;

	if (!d || !d->rules || !d->decls)
		return;
	for (i = 0; i < d->nrules; i++) {
		struct br_rule *r = &d->rules[i];
		const char *raw;
		struct br_decl tmp[BR_DECLS];
		unsigned int nd = 0, k;
		int save_env;
		unsigned int save_nlocal;

		if (!r->raw_off || !r->raw_len)
			continue;
		raw = attr_ptr(d, r->raw_off);
		if (!css_block_uses_var(raw, r->raw_len, name, nlen))
			continue;
		save_env = css_env_active;
		save_nlocal = css_nlocal;
		css_env_active = 0;
		css_nlocal = 0;
		parse_decls(d, raw, r->raw_len, tmp, &nd);
		css_env_active = save_env;
		css_nlocal = save_nlocal;
		if (!nd)
			continue;
		if (nd <= r->nd && r->d_off + r->nd <= d->ndecls) {
			for (k = 0; k < nd; k++)
				d->decls[r->d_off + k] = tmp[k];
			r->nd = (unsigned char)nd;
		} else if (d->ndecls + nd <= d->decl_cap) {
			unsigned int off = d->ndecls;

			for (k = 0; k < nd; k++)
				d->decls[off + k] = tmp[k];
			d->ndecls += nd;
			r->d_off = off;
			r->nd = (unsigned char)nd;
		}
	}
}

/* Parse the custom properties of a root/body inline style and refresh the
 * affected rules.  Called from style.setProperty/cssText/setAttribute. */
void br_runtime_style_changed(struct br_doc *d, unsigned int node)
{
	const char *s;
	unsigned int len, i = 0;
	int changed = 0;

	if (!d || node >= d->nnode || d->nodes[node].type != BR_NODE_ELEM)
		return;
	if (d->nodes[node].tag != BR_TAG_HTML &&
	    d->nodes[node].tag != BR_TAG_BODY)
		return;
	s = br_find_attr(d, node, "style");
	if (!s || !s[0])
		return;
	len = s_len(s);
	while (i < len) {
		unsigned int ps, pe, vs, ve, vi;

		while (i < len && (is_space(s[i]) || s[i] == ';'))
			i++;
		ps = i;
		while (i < len && s[i] != ':' && s[i] != ';')
			i++;
		pe = i;
		if (i >= len || s[i] != ':') {
			if (i < len)
				i++;
			continue;
		}
		i++;
		vs = i;
		i = css_value_end(s, len, i);
		ve = i;
		if (i < len)
			i++;
		while (ps < pe && is_space(s[ps]))
			ps++;
		while (pe > ps && is_space(s[pe - 1]))
			pe--;
		while (vs < ve && is_space(s[vs]))
			vs++;
		while (ve > vs && is_space(s[ve - 1]))
			ve--;
		if (ve - vs >= 10 &&
		    ci_eq_n(s + ve - 10, "!important", 10)) {
			ve -= 10;
			while (ve > vs && is_space(s[ve - 1]))
				ve--;
		}
		if (pe - ps < 3 || s[ps] != '-' || s[ps + 1] != '-' ||
		    ve <= vs)
			continue;
		vi = css_var_find(d, s + ps, pe - ps);
		if (vi < BR_MAX_VARS) {
			const char *old = attr_ptr(d, d->var_val[vi]);
			unsigned int vl = ve - vs;

			if (old && s_len(old) == vl &&
			    !memcmp(old, s + vs, vl))
				continue;
		}
		css_var_set(d, s + ps, pe - ps, s + vs, ve - vs, 1);
		css_refresh_rules_for_var(d, s + ps, pe - ps);
		changed = 1;
	}
	if (changed)
		br_reset_styles(d);
}

/* ---- selector matching ---- */

static int class_has(struct br_doc *d, unsigned int node, const char *cls,
		     unsigned int clen)
{
	const char *s = attr_ptr(d, d->nodes[node].class_off);
	unsigned int i = 0;

	while (s[i]) {
		unsigned int st, n;

		while (s[i] && is_space(s[i]))
			i++;
		st = i;
		while (s[i] && !is_space(s[i]))
			i++;
		n = i - st;
		if (n == clen && ci_eq_n(s + st, cls, n))
			return 1;
	}
	return 0;
}

static int id_eq(struct br_doc *d, unsigned int node, const char *id,
		 unsigned int len)
{
	const char *s = attr_ptr(d, d->nodes[node].id_off);
	unsigned int i;

	for (i = 0; i < len; i++)
		if (s[i] != id[i])
			return 0;
	return s[len] == '\0';
}


static int attr_is(const char *name, unsigned int nlen, const char *lit)
{
	unsigned int n = 0;

	while (lit[n])
		n++;
	return n == nlen && ci_eq_n(name, lit, nlen);
}

static int attr_present(struct br_doc *d, unsigned int node,
			const char *name, unsigned int nlen)
{
	struct br_node *n = &d->nodes[node];

	/* Called for every absent attribute a selector tests: pick the
	 * candidate by length before comparing names. */
#define AP(lit, expr) \
	do { if (ci_eq_n(name, lit, nlen)) return (expr); } while (0)
	switch (nlen) {
	case 2:
		AP("id", attr_ptr(d, n->id_off)[0] != 0);
		break;
	case 3:
		AP("src", attr_ptr(d, n->src_off)[0] != 0);
		AP("alt", attr_ptr(d, n->alt_off)[0] != 0);
		AP("rel", attr_ptr(d, n->rel_off)[0] != 0);
		break;
	case 4:
		AP("open", (n->attr_flags & BR_ATTR_OPEN) != 0);
		AP("href", attr_ptr(d, n->href_off)[0] != 0);
		break;
	case 5:
		AP("inert", (n->attr_flags & BR_ATTR_INERT) != 0);
		AP("class", attr_ptr(d, n->class_off)[0] != 0);
		break;
	case 6:
		AP("hidden", (n->flags & BR_NODE_HIDDEN) != 0);
		break;
	case 7:
		AP("is-open", (n->attr_flags & BR_ATTR_IS_OPEN) != 0);
		break;
	case 8:
		AP("disabled", (n->attr_flags & BR_ATTR_DISABLED) != 0);
		break;
	case 20:
		AP("data-collapse-target",
		   (n->attr_flags & BR_ATTR_COLLAPSE_TARGET) != 0);
		break;
	case 21:
		AP("data-collapse-trigger",
		   (n->attr_flags & BR_ATTR_COLLAPSE_TRIGGER) != 0);
		break;
	}
#undef AP
	return 0;
}

/* ---- Selector engine ----
 *
 * One matcher serves the cascade (rule_try), querySelector(All) and
 * Element.matches.  A compound is an optional type/universal selector
 * followed by .class, #id, [attr], [attr op value i] and :pseudo-class
 * tokens; a complex selector joins compounds with descendant, '>', '+' and
 * '~' combinators and is matched right to left with backtracking.
 *
 * Supported pseudo-classes: :root, :link/:any-link, :first/last/only-child,
 * :first/last/only-of-type, :nth-child/:nth-last-child/:nth-of-type/
 * :nth-last-of-type (an+b, odd, even), :empty, :checked, :disabled,
 * :enabled, :required, :optional, :not/:is/:where/:matches/-webkit-any
 * with selector lists, and :has (descendant, '>', '+' and '~' relative
 * selectors).  User-state pseudo-classes (:hover, :focus, ...) never match
 * and pseudo-elements never match an element; the cascade strips
 * ::before/::after before it gets here. */

static int sel_match(struct br_doc *d, unsigned int node, const char *s,
		     unsigned int len);

/* i is at '(' or '['; returns the index just past the matching close. */
static unsigned int sel_skip_group(const char *s, unsigned int i,
				   unsigned int len)
{
	char open = s[i], close = open == '(' ? ')' : ']', quote = 0;
	int depth = 0;

	for (; i < len; i++) {
		char c = s[i];

		if (quote) {
			if (c == '\\')
				i++;
			else if (c == quote)
				quote = 0;
			continue;
		}
		if (c == '\\')
			i++;
		else if (c == '"' || c == '\'')
			quote = c;
		else if (c == open)
			depth++;
		else if (c == close && --depth == 0)
			return i + 1;
	}
	return len;
}

/* Identifier with CSS backslash escapes (Tailwind's `md\:flex`). */
static unsigned int sel_ident(const char *s, unsigned int i, unsigned int len,
			      char *out, unsigned int cap, unsigned int *olen)
{
	unsigned int n = 0;

	while (i < len) {
		char c = s[i];

		if (c == '\\' && i + 1 < len) {
			c = s[i + 1];
			i += 2;
		} else if (is_ident(c) || (unsigned char)c >= 0x80) {
			i++;
		} else {
			break;
		}
		if (n + 1 < cap)
			out[n++] = c;
	}
	out[n] = '\0';
	*olen = n;
	return i;
}

/* Next top-level item of a comma-separated selector list. */
static int sel_list_next(const char *s, unsigned int len, unsigned int *pos,
			 unsigned int *st, unsigned int *en)
{
	unsigned int i = *pos;

	while (i < len && (is_space(s[i]) || s[i] == ','))
		i++;
	if (i >= len)
		return 0;
	*st = i;
	while (i < len && s[i] != ',') {
		if (s[i] == '(' || s[i] == '[')
			i = sel_skip_group(s, i, len);
		else if (s[i] == '\\' && i + 1 < len)
			i += 2;
		else if (s[i] == '"' || s[i] == '\'') {
			char q = s[i++];

			while (i < len && s[i] != q)
				i++;
			i++;
		} else
			i++;
	}
	if (i > len)
		i = len;
	*en = i;
	while (*en > *st && is_space(s[*en - 1]))
		(*en)--;
	*pos = i;
	return 1;
}

static int sel_list_match(struct br_doc *d, unsigned int node, const char *s,
			  unsigned int len)
{
	unsigned int pos = 0, st, en;

	while (sel_list_next(s, len, &pos, &st, &en))
		if (sel_match(d, node, s + st, en - st))
			return 1;
	return 0;
}

static int sel_same_type(struct br_doc *d, unsigned int a, unsigned int b)
{
	if (d->nodes[a].tag != d->nodes[b].tag)
		return 0;
	if (d->nodes[a].tag != BR_TAG_UNKNOWN)
		return 1;
	return same_string(attr_ptr(d, d->nodes[a].name_off),
			   attr_ptr(d, d->nodes[b].name_off));
}

static unsigned int sel_prev_elem(struct br_doc *d, unsigned int node)
{
	unsigned int c, prev = 0;

	for (c = d->nodes[d->nodes[node].parent].first; c && c != node;
	     c = d->nodes[c].next)
		if (d->nodes[c].type == BR_NODE_ELEM)
			prev = c;
	return c == node ? prev : 0;
}

static unsigned int sel_next_elem(struct br_doc *d, unsigned int node)
{
	unsigned int c;

	for (c = d->nodes[node].next; c; c = d->nodes[c].next)
		if (d->nodes[c].type == BR_NODE_ELEM)
			return c;
	return 0;
}

/* 1-based position among the element siblings (of the same type), counted
 * from the start or, with from_end, from the end. */
static int sel_sibling_pos(struct br_doc *d, unsigned int node, int of_type,
			   int from_end)
{
	unsigned int c;
	int pos = 0, total = 0;

	for (c = d->nodes[d->nodes[node].parent].first; c;
	     c = d->nodes[c].next) {
		if (d->nodes[c].type != BR_NODE_ELEM)
			continue;
		if (of_type && !sel_same_type(d, c, node))
			continue;
		total++;
		if (c == node)
			pos = total;
	}
	if (!pos)
		return 0;
	return from_end ? total - pos + 1 : pos;
}

/* an+b, odd, even.  "of S" is not supported (returns 0). */
static int sel_nth_parse(const char *s, unsigned int len, int *a, int *b)
{
	unsigned int i = 0;
	int sign = 1, num = 0, digits = 0;

	while (len && is_space(s[len - 1]))
		len--;
	while (i < len && is_space(s[i]))
		i++;
	if (len - i == 3 && ci_eq_n(s + i, "odd", 3)) {
		*a = 2;
		*b = 1;
		return 1;
	}
	if (len - i == 4 && ci_eq_n(s + i, "even", 4)) {
		*a = 2;
		*b = 0;
		return 1;
	}
	if (i < len && (s[i] == '+' || s[i] == '-'))
		sign = s[i++] == '-' ? -1 : 1;
	while (i < len && s[i] >= '0' && s[i] <= '9') {
		num = num * 10 + (s[i++] - '0');
		digits = 1;
	}
	if (i < len && (s[i] == 'n' || s[i] == 'N')) {
		*a = sign * (digits ? num : 1);
		*b = 0;
		i++;
		while (i < len && is_space(s[i]))
			i++;
		if (i < len && (s[i] == '+' || s[i] == '-')) {
			int bs = s[i++] == '-' ? -1 : 1, bv = 0, bd = 0;

			while (i < len && is_space(s[i]))
				i++;
			while (i < len && s[i] >= '0' && s[i] <= '9') {
				bv = bv * 10 + (s[i++] - '0');
				bd = 1;
			}
			if (!bd)
				return 0;
			*b = bs * bv;
		}
	} else {
		if (!digits)
			return 0;
		*a = 0;
		*b = sign * num;
	}
	return i == len;
}

static int sel_nth_ok(int a, int b, int pos)
{
	if (pos <= 0)
		return 0;
	if (!a)
		return pos == b;
	return (pos - b) / a >= 0 && (pos - b) % a == 0;
}

static int sel_attr_test(struct br_doc *d, unsigned int node,
			 const char *name, int op, const char *want,
			 unsigned int wl, int icase)
{
	const char *have = br_find_attr(d, node, name);
	unsigned int n, i;

	if (!have) {
		/* Boolean attributes the parser keeps as flags. */
		if (!attr_present(d, node, name, text_len(name)))
			return 0;
		have = "";
	}
	if (!op)
		return 1;
	n = text_len(have);
#define SEL_EQ(p, q, l) (icase ? ci_eq_n((p), (q), (l)) : same_string_n((p), (q), (l)))
	switch (op) {
	case '=':
		return n == wl && SEL_EQ(have, want, wl);
	case '^':
		return wl && n >= wl && SEL_EQ(have, want, wl);
	case '$':
		return wl && n >= wl && SEL_EQ(have + n - wl, want, wl);
	case '*':
		if (!wl)
			return 0;
		for (i = 0; i + wl <= n; i++)
			if (SEL_EQ(have + i, want, wl))
				return 1;
		return 0;
	case '|':
		return n >= wl && SEL_EQ(have, want, wl) &&
		       (n == wl || have[wl] == '-');
	case '~':
		if (!wl)
			return 0;
		for (i = 0; i < n; ) {
			unsigned int st;

			while (i < n && is_space(have[i]))
				i++;
			st = i;
			while (i < n && !is_space(have[i]))
				i++;
			if (i - st == wl && SEL_EQ(have + st, want, wl))
				return 1;
		}
		return 0;
	}
#undef SEL_EQ
	return 0;
}

static int sel_empty(struct br_doc *d, unsigned int node)
{
	unsigned int c;

	for (c = d->nodes[node].first; c; c = d->nodes[c].next) {
		if (d->nodes[c].type == BR_NODE_ELEM)
			return 0;
		if (d->nodes[c].type == BR_NODE_TEXT && d->nodes[c].text_len)
			return 0;
	}
	return 1;
}

static int sel_has_desc(struct br_doc *d, unsigned int node, const char *s,
			unsigned int len)
{
	unsigned int c;

	for (c = d->nodes[node].first; c; c = d->nodes[c].next) {
		if (d->nodes[c].type != BR_NODE_ELEM)
			continue;
		if (sel_match(d, c, s, len) || sel_has_desc(d, c, s, len))
			return 1;
	}
	return 0;
}

/* :has() with an optional leading relative combinator per list item. */
static int sel_has(struct br_doc *d, unsigned int node, const char *s,
		   unsigned int len)
{
	unsigned int pos = 0, st, en, c;

	while (sel_list_next(s, len, &pos, &st, &en)) {
		char comb = s[st];

		if (comb == '>' || comb == '+' || comb == '~') {
			st++;
			while (st < en && is_space(s[st]))
				st++;
		} else {
			comb = ' ';
		}
		if (st >= en)
			continue;
		if (comb == '>') {
			for (c = d->nodes[node].first; c; c = d->nodes[c].next)
				if (d->nodes[c].type == BR_NODE_ELEM &&
				    sel_match(d, c, s + st, en - st))
					return 1;
		} else if (comb == '+') {
			c = sel_next_elem(d, node);
			if (c && sel_match(d, c, s + st, en - st))
				return 1;
		} else if (comb == '~') {
			for (c = sel_next_elem(d, node); c;
			     c = sel_next_elem(d, c))
				if (sel_match(d, c, s + st, en - st))
					return 1;
		} else if (sel_has_desc(d, node, s + st, en - st)) {
			return 1;
		}
	}
	return 0;
}

static int sel_name_is(const char *name, unsigned int nl, const char *lit)
{
	return text_len(lit) == nl && ci_eq_n(name, lit, nl);
}

/* Pseudo-class names the engine models; anything else never matches and
 * makes a top-level rule unsupported (see css_selector_supported()). */
static int sel_pseudo_known(const char *name, unsigned int nl, int fn)
{
	static const char *const plain[] = {
		"root", "link", "any-link", "visited", "first-child",
		"last-child", "only-child", "first-of-type", "last-of-type",
		"only-of-type", "empty", "checked", "disabled", "enabled",
		"required", "optional",
	};
	static const char *const func[] = {
		"not", "is", "where", "matches", "-webkit-any", "has",
		"nth-child", "nth-last-child", "nth-of-type",
		"nth-last-of-type",
	};
	unsigned int k;

	if (fn) {
		for (k = 0; k < sizeof(func) / sizeof(func[0]); k++)
			if (sel_name_is(name, nl, func[k]))
				return 1;
		return 0;
	}
	for (k = 0; k < sizeof(plain) / sizeof(plain[0]); k++)
		if (sel_name_is(name, nl, plain[k]))
			return 1;
	return 0;
}

static int sel_form_control(struct br_doc *d, unsigned int node)
{
	unsigned int t = d->nodes[node].tag;

	return t == BR_TAG_INPUT || t == BR_TAG_BUTTON ||
	       t == BR_TAG_SELECT || t == BR_TAG_TEXTAREA ||
	       t == BR_TAG_OPTION;
}

static int sel_pseudo(struct br_doc *d, unsigned int node, const char *name,
		      unsigned int nl, const char *arg, unsigned int al,
		      int fn)
{
	struct br_node *n = &d->nodes[node];
	int a, b;

	if (fn) {
		if (sel_name_is(name, nl, "not"))
			return !sel_list_match(d, node, arg, al);
		if (sel_name_is(name, nl, "is") ||
		    sel_name_is(name, nl, "where") ||
		    sel_name_is(name, nl, "matches") ||
		    sel_name_is(name, nl, "-webkit-any"))
			return sel_list_match(d, node, arg, al);
		if (sel_name_is(name, nl, "has"))
			return sel_has(d, node, arg, al);
		if (!sel_nth_parse(arg, al, &a, &b))
			return 0;
		if (sel_name_is(name, nl, "nth-child"))
			return sel_nth_ok(a, b, sel_sibling_pos(d, node, 0, 0));
		if (sel_name_is(name, nl, "nth-last-child"))
			return sel_nth_ok(a, b, sel_sibling_pos(d, node, 0, 1));
		if (sel_name_is(name, nl, "nth-of-type"))
			return sel_nth_ok(a, b, sel_sibling_pos(d, node, 1, 0));
		if (sel_name_is(name, nl, "nth-last-of-type"))
			return sel_nth_ok(a, b, sel_sibling_pos(d, node, 1, 1));
		return 0;
	}
	if (sel_name_is(name, nl, "root"))
		return n->tag == BR_TAG_HTML;
	if (sel_name_is(name, nl, "link") || sel_name_is(name, nl, "any-link"))
		/* No history state: every link is unvisited. */
		return n->tag == BR_TAG_A && n->href_off;
	if (sel_name_is(name, nl, "first-child"))
		return sel_sibling_pos(d, node, 0, 0) == 1;
	if (sel_name_is(name, nl, "last-child"))
		return sel_sibling_pos(d, node, 0, 1) == 1;
	if (sel_name_is(name, nl, "only-child"))
		return sel_sibling_pos(d, node, 0, 0) == 1 &&
		       sel_sibling_pos(d, node, 0, 1) == 1;
	if (sel_name_is(name, nl, "first-of-type"))
		return sel_sibling_pos(d, node, 1, 0) == 1;
	if (sel_name_is(name, nl, "last-of-type"))
		return sel_sibling_pos(d, node, 1, 1) == 1;
	if (sel_name_is(name, nl, "only-of-type"))
		return sel_sibling_pos(d, node, 1, 0) == 1 &&
		       sel_sibling_pos(d, node, 1, 1) == 1;
	if (sel_name_is(name, nl, "empty"))
		return sel_empty(d, node);
	if (sel_name_is(name, nl, "checked"))
		return br_find_attr(d, node, "checked") != 0 ||
		       (n->tag == BR_TAG_OPTION &&
			br_find_attr(d, node, "selected") != 0);
	if (sel_name_is(name, nl, "disabled"))
		return sel_form_control(d, node) &&
		       (n->attr_flags & BR_ATTR_DISABLED);
	if (sel_name_is(name, nl, "enabled"))
		return sel_form_control(d, node) &&
		       !(n->attr_flags & BR_ATTR_DISABLED);
	if (sel_name_is(name, nl, "required"))
		return sel_form_control(d, node) &&
		       br_find_attr(d, node, "required") != 0;
	if (sel_name_is(name, nl, "optional"))
		return sel_form_control(d, node) &&
		       !br_find_attr(d, node, "required");
	return 0;
}

static int compound_match(struct br_doc *d, unsigned int node, const char *s,
			  unsigned int len)
{
	char buf[64];
	unsigned int i = 0, bl;

	if (d->nodes[node].type != BR_NODE_ELEM)
		return 0;
	if (i < len && s[i] == '*') {
		i++;
	} else if (i < len && (is_ident(s[i]) || s[i] == '\\')) {
		unsigned int tag;

		i = sel_ident(s, i, len, buf, 32, &bl);
		tag = d->nodes[node].tag;
		if (!tag_hash_ready)
			tag_hash_build();
		if (tag != BR_TAG_UNKNOWN && tag < BR_TAG_MAX &&
		    tag_name_of[tag]) {
			/* Tag names are unique: the selector names this
			 * element's tag or another one. */
			const char *tn = tag_name_of[tag];

			if (!ci_eq_n(tn, buf, bl) || tn[bl] != '\0')
				return 0;
		} else {
			const char *raw = attr_ptr(d,
						   d->nodes[node].name_off);

			if (tag != BR_TAG_UNKNOWN ||
			    !ci_eq_n(raw, buf, bl) || raw[bl] != '\0' ||
			    br_tag_from_name(buf) != BR_TAG_UNKNOWN)
				return 0;
		}
	}
	if (i >= len)
		return i > 0;
	while (i < len) {
		char c = s[i];

		if (c == '.' || c == '#') {
			i = sel_ident(s, i + 1, len, buf, sizeof(buf), &bl);
			if (!bl)
				return 0;
			if (c == '.' ? !class_has(d, node, buf, bl) :
			    !id_eq(d, node, buf, bl))
				return 0;
		} else if (c == '[') {
			unsigned int e = sel_skip_group(s, i, len), j = i + 1;
			unsigned int vs = 0, vl = 0, k;
			char name[32];
			int op = 0, icase = 0;

			while (j < e && is_space(s[j]))
				j++;
			k = 0;
			while (j < e && (is_ident(s[j]) || s[j] == ':') &&
			       k + 1 < sizeof(name)) {
				char ch = s[j++];

				name[k++] = (ch >= 'A' && ch <= 'Z') ?
					(char)(ch + 32) : ch;
			}
			name[k] = '\0';
			if (!k)
				return 0;
			while (j < e && is_space(s[j]))
				j++;
			if (j < e && s[j] == '=') {
				op = '=';
				j++;
			} else if (j + 1 < e && s[j + 1] == '=' &&
				   (s[j] == '~' || s[j] == '|' ||
				    s[j] == '^' || s[j] == '$' || s[j] == '*')) {
				op = s[j];
				j += 2;
			}
			if (op) {
				while (j < e && is_space(s[j]))
					j++;
				if (j < e && (s[j] == '"' || s[j] == '\'')) {
					char q = s[j++];

					vs = j;
					while (j < e && s[j] != q)
						j++;
					vl = j - vs;
					j++;
				} else {
					vs = j;
					while (j < e && s[j] != ']' &&
					       !is_space(s[j]))
						j++;
					vl = j - vs;
				}
				while (j < e && is_space(s[j]))
					j++;
				if (j < e && (s[j] == 'i' || s[j] == 'I'))
					icase = 1;
			}
			if (!sel_attr_test(d, node, name, op, s + vs, vl,
					   icase))
				return 0;
			i = e;
		} else if (c == ':') {
			unsigned int st, nl, as = 0, al = 0;
			int fn = 0;

			if (i + 1 < len && s[i + 1] == ':')
				return 0;       /* pseudo-element */
			st = ++i;
			while (i < len && is_ident(s[i]))
				i++;
			nl = i - st;
			if (i < len && s[i] == '(') {
				unsigned int e = sel_skip_group(s, i, len);

				fn = 1;
				as = i + 1;
				al = e > as ? e - as - 1 : 0;
				i = e;
			}
			if (!sel_pseudo(d, node, s + st, nl, s + as, al, fn))
				return 0;
		} else {
			return 0;
		}
	}
	return 1;
}

/* Split a complex selector into compounds; returns the count or -1. */
static int sel_split(const char *s, unsigned int len, struct sel_part *p)
{
	unsigned int i = 0;
	int n = 0;
	char comb = 0;

	while (i < len && is_space(s[i]))
		i++;
	while (i < len) {
		unsigned int st = i;

		while (i < len && !is_space(s[i]) && s[i] != '>' &&
		       s[i] != '+' && s[i] != '~') {
			if (s[i] == '(' || s[i] == '[')
				i = sel_skip_group(s, i, len);
			else if (s[i] == '\\' && i + 1 < len)
				i += 2;
			else
				i++;
		}
		if (i == st || n == SEL_PARTS)
			return -1;
		p[n].st = (unsigned short)st;
		p[n].en = (unsigned short)(i > len ? len : i);
		p[n].comb = comb;
		n++;
		comb = 0;
		while (i < len && is_space(s[i])) {
			comb = ' ';
			i++;
		}
		if (i < len && (s[i] == '>' || s[i] == '+' || s[i] == '~')) {
			comb = s[i++];
			while (i < len && is_space(s[i]))
				i++;
			if (i >= len)
				return -1;
		}
	}
	return n;
}

/* parts[k] matched at node; check parts[0..k-1] through its combinator. */
/* The parent for combinator matching, or -1 at the top.  Index 0 is a real
 * parent when the page starts with <html> (node 0 is that element; see
 * br_parse), so `[data-theme=light] .x` and `html > body` can match it. */
static int sel_parent(struct br_doc *d, unsigned int node)
{
	unsigned int p = d->nodes[node].parent;

	if (p)
		return (int)p;
	if (node != 0 && d->nodes[0].type == BR_NODE_ELEM &&
	    d->nodes[0].tag == BR_TAG_HTML &&
	    !(d->nodes[node].flags & BR_NODE_DETACHED))
		return 0;
	return -1;
}

/* Match compounds p[0..k-1] leftwards from node, which matched p[k].
 * Returns 1 on a match, 0 when this candidate fails and -1 when the match
 * fails completely: a descendant combinator walked to the root without a
 * match.  Every candidate an outer loop would try next is an ancestor of
 * this one or a sibling sharing its ancestors, so it would fail the same
 * way (WebKit's SelectorFailsCompletely).  `.a .b .c` used to rescan the
 * ancestor chain once per ancestor matching .b. */
static int sel_walk(struct br_doc *d, unsigned int node, const char *s,
		    const struct sel_part *p, int k)
{
	unsigned int c, pl;
	const char *ps;
	int r;

	if (k == 0)
		return 1;
	ps = s + p[k - 1].st;
	pl = p[k - 1].en - p[k - 1].st;
	switch (p[k].comb) {
	case '>': {
		int pc = sel_parent(d, node);

		if (pc < 0)
			return -1;
		if (!compound_match(d, (unsigned int)pc, ps, pl))
			return 0;
		return sel_walk(d, (unsigned int)pc, s, p, k - 1);
	}
	case '+':
		c = sel_prev_elem(d, node);
		if (!c || !compound_match(d, c, ps, pl))
			return 0;
		return sel_walk(d, c, s, p, k - 1);
	case '~':
		for (c = sel_prev_elem(d, node); c; c = sel_prev_elem(d, c))
			if (compound_match(d, c, ps, pl)) {
				r = sel_walk(d, c, s, p, k - 1);
				if (r)
					return r;
			}
		return 0;
	default: {
		int pc;

		for (pc = sel_parent(d, node); pc >= 0;
		     pc = sel_parent(d, (unsigned int)pc))
			if (compound_match(d, (unsigned int)pc, ps, pl)) {
				r = sel_walk(d, (unsigned int)pc, s, p, k - 1);
				if (r)
					return r;
			}
		return -1;
	}
	}
}

static int sel_from(struct br_doc *d, unsigned int node, const char *s,
		    const struct sel_part *p, int k)
{
	return sel_walk(d, node, s, p, k) > 0;
}

/* Match one complex selector.  right_done: the caller already matched the
 * rightmost compound (the rule index key). */
/* Split selectors, keyed by their address in the attribute arena (rule
 * selectors and the :is()/:not() arguments inside them never change while
 * the document lives; doc_reset clears the cache).  The cascade matches
 * the same few hundred rules against every element. */
#define SPLIT_CACHE       512
#define SPLIT_CACHE_PARTS 8
static struct split_ent {
	const char *s;
	unsigned short len;
	signed char np;
	struct sel_part parts[SPLIT_CACHE_PARTS];
} split_cache[SPLIT_CACHE];

static void split_cache_clear(void)
{
	unsigned int i;

	for (i = 0; i < SPLIT_CACHE; i++)
		split_cache[i].s = 0;
}

static int selector_match(struct br_doc *d, unsigned int node, const char *s,
			  unsigned int len, int right_done)
{
	struct sel_part parts[SEL_PARTS];
	const struct sel_part *pp = parts;
	int np;

	if (s >= d->attrs && s < d->attrs + d->attrs_used && len < 0xFFFF) {
		struct split_ent *e = &split_cache[
			(((unsigned int)(s - d->attrs) >> 1) ^ (len * 31u)) %
			SPLIT_CACHE];

		if (e->s == s && e->len == len) {
			int k;

			/* Copied: a nested match (:is, :has) may reuse
			 * the slot while this one still walks it. */
			np = e->np;
			for (k = 0; k < np; k++)
				parts[k] = e->parts[k];
		} else {
			np = sel_split(s, len, parts);
			if (np <= SPLIT_CACHE_PARTS) {
				int k;

				e->s = s;
				e->len = (unsigned short)len;
				e->np = (signed char)np;
				for (k = 0; k < np; k++)
					e->parts[k] = parts[k];
			}
		}
	} else {
		np = sel_split(s, len, parts);
	}
	if (np <= 0)
		return 0;
	if (!right_done &&
	    !compound_match(d, node, s + pp[np - 1].st,
			    pp[np - 1].en - pp[np - 1].st))
		return 0;
	return sel_from(d, node, s, pp, np - 1);
}

static int sel_match(struct br_doc *d, unsigned int node, const char *s,
		     unsigned int len)
{
	return selector_match(d, node, s, len, 0);
}

/* One querySelectorAll() selector, split once: the per-node work is then
 * a cheap test of the rightmost compound's leading tag/class/id before the
 * full match, instead of re-parsing the selector text for every node. */
struct query_sel {
	const char *s;
	struct sel_part parts[SEL_PARTS];
	int np;
	unsigned int tag;       /* BR_TAG_UNKNOWN: no tag test */
	char key[64];           /* first .class or #id of the rightmost part */
	unsigned int key_len;
	char key_kind;          /* '.', '#' or 0 */
	/* A custom element name (`a-teaser`): only BR_TAG_UNKNOWN nodes
	 * with that raw name can match. */
	char raw_tag[32];
	unsigned int raw_len;
	/* `[name...]` leading the rightmost part: the attribute must exist. */
	char attr[32];
	unsigned int attr_len;
	int exact;              /* the pre-tests decide the whole match */
	int dedupe;             /* a later selector of a list: skip repeats */
};

static int query_sel_init(struct query_sel *q, const char *s,
			  unsigned int len)
{
	unsigned int i, e, bl;
	char buf[64];

	while (len > 0 && s[0] == ' ') {
		s++;
		len--;
	}
	while (len > 0 && s[len - 1] == ' ')
		len--;
	q->s = s;
	q->np = len ? sel_split(s, len, q->parts) : 0;
	q->tag = BR_TAG_UNKNOWN;
	q->key_kind = 0;
	q->key_len = 0;
	q->raw_len = 0;
	q->attr_len = 0;
	q->exact = 0;
	if (q->np <= 0)
		return 0;
	i = q->parts[q->np - 1].st;
	e = q->parts[q->np - 1].en;
	if (i < e && (is_ident(s[i]) || s[i] == '\\')) {
		i = sel_ident(s, i, e, buf, 32, &bl);
		q->tag = br_tag_from_name(buf);
		if (q->tag == BR_TAG_UNKNOWN && bl && bl < 32) {
			memcpy(q->raw_tag, buf, bl);
			q->raw_len = bl;
		}
		if (i == e && q->np == 1 &&
		    (q->tag != BR_TAG_UNKNOWN || q->raw_len))
			q->exact = 1;
	}
	if (i < e && s[i] == '[') {
		/* The name as compound_match() reads it (lower-cased). */
		unsigned int j = i + 1, ge = sel_skip_group(s, i, e), k = 0;

		while (j < ge && is_space(s[j]))
			j++;
		while (j < ge && (is_ident(s[j]) || s[j] == ':') &&
		       k + 1 < sizeof(q->attr)) {
			char ch = s[j++];

			q->attr[k++] = (ch >= 'A' && ch <= 'Z') ?
				(char)(ch + 32) : ch;
		}
		q->attr[k] = '\0';
		if (k && j < ge && (is_ident(s[j]) || s[j] == ':'))
			k = 0;          /* too long: no pre-test */
		q->attr_len = k;
		/* `[name]` alone: presence is the whole test. */
		if (k && j + 1 == ge && s[j] == ']' && ge == e &&
		    q->np == 1 && i == q->parts[0].st)
			q->exact = 1;
	}
	if (i < e && (s[i] == '.' || s[i] == '#')) {
		char kind = s[i];

		sel_ident(s, i + 1, e, q->key, sizeof(q->key), &bl);
		if (bl && bl < sizeof(q->key)) {
			q->key_kind = kind;
			q->key_len = bl;
		}
	}
	return 1;
}

static int query_sel_match(struct br_doc *d, unsigned int node,
			   const struct query_sel *q)
{
	const struct sel_part *r = &q->parts[q->np - 1];

	if (q->tag != BR_TAG_UNKNOWN && d->nodes[node].tag != q->tag)
		return 0;
	if (q->raw_len) {
		const char *raw = attr_ptr(d, d->nodes[node].name_off);

		if (d->nodes[node].tag != BR_TAG_UNKNOWN ||
		    !ci_eq_n(raw, q->raw_tag, q->raw_len) ||
		    raw[q->raw_len] != '\0')
			return 0;
	}
	if (q->attr_len && !br_find_attr(d, node, q->attr) &&
	    !attr_present(d, node, q->attr, q->attr_len))
		return 0;
	if (q->exact)
		return 1;
	if (q->key_kind == '.' && !class_has(d, node, q->key, q->key_len))
		return 0;
	if (q->key_kind == '#' && !id_eq(d, node, q->key, q->key_len))
		return 0;
	if (!compound_match(d, node, q->s + r->st, r->en - r->st))
		return 0;
	return sel_from(d, node, q->s, q->parts, q->np - 1);
}

static void query_add(unsigned int *out, unsigned int max,
		      unsigned int *count, unsigned int node, int dedupe)
{
	unsigned int i;

	if (dedupe)
		for (i = 0; i < *count; i++)
			if (out[i] == node + 1)
				return;
	if (*count < max)
		out[(*count)++] = node + 1;
}

/* Document order, iteratively: every element below `top`. */
static void query_walk(struct br_doc *d, unsigned int top,
		       const struct query_sel *q, unsigned int *out,
		       unsigned int max, unsigned int *count)
{
	unsigned int c = d->nodes[top].first;

	while (c && c < d->nnode) {
		if (d->nodes[c].type == BR_NODE_ELEM &&
		    query_sel_match(d, c, q))
			query_add(out, max, count, c, q->dedupe);
		if (d->nodes[c].first) {
			c = d->nodes[c].first;
			continue;
		}
		while (c != top && !d->nodes[c].next) {
			c = d->nodes[c].parent;
			if (c >= d->nnode || (c == 0 && top != 0))
				return;
		}
		if (c == top)
			return;
		c = d->nodes[c].next;
	}
}

unsigned int br_query_all(struct br_doc *d, unsigned int root,
			  const char *selector, unsigned int *out,
			  unsigned int max)
{
	unsigned int count = 0, i = 0, len, start, end, nsel = 0;
	struct query_sel q;

	if (!d || !selector || !out || max == 0)
		return 0;
	len = text_len(selector);
	while (sel_list_next(selector, len, &i, &start, &end)) {
		if (!query_sel_init(&q, selector + start, end - start))
			continue;
		q.dedupe = nsel++ > 0;
		/* root 0 is the document: everything attached below node 0
		 * (node 0 itself is not a result, as before). */
		if (root == 0)
			query_walk(d, 0, &q, out, max, &count);
		else if (root <= d->nnode)
			query_walk(d, root - 1, &q, out, max, &count);
	}
	return count;
}


/* Specificity as a*100 + b*10 + c (ids, classes/attributes/pseudo-classes,
 * types/pseudo-elements); :is/:not/:has take their most specific argument
 * and :where counts nothing. */
static unsigned int selector_specificity(const char *s, unsigned int len)
{
	unsigned int i = 0, spec = 0, bl;
	char buf[64];

	while (i < len) {
		char c = s[i];

		if (c == '#' || c == '.') {
			spec += c == '#' ? 100 : 10;
			i = sel_ident(s, i + 1, len, buf, sizeof(buf), &bl);
		} else if (c == '[') {
			spec += 10;
			i = sel_skip_group(s, i, len);
		} else if (c == ':') {
			unsigned int st, nl;

			if (i + 1 < len && s[i + 1] == ':') {
				spec += 1;
				i += 2;
				while (i < len && is_ident(s[i]))
					i++;
				continue;
			}
			st = ++i;
			while (i < len && is_ident(s[i]))
				i++;
			nl = i - st;
			if (i < len && s[i] == '(') {
				unsigned int e = sel_skip_group(s, i, len);

				if (sel_name_is(s + st, nl, "where")) {
					/* zero */
				} else if (sel_name_is(s + st, nl, "not") ||
					   sel_name_is(s + st, nl, "is") ||
					   sel_name_is(s + st, nl, "has") ||
					   sel_name_is(s + st, nl, "matches") ||
					   sel_name_is(s + st, nl,
						       "-webkit-any")) {
					unsigned int pos = 0, as, ae, best = 0;
					unsigned int al = e > i + 1 ?
						e - i - 2 : 0;

					while (sel_list_next(s + i + 1, al,
							     &pos, &as, &ae)) {
						unsigned int v =
							selector_specificity(
								s + i + 1 + as,
								ae - as);

						if (v > best)
							best = v;
					}
					spec += best;
				} else {
					spec += 10;
				}
				i = e;
			} else if (sel_name_is(s + st, nl, "before") ||
				   sel_name_is(s + st, nl, "after")) {
				spec += 1;
			} else {
				spec += 10;
			}
		} else if (is_ident(c) || c == '\\') {
			spec += 1;
			i = sel_ident(s, i, len, buf, sizeof(buf), &bl);
		} else {
			i++;
		}
	}
	return spec;
}

/* Cascade filter: drop a selector the engine cannot match (user-state
 * pseudo-classes, unknown pseudo-classes, pseudo-elements other than the
 * ones the caller handles), so it does not waste a rule slot.  Arguments of
 * functional pseudo-classes are not checked: an unknown pseudo-class there
 * is simply false, which is right for :not(:hover). */
static int css_selector_supported(const char *s, unsigned int len)
{
	struct sel_part parts[SEL_PARTS];
	unsigned int i = 0;

	if (sel_split(s, len, parts) <= 0)
		return 0;
	while (i < len) {
		if (s[i] == '(' || s[i] == '[') {
			i = sel_skip_group(s, i, len);
		} else if (s[i] == '\\') {
			i += 2;
		} else if (s[i] == ':') {
			unsigned int st, nl;
			int fn;

			if (i + 1 < len && s[i + 1] == ':')
				return 0;
			st = ++i;
			while (i < len && is_ident(s[i]))
				i++;
			nl = i - st;
			fn = i < len && s[i] == '(';
			if (!sel_pseudo_known(s + st, nl, fn))
				return 0;
		} else {
			i++;
		}
	}
	return 1;
}

#define RULE_MATCH_MAX 512

/* 0 while computing an element's style, 1/2 inside br_pseudo(). */
static int cascade_pe;

struct rule_match {
	unsigned short idx;
	short spec;             /* precedence of normal declarations */
	short spec_imp;         /* precedence of !important declarations */
};

/* Cascade precedence = band * CASCADE_BAND + specificity (capped below the
 * band).  Normal declarations: layers in order (1..BR_MAX_LAYERS), then
 * unlayered rules, then the style attribute.  !important reverses the
 * layer order: unlayered lowest, the first layer highest, the style
 * attribute above all.  Both fit a short. */
#define CASCADE_BAND        512
#define CASCADE_UNLAYERED   (BR_MAX_LAYERS + 1)
#define CASCADE_INLINE      (BR_MAX_LAYERS + 2)

static int cascade_rank(unsigned int layer, unsigned int spec, int important)
{
	unsigned int band;

	if (spec >= CASCADE_BAND)
		spec = CASCADE_BAND - 1;
	if (important)
		band = layer ? CASCADE_UNLAYERED - layer : 0;
	else
		band = layer ? layer : CASCADE_UNLAYERED;
	return (int)(band * CASCADE_BAND + spec);
}

static struct rule_match rule_matches[RULE_MATCH_MAX];
static unsigned int nrule_matches;

/* ---- Ancestor filter ----
 *
 * A descendant or child selector (`.nav .item`, `#main > p`) whose key
 * matches still has to walk every ancestor up to the root before it can
 * fail.  The element's ancestors' classes, ids and tags go into a 1024-bit
 * Bloom filter (cached for the last parent: siblings are cascaded one
 * after another), and a rule records up to two keys its ancestor compounds
 * require; a key that is certainly absent rejects the rule without the
 * walk.  Hashes are case-insensitive like class_has(), so a filter can
 * only err towards "maybe present".  Any DOM mutation drops the cache. */
static unsigned int anc_bits[32];
static int anc_for = -2;               /* first ancestor the bits describe */

static void anc_filter_invalidate(void)
{
	anc_for = -2;
}

static unsigned int anc_tag_key(unsigned int tag)
{
	return (tag + 1u) * 0x9E3779B1u;
}

static void anc_add(unsigned int h)
{
	anc_bits[(h & 1023u) >> 5] |= 1u << (h & 31u);
	anc_bits[((h >> 10) & 1023u) >> 5] |= 1u << ((h >> 10) & 31u);
}

static int anc_maybe(unsigned int h)
{
	return (anc_bits[(h & 1023u) >> 5] & (1u << (h & 31u))) &&
	       (anc_bits[((h >> 10) & 1023u) >> 5] &
		(1u << ((h >> 10) & 31u)));
}

static void anc_filter_for(struct br_doc *d, int pc)
{
	unsigned int i;

	if (pc == anc_for)
		return;
	for (i = 0; i < 32; i++)
		anc_bits[i] = 0;
	anc_for = pc;
	for (; pc >= 0; pc = sel_parent(d, (unsigned int)pc)) {
		const struct br_node *n = &d->nodes[pc];
		const char *cls = attr_ptr(d, n->class_off);
		const char *id = attr_ptr(d, n->id_off);

		if (n->tag != BR_TAG_UNKNOWN) {
			anc_add(anc_tag_key(n->tag));
		} else if (n->type == BR_NODE_ELEM) {
			const char *raw = attr_ptr(d, n->name_off);
			unsigned int rl = s_len(raw);

			/* A custom element: `a-teaser *` needs one above. */
			if (rl && rl < 32)
				anc_add(rule_tag_hash(raw, rl));
		}
		if (id[0])
			anc_add(rule_hash32(id, s_len(id)));
		i = 0;
		while (cls[i]) {
			unsigned int st;

			while (cls[i] && is_space(cls[i]))
				i++;
			st = i;
			while (cls[i] && !is_space(cls[i]))
				i++;
			if (i > st)
				anc_add(rule_hash32(cls + st, i - st));
		}
	}
}

/* The key a compound certainly needs: its #id, else its first .class,
 * else its tag or custom-element name; 0 when it has none (`*`, `[x]`,
 * `:root`). */
static unsigned int compound_key(const char *s, unsigned int len)
{
	unsigned int i = 0, tagk = 0, clsk = 0, n, e;
	char buf[96];

	if (i < len && (is_ident(s[i]) || s[i] == '\\')) {
		unsigned int tag;

		i = sel_ident(s, i, len, buf, 32, &n);
		tag = br_tag_from_name(buf);
		if (tag != BR_TAG_UNKNOWN)
			tagk = anc_tag_key(tag);
		else if (n + 1 < 32 && (i >= len || s[i] != '|'))
			tagk = rule_tag_hash(buf, n);
	}
	while (i < len) {
		if (s[i] == '(' || s[i] == '[') {
			i = sel_skip_group(s, i, len);
			continue;
		}
		if (s[i] == '\\') {
			i += 2;
			continue;
		}
		if (s[i] == '#' || s[i] == '.') {
			char c = s[i];

			e = sel_ident(s, i + 1, len, buf, sizeof(buf), &n);
			if (n && n + 1 < sizeof(buf)) {
				if (c == '#')
					return rule_hash32(buf, n);
				if (!clsk)
					clsk = rule_hash32(buf, n);
			}
			i = e;
			continue;
		}
		i++;
	}
	return clsk ? clsk : tagk;
}

static void rule_anc_keys(struct br_rule *r, const char *sel,
			  const struct sel_part *p, int np)
{
	int j;

	r->nanc = 0;
	/* A compound left of ' '/'>' is an ancestor of the compound to its
	 * right, and that one is the element, an ancestor of it or a
	 * sibling of one (`.a > b ~ c`: .a is c's parent too). */
	for (j = np - 2; j >= 0 && r->nanc < 2; j--) {
		unsigned int k;

		if (p[j + 1].comb != ' ' && p[j + 1].comb != '>')
			continue;
		k = compound_key(sel + p[j].st, p[j].en - p[j].st);
		if (k)
			r->anc[r->nanc++] = k;
	}
}

static int anc_reject(const struct br_rule *r)
{
	unsigned int i;

	for (i = 0; i < r->nanc; i++)
		if (!anc_maybe(r->anc[i]))
			return 1;
	return 0;
}

/* The names of the element's attributes, as a 64-bit Bloom filter:
 * everything br_find_attr() or attr_present() can report present.  A
 * rule whose key compound tests an attribute the filter certainly lacks
 * cannot match (Tailwind/GitHub style sheets put hundreds of `[x]` and
 * `[x=y]` rules in the universal list). */
static unsigned int attr_bits[2];

static void attr_bits_add(unsigned int h)
{
	attr_bits[(h >> 5) & 1u] |= 1u << (h & 31u);
	attr_bits[(h >> 11) & 1u] |= 1u << ((h >> 6) & 31u);
}

static int attr_maybe(unsigned int h)
{
	return (attr_bits[(h >> 5) & 1u] & (1u << (h & 31u))) &&
	       (attr_bits[(h >> 11) & 1u] & (1u << ((h >> 6) & 31u)));
}

/* The distinct name hashes behind attr_bits, for the attribute buckets. */
#define ATTR_NAMES_MAX 64
static unsigned int attr_names[ATTR_NAMES_MAX];
static unsigned int nattr_names;
static int attr_names_full;

static void attr_bits_name(const char *name)
{
	unsigned int h = rule_hash32(name, s_len(name)) | 1u, i;

	attr_bits_add(h);
	for (i = 0; i < nattr_names; i++)
		if (attr_names[i] == h)
			return;
	if (nattr_names < ATTR_NAMES_MAX)
		attr_names[nattr_names++] = h;
	else
		attr_names_full = 1;
}

static void attr_filter_for(struct br_doc *d, unsigned int node)
{
	const struct br_node *n = &d->nodes[node];
	const char *p = d->attrs + n->extra_off, *end = p + n->extra_len;

	attr_bits[0] = attr_bits[1] = 0;
	nattr_names = 0;
	attr_names_full = 0;
	while (p + 1 < end) {
		attr_bits_name(p);
		p += text_len(p) + 1;
		if (p >= end)
			break;
		p += text_len(p) + 1;
	}
	if (n->id_off)
		attr_bits_name("id");
	if (n->class_off)
		attr_bits_name("class");
	if (n->style_off)
		attr_bits_name("style");
	if (n->href_off)
		attr_bits_name("href");
	if (n->src_off)
		attr_bits_name("src");
	if (n->alt_off)
		attr_bits_name("alt");
	if (n->rel_off)
		attr_bits_name("rel");
	if (n->attr_flags & BR_ATTR_OPEN)
		attr_bits_name("open");
	if (n->attr_flags & BR_ATTR_INERT)
		attr_bits_name("inert");
	if (n->flags & BR_NODE_HIDDEN)
		attr_bits_name("hidden");
	if (n->attr_flags & BR_ATTR_IS_OPEN)
		attr_bits_name("is-open");
	if (n->attr_flags & BR_ATTR_DISABLED)
		attr_bits_name("disabled");
	if (n->attr_flags & BR_ATTR_COLLAPSE_TARGET)
		attr_bits_name("data-collapse-target");
	if (n->attr_flags & BR_ATTR_COLLAPSE_TRIGGER)
		attr_bits_name("data-collapse-trigger");
}

/* ::before/::after (bit pe) rules declaring `content` that the element
 * cascade saw match: br_pseudo() skips its own cascade for the others. */
static unsigned char cascade_pe_seen;

static int rule_sel_match(struct br_doc *d, unsigned int node,
			  const struct br_rule *r)
{
	const char *key = attr_ptr(d, r->key_off);
	int key_ok = 0;

	if (key[0]) {
		if (!compound_match(d, node, key, s_len(key)))
			return 0;
		key_ok = 1;
	}
	return (r->single && key_ok) ||
	       selector_match(d, node, attr_ptr(d, r->sel_off),
			      s_len(attr_ptr(d, r->sel_off)), key_ok);
}

static void rule_try(struct br_doc *d, unsigned int node, unsigned int idx)
{
	struct br_rule *r = &d->rules[idx];
	int spec;

	if (r->nanc && anc_reject(r))
		return;
	if (r->attr_key && !attr_maybe(r->attr_key))
		return;
	if (r->pe != cascade_pe) {
		if (!cascade_pe && r->pe_content &&
		    !(cascade_pe_seen & r->pe) && rule_sel_match(d, node, r))
			cascade_pe_seen |= r->pe;
		return;
	}
	if (!rule_sel_match(d, node, r))
		return;
	spec = (int)r->spec;
	if (nrule_matches < RULE_MATCH_MAX) {
		rule_matches[nrule_matches].idx = (unsigned short)idx;
		rule_matches[nrule_matches].spec =
			(short)cascade_rank(r->layer, (unsigned int)spec, 0);
		rule_matches[nrule_matches].spec_imp =
			(short)cascade_rank(r->layer, (unsigned int)spec, 1);
		nrule_matches++;
	}
}

/* `want`: the full hash of the class/id whose bucket this is (0 for the
 * tag and universal lists); rules filed under another name are skipped. */
static void rule_scan_list(struct br_doc *d, unsigned int node,
			   unsigned short head, unsigned int want)
{
	while (head != 0xFFFF) {
		unsigned int kh = d->rules[head].key_hash;

		if (!want || !kh || kh == want)
			rule_try(d, node, head);
		head = d->rule_next[head];
	}
}

static void rule_scan_name(struct br_doc *d, unsigned int node,
			   const char *name, unsigned int len)
{
	unsigned int h;

	if (!len)
		return;
	h = rule_hash32(name, len);
	rule_scan_list(d, node, d->rule_bucket[h % BR_RULE_HASH], h);
}

static void rule_collect(struct br_doc *d, unsigned int node)
{
	const char *cls = attr_ptr(d, d->nodes[node].class_off);
	const char *id = attr_ptr(d, d->nodes[node].id_off);
	unsigned int tag = d->nodes[node].tag;
	unsigned int i;

	nrule_matches = 0;
	cascade_pe_seen = 0;
	anc_filter_for(d, sel_parent(d, node));
	attr_filter_for(d, node);
	rule_scan_list(d, node, d->rule_any, 0);
	if (tag != BR_TAG_UNKNOWN && tag < BR_TAG_MAX) {
		rule_scan_list(d, node, d->rule_tag[tag], 0);
	} else if (d->nodes[node].type == BR_NODE_ELEM) {
		const char *raw = attr_ptr(d, d->nodes[node].name_off);
		unsigned int h, rl = s_len(raw);

		if (rl && rl < 32) {
			h = rule_tag_hash(raw, rl);
			rule_scan_list(d, node,
				       d->rule_bucket[h % BR_RULE_HASH], h);
		}
	}
	if (attr_names_full) {
		/* More distinct attribute names than the list holds: visit
		 * every attribute bucket (never seen on real pages). */
		for (i = 0; i < d->nrules; i++)
			if (d->rules[i].attr_key && d->rules[i].key_hash ==
			    rule_attr_hash(d->rules[i].attr_key))
				rule_try(d, node, i);
	} else {
		for (i = 0; i < nattr_names; i++) {
			unsigned int h = rule_attr_hash(attr_names[i]);

			rule_scan_list(d, node,
				       d->rule_bucket[h % BR_RULE_HASH], h);
		}
	}
	if (id[0])
		rule_scan_name(d, node, id, s_len(id));
	i = 0;
	while (cls[i]) {
		unsigned int st, n;

		while (cls[i] && is_space(cls[i]))
			i++;
		st = i;
		while (cls[i] && !is_space(cls[i]))
			i++;
		n = i - st;
		if (n)
			rule_scan_name(d, node, cls + st, n);
	}
	/* Rules must cascade in document order even though the index visits
	 * them in bucket order. */
	for (i = 1; i < nrule_matches; i++) {
		struct rule_match m = rule_matches[i];
		unsigned int j = i;

		while (j > 0 && rule_matches[j - 1].idx > m.idx) {
			rule_matches[j] = rule_matches[j - 1];
			j--;
		}
		rule_matches[j] = m;
	}
}

static void resolve_size_field(unsigned short *val, unsigned char *kind,
			       int font_px)
{
	if (*kind == 4) {
		*val = (unsigned short)(*val * font_px / 100);
		*kind = 1;
	} else if (*kind == 5) {
		*val = (unsigned short)(*val * root_font_px / 100);
		*kind = 1;
	}
}

static void resolve_size_units(struct br_style *st)
{
	resolve_size_field(&st->width, &st->width_kind, st->font_px);
	resolve_size_field(&st->max_width, &st->max_width_kind, st->font_px);
	resolve_size_field(&st->min_width, &st->min_width_kind, st->font_px);
	resolve_size_field(&st->height, &st->height_kind, st->font_px);
	resolve_size_field(&st->min_height, &st->min_height_kind, st->font_px);
	resolve_size_field(&st->max_height, &st->max_height_kind, st->font_px);
}

static void set_border_side_w(struct br_style *st, int side, int v)
{
	if (v < 0)
		v = 0;
	if (v > 32)
		v = 32;
	st->border_w[side] = (unsigned char)v;
	if (st->border_w[side] && !st->border_c[side])
		st->border_c[side] = st->color;
}

static void set_border_side_c(struct br_style *st, int side, int v)
{
	st->border_c[side] = (unsigned short)v;
}

static void apply_decl(struct br_style *st, const struct br_decl *dcl,
		       const struct br_style *parent)
{
	switch (dcl->prop) {
	case PROP_COLOR:
		st->color = (unsigned short)dcl->val;
		break;
	case PROP_COLOR_INHERIT:
		if (parent)
			st->color = parent->color;
		break;
	case PROP_ACCENT:
		st->accent = (unsigned short)dcl->val;
		st->accent_set = 1;
		break;
	case PROP_SHADOW_SET:
		st->shadow_set = (unsigned char)(dcl->val != 0);
		break;
	case PROP_SHADOW_X:
		st->shadow_x = (signed short)dcl->val;
		break;
	case PROP_SHADOW_Y:
		st->shadow_y = (signed short)dcl->val;
		break;
	case PROP_SHADOW_BLUR:
		st->shadow_blur = (unsigned char)dcl->val;
		break;
	case PROP_SHADOW_SPREAD:
		st->shadow_spread = (signed char)dcl->val;
		break;
	case PROP_SHADOW_C:
		st->shadow_c = (unsigned short)dcl->val;
		break;
	case PROP_SHADOW_A:
		st->shadow_a = (unsigned char)dcl->val;
		break;
	case PROP_BG:
		st->bg = (unsigned short)dcl->val;
		st->bg_alpha = 255;
		st->has_bg = 1;
		st->bg_set = 1;
		break;
	case PROP_BG_ALPHA:
		st->bg_alpha = (unsigned char)dcl->val;
		break;
	case PROP_BG_NONE:
		st->has_bg = 0;
		st->bg_alpha = 0;
		st->bg_set = 1;
		break;
	case PROP_BG_IMAGE:
		st->bg_image = (unsigned short)dcl->val;
		break;
	case PROP_BG_REPEAT:
		st->bg_repeat = (unsigned char)dcl->val;
		break;
	case PROP_BG_POS_X_KIND:
		st->bg_pos_x_kind = (unsigned char)dcl->val;
		break;
	case PROP_BG_POS_X:
		st->bg_pos_x = (signed short)dcl->val;
		break;
	case PROP_BG_POS_Y_KIND:
		st->bg_pos_y_kind = (unsigned char)dcl->val;
		break;
	case PROP_BG_POS_Y:
		st->bg_pos_y = (signed short)dcl->val;
		break;
	case PROP_BG_SIZE_KIND:
		st->bg_size_kind = (unsigned char)dcl->val;
		break;
	case PROP_BG_SIZE_W:
		st->bg_size_w = (unsigned short)dcl->val;
		break;
	case PROP_BG_SIZE_H:
		st->bg_size_h = (unsigned short)dcl->val;
		break;
	case PROP_FONT_PX:
		st->font_raw = (unsigned short)dcl->val;
		break;
	case PROP_FONT_UNIT:
		st->font_unit = (unsigned char)dcl->val;
		break;
	case PROP_BOLD:
		st->bold = (unsigned char)(dcl->val == 2 ? 2 :
					   dcl->val ? 1 : 0);
		break;
	case PROP_ITALIC:
		st->italic = (unsigned char)(dcl->val != 0);
		break;
	case PROP_MONO:
		st->mono = (unsigned char)(dcl->val != 0);
		break;
	case PROP_FONT_FACE:
		st->font_face = (unsigned char)dcl->val;
		break;
	case PROP_FONT_FAMILY_INHERIT:
		if (parent) {
			st->font_face = parent->font_face;
			st->mono = parent->mono;
		}
		break;
	case PROP_FONT_INHERIT:
		if (parent) {
			st->font_px = parent->font_px;
			st->font_raw = parent->font_raw;
			st->font_unit = 0;
			st->bold = parent->bold;
			st->italic = parent->italic;
			st->mono = parent->mono;
			st->font_face = parent->font_face;
			st->line_h_px = parent->line_h_px;
			st->line_h_pct = parent->line_h_pct;
		}
		break;
	case PROP_ALIGN:
		st->align = (unsigned char)dcl->val;
		break;
	case PROP_UNDERLINE:
		st->underline = (unsigned char)(dcl->val != 0);
		break;
	case PROP_STRIKE:
		st->strike = (unsigned char)(dcl->val != 0);
		break;
	case PROP_OVERLINE:
		st->overline = (unsigned char)(dcl->val != 0);
		break;
	case PROP_DISPLAY:
		st->display = (unsigned char)(dcl->val &
					      ~BR_DISPLAY_INLINE_FLAG);
		st->inline_flex = (dcl->val & BR_DISPLAY_INLINE_FLAG) != 0;
		st->list_item = 0;
		break;
	case PROP_VIS_HIDDEN:
		st->vis_hidden = (unsigned char)(dcl->val != 0);
		break;
	case PROP_OPACITY_HIDDEN:
		st->opacity = (unsigned char)(255 - (dcl->val & 255));
		st->opacity_hidden = (unsigned char)(st->opacity == 0);
		break;
	case PROP_FILL_MODE:
		st->fill_mode = (unsigned char)dcl->val;
		break;
	case PROP_FILL:
		st->fill = (unsigned short)dcl->val;
		break;
	case PROP_STROKE_MODE:
		st->stroke_mode = (unsigned char)dcl->val;
		break;
	case PROP_STROKE:
		st->stroke = (unsigned short)dcl->val;
		break;
	case PROP_STROKE_W:
		st->stroke_w = (unsigned short)dcl->val;
		break;
	case PROP_FILL_RULE:
		st->fill_evenodd = (unsigned char)(dcl->val != 0);
		break;
	case PROP_OVERFLOW_HIDDEN:
		st->overflow_hidden = (unsigned char)(dcl->val != 0);
		break;
	case PROP_OVERFLOW_SCROLL:
		st->overflow_scroll = (unsigned char)(dcl->val != 0);
		break;
	case PROP_MT: st->mt = dcl->val; break;
	case PROP_MT_CPX: st->mp_calc_px[0] = (signed short)dcl->val; break;
	case PROP_MR_CPX: st->mp_calc_px[1] = (signed short)dcl->val; break;
	case PROP_MB_CPX: st->mp_calc_px[2] = (signed short)dcl->val; break;
	case PROP_ML_CPX: st->mp_calc_px[3] = (signed short)dcl->val; break;
	case PROP_PT_CPX: st->mp_calc_px[4] = (signed short)dcl->val; break;
	case PROP_PR_CPX: st->mp_calc_px[5] = (signed short)dcl->val; break;
	case PROP_PB_CPX: st->mp_calc_px[6] = (signed short)dcl->val; break;
	case PROP_PL_CPX: st->mp_calc_px[7] = (signed short)dcl->val; break;
	case PROP_MR: st->mr = dcl->val; break;
	case PROP_MB: st->mb = dcl->val; break;
	case PROP_ML: st->ml = dcl->val; break;
	case PROP_ML_AUTO: st->ml_auto = (unsigned char)(dcl->val != 0); break;
	case PROP_MR_AUTO: st->mr_auto = (unsigned char)(dcl->val != 0); break;
	case PROP_BOX_SIZING: st->box_sizing = (unsigned char)(dcl->val != 0);
		break;
	case PROP_PT: st->pt = dcl->val; break;
	case PROP_PR: st->pr = dcl->val; break;
	case PROP_PB: st->pb = dcl->val; break;
	case PROP_PL: st->pl = dcl->val; break;
	case PROP_MT_U:
	case PROP_MR_U:
	case PROP_MB_U:
	case PROP_ML_U:
	case PROP_PT_U:
	case PROP_PR_U:
	case PROP_PB_U:
	case PROP_PL_U:
		st->mp_unit[dcl->prop - PROP_MT_U] =
			(unsigned char)dcl->val;
		break;
	case PROP_BORDER_W:
		set_border_side_w(st, 0, dcl->val);
		set_border_side_w(st, 1, dcl->val);
		set_border_side_w(st, 2, dcl->val);
		set_border_side_w(st, 3, dcl->val);
		break;
	case PROP_BORDER_COLOR:
		set_border_side_c(st, 0, dcl->val);
		set_border_side_c(st, 1, dcl->val);
		set_border_side_c(st, 2, dcl->val);
		set_border_side_c(st, 3, dcl->val);
		break;
	case PROP_BW_T: set_border_side_w(st, 0, dcl->val); break;
	case PROP_BW_R: set_border_side_w(st, 1, dcl->val); break;
	case PROP_BW_B: set_border_side_w(st, 2, dcl->val); break;
	case PROP_BW_L: set_border_side_w(st, 3, dcl->val); break;
	case PROP_BC_T: set_border_side_c(st, 0, dcl->val); break;
	case PROP_BC_R: set_border_side_c(st, 1, dcl->val); break;
	case PROP_BC_B: set_border_side_c(st, 2, dcl->val); break;
	case PROP_BC_L: set_border_side_c(st, 3, dcl->val); break;
	case PROP_BS_T: st->border_s[0] = (unsigned char)dcl->val; break;
	case PROP_BS_R: st->border_s[1] = (unsigned char)dcl->val; break;
	case PROP_BS_B: st->border_s[2] = (unsigned char)dcl->val; break;
	case PROP_BS_L: st->border_s[3] = (unsigned char)dcl->val; break;
	case PROP_BT_T: st->border_t[0] = (unsigned char)dcl->val; break;
	case PROP_BT_R: st->border_t[1] = (unsigned char)dcl->val; break;
	case PROP_BT_B: st->border_t[2] = (unsigned char)dcl->val; break;
	case PROP_BT_L: st->border_t[3] = (unsigned char)dcl->val; break;
	case PROP_RADIUS_TL:
	case PROP_RADIUS_TR:
	case PROP_RADIUS_BR:
	case PROP_RADIUS_BL:
		st->radius[dcl->prop - PROP_RADIUS_TL] =
			(unsigned char)dcl->val;
		st->radius_pct[dcl->prop - PROP_RADIUS_TL] = 0;
		break;
	case PROP_RADIUS_PCT_TL:
	case PROP_RADIUS_PCT_TR:
	case PROP_RADIUS_PCT_BR:
	case PROP_RADIUS_PCT_BL:
		st->radius_pct[dcl->prop - PROP_RADIUS_PCT_TL] =
			(unsigned char)dcl->val;
		st->radius[dcl->prop - PROP_RADIUS_PCT_TL] = 0;
		break;
	case PROP_LIST_NONE:
		st->no_bullet = (unsigned char)(dcl->val != 0);
		break;
	case PROP_LIST_STYLE:
		st->list_style = (unsigned char)dcl->val;
		break;
	case PROP_CONTENT:
		st->content = (unsigned short)dcl->val;
		break;
	case PROP_ASPECT_W:
		st->aspect_w = (unsigned short)dcl->val;
		break;
	case PROP_ASPECT_H:
		st->aspect_h = (unsigned short)dcl->val;
		break;
	case PROP_NOWRAP:
		st->nowrap = (unsigned char)(dcl->val != 0);
		break;
	case PROP_WIDTH:
		st->width = (unsigned short)dcl->val;
		break;
	case PROP_WIDTH_KIND:
		st->width_kind = (unsigned char)dcl->val;
		break;
	case PROP_WIDTH_CALC_PCT:
		st->width_calc_pct = dcl->val;
		break;
	case PROP_WIDTH_CALC_PX:
		st->width_calc_px = dcl->val;
		break;
	case PROP_MAXW:
		st->max_width = (unsigned short)dcl->val;
		break;
	case PROP_MAXW_KIND:
		st->max_width_kind = (unsigned char)dcl->val;
		break;
	case PROP_MAXW_CALC_PCT:
		st->max_width_calc_pct = (signed short)dcl->val;
		break;
	case PROP_MAXW_CALC_PX:
		st->max_width_calc_px = (signed short)dcl->val;
		break;
	case PROP_MINW:
		st->min_width = (unsigned short)dcl->val;
		break;
	case PROP_MINW_KIND:
		st->min_width_kind = (unsigned char)dcl->val;
		break;
	case PROP_MINW_CALC_PCT:
		st->min_width_calc_pct = (signed short)dcl->val;
		break;
	case PROP_MINW_CALC_PX:
		st->min_width_calc_px = (signed short)dcl->val;
		break;
	case PROP_HEIGHT:
		st->height = (unsigned short)dcl->val;
		break;
	case PROP_HEIGHT_KIND:
		st->height_kind = (unsigned char)dcl->val;
		break;
	case PROP_HEIGHT_CALC_PCT:
		st->height_calc_pct = (signed short)dcl->val;
		break;
	case PROP_HEIGHT_CALC_PX:
		st->height_calc_px = (signed short)dcl->val;
		break;
	case PROP_MINH:
		st->min_height = (unsigned short)dcl->val;
		break;
	case PROP_MINH_KIND:
		st->min_height_kind = (unsigned char)dcl->val;
		break;
	case PROP_MINH_CALC_PCT:
		st->min_height_calc_pct = (signed short)dcl->val;
		break;
	case PROP_MINH_CALC_PX:
		st->min_height_calc_px = (signed short)dcl->val;
		break;
	case PROP_MAXH:
		st->max_height = (unsigned short)dcl->val;
		break;
	case PROP_MAXH_KIND:
		st->max_height_kind = (unsigned char)dcl->val;
		break;
	case PROP_MAXH_CALC_PCT:
		st->max_height_calc_pct = (signed short)dcl->val;
		break;
	case PROP_MAXH_CALC_PX:
		st->max_height_calc_px = (signed short)dcl->val;
		break;
	case PROP_LH_PCT:
		st->line_h_pct = (unsigned char)dcl->val;
		break;
	case PROP_LH_PX:
		st->line_h_px = (unsigned short)dcl->val;
		break;
	case PROP_UPPER:
		st->uppercase = (unsigned char)(dcl->val != 0);
		break;
	case PROP_CURSOR:
		st->cursor = (unsigned char)dcl->val;
		break;
	case PROP_PE_NONE:
		st->pe_none = (unsigned char)(dcl->val != 0);
		break;
	case PROP_TX_PCT:
		st->tx_pct = (unsigned char)(dcl->val != 0);
		break;
	case PROP_TY_PCT:
		st->ty_pct = (unsigned char)(dcl->val != 0);
		break;
	case PROP_TR_MASK:
		st->tr_mask = (unsigned char)dcl->val;
		break;
	case PROP_TR_MS:
		st->tr_ms = (unsigned short)dcl->val;
		break;
	case PROP_TR_EASE:
		st->tr_ease = (unsigned char)dcl->val;
		break;
	case PROP_FLOAT:
		st->float_left = (unsigned char)dcl->val;
		break;
	case PROP_CLEAR:
		st->clear = (unsigned char)dcl->val;
		break;
	case PROP_FLEX_GROW:
		st->flex_grow = (unsigned char)dcl->val;
		break;
	case PROP_FLEX_SHRINK:
		st->flex_shrink = (unsigned char)dcl->val;
		break;
	case PROP_FLEX_COL:
		st->flex_col = (unsigned char)(dcl->val == 1);
		st->flex_rev = (unsigned char)(dcl->val == 2);
		break;
	case PROP_FLEX_WRAP:
		st->flex_wrap = (unsigned char)(dcl->val == 1);  /* 2: nowrap */
		break;
	case PROP_JUSTIFY:
		st->justify = (unsigned char)dcl->val;
		break;
	case PROP_ALIGN_ITEMS:
		st->align_items = (unsigned char)dcl->val;
		break;
	case PROP_ALIGN_SELF:
		st->align_self = (unsigned char)dcl->val;
		break;
	case PROP_GRID_NCOLS:
		st->grid_ncols = (unsigned char)dcl->val;
		break;
	case PROP_GRID_GAP:
		st->grid_gap = (unsigned char)dcl->val;
		break;
	case PROP_GRID_SLOT:
		st->grid_slot = (unsigned char)dcl->val;
		break;
	case PROP_GRID_AUTO:
		st->grid_auto = (unsigned char)dcl->val;  /* 1 auto-fit, >16 fixed */
		break;
	case PROP_G_COLS: st->g_cols = (unsigned short)dcl->val; break;
	case PROP_G_ROWS: st->g_rows = (unsigned short)dcl->val; break;
	case PROP_G_AREAS: st->g_areas = (unsigned short)dcl->val; break;
	case PROP_G_COL: st->g_col = (unsigned short)dcl->val; break;
	case PROP_G_ROW: st->g_row = (unsigned short)dcl->val; break;
	case PROP_G_AREA: st->g_area = (unsigned short)dcl->val; break;
	case PROP_G_RGAP: st->g_rgap = (unsigned char)dcl->val; break;
	case PROP_G_FLOW: st->g_flow_col = (unsigned char)dcl->val; break;
	case PROP_POS:
		st->pos = (unsigned char)dcl->val;
		break;
	case PROP_LEFT:
		st->left = dcl->val;
		break;
	case PROP_TOP:
		st->top = dcl->val;
		break;
	case PROP_RIGHT:
		st->right = dcl->val;
		break;
	case PROP_BOTTOM:
		st->bottom = dcl->val;
		break;
	case PROP_LEFT_SET:
		st->left_set = (unsigned char)(dcl->val != 0);
		break;
	case PROP_TOP_SET:
		st->top_set = (unsigned char)(dcl->val != 0);
		break;
	case PROP_RIGHT_SET:
		st->right_set = (unsigned char)(dcl->val != 0);
		break;
	case PROP_BOTTOM_SET:
		st->bottom_set = (unsigned char)(dcl->val != 0);
		break;
	case PROP_LEFT_PCT:
		st->left_pct = (unsigned char)(dcl->val != 0);
		break;
	case PROP_TOP_PCT:
		st->top_pct = (unsigned char)(dcl->val != 0);
		break;
	case PROP_RIGHT_PCT:
		st->right_pct = (unsigned char)(dcl->val != 0);
		break;
	case PROP_BOTTOM_PCT:
		st->bottom_pct = (unsigned char)(dcl->val != 0);
		break;
	case PROP_ZINDEX:
		st->z_index = dcl->val;
		break;
	case PROP_ZSET:
		st->z_set = (unsigned char)(dcl->val != 0);
		break;
	case PROP_TRANSFORM_X:
		st->tx = dcl->val;
		break;
	case PROP_TRANSFORM_Y:
		st->ty = dcl->val;
		break;
	case PROP_TRANSFORM_SET:
		st->transform_set = (unsigned char)(dcl->val != 0);
		break;
	case PROP_TRANSFORM_PAINT:
		st->transform_scale = (unsigned char)(dcl->val != 0);
		break;
	case PROP_SCALE_X:
		st->scale_x = (signed short)dcl->val;
		break;
	case PROP_SCALE_Y:
		st->scale_y = (signed short)dcl->val;
		break;
	case PROP_ROTATE:
		st->rotate_x100 = (signed short)dcl->val;
		break;
	case PROP_ORIGIN_X_KIND:
		st->origin_x_kind = (unsigned char)dcl->val;
		break;
	case PROP_ORIGIN_X:
		st->origin_x = (signed short)dcl->val;
		break;
	case PROP_ORIGIN_Y_KIND:
		st->origin_y_kind = (unsigned char)dcl->val;
		break;
	case PROP_ORIGIN_Y:
		st->origin_y = (signed short)dcl->val;
		break;
	default:
		break;
	}
}

/* The element's custom properties for rules flagged USES_SCOPED: the
 * definitions of its matched rules in cascade order (precedence first,
 * then document order), over the document-wide table.  Inheritance from
 * ancestors is not modelled; a name no matched rule defines falls back to
 * the global table as before.  Tailwind (`.shadow { --tw-shadow: ...;
 * box-shadow: var(--tw-shadow) }`) and Infima's grid (`.col--3` sets
 * `--ifm-col-width`, `.col[class*=col--]` uses it) rely on this. */
static void css_env_build(struct br_doc *d)
{
	static unsigned short order[RULE_MATCH_MAX];
	unsigned int i, need = 0, n = 0;

	css_env_active = 0;
	css_nlocal = 0;
	if (cascade_pe) {
		/* Start from the element's own variables; the pseudo-element's
		 * rules may still override one below. */
		for (i = 0; i < css_npe_env && css_nlocal < CSS_LOCAL_VARS; i++)
			css_local[css_nlocal++] = css_pe_env[i];
	}
	for (i = 0; i < nrule_matches; i++)
		if (d->rules[rule_matches[i].idx].var_scope &
		    BR_RULE_USES_SCOPED)
			need = 1;
	if (!need)
		return;
	/* Definitions apply lowest precedence first so the winner is
	 * written last (stable: document order within a precedence). */
	for (i = 0; i < nrule_matches; i++) {
		struct br_rule *r = &d->rules[rule_matches[i].idx];
		unsigned int j = n;

		if (!(r->var_scope & BR_RULE_DEFINES_SCOPED))
			continue;
		while (j > 0 && rule_matches[order[j - 1]].spec >
				rule_matches[i].spec) {
			order[j] = order[j - 1];
			j--;
		}
		order[j] = i;
		n++;
	}
	for (i = 0; i < n; i++) {
		struct br_rule *r = &d->rules[rule_matches[order[i]].idx];
		const char *raw = attr_ptr(d, r->raw_off);
		unsigned int save = css_nlocal, k;

		/* Collect this block's definitions after the earlier ones,
		 * replacing a name already present. */
		{
			unsigned int base = save;

			css_local_append(raw, r->raw_len);
			for (k = base; k < css_nlocal; k++) {
				int prev = css_local_find_before(
					css_local[k].name, css_local[k].nlen, base);

				if (prev >= 0) {
					css_local[prev] = css_local[k];
					css_local[k].nlen = 0;
				}
			}
		}
	}
	css_env_active = 1;
}

/* Collect the scoped custom-property definitions of the element's normal
 * (non-pseudo) matched rules, in cascade order, for br_pseudo(). */
static void css_pe_env_collect(struct br_doc *d, unsigned int node)
{
	static unsigned short order[RULE_MATCH_MAX];
	unsigned int i, n = 0;
	int saved = cascade_pe;

	css_npe_env = 0;
	cascade_pe = 0;
	rule_collect(d, node);
	for (i = 0; i < nrule_matches; i++) {
		struct br_rule *r = &d->rules[rule_matches[i].idx];
		unsigned int j = n;

		if (!(r->var_scope & BR_RULE_DEFINES_SCOPED))
			continue;
		while (j > 0 && rule_matches[order[j - 1]].spec >
				rule_matches[i].spec) {
			order[j] = order[j - 1];
			j--;
		}
		order[j] = (unsigned short)i;
		n++;
	}
	for (i = 0; i < n; i++) {
		struct br_rule *r = &d->rules[rule_matches[order[i]].idx];
		const char *raw = attr_ptr(d, r->raw_off);
		unsigned int k;

		css_nlocal = 0;
		css_local_append(raw, r->raw_len);
		for (k = 0; k < css_nlocal; k++) {
			unsigned int q, found = css_npe_env;

			for (q = 0; q < css_npe_env; q++)
				if (css_pe_env[q].nlen == css_local[k].nlen &&
				    !memcmp(css_pe_env[q].name,
					    css_local[k].name,
					    css_local[k].nlen)) {
					found = q;
					break;
				}
			if (found < css_npe_env)
				css_pe_env[found] = css_local[k];
			else if (css_npe_env < CSS_LOCAL_VARS)
				css_pe_env[css_npe_env++] = css_local[k];
		}
	}
	css_nlocal = 0;
	cascade_pe = saved;
}

static void cascade_decl(struct br_style *st, const struct br_decl *dcl,
			 int spec, int spec_imp, short *best, short *best_imp,
			 const struct br_style *parent)
{
	unsigned char p = dcl->prop;

	if (p >= PROP_COUNT)
		return;
	/* A transparent background competes with a colour for one slot. */
	if (p == PROP_BG_NONE || p == PROP_COLOR_INHERIT)
		p = p == PROP_BG_NONE ? PROP_BG : PROP_COLOR;
	if (dcl->important) {
		if (spec_imp >= best_imp[p]) {
			apply_decl(st, dcl, parent);
			best_imp[p] = (short)spec_imp;
		}
	} else if (best_imp[p] < 0 && spec >= best[p]) {
		apply_decl(st, dcl, parent);
		best[p] = (short)spec;
	}
}

void br_style_for(struct br_doc *d, unsigned int node,
		  const struct br_style *parent, struct br_style *out)
{
	unsigned int tag;
	short best[PROP_COUNT], best_imp[PROP_COUNT];
	unsigned int i;
	unsigned char pe_seen;

	if (d->ndirty || d->dirty_all)
		dirty_flush(d);
	if (!cascade_pe && d->nodes[node].style_valid) {
		*out = d->nodes[node].style;
		return;
	}

	*out = *parent;
	if (d->nodes[node].type == BR_NODE_COMMENT) {
		out->display = BR_DISPLAY_NONE;
		return;
	}
	out->has_bg = 0;
	out->bg_alpha = 255;
	out->bg_set = 0;
	out->shadow_set = 0;
	out->bg_image = 0;
	out->bg_repeat = 0;
	out->bg_pos_x_kind = out->bg_pos_y_kind = 0;
	out->bg_pos_x = out->bg_pos_y = 0;
	out->bg_size_kind = out->bg_size_w = out->bg_size_h = 0;
	out->float_left = 0;
	out->clear = 0;
	out->list_item = 0;
	out->font_unit = 0;
	for (i = 0; i < 4; i++) {
		out->border_w[i] = 0;
		out->border_c[i] = 0;
		out->border_s[i] = BR_BORDER_SOLID;
		out->radius[i] = 0;
		out->radius_pct[i] = 0;
	}
	out->width = out->max_width = out->min_width = out->height = 0;
	out->min_height = out->max_height = 0;
	out->width_calc_pct = out->width_calc_px = 0;
	out->height_calc_pct = out->height_calc_px = 0;
	out->min_height_calc_pct = out->min_height_calc_px = 0;
	out->max_height_calc_pct = out->max_height_calc_px = 0;
	out->min_width_calc_pct = out->min_width_calc_px = 0;
	out->max_width_calc_pct = out->max_width_calc_px = 0;
	out->width_kind = out->max_width_kind = out->min_width_kind = 0;
	out->height_kind = out->min_height_kind = out->max_height_kind = 0;
	out->box_sizing = 0;
	out->ml_auto = out->mr_auto = 0;
	out->mt = out->mr = out->mb = out->ml = 0;
	out->pt = out->pr = out->pb = out->pl = 0;
	for (i = 0; i < 8; i++) {
		out->mp_unit[i] = 0;
		out->mp_calc_px[i] = 0;
	}
	out->flex_grow = out->flex_col = out->flex_wrap = 0;
	out->flex_shrink = 1;
	out->flex_rev = 0;
	out->justify = out->align_items = out->align_self = 0;
	out->grid_ncols = out->grid_gap = out->grid_slot = 0;
	out->grid_auto = 0;
	out->g_rgap = 0;
	out->g_flow_col = 0;
	out->g_cols = out->g_rows = out->g_areas = 0;
	out->g_col = out->g_row = out->g_area = 0;
	out->aspect_w = out->aspect_h = 0;
	out->pos = out->left_set = out->top_set = 0;
	out->right_set = out->bottom_set = 0;
	out->left_pct = out->top_pct = out->right_pct = out->bottom_pct = 0;
	out->left = out->top = out->right = out->bottom = 0;
	out->z_index = 0;
	out->z_set = 0;
	out->tx = out->ty = 0;
	out->tx_pct = out->ty_pct = 0;
	out->transform_set = 0;
	out->opacity = 255;
	out->tr_mask = 0;
	out->tr_ms = 0;
	out->tr_ease = BR_EASE_EASE;
	out->transform_scale = 0;
	out->scale_x = out->scale_y = 100;
	out->rotate_x100 = 0;
	out->origin_x = out->origin_y = 50;
	out->origin_x_kind = out->origin_y_kind = 1;
	out->vis_hidden = out->opacity_hidden = 0;
	out->inline_flex = 0;
	out->overflow_hidden = 0;
	out->overflow_scroll = 0;
	out->content = 0;
	/* A pseudo-element is an anonymous inline box: none of the
	 * element's UA defaults or presentational hints apply to it. */
	tag = cascade_pe ? BR_TAG_SPAN : d->nodes[node].tag;
	out->display = br_tag_is_block(tag) ? BR_DISPLAY_BLOCK :
					      BR_DISPLAY_INLINE;
	for (i = 0; i < PROP_COUNT; i++) {
		best[i] = -1;
		best_imp[i] = -1;
	}

	if (!cascade_pe)
	switch (tag) {
	case BR_TAG_HEAD:
	case BR_TAG_TITLE:
	case BR_TAG_META:
	case BR_TAG_LINK:
	case BR_TAG_BASE:
	case BR_TAG_SCRIPT:
	case BR_TAG_STYLE:
	case BR_TAG_NOSCRIPT:                   /* scripting is always on */
	case BR_TAG_TEMPLATE:                   /* inert until cloned by script */
		out->display = BR_DISPLAY_NONE;
		break;
	case BR_TAG_BODY:
		/* The UA default: the page itself has no gutter, so a site's
		 * `body { margin: 0 }` really starts at the canvas edge. */
		out->mt = out->mb = out->ml = out->mr = 8;
		break;
	case BR_TAG_P:
		/* Chrome UA: p { margin-block: 1em } (relative to the p's
		 * own font size). */
		out->mt = out->mb = 100;
		out->mp_unit[0] = out->mp_unit[2] = 2;
		break;
	case BR_TAG_H1:
		/* Chrome UA headings are em-relative to the parent (so a
		 * 14px page gets a 21px h2, not 24px) and carry em margins. */
		out->font_raw = 200; out->font_unit = 2;
		out->bold = 1;
		out->mt = out->mb = 67;
		out->mp_unit[0] = out->mp_unit[2] = 2;
		break;
	case BR_TAG_H2:
		out->font_raw = 150; out->font_unit = 2;
		out->bold = 1;
		out->mt = out->mb = 83;
		out->mp_unit[0] = out->mp_unit[2] = 2;
		break;
	case BR_TAG_H3: case BR_TAG_H4: case BR_TAG_H5: case BR_TAG_H6:
		out->bold = 1;
		out->font_unit = 2;
		out->mp_unit[0] = out->mp_unit[2] = 2;
		if (tag == BR_TAG_H3) {
			out->font_raw = 117;
			out->mt = out->mb = 100;
		} else if (tag == BR_TAG_H4) {
			out->font_raw = 100;
			out->mt = out->mb = 133;
		} else if (tag == BR_TAG_H5) {
			out->font_raw = 83;
			out->mt = out->mb = 167;
		} else {
			out->font_raw = 67;
			out->mt = out->mb = 233;
		}
		break;
	case BR_TAG_UL: case BR_TAG_OL:
		out->mt = out->mb = 100;
		out->mp_unit[0] = out->mp_unit[2] = 2;
		out->pl = 40;
		break;
	case BR_TAG_LI:
		out->list_item = 1;
		break;
	case BR_TAG_HR:
		/* Chrome UA: hr is a block with 0.5em margins and a 1px inset
		 * border; author CSS (Pankow's border:0 + border-top)
		 * overrides it. */
		out->mt = out->mb = 50;
		out->mp_unit[0] = out->mp_unit[2] = 2;
		out->border_w[0] = out->border_w[2] = 1;
		out->border_c[0] = out->border_c[2] = 0x8410;
		break;
	case BR_TAG_BLOCKQUOTE:
		out->mt = out->mb = 100;
		out->mp_unit[0] = out->mp_unit[2] = 2;
		out->ml = out->mr = 40;
		break;
	case BR_TAG_PRE:
		out->mt = out->mb = 13;
		out->mono = 1;
		out->font_face = 0;
		out->font_px = 13;
		/* Chrome's generic monospace (Noto Sans Mono here) has a
		 * ~1.38 line-height; author sheets that set line-height
		 * (`.code-block code { line-height: 1.5 }`) override it. */
		out->line_h_pct = 138;
		if (!theme_light) {
			out->has_bg = 1;
			out->bg = theme_panel;
		}
		break;
	case BR_TAG_CENTER:
		out->align = BR_ALIGN_CENTER;
		break;
	case BR_TAG_A:
		out->color = theme_link; out->underline = 1;
		break;
	case BR_TAG_B: case BR_TAG_STRONG:
		out->bold = 1;
		break;
	case BR_TAG_I: case BR_TAG_EM:
		out->italic = 1;
		break;
	case BR_TAG_U:
		out->underline = 1;
		break;
	case BR_TAG_S: case BR_TAG_STRIKE:
		out->strike = 1;
		break;
	case BR_TAG_CODE:
		/* Chrome's UA sheet gives code only the monospace font, no
		 * colour; the old purple tinted every inline code chip on
		 * pages with their own colour scheme (Pankow's docs). */
		out->mono = 1;
		out->font_face = 0;
		break;
	case BR_TAG_SMALL:
		out->font_px = 13;
		break;
	case BR_TAG_BIG:
		out->font_px = 20;
		break;
	case BR_TAG_TD: case BR_TAG_TH:
		out->pr = 12;
		/* A cell establishes left-aligned content even inside a legacy
		 * <center> (HN's outer page wrapper); author CSS/align below
		 * can still override this. */
		out->align = BR_ALIGN_LEFT;
		break;
	case BR_TAG_VIDEO:
		out->display = BR_DISPLAY_BLOCK;
		break;
	case BR_TAG_AUDIO:
		/* The inline player is a block box (see layout_block(): the
		 * <audio> branch paints it and advances the flow). */
		out->display = BR_DISPLAY_BLOCK;
		break;
	case BR_TAG_SVG:
		/* An SVG is a replaced inline box, like <img>: Docusaurus'
		 * external-link icon follows its link text on the same line.
		 * Flex rows still treat it as an item (flex_wants_row). */
		out->display = BR_DISPLAY_INLINE;
		break;
	case BR_TAG_INPUT: case BR_TAG_TEXTAREA: case BR_TAG_SELECT:
	case BR_TAG_BUTTON:
		/* Chrome form controls do not inherit the page's font: the
		 * UA sheet gives them a 13.33px system font unless author CSS
		 * sets one (Pankow's buttons opt back into Inter with
		 * font-family: inherit). */
		out->font_px = 13;
		out->bold = 0;
		out->italic = 0;
		out->mono = 0;
		out->font_face = 0;
		break;
	default:
		break;
	}

	/* Legacy bgcolor/align attributes (tables/cells/body) are
	 * presentational hints; author CSS still wins because it is applied
	 * below. */
	if (!cascade_pe) {
		unsigned short bgc;
		const char *bga = br_find_attr(d, node, "bgcolor");
		const char *ala = br_find_attr(d, node, "align");

		if (bga && parse_color(bga, s_len(bga), &bgc)) {
			out->bg = bgc;
			out->has_bg = 1;
		}
		if (ala) {
			if (same_string(ala, "right"))
				out->align = BR_ALIGN_RIGHT;
			else if (same_string(ala, "center"))
				out->align = BR_ALIGN_CENTER;
			else if (same_string(ala, "left"))
				out->align = BR_ALIGN_LEFT;
		}
	}

	/* presentational <font color>: author CSS below still wins */
	if (!cascade_pe && d->nodes[node].color_off) {
		unsigned short c;
		const char *v = attr_ptr(d, d->nodes[node].color_off);
		if (parse_color(v, s_len(v), &c))
			out->color = c;
	}
	/* SVG presentation attributes; CSS declarations still win below. */
	if (!cascade_pe && in_svg(d, node)) {
		const char *fa = br_find_attr(d, node, "fill");
		const char *sa = br_find_attr(d, node, "stroke");
		const char *wa = br_find_attr(d, node, "stroke-width");
		const char *ra = br_find_attr(d, node, "fill-rule");
		const char *ca = br_find_attr(d, node, "color");
		unsigned short c;
		int mode;

		if (ca && parse_color(ca, s_len(ca), &c))
			out->color = c;
		if (fa && (mode = paint_mode(fa, s_len(fa), &c)) != 0) {
			out->fill_mode = (unsigned char)mode;
			if (mode == BR_PAINT_COLOR)
				out->fill = c;
		}
		if (sa && (mode = paint_mode(sa, s_len(sa), &c)) != 0) {
			out->stroke_mode = (unsigned char)mode;
			if (mode == BR_PAINT_COLOR)
				out->stroke = c;
		}
		if (wa) {
			int sw = svg_len16(wa, s_len(wa));

			if (sw >= 0)
				out->stroke_w = (unsigned short)sw;
		}
		if (ra)
			out->fill_evenodd = same_string(ra, "evenodd");
	}

	/* UA behaviour for a closed <details>: only its <summary> is shown.
	 * Author CSS below can still override this. */
	if (!cascade_pe && tag != BR_TAG_SUMMARY && d->nodes[node].parent) {
		unsigned int p = d->nodes[node].parent;

		if (p < d->nnode && d->nodes[p].tag == BR_TAG_DETAILS &&
		    !br_find_attr(d, p, "open"))
			out->display = BR_DISPLAY_NONE;
	}

	rule_collect(d, node);
	pe_seen = cascade_pe_seen;
	css_env_build(d);
	for (i = 0; i < nrule_matches; i++) {
		struct br_rule *r = &d->rules[rule_matches[i].idx];
		int spec = rule_matches[i].spec;
		int spec_imp = rule_matches[i].spec_imp;
		unsigned int k;

		if ((r->var_scope & BR_RULE_USES_SCOPED) && css_env_active) {
			/* Re-expand against this element's variables. */
			struct br_decl decls[BR_DECLS];
			unsigned int nd;

			parse_decls(d, attr_ptr(d, r->raw_off), r->raw_len,
				    decls, &nd);
			for (k = 0; k < nd; k++)
				cascade_decl(out, &decls[k], spec, spec_imp,
					     best, best_imp, parent);
			continue;
		}
		for (k = 0; k < r->nd; k++)
			cascade_decl(out, &d->decls[r->d_off + k], spec,
				     spec_imp, best, best_imp, parent);
	}
	css_env_active = 0;
	css_nlocal = 0;

	if (!cascade_pe && d->nodes[node].style_off) {
		struct br_decl decls[BR_DECLS];
		unsigned int nd, k;
		const char *v = attr_ptr(d, d->nodes[node].style_off);

		parse_decls(d, v, s_len(v), decls, &nd);
		for (k = 0; k < nd; k++)
			cascade_decl(out, &decls[k],
				     CASCADE_INLINE * CASCADE_BAND,
				     CASCADE_INLINE * CASCADE_BAND, best,
				     best_imp, parent);
	}

	if (out->font_unit) {
		int px = out->font_raw;

		if (out->font_unit == 2)
			px = parent->font_px * out->font_raw / 100;
		else if (out->font_unit == 3)
			px = root_font_px * out->font_raw / 100;
		else if (out->font_unit == 4)
			px = parent->font_px * out->font_raw / 10000;
		if (px < 8)
			px = 8;
		if (px > 72)
			px = 72;
		out->font_px = (unsigned char)px;
	}
	resolve_size_units(out);
	if (!cascade_pe && (d->nodes[node].flags & BR_NODE_HIDDEN))
		out->display = BR_DISPLAY_NONE;
	/* Invisible in-flow content is dropped (it would otherwise take
	 * space this engine cannot hide well).  An absolute/fixed box keeps
	 * its display: it moves nothing, and scripts measure it while it is
	 * still transparent (Bootstrap's tooltip is `opacity: 0` until it
	 * gets `.in`).  The layout lays it out without painting it. */
	if (((out->vis_hidden || out->opacity_hidden) &&
	     out->pos != 1 && out->pos != 2) ||
	    (out->overflow_hidden && out->height_kind == 1 &&
	     out->height == 0))
		out->display = BR_DISPLAY_NONE;

	if (cascade_pe)
		return;
	d->nodes[node].style = *out;
	d->nodes[node].style_valid = 1;
	/* No ::before/::after rule with `content` matches: mark the
	 * pseudo-elements checked and absent (br_pseudo's pe_state bits). */
	if (!(pe_seen & 1))
		d->nodes[node].pe_state = (unsigned char)
			((d->nodes[node].pe_state & ~3) | 1);
	if (!(pe_seen & 2))
		d->nodes[node].pe_state = (unsigned char)
			((d->nodes[node].pe_state & ~12) | 4);
}

unsigned int br_pseudo(struct br_doc *d, unsigned int node, int pe,
		       const struct br_style *elem, struct br_style *out,
		       char *buf, unsigned int cap)
{
	struct br_node *n;
	unsigned char chk = pe == 1 ? 1 : 4, has = (unsigned char)(chk << 1);
	const char *c;
	unsigned int len = 0;

	if (d->ndirty || d->dirty_all)
		dirty_flush(d);
	if (out) {
		out->content = 0;
		out->display = BR_DISPLAY_NONE;
	}
	if (!d || !d->npe_rules || node >= d->nnode || !cap ||
	    (pe != 1 && pe != 2))
		return 0;
	n = &d->nodes[node];
	if (n->type != BR_NODE_ELEM ||
	    ((n->pe_state & chk) && !(n->pe_state & has)))
		return 0;
	cascade_pe = pe;
	css_pe_env_collect(d, node);
	br_style_for(d, node, elem, out);
	css_npe_env = 0;
	cascade_pe = 0;
	if (out->content == BR_CONTENT_EMPTY) {
		/* No text; the caller may still draw the box (an icon
		 * with a size and a background image). */
		buf[0] = '\0';
		n->pe_state |= chk;
		if (out->display != BR_DISPLAY_NONE &&
		    (out->width_kind || out->height_kind ||
		     (out->aspect_w && out->aspect_h)) &&
		    (out->has_bg || out->bg_image))
			n->pe_state |= has;
		else
			out->display = BR_DISPLAY_NONE;
		return 0;
	}
	if (out->content && out->display != BR_DISPLAY_NONE &&
	    out->pos != 1 && out->pos != 2) {
		c = attr_ptr(d, d->content_off[out->content - 1]);
		while (*c && len + 1 < cap) {
			if (*c == '\001') {
				char name[32];
				unsigned int k = 0;
				const char *v;

				c++;
				while (*c && *c != '\002' && k + 1 < sizeof(name))
					name[k++] = *c++;
				name[k] = '\0';
				if (*c == '\002')
					c++;
				v = br_find_attr(d, node, name);
				while (v && *v && len + 1 < cap)
					buf[len++] = *v++;
				continue;
			}
			buf[len++] = *c++;
		}
	}
	buf[len] = '\0';
	n->pe_state |= chk;
	if (len)
		n->pe_state |= has;
	return len;
}

/* ---- HTML parser ---- */

static void stack_recount_pre(struct br_doc *d, unsigned short *stack,
			      unsigned int sp, int *pre)
{
	unsigned int i;

	*pre = 0;
	for (i = 1; i <= sp; i++)
		if (d->nodes[stack[i]].tag == BR_TAG_PRE)
			(*pre)++;
}

static void implicit_close(struct br_doc *d, unsigned short *stack,
			   unsigned int *sp, unsigned int tag)
{
	while (*sp > 0) {
		unsigned int top = d->nodes[stack[*sp]].tag;

		if (top == BR_TAG_P && br_tag_is_block(tag)) {
			(*sp)--;
			continue;
		}
		if (top == BR_TAG_LI && tag == BR_TAG_LI) {
			(*sp)--;
			continue;
		}
		if ((top == BR_TAG_TD || top == BR_TAG_TH) &&
		    (tag == BR_TAG_TD || tag == BR_TAG_TH || tag == BR_TAG_TR)) {
			(*sp)--;
			continue;
		}
		if (top == BR_TAG_TR && tag == BR_TAG_TR) {
			(*sp)--;
			continue;
		}
		break;
	}
}

static int has_attr_token(const char *s, unsigned int len, const char *name)
{
	unsigned int i, n = s_len(name);

	for (i = 0; i + n <= len; i++) {
		if (i && !is_space(s[i - 1]) && s[i - 1] != '/')
			continue;
		if (!ci_eq_n(s + i, name, n))
			continue;
		if (i + n == len || is_space(s[i + n]) || s[i + n] == '=')
			return 1;
	}
	return 0;
}

static int stack_has_svg(const struct br_doc *d,
			 const unsigned short *stack, unsigned int sp)
{
	unsigned int k;

	for (k = 0; k <= sp && k < 64; k++)
		if (d->nodes[stack[k]].tag == BR_TAG_SVG)
			return 1;
	return 0;
}

/* Skip an element subtree by finding its closing tag.  Used for SVG
 * <title>/<desc>/<metadata> metadata, which must not enter the flow or
 * overwrite the document title. */
static unsigned int skip_element(const char *html, unsigned int len,
				 unsigned int i, const char *name,
				 unsigned int n)
{
	char close[40];
	unsigned int k = 0, p;

	close[k++] = '<';
	close[k++] = '/';
	while (k < sizeof(close) - 1 && n--)
		close[k++] = *name++;
	p = (unsigned int)find_ci(html, len, close, k, i);
	if ((int)p < 0)
		return len;
	p += k;
	while (p < len && html[p] != '>')
		p++;
	if (p < len)
		p++;
	return p;
}

/* Store a <script src=...> value in the attribute arena.  Kept separate from
 * parse_attrs() so script-only attributes cannot be confused with the
 * value/d attributes that also use src_off on other elements. */
static unsigned int script_src_attr(struct br_doc *d, const char *s,
				    unsigned int len)
{
	unsigned int i = 0;

	while (i < len) {
		unsigned int ns, ne, vs, ve;
		char quote = 0;

		while (i < len && is_space(s[i]))
			i++;
		if (i >= len || s[i] == '/')
			break;
		ns = i;
		while (i < len && !is_space(s[i]) && s[i] != '=' && s[i] != '>')
			i++;
		ne = i;
		while (i < len && is_space(s[i]))
			i++;
		if (i >= len || s[i] != '=')
			continue;
		i++;
		while (i < len && is_space(s[i]))
			i++;
		if (i < len && (s[i] == '"' || s[i] == '\'')) {
			quote = s[i++];
			vs = i;
			while (i < len && s[i] != quote)
				i++;
			ve = i;
			if (i < len)
				i++;
		} else {
			vs = i;
			while (i < len && !is_space(s[i]) && s[i] != '>')
				i++;
			ve = i;
		}
		if (ne > ns && ci_eq_n(s + ns, "src", ne - ns))
			return store_attr(d, s + vs, ve - vs, BR_URL_ATTR_MAX);
	}
	return 0;
}

/* JavaScript only: skip structured-data/template script blocks (JSON-LD,
 * application/json, text/template, ...) and non-JS type values.  External
 * src scripts are allowed; the browser fetches them separately.  Returns 1
 * for a classic script, 2 for type="module", 0 to skip (also for a
 * `nomodule` fallback, since module scripts run). */
/* 0: not a script we run, 1 classic, 2 module, 3 import map.  *flags gets
 * BR_SCRIPT_DEFER/ASYNC from the attributes. */
static int script_is_javascript(const char *s, unsigned int len,
				unsigned int *flags)
{
	int kind = 1;

	unsigned int i = 0;

	while (i < len) {
		unsigned int ns, ne, vs = 0, ve = 0;
		char quote = 0;
		int has_val = 0;

		while (i < len && is_space(s[i]))
			i++;
		if (i >= len)
			break;
		ns = i;
		while (i < len && !is_space(s[i]) && s[i] != '=' && s[i] != '/')
			i++;
		ne = i;
		while (i < len && is_space(s[i]))
			i++;
		if (i < len && s[i] == '=') {
			i++;
			while (i < len && is_space(s[i]))
				i++;
			if (i < len && (s[i] == '"' || s[i] == '\'')) {
				quote = s[i++];
				vs = i;
				while (i < len && s[i] != quote)
					i++;
				ve = i;
				if (i < len)
					i++;
			} else {
				vs = i;
				while (i < len && !is_space(s[i]) && s[i] != '/')
					i++;
				ve = i;
			}
			has_val = 1;
		} else if (i == ne) {
			i++;
		}
		if (ne - ns == 8 && ci_eq_n(s + ns, "nomodule", 8))
			return 0;
		if (ne - ns == 5 && ci_eq_n(s + ns, "defer", 5))
			*flags |= BR_SCRIPT_DEFER;
		if (ne - ns == 5 && ci_eq_n(s + ns, "async", 5))
			*flags |= BR_SCRIPT_ASYNC;
		if (ne - ns == 4 && ci_eq_n(s + ns, "type", 4)) {
			unsigned int vn = has_val ? ve - vs : 0;

			if (vn == 0)
				continue;
			if (vn == 6 && ci_eq_n(s + vs, "module", 6)) {
				kind = 2;
				continue;
			}
			if (vn == 9 && ci_eq_n(s + vs, "importmap", 9)) {
				kind = 3;
				continue;
			}
			if ((vn == 15 && ci_eq_n(s + vs, "text/javascript", 15)) ||
			    (vn == 22 &&
			     ci_eq_n(s + vs, "application/javascript", 22)) ||
			    (vn == 15 && ci_eq_n(s + vs, "text/ecmascript", 15)) ||
			    (vn == 22 &&
			     ci_eq_n(s + vs, "application/ecmascript", 22)))
				continue;
			return 0;
		}
	}
	if (kind == 3)
		*flags = BR_SCRIPT_IMPORTMAP;
	else if (kind == 2)
		*flags |= BR_SCRIPT_DEFER;
	return kind;
}

static int br_parse_pass(struct br_doc *d, const char *html,
			 unsigned int len)
{
	unsigned short stack[64];
	unsigned int sp = 0;
	unsigned int i = 0;
	int pre = 0;
	unsigned int css_len = 0;

	if (!d)
		return -1;
	if (!d->nodes)
		br_doc_init(d);
	if (!d->nodes || !d->text || !d->attrs)
		return -1;
	/* Size the node arena for this page: about two nodes per tag (text
	 * runs) plus headroom for script-built DOM, so a small page does not
	 * pay for the 32K-node worst case (~10 MB of the 64 MB heap). */
	{
		unsigned int k, tags = 0, want;

		for (k = 0; k + 1 < len; k++)
			if (html[k] == '<' && html[k + 1] != '/')
				tags++;
		want = tags * 2 + 8192;
		if (want < BR_NODES_MIN)
			want = BR_NODES_MIN;
		if (want > BR_MAX_NODES)
			want = BR_MAX_NODES;
		if (want > d->node_cap) {
			struct br_node *nn = malloc(want * sizeof(*d->nodes));

			if (nn) {
				free(d->nodes);
				d->nodes = nn;
				d->node_cap = want;
			}
		}
	}
	doc_reset(d);
	d->script_src = html;
	stack[0] = 0;
	d->nodes[0].type = BR_NODE_ELEM;
	d->nodes[0].tag = BR_TAG_UNKNOWN;

	while (i < len) {
		if (html[i] != '<') {
			unsigned int st = i;

			while (i < len && html[i] != '<')
				i++;
			if (sp <= 63)
				append_text(d, stack[sp], html + st, i - st, pre);
			continue;
		}

		if (i + 3 < len && html[i + 1] == '!' && html[i + 2] == '-' &&
		    html[i + 3] == '-') {
			int p = find_ci(html, len, "-->", 3, i + 4);
			unsigned int end = p >= 0 ? (unsigned int)p : len;

			/* Comments stay in the tree (display: none): Svelte
			 * and other hydrating frameworks walk the server
			 * markup with firstChild/nextSibling and expect their
			 * <!--[--> / <!--]--> markers there. */
			if (sp <= 63) {
				unsigned int h = br_create_comment(d,
					html + i + 4,
					end > i + 4 ? end - i - 4 : 0);

				if (h)
					br_append_child(d, stack[sp], h);
			}
			i = p >= 0 ? (unsigned int)p + 3 : len;
			continue;
		}
		if (i + 1 < len && (html[i + 1] == '!' || html[i + 1] == '?')) {
			while (i < len && html[i] != '>')
				i++;
			if (i < len)
				i++;
			continue;
		}
		if (i + 1 < len && html[i + 1] == '/') {
			unsigned int ns = i + 2, ne, tag, k, n;
			char name[64];

			while (ns < len && is_space(html[ns]))
				ns++;
			ne = ns;
			while (ne < len && is_ident(html[ne]))
				ne++;
			if (ne == ns) {
				i++;
				continue;
			}
			n = ne - ns;
			if (n >= sizeof(name))
				n = sizeof(name) - 1;
			for (k = 0; k < n; k++)
				name[k] = html[ns + k];
			name[n] = '\0';
			tag = br_tag_from_name(name);
			i = ne;
			while (i < len && html[i] != '>')
				i++;
			if (i < len)
				i++;
			for (k = sp; k > 0; k--) {
				struct br_node *nd = &d->nodes[stack[k]];

				if (tag == BR_TAG_UNKNOWN) {
					const char *raw = attr_ptr(d, nd->name_off);

					if (nd->tag == BR_TAG_UNKNOWN &&
					    ci_eq_n(raw, name, n) &&
					    raw[n] == '\0') {
						sp = k - 1;
						break;
					}
				} else if (nd->tag == tag) {
					sp = k - 1;
					break;
				}
			}
			stack_recount_pre(d, stack, sp, &pre);
			continue;
		}

		/* start tag */
		{
			unsigned int ns = i + 1, ne, tag, k, n;
			char name[64];
			unsigned int attr_start, attr_end;
			int selfclose = 0;

			while (ns < len && is_space(html[ns]))
				ns++;
			ne = ns;
			while (ne < len && (is_ident(html[ne]) || html[ne] == ':'))
				ne++;
			if (ne == ns) {
				/* stray '<' */
				append_text(d, stack[sp], html + i, 1, pre);
				i++;
				continue;
			}
			n = ne - ns;
			if (n >= sizeof(name))
				n = sizeof(name) - 1;
			for (k = 0; k < n; k++)
				name[k] = html[ns + k];
			name[n] = '\0';
			tag = br_tag_from_name(name);

			attr_start = ne;
			{
				unsigned int q = ne;
				char quote = 0;
				while (q < len) {
					char c = html[q];
					if (quote) {
						if (c == quote)
							quote = 0;
					} else if (c == '"' || c == '\'') {
						quote = c;
					} else if (c == '>') {
						break;
					}
					q++;
				}
				attr_end = q;
				/* `/>` closes the tag only when the slash is
				 * not the end of an unquoted attribute value:
				 * Docusaurus writes `<a href=/installation/>`,
				 * which used to self-close the link and leave
				 * its label outside it. */
				if (q > attr_start && html[q - 1] == '/' &&
				    (q - 1 == attr_start ||
				     is_space(html[q - 2]) ||
				     html[q - 2] == '"' || html[q - 2] == '\''))
					selfclose = 1;
				i = q < len ? q + 1 : len;
			}
			if (tag == BR_TAG_SCRIPT) {
				int p = find_ci(html, len, "</script", 8, i);
				unsigned int end = p >= 0 ? (unsigned int)p : len;
				unsigned int idx;
				struct br_script *script = 0;

				unsigned int sflags = 0;
				int kind = script_is_javascript(html + attr_start,
							attr_end - attr_start,
							&sflags);

				if (kind) {
					if (d->nscripts < BR_MAX_SCRIPTS) {
						script = &d->scripts[d->nscripts++];
						script->module = kind == 2;
						script->flags = sflags;
						script->node = 0;
						script->off = i;
						script->len = end > i ? end - i : 0;
						script->src_off = script_src_attr(
							d, html + attr_start,
							attr_end - attr_start);
					} else {
						d->scripts_truncated = 1;
					}
				}
				/* Keep the element in the DOM even though its body is
				 * executed separately: scripts (Piwik, analytics)
				 * insert a sibling after getElementsByTagName('script')
				 * [0], and the element must exist for that to work. */
				idx = node_append(d, stack[sp], BR_NODE_ELEM,
						  (unsigned char)tag);
				if (idx)
					parse_attrs(d, &d->nodes[idx],
						    html + attr_start,
						    attr_end - attr_start);
				if (script)
					script->node = idx;
				if (idx && !kind && end > i)
					append_raw_text(d, idx, html + i, end - i);
				i = p >= 0 ? (unsigned int)p + 8 : len;
				while (i < len && html[i] != '>')
					i++;
				if (i < len)
					i++;
				continue;
			}
			/* Scripting is always enabled, so <noscript> is a
			 * raw-text element (HTML "in head/in body, scripting
			 * flag set"): its markup must not reach the DOM or the
			 * cascade.  google.com puts a meta refresh and
			 * `table,div,span,p{display:none}` in one, which hid
			 * the whole page and left only the "click here" link. */
			if (tag == BR_TAG_NOSCRIPT && !selfclose) {
				int p = find_ci(html, len, "</noscript", 10, i);
				unsigned int end = p >= 0 ? (unsigned int)p : len;
				unsigned int idx;

				idx = node_append(d, stack[sp], BR_NODE_ELEM,
						  (unsigned char)tag);
				if (idx) {
					parse_attrs(d, &d->nodes[idx],
						    html + attr_start,
						    attr_end - attr_start);
					if (end > i)
						append_raw_text(d, idx, html + i,
								end - i);
				}
				i = p >= 0 ? (unsigned int)p + 10 : len;
				while (i < len && html[i] != '>')
					i++;
				if (i < len)
					i++;
				continue;
			}
			if (stack_has_svg(d, stack, sp) &&
			    (tag == BR_TAG_TITLE ||
			     (tag == BR_TAG_UNKNOWN &&
			      (ci_eq_n(name, "desc", 4) ||
			       ci_eq_n(name, "metadata", 8))))) {
				i = skip_element(html, len, i, name, n);
				continue;
			}
			/* A closed <details> is collapsed at style time, not
			 * parse time: the <summary> (the hamburger button on
			 * tagesschau and many mobile menus) must stay in the
			 * DOM. */
			if (tag == BR_TAG_STYLE) {
				int p = find_ci(html, len, "</style", 7, i);
				unsigned int end = p >= 0 ? (unsigned int)p : len;
				unsigned int cend = end;
				unsigned int idx;

				while (cend > i && is_space(html[cend - 1]))
					cend--;
				if (css_len + (cend - i) + 2 < BR_CSS_SIZE) {
					for (k = i; k < cend; k++)
						css_store[css_len++] = html[k];
					css_store[css_len++] = '\n';
				}
				/* The CSS is collected above, but keep a display:none
				 * element so getElementsByTagName('style')/parentNode
				 * behave like a real document. */
				idx = node_append(d, stack[sp], BR_NODE_ELEM,
						  (unsigned char)tag);
				if (idx)
					parse_attrs(d, &d->nodes[idx],
						    html + attr_start,
						    attr_end - attr_start);
				i = p >= 0 ? (unsigned int)p + 7 : len;
				while (i < len && html[i] != '>')
					i++;
				if (i < len)
					i++;
				continue;
			}
			if (tag == BR_TAG_TITLE) {
				int p = find_ci(html, len, "</title", 7, i);
				unsigned int end = p >= 0 ? (unsigned int)p : len;
				unsigned int tn = 0;
				char tmp[BR_TITLE_MAX];

				tn = decode_text(html + i, end - i, tmp,
						 sizeof(tmp), 1);
				(void)tn;
				s_copy(d->title, tmp, sizeof(d->title));
				i = p >= 0 ? (unsigned int)p + 7 : len;
				while (i < len && html[i] != '>')
					i++;
				if (i < len)
					i++;
				continue;
			}

			if (tag == BR_TAG_BR || tag == BR_TAG_HR ||
			    tag == BR_TAG_IMG || br_tag_is_void(tag)) {
				unsigned int idx;
				implicit_close(d, stack, &sp, tag);
				idx = node_append(d, stack[sp], BR_NODE_ELEM,
						  (unsigned char)tag);
				if (idx)
					parse_attrs(d, &d->nodes[idx],
						    html + attr_start,
						    attr_end - attr_start);
				continue;
			}

			if (sp >= 63) {
				d->truncated = 1;
				continue;
			}
			implicit_close(d, stack, &sp, tag);
			{
				unsigned int idx = node_append(d, stack[sp],
							       BR_NODE_ELEM,
							       (unsigned char)tag);
				if (!idx)
					continue;
				parse_attrs(d, &d->nodes[idx],
					    html + attr_start,
					    attr_end - attr_start);
				if (tag == BR_TAG_UNKNOWN)
					d->nodes[idx].name_off =
						store_attr(d, name, n, 63);
				/* HTML ignores the self-closing flag on a
				 * normal element (`<div/>` opens a div); only
				 * SVG content (and unknown/custom tags, kept
				 * as before) honours it. */
				if (selfclose && tag != BR_TAG_UNKNOWN &&
				    tag != BR_TAG_SVG &&
				    !stack_has_svg(d, stack, sp))
					selfclose = 0;
				if (!selfclose) {
					sp++;
					stack[sp] = (unsigned short)idx;
					if (tag == BR_TAG_PRE)
						pre++;
				}
			}
		}
	}

	d->inline_css_len = css_len;
	return 0;
}

/* Parse a page.  A document that (nearly) fills the node arena is parsed
 * again with layout-irrelevant whitespace runs dropped (ws_ignorable), so
 * huge pages (Sphinx docs: 16K tags) fit and keep room for script-built
 * nodes; normal pages keep every text node, since CSS can make blocks
 * inline (li { display: inline }) and then the spaces matter. */
int br_parse(struct br_doc *d, const char *html, unsigned int len)
{
	int rv;

	ws_prune = 0;
	rv = br_parse_pass(d, html, len);
	if (rv == 0 && d->nnode + 2048 > d->node_cap) {
		ws_prune = 1;
		rv = br_parse_pass(d, html, len);
		ws_prune = 0;
	}
	return rv;
}

int br_parse_plain(struct br_doc *d, const char *text, unsigned int len)
{
	if (!d->nodes)
		br_doc_init(d);
	if (!d->nodes || !d->text || !d->attrs)
		return -1;
	doc_reset(d);
	d->plain = 1;
	d->nodes[0].type = BR_NODE_ELEM;
	d->nodes[0].tag = BR_TAG_UNKNOWN;
	append_text(d, 0, text, len, 1);
	return 0;
}

/* A standalone image response: a synthetic document with one <img>.  The
 * caller decodes the already-fetched body into image slot 0 and sets the
 * returned node's img_index. */
unsigned int br_parse_image_doc(struct br_doc *d, const char *src)
{
	unsigned int idx;

	if (!d->nodes)
		br_doc_init(d);
	if (!d->nodes || !d->text || !d->attrs)
		return 0;
	doc_reset(d);
	d->nodes[0].type = BR_NODE_ELEM;
	d->nodes[0].tag = BR_TAG_UNKNOWN;
	idx = node_append(d, 0, BR_NODE_ELEM, BR_TAG_IMG);
	if (!idx)
		return 0;
	d->nodes[idx].src_off = store_attr(d, src, s_len(src), 220);
	return idx;
}
