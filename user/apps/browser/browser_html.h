/* browser_html: a small tolerant HTML tree + CSS cascade for the browser.
 *
 * Freestanding and independent of ngui: it parses a byte buffer into a static
 * node/string arena and resolves the subset of CSS the browser understands.
 * One document is live at a time (the browser is single-threaded). */
#ifndef BROWSER_HTML_H
#define BROWSER_HTML_H

#include "cursor_abi.h"

#define BR_CURSOR_AUTO 0

#define BR_MAX_NODES     32768
#define BR_NODES_MIN     8192    /* initial arena; br_parse() grows it */

/* CSS transitions the engine animates (br_style.tr_mask). */
#define BR_TR_OPACITY   1
#define BR_TR_TRANSFORM 2
#define BR_EASE_LINEAR  0
#define BR_EASE_EASE    1
#define BR_EASE_IN      2
#define BR_EASE_OUT     3
#define BR_EASE_IN_OUT  4
#define BR_TEXT_SIZE     2097152
#define BR_ATTR_SIZE     4194304
#define BR_CSS_SIZE      262144  /* inline <style> text; google.com has ~94 KB */
#define BR_MAX_RULES     32768
/* Declarations of all rules, shared by a selector list's rules. */
#define BR_DECL_POOL     196608
#define BR_RULE_FALLBACK 256
#define BR_MAX_FACES     16
#define BR_FACE_FAMILY   40
#define BR_FACE_URL      192
#define BR_MAX_VARS      512
#define BR_MAX_RAWV      4096    /* raw property values (grid templates) */
#define BR_MAX_LAYERS    48
/* br_style.content for `content: ""`: a box without generated text. */
#define BR_CONTENT_EMPTY 0x7FFF
#define BR_RULE_USES_SCOPED    1
#define BR_RULE_DEFINES_SCOPED 2
/* Generated `content` strings (one slot per rule): an icon font's
 * stylesheet declares one per icon and Font Awesome 6 has ~2000. */
#define BR_MAX_CONTENT   4096
#define BR_TAG_MAX       128
#define BR_RULE_HASH     1024
#define BR_DECLS         128
#define BR_TITLE_MAX     96
#define BR_MAX_SCRIPTS   96
/* href/src values: google.com links its main script with a ~3.7 KB URL.
 * Matches BR_URL_MAX in browser.c and UHTTP_PATH_MAX. */
#define BR_URL_ATTR_MAX  4095

/* Node types. */
#define BR_NODE_TEXT     0
#define BR_NODE_ELEM     1
#define BR_NODE_COMMENT  2
#define BR_NODE_FRAGMENT 3

/* Text-node flag: whitespace was preserved (<pre>). */
#define BR_NODE_PREFORMAT 1
/* Element flag: the HTML hidden attribute is present. */
#define BR_NODE_HIDDEN   2
/* Element flag: width_attr/height_attr hold an SVG viewBox. */
#define BR_NODE_VIEWBOX  4
/* Node is not part of the document tree (created or removed at runtime). */
#define BR_NODE_DETACHED 8
/* <script> element: already started (parser- or innerHTML-created, or run
 * once after a script inserted it); never run again. */
#define BR_NODE_SCRIPT_DONE 16

/* Extra attribute presence flags (data-collapse-*, state attributes).
 * Stored separately because struct br_style/selector matching needs them
 * but the node flags byte is already used. */
#define BR_ATTR_COLLAPSE_TARGET  0x01
#define BR_ATTR_COLLAPSE_TRIGGER 0x02
#define BR_ATTR_IS_OPEN          0x04
#define BR_ATTR_DISABLED         0x08
#define BR_ATTR_OPEN             0x10
#define BR_ATTR_INERT            0x20
#define BR_ATTR_ANCHOR_MIDDLE    0x40
#define BR_ATTR_ANCHOR_END       0x80

/* Display values in struct br_style. */
#define BR_DISPLAY_INLINE 0
#define BR_DISPLAY_BLOCK  1
#define BR_DISPLAY_NONE   2
#define BR_DISPLAY_FLEX   3
#define BR_DISPLAY_GRID   4
#define BR_DISPLAY_INLINE_BLOCK 5

#define BR_GRID_FIXED 16           /* grid_auto: fixed column count base */
/* Decl-only bit: display:inline-flex is FLEX plus st->inline_flex. */
#define BR_DISPLAY_INLINE_FLAG 0x40

/* Text alignment. */
#define BR_ALIGN_LEFT   0
#define BR_ALIGN_CENTER 1
#define BR_ALIGN_RIGHT  2

/* list-style-type; AUTO follows the parent ul/ol. */
#define BR_LIST_AUTO        0
#define BR_LIST_DISC        1
#define BR_LIST_CIRCLE      2
#define BR_LIST_SQUARE      3
#define BR_LIST_DECIMAL     4
#define BR_LIST_LOWER_ALPHA 5
#define BR_LIST_UPPER_ALPHA 6
#define BR_LIST_LOWER_ROMAN 7
#define BR_LIST_UPPER_ROMAN 8
#define BR_LIST_NONE        9

#define BR_BORDER_SOLID   0
#define BR_BORDER_DASHED  1
#define BR_BORDER_DOTTED  2

enum br_tag {
	BR_TAG_UNKNOWN = 0,
	BR_TAG_HTML, BR_TAG_HEAD, BR_TAG_BODY, BR_TAG_TITLE, BR_TAG_STYLE,
	BR_TAG_SCRIPT, BR_TAG_META, BR_TAG_LINK, BR_TAG_BASE, BR_TAG_NOSCRIPT,
	BR_TAG_P, BR_TAG_DIV, BR_TAG_SPAN, BR_TAG_A, BR_TAG_B, BR_TAG_STRONG,
	BR_TAG_I, BR_TAG_EM, BR_TAG_U, BR_TAG_CODE, BR_TAG_FONT, BR_TAG_SMALL,
	BR_TAG_BIG, BR_TAG_BR, BR_TAG_HR, BR_TAG_IMG, BR_TAG_PICTURE,
	BR_TAG_H1, BR_TAG_H2, BR_TAG_H3, BR_TAG_H4, BR_TAG_H5, BR_TAG_H6,
	BR_TAG_UL, BR_TAG_OL, BR_TAG_LI, BR_TAG_BLOCKQUOTE, BR_TAG_PRE,
	BR_TAG_CENTER, BR_TAG_TABLE, BR_TAG_THEAD, BR_TAG_TBODY, BR_TAG_TFOOT,
	BR_TAG_TR, BR_TAG_TD, BR_TAG_TH, BR_TAG_CAPTION,
	BR_TAG_FORM, BR_TAG_INPUT, BR_TAG_BUTTON, BR_TAG_LABEL, BR_TAG_SELECT,
	BR_TAG_OPTION, BR_TAG_TEXTAREA, BR_TAG_IFRAME, BR_TAG_SVG,
	BR_TAG_VIDEO, BR_TAG_AUDIO, BR_TAG_CANVAS, BR_TAG_OBJECT,
	BR_TAG_MAIN, BR_TAG_HEADER, BR_TAG_FOOTER, BR_TAG_NAV, BR_TAG_SECTION,
	BR_TAG_ARTICLE, BR_TAG_ASIDE, BR_TAG_FIGURE, BR_TAG_FIGCAPTION,
	BR_TAG_DETAILS, BR_TAG_SUMMARY, BR_TAG_DL, BR_TAG_DT, BR_TAG_DD,
	BR_TAG_ADDRESS, BR_TAG_MARK, BR_TAG_TIME, BR_TAG_ABBR, BR_TAG_CITE,
	BR_TAG_Q, BR_TAG_S, BR_TAG_STRIKE, BR_TAG_SUB, BR_TAG_SUP,
	BR_TAG_BGSOUND, BR_TAG_EMBED, BR_TAG_PARAM, BR_TAG_SOURCE,
	BR_TAG_TRACK, BR_TAG_WBR, BR_TAG_AREA, BR_TAG_COL, BR_TAG_COLGROUP,
	BR_TAG_TEMPLATE
};

struct br_style {
	unsigned short color;
	unsigned short accent;      /* accent-color (e.g. range sliders) */
	unsigned short bg;
	unsigned short border_c[4]; /* top, right, bottom, left */
	unsigned short bg_image;    /* 1-based background URL, 0 none */
	unsigned char bg_repeat;    /* 0 repeat, 1 no-repeat, 2 repeat-x, 3 repeat-y */
	unsigned char bg_pos_x_kind, bg_pos_y_kind; /* 0 px, 1 percent */
	signed short bg_pos_x, bg_pos_y;
	unsigned char bg_size_kind; /* 0 auto/stretch, 1 px, 2 percent, 3 cover, 4 contain */
	unsigned short bg_size_w, bg_size_h;
	unsigned char accent_set;
	/* Single effective box-shadow (multiple CSS layers are folded
	 * into one weighted shadow). */
	signed short shadow_x, shadow_y;
	unsigned char shadow_blur, shadow_a, shadow_set;
	signed char shadow_spread;
	unsigned short shadow_c;
	unsigned char has_bg;
	unsigned char bg_alpha;     /* background-alpha: 0..255 (255 opaque) */
	unsigned char bg_set;       /* author set background (colour or transparent) */
	unsigned char font_px;      /* 8..48 */
	unsigned short font_raw;    /* font-size before unit resolution */
	unsigned char font_unit;    /* 0 inherited, 1 px, 2 em, 3 rem, 4 % */
	unsigned char bold;
	unsigned char italic;
	unsigned char mono;
	unsigned char font_face;    /* 1-based @font-face id, 0 = built-in */
	unsigned char underline;
	unsigned char strike;       /* text-decoration: line-through */
	unsigned char overline;     /* text-decoration: overline */
	unsigned char align;        /* BR_ALIGN_* */
	unsigned char display;      /* BR_DISPLAY_* */
	unsigned char vis_hidden, opacity_hidden, overflow_hidden;
	unsigned char overflow_scroll; /* overflow-y: auto|scroll */
	unsigned char float_left;   /* float: left/right */
	unsigned char clear;        /* 0 none, 1 left, 2 right, 3 both */
	unsigned char flex_grow;    /* flex-grow, 0..100 */
	unsigned char flex_shrink;  /* flex-shrink, 0 = don't shrink */
	unsigned char flex_col;     /* flex-direction: column */
	unsigned char flex_rev;     /* flex-direction: row-reverse */
	unsigned char flex_wrap;    /* flex-wrap: wrap */
	unsigned char justify;      /* 0 start, 1 center, 2 end, 3 between, 4 around */
	unsigned char align_items;  /* 0 stretch, 1 center, 2 end, 3 start */
	unsigned char align_self;   /* 0 auto, else align_items + 1 */
	unsigned char grid_ncols;   /* 1 or 2 supported */
	unsigned char grid_gap;     /* column gap, px */
	unsigned char g_rgap;       /* row gap, px */
	unsigned char g_flow_col;   /* grid-auto-flow: column */
	/* CSS grid, as raw values (br_rawv() index, 0 = none): the general
	 * grid layout parses them with the container's width at hand. */
	unsigned short g_cols, g_rows, g_areas;  /* grid-template-* */
	unsigned short g_col, g_row, g_area;     /* item placement */
	unsigned char grid_slot;    /* 0 auto, 1 full, 2 left, 3 right */
	unsigned char grid_auto;    /* 1: repeat(auto-fit, minmax(width, 1fr));
				     * BR_GRID_FIXED + N: N equal columns */
	unsigned char pos;          /* 0 static, 1 absolute, 2 fixed, 3 relative */
	unsigned char left_set, top_set, right_set, bottom_set;
	unsigned char left_pct, top_pct, right_pct, bottom_pct;
	signed short left, top, right, bottom;
	signed short z_index;
	unsigned char z_set;
	signed short tx, ty;
	unsigned char tx_pct, ty_pct; /* tx/ty are percent of the own box */
	unsigned char transform_set;
	unsigned char opacity;      /* 0..255 (255 opaque); not inherited */
	unsigned char tr_mask;      /* BR_TR_*: transitioned properties */
	unsigned char tr_ease;      /* BR_EASE_* */
	unsigned short tr_ms;       /* transition duration */
	unsigned char transform_scale; /* scale()/rotate() paint hint */
	signed short scale_x, scale_y; /* hundredths, 100 = 1.0 */
	signed short rotate_x100;      /* hundredths of a degree */
	signed short origin_x, origin_y;
	unsigned char origin_x_kind, origin_y_kind; /* 0 px, 1 percent */
	unsigned char no_bullet;    /* list-style: none (inherited) */
	unsigned char list_style;   /* BR_LIST_* (inherited from ul/ol) */
	unsigned char list_item;    /* li marker is drawn */
	unsigned char nowrap;       /* white-space: nowrap (inherited) */
	unsigned char uppercase;    /* text-transform: uppercase (inherited) */
	unsigned char pe_none;      /* pointer-events: none (inherited) */
	unsigned char cursor;       /* CSS cursor (inherited): BR_CURSOR_AUTO or
				       enum cursor_shape + 1 */
	unsigned char border_w[4];  /* top, right, bottom, left */
	unsigned char border_s[4];  /* BR_BORDER_* per side */
	unsigned char border_t[4];  /* 1 = fully transparent border side */
	/* border-radius, one entry per corner: TL, TR, BR, BL.  radius is
	 * pixels, radius_pct a percentage of the box (0 = not set). */
	unsigned char radius[4];
	unsigned char radius_pct[4];
	unsigned char width_kind;   /* 0 none, 1 px, 2 percent, 3 calc */
	unsigned short width;
	signed short width_calc_pct;
	signed short width_calc_px;
	unsigned char max_width_kind;
	unsigned short max_width;
	unsigned char min_width_kind;
	unsigned short min_width;
	unsigned char height_kind;
	unsigned short height;
	signed short height_calc_pct, height_calc_px;
	unsigned char min_height_kind;
	unsigned short min_height;
	signed short min_height_calc_pct, min_height_calc_px;
	unsigned char max_height_kind;
	unsigned short max_height;
	signed short max_height_calc_pct, max_height_calc_px;
	signed short min_width_calc_pct, min_width_calc_px;
	signed short max_width_calc_pct, max_width_calc_px;
	unsigned char box_sizing;   /* 0 content-box, 1 border-box */
	unsigned char ml_auto, mr_auto;
	unsigned char line_h_pct;   /* percent of font size, 0 = default */
	unsigned short line_h_px;   /* absolute px, 0 = default */
	signed short mt, mb, ml, mr;
	signed short pt, pb, pl, pr;
	/* mt, mr, mb, ml, pt, pr, pb, pl: 0 px, 1 %, 2 em, 3 rem, 4 auto,
	 * 5 calc (the raw value is the percent, mp_calc_px the px part) */
	unsigned char mp_unit[8];
	signed short mp_calc_px[8];
	/* SVG paint (inherited, like CSS fill/stroke): BR_PAINT_* modes.
	 * stroke_w is in 1/16 user units; 0 means the default 1. */
	unsigned char fill_mode, stroke_mode, fill_evenodd;
	unsigned short fill, stroke;
	unsigned short stroke_w;
	unsigned char inline_flex;  /* display:inline-flex (not inherited) */
	unsigned short content;     /* ::before/::after content: index + 1 */
	unsigned short aspect_w, aspect_h; /* aspect-ratio (x100), 0 = auto */
};

#define BR_PAINT_UNSET   0    /* fill: black, stroke: none */
#define BR_PAINT_COLOR   1
#define BR_PAINT_NONE    2
#define BR_PAINT_CURRENT 3    /* currentColor -> style color */
#define BR_PAINT_URL     4    /* url(#id): resolved from the attribute */

struct br_node {
	unsigned char type;
	unsigned char tag;
	unsigned char flags;
	unsigned char attr_flags;
	unsigned short parent;
	unsigned short first;
	unsigned short last;
	unsigned short next;
	unsigned int text_off;      /* text arena offset (text nodes) */
	unsigned short text_len;
	unsigned int href_off;
	unsigned int class_off;
	unsigned int id_off;
	unsigned int style_off;
	unsigned int src_off;
	unsigned int alt_off;
	unsigned int color_off;
	unsigned int rel_off;
	unsigned int name_off;      /* raw tag name for custom elements */
	unsigned int extra_off;     /* packed name\0value\0 list for getAttribute */
	unsigned short extra_len;
	unsigned short width_attr;
	unsigned short height_attr;
	unsigned char width_pct;
	unsigned char height_pct;
	unsigned char colspan;
	unsigned char rowspan;
	short bg_img_index;         /* -1 until loaded, -2 failed */
	short img_index;            /* -1 until the image is loaded */
	signed short svg_x, svg_y;  /* inline SVG x/y or line x1/y1 */
	unsigned char svg_rx;       /* inline SVG rect corner radius */
	struct br_style style;      /* computed-style cache */
	unsigned char style_valid;
	unsigned char pe_state;     /* br_pseudo() cache: 1/4 checked, 2/8 has */
};

struct br_decl {
	unsigned char prop;
	unsigned char important;
	short val;
};

struct br_rule {
	unsigned int sel_off;       /* selector text in the attr arena */
	unsigned int key_off;       /* rightmost compound, for a fast prefilter */
	unsigned short spec;        /* selector specificity */
	unsigned char nd;
	unsigned char single;       /* one compound, no ancestor walk needed */
	unsigned char pe;           /* 0 element, 1 ::before, 2 ::after */
	unsigned char layer;        /* 0 unlayered, else @layer order (1-based) */
	/* BR_RULE_USES_SCOPED / BR_RULE_DEFINES_SCOPED: the block uses or
	 * defines a custom property whose value depends on the element (see
	 * br_style_for); raw_off/raw_len keep the unexpanded block. */
	unsigned char var_scope;
	/* A ::before/::after rule that declares `content` (or may, through
	 * a per-element var() block): only these can create the box. */
	unsigned char pe_content;
	unsigned short raw_len;
	unsigned int raw_off;
	unsigned int d_off;         /* first declaration in d->decls */
	/* Full hash of the class/id the rule is indexed under (0: tag or
	 * universal list): a bucket scan skips the other names in the
	 * bucket without parsing their selectors. */
	unsigned int key_hash;
	/* Keys (class/id hash, or a tag) that ancestor compounds of a
	 * descendant/child selector require: checked against the element's
	 * ancestor filter before the ancestor walk. */
	unsigned int anc[2];
	unsigned char nanc;
	/* Hash of an attribute the key compound tests with `[name...]`
	 * (0: none): checked against the element's attribute-name filter
	 * before the selector is parsed. */
	unsigned int attr_key;
};

/* An inline <script> body.  off/len index script_src, the buffer passed to
 * br_parse(); the caller must keep it alive for as long as the document (the
 * browser keeps the page body until the next navigation). */
#define BR_SCRIPT_DEFER     1   /* defer, or a module: after parsing */
#define BR_SCRIPT_ASYNC     2   /* async: run after the classic scripts */
#define BR_SCRIPT_IMPORTMAP 4   /* <script type="importmap"> JSON */
struct br_script {
	unsigned int off;       /* inline body, or empty for src scripts */
	unsigned int len;
	unsigned int src_off;   /* src attribute in the attr arena, 0 if inline */
	unsigned int module;    /* type="module": run as an ES module */
	unsigned int flags;     /* BR_SCRIPT_* */
	unsigned int node;      /* the <script> element (document.currentScript) */
};

#define BR_DIRTY_MAX 256
/* br_doc.sel_flags: selector features that widen a mutation's reach. */
#define BR_SELF_SIB  1  /* + / ~ or a forward structural pseudo-class */
#define BR_SELF_BACK 2  /* :nth-last-*, :last-of-type, :only-of-type */
#define BR_SELF_HAS  4  /* :has(): an ancestor can depend on anything */

struct br_doc {
	struct br_node *nodes;
	unsigned int nnode;
	unsigned int node_cap;      /* allocated nodes (<= BR_MAX_NODES) */
	unsigned int root;
	char *text;
	unsigned int text_used;
	char *attrs;
	unsigned int attrs_used;
	struct br_rule *rules;
	unsigned int nrules;
	unsigned int rule_cap;
	struct br_decl *decls;      /* rule declaration pool */
	unsigned int ndecls;
	unsigned int decl_cap;
	char title[BR_TITLE_MAX];
	unsigned int inline_css_len;
	/* CSS custom properties, stored in the attr arena.  A pragmatic
	 * single table: the last definition wins, which matches :root. */
	unsigned int var_name[BR_MAX_VARS];
	unsigned int var_val[BR_MAX_VARS];
	/* BR_VAR_ROOT: set by a :root, html, body or * rule; BR_VAR_CONFLICT: two
	 * component rules disagree, so var() uses its fallback. */
	unsigned char var_flags[BR_MAX_VARS];
	unsigned short var_slot[1024];
	unsigned int nvars;
	/* Raw property values for br_rawv(); index 0 is unused. */
	unsigned int rawv_off[BR_MAX_RAWV];
	unsigned int nrawv;
	/* @layer names (hash of the full dotted name) in order of first
	 * appearance; a rule's `layer` indexes this table + 1. */
	unsigned int layer_hash[BR_MAX_LAYERS];
	unsigned int nlayers;
	/* Rule index: rightmost class/id/tag -> linked list of rule indices. */
	unsigned short rule_next[BR_MAX_RULES];
	unsigned short rule_bucket[BR_RULE_HASH];
	unsigned short rule_tag[BR_TAG_MAX];
	unsigned short rule_any;
	/* ::before/::after content strings (attr arena offsets); attr(x) is
	 * stored as \001x\002 and expanded per element. */
	unsigned int content_off[BR_MAX_CONTENT];
	unsigned short ncontent;
	unsigned short npe_rules;
	int truncated;
	int plain;                  /* text/plain: one preformatted text node */
	const char *script_src;     /* buffer the script offsets point into */
	struct br_script scripts[BR_MAX_SCRIPTS];
	unsigned short nscripts;
	unsigned short scripts_truncated;
	/* Style invalidation queued by DOM mutations and applied by the next
	 * cascade (dirty_flush() in browser_html.c): only the nodes a change
	 * can affect lose their cached style, not the whole document. */
	struct br_dirty {
		unsigned short node, a, b;
		unsigned char kind;
	} dirty[BR_DIRTY_MAX];
	unsigned short ndirty;
	unsigned char dirty_all;    /* queue overflowed: reset everything */
	unsigned char sel_flags;    /* BR_SELF_*: what the rules depend on */
};

void br_doc_init(struct br_doc *d);
/* ::before (pe 1) or ::after (pe 2) of an element: the pseudo-element's
 * style (inheriting from the element's style `elem`) and its generated
 * text.  Returns the text length; 0 when there is no content, or when the
 * pseudo-element is display:none or absolutely positioned.  `content: ""`
 * returns 0 with out->content == BR_CONTENT_EMPTY and a visible display
 * when the box has a size and a background (an icon to draw). */
unsigned int br_pseudo(struct br_doc *d, unsigned int node, int pe,
		       const struct br_style *elem, struct br_style *out,
		       char *buf, unsigned int cap);
void br_set_rule_store(struct br_doc *d, struct br_rule *buf,
		       unsigned int cap, struct br_decl *decls,
		       unsigned int decl_cap);
int  br_parse(struct br_doc *d, const char *html, unsigned int len);
int  br_parse_plain(struct br_doc *d, const char *text, unsigned int len);
unsigned int br_parse_image_doc(struct br_doc *d, const char *src);

/* External CSS is parsed by the browser after br_parse(); parse the inline
 * <style> blocks last so the cascade order matches the document. */
void br_set_viewport(unsigned int width);
/* A media query list (`screen and (min-width: 600px)`) against the
 * viewport set above; window.matchMedia() uses the same answers as CSS. */
int  br_media_matches(const char *query);
/* A raw property value stored by the CSS parser (grid templates and
 * placements); "" for 0 or an unknown index. */
const char *br_rawv(const struct br_doc *d, unsigned int idx);
void br_set_theme(unsigned short text, unsigned short bg,
		  unsigned short panel, unsigned short link);
void br_parse_css_text(struct br_doc *d, const char *css, unsigned int len);
/* CSS colour value (names, #hex, rgb()/rgba()) -> RGB565; 1 on success. */
int  br_parse_color(const char *s, unsigned int len, unsigned short *out);
void br_parse_inline_css(struct br_doc *d);
void br_reset_styles(struct br_doc *d);
/* The style attribute of a root/body element changed: custom properties
 * set on it update the document-wide variable table and re-expand rules
 * that referenced them. */
void br_runtime_style_changed(struct br_doc *d, unsigned int node);

/* A node's style: parent inherited values, UA defaults, matching rules, then
 * the inline style attribute.  Results are cached in the node until
 * br_reset_styles(). */
void br_style_for(struct br_doc *d, unsigned int node,
		  const struct br_style *parent, struct br_style *out);

int  br_tag_is_block(unsigned int tag);
int  br_tag_is_void(unsigned int tag);
const char *br_tag_name(unsigned int tag);
unsigned int br_tag_from_name(const char *name);
const char *br_bg_image_url(unsigned int idx);
unsigned int br_root_font_px(void);

/* @font-face table.  Ids are 1-based; the browser resolves URLs against the
 * stored base (the stylesheet URL or the page URL) and loads the faces.
 * Each (family, weight, style) is one entry; br_style.font_face holds the
 * family's first entry and the browser picks the variant at layout. */
struct br_font_face_info {
	int family_id;              /* 1-based id of the family's first face */
	unsigned int wmin, wmax;    /* weight range, 400 = normal */
	int italic;
	int used;                   /* named by a font-family declaration */
};
int br_font_face_count(void);
int br_font_face_info(int id, struct br_font_face_info *out);
const char *br_font_face_url(int id);
const char *br_font_face_url2(int id);
const char *br_font_face_base(int id);
const char *br_font_face_family(int id);
void br_set_font_base(const char *base);

/* Runtime DOM helpers used by the JavaScript bindings.  br_find_id returns
 * node + 1 (0 means no match); br_text_content concatenates the subtree's
 * text nodes into out and returns the (possibly truncated) length. */
unsigned int br_find_id(struct br_doc *d, const char *id);
unsigned int br_find_tag(struct br_doc *d, unsigned int tag);
/* 1 when the node is not in the document (removed, or never inserted). */
int br_node_detached(struct br_doc *d, unsigned int node);
unsigned int br_text_content(struct br_doc *d, unsigned int node,
			     char *out, unsigned int cap);
int br_set_text_content(struct br_doc *d, unsigned int node,
			const char *text, unsigned int len);
int br_set_text_node(struct br_doc *d, unsigned int node,
		     const char *text, unsigned int len);

/* Runtime DOM construction and mutation (node handles are index + 1). */
unsigned int br_create_element(struct br_doc *d, const char *name,
			       unsigned int len);
unsigned int br_create_text(struct br_doc *d, const char *text,
			    unsigned int len);
unsigned int br_create_comment(struct br_doc *d, const char *text,
			       unsigned int len);
unsigned int br_create_fragment(struct br_doc *d);
unsigned int br_clone_node(struct br_doc *d, unsigned int node, int deep);
int br_append_child(struct br_doc *d, unsigned int parent,
		    unsigned int child);
int br_insert_before(struct br_doc *d, unsigned int parent,
		     unsigned int child, unsigned int before);
int br_remove_child(struct br_doc *d, unsigned int parent,
		    unsigned int child);
unsigned int br_find_child(struct br_doc *d, unsigned int parent,
			   unsigned int child);

const char *br_find_attr(struct br_doc *d, unsigned int node,
			 const char *name);
int br_set_attr(struct br_doc *d, unsigned int node, const char *name,
		const char *value, unsigned int len);
int br_remove_attr(struct br_doc *d, unsigned int node, const char *name);

/* Replace a node's children with a parsed HTML fragment. */
int br_set_inner_html(struct br_doc *d, unsigned int node,
		      const char *html, unsigned int len);

/* Simple selector subset: #id, .class, tag, [attr], [attr=v],
 * [attr^=v], [attr$=v], [attr*=v], compounds and descendant chains. */
unsigned int br_query_all(struct br_doc *d, unsigned int root,
			  const char *selector, unsigned int *out,
			  unsigned int max);
int br_matches(struct br_doc *d, unsigned int node, const char *selector);

const char *br_href(struct br_doc *d, unsigned int node);
const char *br_src(struct br_doc *d, unsigned int node);
const char *br_alt(struct br_doc *d, unsigned int node);
const char *br_rel(struct br_doc *d, unsigned int node);
const char *br_value(struct br_doc *d, unsigned int node);
const char *br_placeholder(struct br_doc *d, unsigned int node);
const char *br_type(struct br_doc *d, unsigned int node);

#endif
