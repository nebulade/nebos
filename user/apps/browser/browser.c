/* browser: a small HTML/CSS browser built on ngui, the image library and the
 * shared uhttp client.
 *
 * Page scripts run on the vendored QuickJS engine (modern ECMAScript) through
 * the DOM layer in js_browser.c; forms render and submit natively.  External CSS is loaded over uhttp, and images are
 * decoded with img.c and drawn inline.  Page-scoped buffers (page body,
 * rules and image bitmaps) come from the ring-3 libc heap; each image gets an
 * exact-size decode arena that is freed as soon as the scaled bitmap exists.
 * The DOM and the image/CSS I/O scratch use fixed static arenas.
 */

#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <ucmd_heap.h>

#include "ucmd_lib.h"
#include "ngui.h"
#include "browser_html.h"
#include "browser_audio.h"
#include "js_browser.h"
#include "uhttp.h"
#include "uhttp_cookie.h"
#include "img.h"
#include "inflate.h"
#include "ufont.h"
#include "svg_raster.h"

static void svg_cache_clear(void);
static unsigned char *decode_arena;      /* see decode_arena_get() */
static unsigned int decode_arena_size;

/* Start wide enough for the desktop nav; smaller screens fall back to
 * 960x640 and 780x540, which still fit a 1024x768 panel. */
#define BR_W            1100
#define BR_H            700
#define BR_TOOLBAR_H    30
#define BR_STATUS_H     18

#define BR_PAGE_MAX     (2u * 1024u * 1024u)
#define BR_IMG_FILE_MAX (1024u * 1024u)
#define BR_IMG_PIX_MAX  (8u * 1024u * 1024u)
#define BR_MAX_IMAGES   256
/* Decoded display bitmaps share the page heap: cap their total pixels
 * (RGB565 plus an optional alpha plane) instead of their count. */
#define BR_IMG_PIXEL_BUDGET (4u * 1024u * 1024u)
#define BR_IMG_DISP_BUDGET  (6u * 1024u * 1024u)
#define BR_IMG_ARENA_MAX (24u * 1024u * 1024u)
#define BR_IMG_LAYOUT_W 1000
/* Decode completed image jobs for at most this long per main-loop pass, then
 * return to input/painting.  One image per pass plus a 10 ms sleep made a
 * page of small icons trickle in. */
#define BR_IMG_DECODE_BUDGET_MS 40u
/* Coalesce image-driven repaints: each decode invalidates the page, and a
 * full repaint per image made loading superlinear on image-heavy pages. */
#define BR_IMG_REPAINT_MS 100u
#define BR_IMG_STAT_LOG 3584
/* An image job may hold a fetch helper this long.  The page/script
 * deadline (UHTTP_TOTAL_TIMEOUT_MS) is minutes; one unreachable image host
 * must not starve the other images of all four helpers that long. */
#define BR_IMG_JOB_TIMEOUT_MS 30000u
#define BR_CSS_MAX      (832u * 1024u)
#define BR_CSS_COMP_MAX (192u * 1024u)
/* Scripts and ES modules: Vite bundles reach ~1.7 MB (the Cloudron
 * dashboard's main chunk), Tidal's entry chunk is 2.17 MB and Cubby's is
 * 5.5 MB; the fetch helper's own FETCH_MAX is 16 MB, so only this
 * browser-side cap applies. */
#define BR_SCRIPT_MAX   (8u * 1024u * 1024u)
#define FETCH_ABORT     (-2)
/* Session cache for remote stylesheets (per launch; cleared at startup). */
#define CSS_CACHE_MAX      16
#define CSS_CACHE_FILE_MAX (256u * 1024u)
#define CSS_CACHE_PREFIX   "bcss-"
#define SCRIPT_CACHE_MAX      24
#define SCRIPT_CACHE_FILE_MAX BR_SCRIPT_MAX
#define SCRIPT_CACHE_PREFIX   "bjs-"
/* Web fonts cached for the boot; /share holds 64 entries / 16 MB in all. */
#define FONT_CACHE_MAX        8
#define FONT_CACHE_PREFIX     "bfont-"
/* The ufont arena (built-in faces, @font-face files and glyph masks); the
 * 512 KB default holds the built-in set but not a page's web fonts. */
#define BR_FONT_ARENA         (3u * 1024u * 1024u)
#define BR_MAX_SHEETS   24
#define BR_HISTORY      16
#define BR_URL_MAX      4096   /* = UHTTP_PATH_MAX: google.com's JS URL is ~3.7 KB */
#define BR_STATUS_MAX   200

#define BR_IMG_RGB565(r, g, b) \
	((unsigned short)((((r) >> 3) << 11) | (((g) >> 2) << 5) | ((b) >> 3)))
#define BR_GRAY   0x8410

enum {
	ID_URL = 1,
	ID_GO,
	ID_BACK,
	ID_FORWARD,
	ID_RELOAD,
	ID_HOME,
	ID_DOWNLOADS
};

#define ACT_NAV      (1u << 0)
#define ACT_BACK     (1u << 1)
#define ACT_FORWARD  (1u << 2)
#define ACT_RELOAD   (1u << 3)
#define ACT_HOME     (1u << 4)
#define ACT_CLOSE    (1u << 5)

#define ACT_WAIT_NAV (ACT_NAV | ACT_BACK | ACT_FORWARD | ACT_RELOAD | \
		      ACT_HOME | ACT_CLOSE)

/* ---- downloads --------------------------------------------------------
 * A context-menu download is one entry in dl_tab; one curl __serve helper
 * fetches at a time so the page's own workers keep their slots.  The body
 * lands in /share/bf..., then the browser copies it to /data/DOWNLOAD (or
 * /share/DOWNLOAD without an installed disk).  The list doubles as the
 * toolbar panel's history and is persisted best-effort next to the other
 * browser state. */
#define DL_MAX          24
#define DL_URL_MAX      1024
#define DL_NAME_MAX     32
#define DL_PATH_MAX     64
#define DL_ERR_MAX      64
#define DL_FILE_MAX     (4u * 1024u * 1024u)   /* the helper's FETCH_MAX */
#define DL_PANEL_W      380
#define DL_ROW_H        44
#define DL_PANEL_ROWS   12
#define DL_DIR_DATA     "/data/DOWNLOAD"
#define DL_DIR_SHARE    "/share/DOWNLOAD"
#define DL_SHARE_LIST   "/share/bdownloads"
#define DL_DATA_LIST    "/data/BDOWN.DAT"

enum { DL_QUEUED, DL_RUNNING, DL_SAVING, DL_DONE, DL_FAILED };

struct dl_ent {
	unsigned char used;
	unsigned char state;
	char err[DL_ERR_MAX];
	char name[DL_NAME_MAX];
	char path[DL_PATH_MAX];
	char url[DL_URL_MAX];
	unsigned int got, total, size, stamp;
};

static struct dl_ent dl_tab[DL_MAX];
static int dl_active = -1;
static unsigned int dl_stamp = 1;
static int dl_unseen;
static int dl_panel_open;
static struct ngui_rect dl_button_rect, dl_panel_rect, dl_clear_rect;
static int dl_panel_rows;

/* Context menu opened by a right click on the page. */
#define CTX_MAX     3
#define CTX_ROW_H   28
#define CTX_LABEL_MAX 28
static int ctx_open;
static int ctx_x, ctx_y, ctx_w, ctx_h, ctx_n;
static unsigned int ctx_action[CTX_MAX];
static char ctx_label[CTX_MAX][CTX_LABEL_MAX];
static char ctx_url[CTX_MAX][DL_URL_MAX];

enum { CTX_SAVE_IMAGE, CTX_SAVE_LINK, CTX_SAVE_PAGE };

struct br_image {
	int state;                  /* 0 empty, 1 ready */
	struct img_image img;       /* scaled bitmap at <= BR_IMG_LAYOUT_W */
	int native_w, native_h;
	unsigned int url_hash;      /* <img> source, 0 = not shareable */
	char err[32];
	/* Display-size cache: the box an image is actually painted in.  The
	 * source bitmap above is deliberately capped at BR_IMG_LAYOUT_W so a
	 * window resize can re-scale it; the cached copy is exactly dw x dh,
	 * so every repaint is a 1:1 blit instead of a per-pixel resample. */
	struct img_image disp;
	unsigned int disp_pixels;
	unsigned int disp_last;
};

static struct ngui ui;
static struct ngui_input url_in;
static struct ngui_scroll page_scroll;
static int fragment_scrolled;

static struct br_doc doc;
/* layout_grid()'s per-nesting-level state (page heap). */
struct grid_state;
static struct grid_state *grid_states[8];
static int grid_level;
static void page_theme_set(int light);
static struct br_image images[BR_MAX_IMAGES];
static int image_count;
static unsigned int image_pixels;
static unsigned int image_disp_pixels;
static unsigned int image_disp_clock;

/* Per-image pipeline timing for the status line and /share/IMGSTAT.  The
 * numbers are what decides whether the next work is network, decode or
 * display; keep them cheap (one tick read per phase). */
static unsigned int img_stat_start;
static unsigned int img_stat_wall;
static unsigned int img_stat_net;
static unsigned int img_stat_open;
static unsigned int img_stat_first;
static unsigned int img_stat_io;
static unsigned int img_stat_dec;
static unsigned int img_stat_scale;
static unsigned int img_stat_paint;
static unsigned int img_stat_reflow;
static unsigned int img_stat_bytes;
static int img_stat_n;
static unsigned int img_last_dec_ms;
static unsigned int img_last_scale_ms;
static char img_stat_log[BR_IMG_STAT_LOG];
static unsigned int img_stat_log_len;
static unsigned int img_repaint_ms;
static int img_repaint_pending;

/* Painted border boxes, in page/screen coordinates (layout starts at
 * page_rect.y - scroll).  getBoundingClientRect() subtracts page_rect. */
struct br_layout_box {
	int x, y;
	int w, h;
	unsigned char valid;
};
static struct br_layout_box *layout_boxes;
/* Inner scroll containers: per-node scroll offset and the scrollable /
 * visible content heights from the last measure pass. */
static int *node_scroll_top;
static int *node_scroll_h;
static int *node_scroll_view;
static int layout_overflow_y;   /* bottom of the visible-overflow subtree */
static int layout_ovf_stack[16];
static int layout_ovf_sp;
/* Last painted opacity/translate per element, for CSS transitions. */
struct paint_state {
	short tx, ty;
	unsigned char op;
	unsigned char seen;     /* bit per ANIM_* prop */
};

static struct paint_state *pstate;
/* Inline boxes are built from their line runs in flush_line(): a box is
 * replaced when a new layout pass (or a re-layout at the same or an
 * earlier line) reaches it, and grown when its runs continue on the same
 * or a later line of the same pass.  inline_box_parent[] is the enclosing
 * inline box (node + 1), so nested spans grow their ancestors too. */
static unsigned int inline_box_pass_id;
static unsigned int inline_box_flush_id;
static unsigned int *inline_box_pass;
static unsigned int *inline_box_flush;
static int *inline_box_y;
static unsigned short *inline_box_parent;

/* Images are loaded one per main-loop iteration so the parsed page stays
 * interactive while a slow network/TLS fetch or 4K decode is in progress. */
static int preload_active;
static int preload_max_jobs;
static int preload_pending;
static int preload_wait;
static unsigned int preload_node;
static int preload_loaded;
static int preload_scroll;
static unsigned int scroll_generation;
static unsigned int preload_scroll_gen;
static int preload_rescan;
static char post_status_text[BR_STATUS_MAX];
static char load_timing[BR_STATUS_MAX];
static int post_status_error;
static unsigned int post_status_ttl;

/* One reusable I/O buffer: the two halves double as the gzip input scratch
 * for page/CSS fetches, where the heap has no room for another multi-megabyte
 * body.  Decode arenas are allocated per image instead of living here. */
static unsigned char *image_io_buf;
static struct ufont_face *font_faces[BR_MAX_FACES];
/* [family id - 1][bold * 2 + italic] -> 1-based face id, 0 = built-in. */
static unsigned char font_pick[BR_MAX_FACES][6];
/* A 600/700 request whose family has only lighter faces is emboldened at
 * draw time, as Chrome's synthetic bold does. */
static unsigned char font_pick_synth[BR_MAX_FACES][6];
#define image_file_buf (image_io_buf)
#define image_comp_buf (image_io_buf + BR_IMG_FILE_MAX)
#define BR_PAGE_COMP_MAX (2u * BR_IMG_FILE_MAX)
static struct inflate image_inflate_ws __attribute__((aligned(16)));

#if BR_CSS_MAX + BR_CSS_COMP_MAX > 2u * BR_IMG_FILE_MAX
#error "CSS scratch must fit in image_io_buf"
#endif

static char page_url[BR_URL_MAX];
/* <base href> of the current document, resolved; "" when it has none.
 * resolve_link() uses it in place of page_url. */
static char base_url[BR_URL_MAX];
static char page_title[BR_TITLE_MAX];
static char cwd[64];
static int page_is_local;
static int page_loading;

static char status_text[BR_STATUS_MAX];
static unsigned int status_until;
static int status_error;

#define BR_HIST_STATE_MAX 2048
#define BR_CLIPBOARD_MAX 65536
struct hist_entry {
	char url[BR_URL_MAX];
	char state[BR_HIST_STATE_MAX];
	unsigned int doc;
};
static struct hist_entry history[BR_HISTORY];
static int hist_len, hist_pos;
static unsigned int doc_gen = 1;
static int pending_hist_delta;
static char clipboard_data[BR_CLIPBOARD_MAX];
static unsigned int clipboard_len;

static char click_url[BR_URL_MAX];
static char pending_url[BR_URL_MAX];
#define BR_POST_MAX 4096
static char pending_post[BR_POST_MAX];
static unsigned int pending_post_len;
/* The pending navigation is a POST even when its body is empty (a form
 * without fields, e.g. the OIDC consent auto-submit). */
static int pending_post_is;
/* window "resize" bookkeeping: the page width the last event was for. */
static int resize_sent_w = -1;
static int resize_pending;
static unsigned int pending_action;
static int cancel_fetch;
static int quit;

static struct ngui_rect page_rect;
static int page_gutter = 0;
static unsigned short *page_backbuf;
static int pagebuf_w, pagebuf_h;
static int page_cache_valid;
static int page_frame_dirty;
static struct ngui_rect page_frame_rect;
static int page_overlay_prev;
static int paint_dirty_valid;
static struct ngui_rect paint_dirty_rect;
static int page_cache_scroll;
static unsigned int page_cache_nnode;
static int page_cache_x, page_cache_y, page_cache_w, page_cache_h;
static int layout_valid, layout_left, layout_right;
/* Height of the page viewport: what html/body height:100% resolves to. */
static int layout_view_h;
static unsigned int layout_nnode;
static int layout_content_h;

/* layout output */
struct lay_run {
	unsigned int off;
	unsigned short len;
	signed short gap;
	unsigned short color;
	unsigned short href;
	char lit[28];
	short img;
	signed short dy;       /* inline image vertical offset */
	unsigned short iw, ih;
	unsigned short w;
	unsigned char font_px, bold, italic, mono, underline, strike;
	unsigned char overline, font_face;
	unsigned char transform_scale;
	unsigned char origin_x_kind, origin_y_kind;
	signed short scale_x, scale_y, rotate_x100;
	signed short origin_x, origin_y;
	unsigned char has_lit;
	unsigned int form;          /* node + 1, 0 = not a control */
	unsigned char form_kind;
	unsigned char form_disabled;
	unsigned char lh_pct;       /* line-height % (unitless multiplier) */
	unsigned short lh_px;       /* line-height px */
	/* RUN_PBOX: background colour, background image and its placement
	 * inside the iw x ih box (relative offsets, drawn size). */
	unsigned char pb_has_bg;
	unsigned short pb_bg;
	short pb_img;
	short pb_x, pb_y, pb_w, pb_h;
	/* Innermost inline element (node + 1) whose box this run belongs
	 * to, 0 = none; flush_line() unions the placed runs into
	 * layout_boxes[] so getBoundingClientRect() sees inline boxes. */
	unsigned short box;
};

struct lay {
	int draw;
	struct ngui *ui;
	int left, right;
	int y;
	int line_x, line_y, line_h;
	int line_frac;  /* sub-pixel remainder (1/100 px) of the line flow y */
	int line_left, line_right;
	int parent_top;
	int cb_left, cb_right, cb_top, cb_bottom; /* containing block for absolute boxes */
	int cb_h;       /* definite content height of the containing block for
			 * percentage heights; 0 = indefinite (auto) */
	int run_x;
	int align;
	int depth;
	int space_pending;
	unsigned char float_active;
	int float_left, float_right, float_bottom;
	unsigned int float_owner;   /* the block whose children float */
	struct lay_run runs[96];
	int nruns;
	unsigned short box_owner;  /* node + 1 of the open inline box */
	unsigned char flex_item;   /* laying out a flex/grid item's assigned box */
	/* Margin-collapsing propagation between a block and its first/last
	 * in-flow child (see block_outer_margins). */
	unsigned pass_suppress_mt, pass_suppress_mb;
	unsigned collapse_top_node, collapse_bottom_node;
};

static void inline_box_paint(unsigned int node, const struct br_style *st,
			      int x, int w, int y, unsigned short href);
static void layout_block(struct lay *l, unsigned int node,
			 const struct br_style *st, int depth,
			 unsigned short link);
static int flex_item_width(struct lay *l, unsigned int n,
			   const struct br_style *cs, int avail);
static int flex_clamp_w(const struct br_style *cs, int w, int avail);
static int flex_wants_row(unsigned int parent, const struct br_style *pst);
static int flex_empty_box(unsigned int n, const struct br_style *cs);

struct hit {
	int x, y, w, h;
	unsigned short node;
	/* A painted absolute/fixed box (a modal, its backdrop, a fixed
	 * header): it hides the hits painted before it.  Inserted below the
	 * box's own hits, so its links still win. */
	unsigned char occl;
};

/* Live form state; the DOM attributes stay the initial/default value. */
#define FORM_MAX       64
#define FORM_VALUE_MAX 255
enum {
	FORM_TEXT, FORM_PASSWORD, FORM_CHECKBOX, FORM_RADIO,
	FORM_BUTTON, FORM_SUBMIT, FORM_RESET, FORM_SELECT, FORM_TEXTAREA,
	FORM_RANGE
};
struct form_state {
	unsigned int node;
	char value[FORM_VALUE_MAX + 1];
	unsigned char len, caret, checked, selected, used;
};
static struct form_state form_states[FORM_MAX];
static unsigned int form_focus;
static unsigned int form_dirty;
static unsigned int form_range_drag;

static int form_descendant(unsigned int node, unsigned int form);
static int form_submit_form(unsigned int node, int fire_event);
static int link_fragment_nav(unsigned int node);
static int inner_scroll_keys(struct ngui *ui);
static void inner_scroll_wheel(struct ngui *ui);
static void history_push(const char *url);
static int history_update(const char *url, const char *state, int replace);
static void history_traverse_to(int np);
static void history_traverse_delta(int delta);
static void form_reset_event(unsigned int form);

static unsigned int s_len(const char *s);
static int s_eq(const char *a, const char *b);
static void form_key(int k);
static void form_click(unsigned int node);
static void style_for_node(unsigned int node, struct br_style *out);
static void anim_reset(void);
static void anim_after_frame(void);
static int form_author_styled(const struct br_style *st);
static int css_radius(const struct br_style *st, int corner, int w, int h);
static void form_paint_author(struct ngui *ui, struct ngui_rect box,
			      const struct br_style *st, int focused);

static int form_disabled(unsigned int node)
{
	struct br_node *n = &doc.nodes[node];

	if (n->attr_flags & BR_ATTR_DISABLED)
		return 1;
	return br_find_attr(&doc, node, "disabled") != 0;
}

static int form_kind_of(unsigned int node)
{
	const char *type = br_type(&doc, node);

	if (doc.nodes[node].tag == BR_TAG_TEXTAREA)
		return FORM_TEXTAREA;
	if (doc.nodes[node].tag == BR_TAG_SELECT)
		return FORM_SELECT;
	if (doc.nodes[node].tag == BR_TAG_BUTTON) {
		if (s_eq(type, "reset"))
			return FORM_RESET;
		if (s_eq(type, "button"))
			return FORM_BUTTON;
		return FORM_SUBMIT;
	}
	if (s_eq(type, "password"))
		return FORM_PASSWORD;
	if (s_eq(type, "checkbox"))
		return FORM_CHECKBOX;
	if (s_eq(type, "radio"))
		return FORM_RADIO;
	if (s_eq(type, "range"))
		return FORM_RANGE;
	if (s_eq(type, "submit"))
		return FORM_SUBMIT;
	if (s_eq(type, "reset"))
		return FORM_RESET;
	if (s_eq(type, "button"))
		return FORM_BUTTON;
	return FORM_TEXT;
}

/* ---- range inputs ------------------------------------------------------
 * Values are stored in thousandths as ints so dragging and attribute
 * parsing need no floating point; the string in form_state.value is the
 * canonical HTML value (e.g. "3" or "2.5"). */
static int form_range_parse(const char *s, int *out)
{
	int neg = 0, whole = 0, frac = 0, fdig = 0, any = 0;

	if (!s)
		return 0;
	while (*s == ' ' || *s == '\t')
		s++;
	if (*s == '-') {
		neg = 1;
		s++;
	} else if (*s == '+') {
		s++;
	}
	while (*s >= '0' && *s <= '9') {
		if (whole > 2000000)
			whole = 2000000;
		whole = whole * 10 + (*s - '0');
		any = 1;
		s++;
	}
	if (*s == '.') {
		s++;
		while (*s >= '0' && *s <= '9') {
			if (fdig < 3) {
				frac = frac * 10 + (*s - '0');
				fdig++;
			}
			any = 1;
			s++;
		}
	}
	if (!any)
		return 0;
	while (fdig < 3) {
		frac *= 10;
		fdig++;
	}
	*out = (whole * 1000 + frac) * (neg ? -1 : 1);
	return 1;
}

static void form_range_params(unsigned int node, int *mn, int *mx, int *step)
{
	const char *v;

	*mn = 0;
	*mx = 100000;
	*step = 1000;
	if ((v = br_find_attr(&doc, node, "min")) != 0)
		form_range_parse(v, mn);
	if ((v = br_find_attr(&doc, node, "max")) != 0)
		form_range_parse(v, mx);
	if ((v = br_find_attr(&doc, node, "step")) != 0) {
		int st;

		if (s_eq(v, "any"))
			*step = 0;
		else if (form_range_parse(v, &st) && st > 0)
			*step = st;
	}
	if (*mx < *mn)
		*mx = *mn;
}

static void form_range_snap(unsigned int node, int *val)
{
	int mn, mx, step;

	form_range_params(node, &mn, &mx, &step);
	if (*val < mn)
		*val = mn;
	if (*val > mx)
		*val = mx;
	if (step > 0) {
		long long d = (long long)*val - mn;
		long long n = (d + step / 2) / step;
		long long v = (long long)mn + n * step;

		if (v > mx) {
			v -= step;
			if (v < mn)
				v = mn;
		}
		if (v < mn)
			v = mn;
		*val = (int)v;
	}
}

static void form_range_format(int v, char *buf, unsigned int cap)
{
	int neg = v < 0;
	unsigned int av = (unsigned int)(neg ? -v : v);
	unsigned int whole = av / 1000, frac = av % 1000;

	if (!cap)
		return;
	if (!frac) {
		snprintf(buf, cap, "%s%u", neg ? "-" : "", whole);
	} else {
		char f[8];
		int fl;

		snprintf(f, sizeof(f), "%03u", frac);
		fl = 3;
		while (fl > 0 && f[fl - 1] == '0')
			fl--;
		f[fl] = '\0';
		snprintf(buf, cap, "%s%u.%s", neg ? "-" : "", whole, f);
	}
}

static void form_range_store(struct form_state *fs, int v)
{
	unsigned int n;

	form_range_format(v, fs->value, FORM_VALUE_MAX + 1);
	n = s_len(fs->value);
	fs->len = (unsigned char)(n > FORM_VALUE_MAX ? FORM_VALUE_MAX : n);
	fs->caret = fs->len;
}

static int form_range_default(unsigned int node)
{
	int mn, mx, step, v;

	form_range_params(node, &mn, &mx, &step);
	v = mn + (mx - mn) / 2;
	form_range_snap(node, &v);
	return v;
}

/* Current value in thousandths; attributes define the bounds and the
 * form_state string carries the live value. */
static int form_range_value(unsigned int node, struct form_state *fs, int *mn,
			    int *mx, int *step)
{
	int v;

	form_range_params(node, mn, mx, step);
	if (fs && form_range_parse(fs->value, &v)) {
		if (v < *mn)
			v = *mn;
		if (v > *mx)
			v = *mx;
		return v;
	}
	v = *mn + (*mx - *mn) / 2;
	if (*step > 0) {
		long long d = (long long)v - *mn;
		long long n = (d + *step / 2) / *step;

		v = *mn + (int)(n * *step);
		if (v > *mx) {
			v -= *step;
			if (v < *mn)
				v = *mn;
		}
	}
	return v;
}

static unsigned int form_option_count(unsigned int node)
{
	unsigned int c, n = 0;

	for (c = doc.nodes[node].first; c; c = doc.nodes[c].next)
		if (doc.nodes[c].type == BR_NODE_ELEM &&
		    doc.nodes[c].tag == BR_TAG_OPTION)
			n++;
	return n;
}

static unsigned int form_option_selected(unsigned int node)
{
	unsigned int c, i = 0;

	for (c = doc.nodes[node].first; c; c = doc.nodes[c].next) {
		if (doc.nodes[c].type != BR_NODE_ELEM ||
		    doc.nodes[c].tag != BR_TAG_OPTION)
			continue;
		if (br_find_attr(&doc, c, "selected"))
			return i;
		i++;
	}
	return 0;
}

static unsigned int form_option_text(unsigned int node, unsigned int idx,
				     char *out, unsigned int cap)
{
	unsigned int c, i = 0;

	for (c = doc.nodes[node].first; c; c = doc.nodes[c].next) {
		if (doc.nodes[c].type != BR_NODE_ELEM ||
		    doc.nodes[c].tag != BR_TAG_OPTION)
			continue;
		if (i == idx)
			return br_text_content(&doc, c, out, cap);
		i++;
	}
	return 0;
}

static int form_is_control(unsigned int node);

static struct form_state *form_get(unsigned int node, int create)
{
	struct form_state *slot = 0;
	unsigned int i;

	for (i = 0; i < FORM_MAX; i++) {
		if (form_states[i].used) {
			if (form_states[i].node == node)
				return &form_states[i];
		} else if (!slot) {
			slot = &form_states[i];
		}
	}
	if (create && !slot) {
		/* Full: a client-side router (Docusaurus' React Router)
		 * replaces page content without a navigation, so slots of
		 * controls that left the document pile up until no new
		 * control can be drawn or focused.
		 * Reuse those first, then slots of nodes that are no longer
		 * controls. */
		for (i = 0; i < FORM_MAX && !slot; i++)
			if (form_states[i].node != form_focus &&
			    br_node_detached(&doc, form_states[i].node))
				slot = &form_states[i];
		for (i = 0; i < FORM_MAX && !slot; i++)
			if (form_states[i].node != form_focus &&
			    !form_is_control(form_states[i].node))
				slot = &form_states[i];
	}
	if (!create || !slot)
		return 0;
	slot->node = node;
	slot->len = 0;
	slot->caret = 0;
	slot->checked = br_find_attr(&doc, node, "checked") != 0;
	slot->selected = form_option_selected(node);
	slot->used = 1;
	if (form_kind_of(node) == FORM_RANGE) {
		const char *va = br_value(&doc, node);
		int v;

		if (va && form_range_parse(va, &v))
			form_range_snap(node, &v);
		else
			v = form_range_default(node);
		form_range_store(slot, v);
		return slot;
	}
	{
		unsigned int n = 0;

		if (doc.nodes[node].tag == BR_TAG_TEXTAREA) {
			n = br_text_content(&doc, node, slot->value,
					    FORM_VALUE_MAX + 1);
		} else {
			const char *v = br_value(&doc, node);

			if (v) {
				n = s_len(v);
				if (n > FORM_VALUE_MAX)
					n = FORM_VALUE_MAX;
				for (unsigned int j = 0; j < n; j++)
					slot->value[j] = v[j];
			}
			if (doc.nodes[node].tag == BR_TAG_BUTTON && n == 0)
				n = br_text_content(&doc, node, slot->value,
						    FORM_VALUE_MAX + 1);
		}
		if (n > FORM_VALUE_MAX)
			n = FORM_VALUE_MAX;
		slot->value[n] = '\0';
		slot->len = (unsigned char)n;
		slot->caret = (unsigned char)n;
	}
	return slot;
}

static void form_reset_state(void)
{
	unsigned int i;

	for (i = 0; i < FORM_MAX; i++)
		form_states[i].used = 0;
	form_focus = 0;
	form_range_drag = 0;
}

/* A <button> with element content (an icon <svg>/<img>, a <span> label)
 * is laid out like a normal element so that content shows; only a text or
 * empty button is drawn as a native control.  Clicks still reach it
 * through the box hit test. */
static int button_has_elements(unsigned int node)
{
	unsigned int c;

	if (node >= doc.nnode || doc.nodes[node].tag != BR_TAG_BUTTON)
		return 0;
	for (c = doc.nodes[node].first; c; c = doc.nodes[c].next)
		if (doc.nodes[c].type == BR_NODE_ELEM)
			return 1;
	/* An empty button whose icon is a ::before/::after box (Docusaurus'
	 * sidebar caret) is laid out as an element so the box is drawn. */
	if (!doc.nodes[node].first && doc.npe_rules) {
		struct br_style st, ps;
		char buf[8];
		int pe;

		style_for_node(node, &st);
		for (pe = 1; pe <= 2; pe++)
			if (!br_pseudo(&doc, node, pe, &st, &ps, buf,
				       sizeof(buf)) &&
			    ps.content == BR_CONTENT_EMPTY &&
			    ps.display != BR_DISPLAY_NONE)
				return 1;
	}
	return 0;
}

static int form_is_control(unsigned int node)
{
	unsigned int tag;

	if (node >= doc.nnode || doc.nodes[node].type != BR_NODE_ELEM)
		return 0;
	tag = doc.nodes[node].tag;
	return tag == BR_TAG_INPUT || tag == BR_TAG_TEXTAREA ||
	       tag == BR_TAG_SELECT ||
	       (tag == BR_TAG_BUTTON && !button_has_elements(node));
}

#define HIT_MAX 96
static struct hit hits[HIT_MAX];
static int nhits;

static unsigned short *block_h;
/* Border-box height a flex container stretches an item to (align-items:
 * stretch in a row with a taller line or a definite height), 0 = none.
 * Written by the measure pass, read by both. */
static unsigned short *flex_stretch_h;
/* Measure-pass top of each block (fragment_y() fallback before the first
 * paint, since layout_boxes[] is rewritten in screen coordinates). */
static unsigned short *block_top;
/* Natural border-box height of a table cell before it is stretched to its
 * row, for vertical-align: middle and consistent cell borders. */
static unsigned short *cell_nat_h;
static char (*li_marker)[12];

/* one connection object; the browser fetches one resource at a time */

/* ---- tiny strings ---- */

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

static void s_append(char *d, unsigned int *n, const char *s, unsigned int cap)
{
	while (s && *s && *n + 1 < cap)
		d[(*n)++] = *s++;
	d[*n] = '\0';
}

static void s_append_dec(char *d, unsigned int *n, unsigned int v,
			 unsigned int cap)
{
	char tmp[12];
	unsigned int i = 0, j;

	do {
		tmp[i++] = (char)('0' + v % 10);
		v /= 10;
	} while (v && i < sizeof(tmp));
	for (j = 0; j < i && *n + 1 < cap; j++)
		d[(*n)++] = tmp[i - 1 - j];
	d[*n] = '\0';
}

static int s_eq(const char *a, const char *b)
{
	while (*a && *b) {
		if (*a != *b)
			return 0;
		a++;
		b++;
	}
	return *a == *b;
}

static int starts_with(const char *s, const char *p)
{
	unsigned int i = 0;

	while (p[i]) {
		if (s[i] != p[i])
			return 0;
		i++;
	}
	return 1;
}

static int contains_ci(const char *s, const char *p)
{
	unsigned int i, j;

	for (i = 0; s[i]; i++) {
		for (j = 0; p[j]; j++) {
			char a = s[i + j];
			if (a >= 'A' && a <= 'Z')
				a = (char)(a - 'A' + 'a');
			if (a != p[j])
				break;
		}
		if (!p[j])
			return 1;
	}
	return 0;
}

static char *trim(char *s)
{
	unsigned int n;

	while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n')
		s++;
	n = s_len(s);
	while (n && (s[n - 1] == ' ' || s[n - 1] == '\t' ||
		     s[n - 1] == '\r' || s[n - 1] == '\n'))
		s[--n] = '\0';
	return s;
}

/* ---- per-process heap ---- */

/* Script and module bodies are read into one 2 MB buffer per page and
 * handed out as exact-size copies: a fresh 2 MB malloc per module needs a
 * contiguous hole that GitHub's ~60 modules fragment away (late lazy
 * chunks failed with "out of memory").  read_url() uses it while set. */
static unsigned char *script_scratch_buf;
static int font_npre;    /* see font_prefetch() */
static unsigned char *read_url_scratch;

static unsigned char *script_scratch(void)
{
	if (!script_scratch_buf)
		script_scratch_buf = (unsigned char *)malloc(BR_SCRIPT_MAX + 1);
	return script_scratch_buf;
}

/* The per-node layout side tables (block heights, boxes, list markers,
 * paint state, ...) are ~62 bytes a node: at BR_MAX_NODES they would not
 * fit the 4 MB ring-3 image window next to the code, so they live in the
 * page heap with the document they describe and are rebuilt per page. */
static int node_tables_alloc(void)
{
	unsigned int n = BR_MAX_NODES;
	unsigned char *p = (unsigned char *)calloc(n, sizeof(*layout_boxes) +
		3 * sizeof(unsigned int) + 3 * sizeof(int) +
		7 * sizeof(unsigned short) +
		sizeof(*li_marker) + sizeof(*pstate));

	if (!p)
		return -1;
	layout_boxes = (struct br_layout_box *)p;
	p += n * sizeof(*layout_boxes);
	inline_box_pass = (unsigned int *)p;
	p += n * sizeof(unsigned int);
	inline_box_flush = (unsigned int *)p;
	p += n * sizeof(unsigned int);
	inline_box_y = (int *)p;
	p += n * sizeof(int);
	pstate = (struct paint_state *)p;
	p += n * sizeof(*pstate);
	node_scroll_top = (int *)p;
	p += n * sizeof(int);
	node_scroll_h = (int *)p;
	p += n * sizeof(int);
	node_scroll_view = (int *)p;
	p += n * sizeof(int);
	inline_box_parent = (unsigned short *)p;
	p += n * sizeof(unsigned short);
	block_h = (unsigned short *)p;
	p += n * sizeof(unsigned short);
	flex_stretch_h = (unsigned short *)p;
	p += n * sizeof(unsigned short);
	block_top = (unsigned short *)p;
	p += n * sizeof(unsigned short);
	cell_nat_h = (unsigned short *)p;
	p += n * sizeof(unsigned short);
	li_marker = (char (*)[12])p;
	return 0;
}

static int heap_start(void)
{
	memset(grid_states, 0, sizeof(grid_states));
	grid_level = 0;
	if (node_tables_alloc() != 0)
		return -1;
	image_io_buf = (unsigned char *)malloc(2u * BR_IMG_FILE_MAX);
	if (!image_io_buf)
		return -1;
	page_backbuf = (unsigned short *)malloc(
		(unsigned int)ui.w * (unsigned int)ui.h * 2u);
	pagebuf_w = page_backbuf ? ui.w : 0;
	pagebuf_h = page_backbuf ? ui.h : 0;
	page_cache_valid = 0;
	paint_dirty_valid = 0;
	return 0;
}

static void heap_clear(void)
{
	anim_reset();           /* also drops the page-heap alpha buffer */
	memset(font_faces, 0, sizeof(font_faces));
	memset(font_pick, 0, sizeof(font_pick));
	memset(font_pick_synth, 0, sizeof(font_pick_synth));
	font_npre = 0;          /* prefetched font bodies were in that heap */
	ngui_font_detach(&ui);
	svg_cache_clear();
	decode_arena = 0;        /* lives in the page heap too */
	decode_arena_size = 0;
	heap_reset();
	pstate = 0;             /* the node side tables were in that heap */
	script_scratch_buf = 0;
	/* The document arenas live in that heap; drop the stale pointers so
	 * the next br_parse_plain() allocates fresh ones. */
	doc.nodes = 0;
	doc.text = 0;
	doc.attrs = 0;
	image_io_buf = 0;
	page_backbuf = 0;
	pagebuf_w = pagebuf_h = 0;
	page_cache_valid = 0;
	paint_dirty_valid = 0;
}

static void browser_rules_alloc(void)
{
	struct br_rule *rules;

	struct br_decl *decls;

	rules = (struct br_rule *)malloc(
		(unsigned int)(BR_MAX_RULES * sizeof(struct br_rule)));
	decls = (struct br_decl *)malloc(BR_DECL_POOL * sizeof(*decls));
	br_set_rule_store(&doc, rules, rules ? BR_MAX_RULES : 0, decls,
			  decls ? BR_DECL_POOL : 0);
}

/* ---- status ---- */

static void set_status(const char *s, int err, unsigned int ttl_ms)
{
	s_copy(status_text, s, sizeof(status_text));
	status_error = err;
	status_until = ttl_ms ? u_ticks_ms() + ttl_ms : 0;
	ngui_invalidate(&ui);
}

/* Update the status text without forcing a frame; the throttled image
 * repaint picks it up.  Starting one helper per image used to invalidate the
 * whole page before every decode. */
static void set_status_quiet(const char *s)
{
	s_copy(status_text, s, sizeof(status_text));
	status_error = 0;
	status_until = 0;
}

/* ---- JavaScript ---- */

static int resolve_link(const char *base, const char *href, char *out,
			unsigned int cap);

static char js_last_status[BR_STATUS_MAX];
static int js_last_error;

static void js_host_status(const char *msg, int error)
{
	s_copy(js_last_status, msg, sizeof(js_last_status));
	js_last_error = error;
	set_status(msg, error, 6000);
}

static void js_host_report(const char *msg)
{
	u_puts("[js] ");
	u_puts(msg);
	u_putc('\n');
	s_copy(js_last_status, msg, sizeof(js_last_status));
	js_last_error = 1;
	set_status(msg, 1, 8000);
}

static void js_host_navigate(const char *url)
{
	char resolved[BR_URL_MAX];

	if (!url || !url[0])
		return;
	if (resolve_link(page_url, url, resolved, sizeof(resolved)) != 0)
		return;
	s_copy(pending_url, resolved, sizeof(pending_url));
	pending_action |= ACT_NAV;
	cancel_fetch = 1;
}

static int js_host_scroll_get(void)
{
	return page_scroll.offset;
}

/* Any page or inner-container scroll movement invalidates lazy-image
 * visibility and IntersectionObserver intersections. */
static void browser_scroll_changed(void)
{
	scroll_generation++;
	js_browser_scroll_changed();
}

static void js_host_scroll_set(int y)
{
	if (y < 0)
		y = 0;
	if (page_scroll.content_h > page_scroll.view_h)
		ngui_scroll_to(&page_scroll, y);
	else {
		page_scroll.offset = y;
		page_scroll.dragging = 0;
	}
	browser_scroll_changed();
	ngui_invalidate(&ui);
}

/* element.scrollIntoView(): scroll the nearest scrollable ancestor (the app
 * shell's main body, a sidebar, a directory list), else the page. */
static void js_host_scroll_into_view(unsigned int node, int block)
{
	unsigned int p;
	int guard = 0;

	if (node >= doc.nnode || node >= BR_MAX_NODES ||
	    !layout_boxes[node].valid)
		return;
	for (p = doc.nodes[node].parent; p && p < BR_MAX_NODES &&
	     guard++ < 64; p = doc.nodes[p].parent) {
		struct br_layout_box *b;
		int view_h, max, top, bottom, ny, cont_top, cont_bottom;

		if (!node_scroll_top || !node_scroll_view)
			break;
		view_h = node_scroll_view[p];
		if (!view_h || node_scroll_h[p] <= view_h ||
		    !layout_boxes[p].valid)
			continue;
		b = &layout_boxes[p];
		max = node_scroll_h[p] - view_h;
		top = layout_boxes[node].y;
		bottom = top + layout_boxes[node].h;
		cont_top = b->y;
		cont_bottom = b->y + b->h;
		ny = node_scroll_top[p];
		/* The element's box is already shifted by the current scroll
		 * offset, so move by the visible difference. */
		if (block == 1)
			ny += top - cont_top;
		else if (block == 2)
			ny += (top + bottom) / 2 - (cont_top + cont_bottom) / 2;
		else if (block == 3)
			ny += bottom - cont_bottom;
		else {
			if (top < cont_top)
				ny -= cont_top - top;
			else if (bottom > cont_bottom)
				ny += bottom - cont_bottom;
		}
		if (ny < 0)
			ny = 0;
		if (ny > max)
			ny = max;
		if (ny != node_scroll_top[p]) {
			node_scroll_top[p] = ny;
			browser_scroll_changed();
			ngui_invalidate(&ui);
		}
		return;
	}
	{
		int y = layout_boxes[node].y - page_rect.y + page_scroll.offset;

		if (y < 0)
			y = 0;
		js_host_scroll_set(y);
	}
}

/* Document y of the element with id `frag`, or -1. */
static int fragment_y(const char *frag)
{
	unsigned int i, fl;

	if (!frag || !frag[0])
		return -1;
	fl = s_len(frag);
	for (i = 0; i < doc.nnode && i < BR_MAX_NODES; i++) {
		const char *id;

		if (doc.nodes[i].type != BR_NODE_ELEM)
			continue;
		id = br_find_attr(&doc, i, "id");
		if (!id || s_len(id) != fl || strncmp(id, frag, fl) != 0)
			continue;
		if (layout_boxes[i].valid)
			return layout_boxes[i].y - page_rect.y;
		if (block_top[i])
			return block_top[i];
		return 0;
	}
	return -1;
}

/* Same-document fragment change (location.hash, an <a href="#/x"> click,
 * back/forward between fragments): the page URL, address bar and history
 * follow, nothing is reloaded.  `push` adds a history entry. */
static int page_set_fragment(const char *url, int push)
{
	if (!url || !url[0] || s_len(url) >= sizeof(page_url))
		return -1;
	s_copy(page_url, url, sizeof(page_url));
	s_copy(url_in.text, page_url, NGUI_INPUT_MAX);
	url_in.len = s_len(url_in.text);
	url_in.cursor = url_in.len;
	url_in.scroll = 0;
	if (push)
		history_push(page_url);
	{
		const char *h = page_url;

		while (*h && *h != '#')
			h++;
		if (*h == '#') {
			int y = fragment_y(h + 1);

			if (y >= 0) {
				fragment_scrolled = 1;
				js_host_scroll_set(y);
			}
		}
	}
	ngui_invalidate(&ui);
	return 0;
}

static int js_host_set_hash(const char *url)
{
	return page_set_fragment(url, 1);
}

static int js_host_history_update(const char *url, const char *state,
				  int replace)
{
	return history_update(url, state, replace);
}

static void js_host_history_go(int delta)
{
	pending_hist_delta = delta;
}

static int js_host_history_length(void)
{
	return hist_len > 0 ? hist_len : 1;
}

static const char *js_host_history_state(void)
{
	if (hist_len > 0 && hist_pos >= 0 && hist_pos < hist_len)
		return history[hist_pos].state;
	return "";
}

static int js_host_clipboard_set(const char *text, unsigned int len)
{
	if (!text)
		len = 0;
	if (len >= BR_CLIPBOARD_MAX)
		len = BR_CLIPBOARD_MAX - 1;
	if (len)
		memcpy(clipboard_data, text, len);
	clipboard_data[len] = '\0';
	clipboard_len = len;
	return 0;
}

static int js_host_clipboard_get(char *out, int cap)
{
	if (out && cap > 0) {
		unsigned int n = clipboard_len;

		if (n > (unsigned int)(cap - 1))
			n = (unsigned int)(cap - 1);
		if (n)
			memcpy(out, clipboard_data, n);
		out[n] = '\0';
	}
	return (int)clipboard_len;
}

/* 1 when `url` is this page with a different #fragment (and JavaScript runs
 * the page, so a hash router can react). */
static int same_doc_fragment(const char *url)
{
	unsigned int a = 0, b = 0;

	if (!js_browser_active() || !url)
		return 0;
	while (url[a] && url[a] != '#')
		a++;
	while (page_url[b] && page_url[b] != '#')
		b++;
	return url[a] == '#' && a == b && !strncmp(url, page_url, a) &&
	       !s_eq(url, page_url);
}

static void js_host_changed(void)
{
	/* The mutation itself queued the style invalidation it needs
	 * (browser_html.c, dirty_flush()); only the layout is stale. */
	layout_valid = 0;
	paint_dirty_valid = 0;
	/* Script-built content (Angular's ng-repeat cards) brings new images
	 * and inline background styles: rescan once the main loop is idle. */
	preload_rescan = 1;
	ngui_invalidate(&ui);
}

static void paint_rect_union(struct ngui_rect *acc, int *have,
			     int x, int y, int w, int h)
{
	int x0, y0, x1, y1;

	if (w <= 0 || h <= 0)
		return;
	x0 = x > page_rect.x ? x : page_rect.x;
	y0 = y > page_rect.y ? y : page_rect.y;
	x1 = x + w;
	if (x1 > page_rect.x + page_rect.w)
		x1 = page_rect.x + page_rect.w;
	y1 = y + h;
	if (y1 > page_rect.y + page_rect.h)
		y1 = page_rect.y + page_rect.h;
	if (x1 <= x0 || y1 <= y0)
		return;
	if (!*have) {
		*acc = (struct ngui_rect){x0, y0, x1 - x0, y1 - y0};
		*have = 1;
		return;
	}
	{
		int ax1 = acc->x + acc->w, ay1 = acc->y + acc->h;

		if (x0 < acc->x) acc->x = x0;
		if (y0 < acc->y) acc->y = y0;
		if (x1 > ax1) ax1 = x1;
		if (y1 > ay1) ay1 = y1;
		acc->w = ax1 - acc->x;
		acc->h = ay1 - acc->y;
	}
}

/* Union of the painted boxes of `node` and its subtree, clipped to the
 * page viewport.  A plain paint-only style change only needs this region
 * of the cached page re-rendered. */
static void subtree_paint_union(unsigned int node, struct ngui_rect *acc,
				int *have)
{
	unsigned int c = node;
	unsigned int guard = 0;

	if (node >= doc.nnode || node >= BR_MAX_NODES)
		return;
	for (;;) {
		if (c >= doc.nnode || c >= BR_MAX_NODES ||
		    ++guard > 200000)
			break;
		if (layout_boxes[c].valid && layout_boxes[c].w > 0 &&
		    layout_boxes[c].h > 0)
			paint_rect_union(acc, have, layout_boxes[c].x,
					 layout_boxes[c].y, layout_boxes[c].w,
					 layout_boxes[c].h);
		if (doc.nodes[c].first) {
			c = doc.nodes[c].first;
			continue;
		}
		while (c != node) {
			if (doc.nodes[c].next) {
				c = doc.nodes[c].next;
				break;
			}
			c = doc.nodes[c].parent;
			if (c == 0 && node != 0)
				return;
		}
		if (c == node)
			break;
	}
}

static void js_host_paint_changed(unsigned int node, int flags)
{
	struct ngui_rect r;
	int have = 0;

	if (flags & 1)
		preload_rescan = 1;
	if (!layout_valid || !page_cache_valid || !page_backbuf ||
	    pagebuf_w != ui.w || pagebuf_h != ui.h) {
		paint_dirty_valid = 0;
		ngui_invalidate(&ui);
		return;
	}
	if (page_cache_nnode != doc.nnode ||
	    page_cache_scroll != page_scroll.offset) {
		paint_dirty_valid = 0;
		ngui_invalidate(&ui);
		return;
	}
	if (flags & 2) {
		r = page_rect;
		have = 1;
	} else {
		subtree_paint_union(node, &r, &have);
		if (!have) {
			r = page_rect;
			have = 1;
		} else {
			/* Antialiased edges and transformed descendants can
			 * reach a pixel past the layout box. */
			r.x -= 2;
			r.y -= 2;
			r.w += 4;
			r.h += 4;
			if (r.x < page_rect.x) {
				r.w -= page_rect.x - r.x;
				r.x = page_rect.x;
			}
			if (r.y < page_rect.y) {
				r.h -= page_rect.y - r.y;
				r.y = page_rect.y;
			}
			if (r.x + r.w > page_rect.x + page_rect.w)
				r.w = page_rect.x + page_rect.w - r.x;
			if (r.y + r.h > page_rect.y + page_rect.h)
				r.h = page_rect.y + page_rect.h - r.y;
		}
	}
	if (!paint_dirty_valid) {
		paint_dirty_rect = r;
		paint_dirty_valid = 1;
	} else {
		int have2 = 1;
		struct ngui_rect acc = paint_dirty_rect;

		paint_rect_union(&acc, &have2, r.x, r.y, r.w, r.h);
		paint_dirty_rect = acc;
	}
	ngui_invalidate(&ui);
}

static void js_force_layout(void);

static int js_host_rect(unsigned int node, int *x, int *y, int *w, int *h)
{
	if (node >= BR_MAX_NODES)
		return 0;
	/* A geometry read after a DOM change gets a synchronous layout, like
	 * a browser's forced reflow: Bootstrap's tooltip inserts itself,
	 * reads offsetWidth, then moves itself twice with $.offset(), which
	 * reads its own current position each time. */
	if (!layout_valid)
		js_force_layout();
	if (!layout_boxes[node].valid)
		return 0;
	*x = layout_boxes[node].x - page_rect.x;
	*y = layout_boxes[node].y - page_rect.y;
	*w = layout_boxes[node].w;
	*h = layout_boxes[node].h;
	return 1;
}

/* Intersection of a node's box with the viewport (root == ~0u) or an
 * element root, clipped by every ancestor with overflow hidden/scroll.
 * node == ~0u returns the root bounds (with margins applied).  All
 * coordinates are viewport-relative like js_host_rect(). */
static int browser_visible_rect(unsigned int node, unsigned int root,
				const int margins[4],
				int *ox, int *oy, int *ow, int *oh)
{
	int x0, y0, x1, y1;
	int bx, by, bw, bh;

	if (root != ~0u && root < BR_MAX_NODES && root < doc.nnode) {
		if (!layout_boxes[root].valid)
			return 0;
		bx = layout_boxes[root].x - page_rect.x;
		by = layout_boxes[root].y - page_rect.y;
		bw = layout_boxes[root].w;
		bh = layout_boxes[root].h;
	} else {
		root = ~0u;
		bx = 0;
		by = 0;
		bw = page_rect.w;
		bh = page_rect.h;
	}
	if (margins) {
		bx -= margins[0];
		by -= margins[1];
		bw += margins[0] + margins[2];
		bh += margins[1] + margins[3];
	}
	if (bw <= 0 || bh <= 0)
		return 0;
	if (node == ~0u) {
		*ox = bx;
		*oy = by;
		*ow = bw;
		*oh = bh;
		return 1;
	}
	if (node >= BR_MAX_NODES || node >= doc.nnode ||
	    !layout_boxes[node].valid)
		return 0;
	x0 = layout_boxes[node].x - page_rect.x;
	y0 = layout_boxes[node].y - page_rect.y;
	x1 = x0 + layout_boxes[node].w;
	y1 = y0 + layout_boxes[node].h;
	if (x0 < bx)
		x0 = bx;
	if (y0 < by)
		y0 = by;
	if (x1 > bx + bw)
		x1 = bx + bw;
	if (y1 > by + bh)
		y1 = by + bh;
	if (x0 >= x1 || y0 >= y1)
		return 0;
	/* Clip to every overflow-hidden/scroll ancestor (including an inner
	 * scroll container's visible box, so an element scrolled out of its
	 * pane is not intersecting even if it lies over the viewport). */
	{
		unsigned int p = doc.nodes[node].parent;
		int guard = 0;

		while (p && p < BR_MAX_NODES && p < doc.nnode && guard++ < 64) {
			if (p == root)
				break;
			if (layout_boxes[p].valid && layout_boxes[p].w > 0 &&
			    layout_boxes[p].h > 0) {
				struct br_style ps;

				style_for_node(p, &ps);
				if (ps.overflow_hidden || ps.overflow_scroll) {
					int cx0 = layout_boxes[p].x - page_rect.x;
					int cy0 = layout_boxes[p].y - page_rect.y;
					int cx1 = cx0 + layout_boxes[p].w;
					int cy1 = cy0 + layout_boxes[p].h;

					if (x0 < cx0) x0 = cx0;
					if (y0 < cy0) y0 = cy0;
					if (x1 > cx1) x1 = cx1;
					if (y1 > cy1) y1 = cy1;
					if (x0 >= x1 || y0 >= y1)
						return 0;
				}
			}
			p = doc.nodes[p].parent;
		}
	}
	*ox = x0;
	*oy = y0;
	*ow = x1 - x0;
	*oh = y1 - y0;
	return 1;
}

static int js_host_visible_rect(unsigned int node, unsigned int root,
				const int margins[4], int *x, int *y, int *w,
				int *h)
{
	if (!layout_valid)
		js_force_layout();
	if (!layout_valid || page_rect.w <= 0 || page_rect.h <= 0)
		return 0;
	return browser_visible_rect(node, root, margins, x, y, w, h);
}

static void form_copy_out(const char *s, char *buf, int cap)
{
	int i = 0;

	if (!buf || cap <= 0)
		return;
	while (s && s[i] && i + 1 < cap) {
		buf[i] = s[i];
		i++;
	}
	buf[i] = '\0';
}

static int js_host_form_value(unsigned int node, char *buf, int cap)
{
	struct form_state *fs;
	int kind;

	if (!form_is_control(node))
		return 0;
	kind = form_kind_of(node);
	if (kind == FORM_CHECKBOX || kind == FORM_RADIO)
		return 0;
	if (kind == FORM_SELECT) {
		char opt[64] = "";
		unsigned int c, i = 0;

		fs = form_get(node, 1);
		if (!fs)
			return 0;
		form_option_text(node, fs->selected, opt, sizeof(opt));
		for (c = doc.nodes[node].first; c; c = doc.nodes[c].next) {
			if (doc.nodes[c].type != BR_NODE_ELEM ||
			    doc.nodes[c].tag != BR_TAG_OPTION)
				continue;
			if (i == fs->selected) {
				const char *v = br_value(&doc, c);
				if (v && v[0])
					form_copy_out(v, buf, cap);
				else
					form_copy_out(opt, buf, cap);
				return 1;
			}
			i++;
		}
		form_copy_out(opt, buf, cap);
		return 1;
	}
	fs = form_get(node, 1);
	if (!fs)
		return 0;
	form_copy_out(fs->value, buf, cap);
	return 1;
}

static int js_host_form_checked(unsigned int node)
{
	struct form_state *fs;
	int kind;

	if (!form_is_control(node))
		return -1;
	kind = form_kind_of(node);
	if (kind != FORM_CHECKBOX && kind != FORM_RADIO)
		return -1;
	fs = form_get(node, 1);
	return fs ? fs->checked : 0;
}

static int js_host_form_selected(unsigned int node)
{
	struct form_state *fs;

	if (!form_is_control(node) || form_kind_of(node) != FORM_SELECT)
		return -1;
	fs = form_get(node, 1);
	return fs ? fs->selected : 0;
}

static int js_host_form_set_value(unsigned int node, const char *value)
{
	struct form_state *fs;
	unsigned int n;

	if (!form_is_control(node))
		return 0;
	fs = form_get(node, 1);
	if (!fs)
		return 0;
	if (form_kind_of(node) == FORM_RANGE) {
		int v;

		if (value && form_range_parse(value, &v)) {
			form_range_snap(node, &v);
			form_range_store(fs, v);
		}
		layout_valid = 0;
		ngui_invalidate(&ui);
		return 1;
	}
	n = s_len(value ? value : "");
	if (n > FORM_VALUE_MAX)
		n = FORM_VALUE_MAX;
	for (unsigned int i = 0; i < n; i++)
		fs->value[i] = value[i];
	fs->value[n] = '\0';
	fs->len = (unsigned char)n;
	fs->caret = (unsigned char)n;
	layout_valid = 0;
	ngui_invalidate(&ui);
	return 1;
}

static void form_sync_checked_attr(unsigned int node, int checked)
{
	if (checked)
		br_set_attr(&doc, node, "checked", "", 0);
	else
		br_remove_attr(&doc, node, "checked");
}

static int js_host_form_set_checked(unsigned int node, int checked)
{
	struct form_state *fs;
	int kind;

	if (!form_is_control(node))
		return 0;
	kind = form_kind_of(node);
	if (kind != FORM_CHECKBOX && kind != FORM_RADIO)
		return 0;
	fs = form_get(node, 1);
	if (!fs)
		return 0;
	fs->checked = (unsigned char)(checked != 0);
	form_sync_checked_attr(node, checked);
	layout_valid = 0;
	ngui_invalidate(&ui);
	return 1;
}

static int js_host_form_set_selected(unsigned int node, int index)
{
	struct form_state *fs;
	unsigned int n;

	if (!form_is_control(node) || form_kind_of(node) != FORM_SELECT)
		return 0;
	fs = form_get(node, 1);
	if (!fs)
		return 0;
	n = form_option_count(node);
	if (index < 0)
		index = 0;
	if (n && (unsigned int)index >= n)
		index = (int)n - 1;
	fs->selected = (unsigned char)index;
	layout_valid = 0;
	ngui_invalidate(&ui);
	return 1;
}

static int js_host_form_elements(unsigned int form, unsigned int *out, int cap)
{
	unsigned int i;
	int n = 0;

	if (!form || form >= doc.nnode || doc.nodes[form].type != BR_NODE_ELEM ||
	    doc.nodes[form].tag != BR_TAG_FORM)
		return 0;
	for (i = 0; i < doc.nnode && n < cap; i++) {
		struct br_node *nd = &doc.nodes[i];

		if (i == form || nd->type != BR_NODE_ELEM)
			continue;
		if (nd->tag != BR_TAG_INPUT && nd->tag != BR_TAG_SELECT &&
		    nd->tag != BR_TAG_TEXTAREA && nd->tag != BR_TAG_BUTTON)
			continue;
		if (!form_descendant(i, form))
			continue;
		out[n++] = i;
	}
	return n;
}

static int js_host_form_submit(unsigned int form)
{
	form_submit_form(form, 0);
	return 1;
}

static int js_host_form_reset(unsigned int form)
{
	form_reset_event(form);
	return 1;
}

static void css_computed_name(const char *p, char *out, int cap)
{
	int n = 0;

	for (; p && *p && n + 2 < cap; p++) {
		char c = *p;

		if (c >= 'A' && c <= 'Z') {
			out[n++] = '-';
			c = (char)(c - 'A' + 'a');
		} else if (c == '_') {
			c = '-';
		} else if (c >= 'a' && c <= 'z') {
			/* keep */
		}
		out[n++] = c;
	}
	out[n] = '\0';
	if (!strcmp(out, "css-float"))
		strcpy(out, "float");
}

static void css_rgb(unsigned short c, char *buf, int cap)
{
	int r = ((c >> 11) & 31) * 255 / 31;
	int g = ((c >> 5) & 63) * 255 / 63;
	int b = (c & 31) * 255 / 31;

	snprintf(buf, cap, "rgb(%d, %d, %d)", r, g, b);
}

static void css_mp_value(char *buf, int cap, int raw, int unit, int px,
			 int font_px)
{
	if (unit == 4) {
		snprintf(buf, cap, "auto");
	} else if (unit == 0) {
		snprintf(buf, cap, "%dpx", raw);
	} else if (unit == 1) {
		snprintf(buf, cap, "%d.%02d%%", raw / 100, raw % 100);
	} else if (unit == 2) {
		/* Chrome's getComputedStyle() reports used pixel values. */
		snprintf(buf, cap, "%dpx", font_px * raw / 100);
	} else if (unit == 3) {
		snprintf(buf, cap, "%dpx",
			 (int)br_root_font_px() * raw / 100);
	} else {
		snprintf(buf, cap, "calc(%d.%02d%% + %dpx)",
			 raw / 100, raw % 100, px);
	}
}

static int js_host_computed(unsigned int node, const char *property,
			    char *buf, int cap)
{
	struct br_style st;
	char name[40];

	/* Node 0 is a real element when the page starts with <html>. */
	if (!buf || cap <= 0 || node >= doc.nnode ||
	    (node == 0 && doc.nodes[0].type != BR_NODE_ELEM))
		return 0;
	buf[0] = '\0';
	css_computed_name(property, name, sizeof(name));
	style_for_node(node, &st);

	if (!strcmp(name, "display")) {
		const char *v = "inline";

		if (st.display == BR_DISPLAY_BLOCK)
			v = "block";
		else if (st.display == BR_DISPLAY_NONE)
			v = "none";
		else if (st.display == BR_DISPLAY_FLEX)
			v = "flex";
		else if (st.display == BR_DISPLAY_GRID)
			v = "grid";
		else if (st.display == BR_DISPLAY_INLINE_BLOCK)
			v = "inline-block";
		snprintf(buf, cap, "%s", v);
	} else if (!strcmp(name, "position")) {
		static const char *pos[] = {
			"static", "absolute", "fixed", "relative", "sticky"
		};
		snprintf(buf, cap, "%s", pos[st.pos < 5 ? st.pos : 0]);
	} else if (!strcmp(name, "width") || !strcmp(name, "height")) {
		int is_w = name[0] == 'w';
		int kind = is_w ? st.width_kind : st.height_kind;
		int val = is_w ? st.width : st.height;

		if (kind == 3) {
			if (is_w)
				snprintf(buf, cap, "calc(%d.%02d%% + %dpx)",
					 st.width_calc_pct / 100,
					 st.width_calc_pct % 100,
					 st.width_calc_px);
			else
				snprintf(buf, cap, "calc(%d.%02d%% + %dpx)",
					 st.height_calc_pct / 100,
					 st.height_calc_pct % 100,
					 st.height_calc_px);
		} else if (kind == 1) {
			snprintf(buf, cap, "%dpx", val);
		} else if (kind == 2) {
			snprintf(buf, cap, "%d.%02d%%", val / 100, val % 100);
		} else {
			snprintf(buf, cap, "auto");
		}
	} else if (!strcmp(name, "color") ||
		   !strcmp(name, "background-color")) {
		if (!strcmp(name, "background-color") && !st.has_bg)
			snprintf(buf, cap, "rgba(0, 0, 0, 0)");
		else
			css_rgb(name[0] == 'c' ? st.color : st.bg, buf, cap);
	} else if (!strcmp(name, "fill") || !strcmp(name, "stroke")) {
		int is_fill = name[0] == 'f';
		int mode = is_fill ? st.fill_mode : st.stroke_mode;

		if (mode == BR_PAINT_COLOR)
			css_rgb(is_fill ? st.fill : st.stroke, buf, cap);
		else if (mode == BR_PAINT_CURRENT)
			css_rgb(st.color, buf, cap);
		else if (mode == BR_PAINT_UNSET && is_fill)
			snprintf(buf, cap, "rgb(0, 0, 0)");
		else if (mode == BR_PAINT_URL)
			snprintf(buf, cap, "url()");
		else
			snprintf(buf, cap, "none");
	} else if (!strcmp(name, "font-size")) {
		snprintf(buf, cap, "%dpx", st.font_px);
	} else if (!strcmp(name, "font-weight")) {
		snprintf(buf, cap, "%s", st.bold == 2 ? "500" :
			 st.bold ? "700" : "400");
	} else if (!strcmp(name, "font-style")) {
		snprintf(buf, cap, "%s", st.italic ? "italic" : "normal");
	} else if (!strcmp(name, "font-family")) {
		if (st.font_face > 0 && st.font_face <= BR_MAX_FACES &&
		    br_font_face_family(st.font_face)[0])
			snprintf(buf, cap, "%s",
				 br_font_face_family(st.font_face));
		else
			snprintf(buf, cap, "%s",
				 st.mono ? "monospace" : "sans-serif");
	} else if (!strcmp(name, "text-align")) {
		static const char *al[] = { "left", "center", "right", "justify" };
		snprintf(buf, cap, "%s", al[st.align < 4 ? st.align : 0]);
	} else if (!strcmp(name, "float")) {
		snprintf(buf, cap, "%s", st.float_left == 1 ? "left" :
				 st.float_left == 2 ? "right" : "none");
	} else if (!strcmp(name, "clear")) {
		static const char *cl[] = { "none", "left", "right", "both" };
		snprintf(buf, cap, "%s", cl[st.clear < 4 ? st.clear : 0]);
	} else if (!strcmp(name, "opacity")) {
		if (st.opacity >= 255)
			snprintf(buf, cap, "1");
		else
			snprintf(buf, cap, "0.%02d",
				 (st.opacity * 100 + 127) / 255 > 99 ? 99 :
				 (st.opacity * 100 + 127) / 255);
	} else if (!strcmp(name, "visibility")) {
		snprintf(buf, cap, "%s", st.vis_hidden ? "hidden" : "visible");
	} else if (!strcmp(name, "overflow")) {
		snprintf(buf, cap, "%s",
			 st.overflow_hidden ? "hidden" : "visible");
	} else if (!strcmp(name, "white-space")) {
		snprintf(buf, cap, "%s", st.nowrap ? "nowrap" : "normal");
	} else if (!strcmp(name, "text-transform")) {
		snprintf(buf, cap, "%s", st.uppercase ? "uppercase" : "none");
	} else if (!strcmp(name, "box-sizing")) {
		snprintf(buf, cap, "%s",
			 st.box_sizing ? "border-box" : "content-box");
	} else if (!strcmp(name, "line-height")) {
		if (st.line_h_px)
			snprintf(buf, cap, "%dpx", st.line_h_px);
		else if (st.line_h_pct)
			snprintf(buf, cap, "%d%%", st.line_h_pct);
		else
			snprintf(buf, cap, "normal");
	} else if (!strcmp(name, "z-index")) {
		if (st.z_set)
			snprintf(buf, cap, "%d", st.z_index);
		else
			snprintf(buf, cap, "auto");
	} else if (!strcmp(name, "top") || !strcmp(name, "left") ||
		   !strcmp(name, "right") || !strcmp(name, "bottom")) {
		int set = name[0] == 't' ? st.top_set :
			  name[0] == 'l' ? st.left_set :
			  name[0] == 'r' ? st.right_set : st.bottom_set;
		int pct = name[0] == 't' ? st.top_pct :
			  name[0] == 'l' ? st.left_pct :
			  name[0] == 'r' ? st.right_pct : st.bottom_pct;
		int v = name[0] == 't' ? st.top :
			name[0] == 'l' ? st.left :
			name[0] == 'r' ? st.right : st.bottom;

		if (set && pct) {
			int av = v < 0 ? -v : v;

			if (av % 100 == 0)
				snprintf(buf, cap, "%s%d%%",
					 v < 0 ? "-" : "", av / 100);
			else
				snprintf(buf, cap, "%s%d.%02d%%",
					 v < 0 ? "-" : "", av / 100,
					 av % 100);
		} else if (set)
			snprintf(buf, cap, "%dpx", v);
		else
			snprintf(buf, cap, "auto");
	} else if (!strcmp(name, "margin-top") || !strcmp(name, "margin-right") ||
		   !strcmp(name, "margin-bottom") ||
		   !strcmp(name, "margin-left") ||
		   !strcmp(name, "padding-top") ||
		   !strcmp(name, "padding-right") ||
		   !strcmp(name, "padding-bottom") ||
		   !strcmp(name, "padding-left")) {
		int is_pad = name[0] == 'p';
		int side = name[strlen(name) - 1] == 'p' ? 0 :
			   name[strlen(name) - 1] == 't' ? 1 :
			   name[strlen(name) - 1] == 'm' ? 2 : 3;

		/* last letter: top p, right t, bottom m, left t (ambiguity). */
		if (!strcmp(name, "margin-right") ||
		    !strcmp(name, "padding-right"))
			side = 1;
		else if (!strcmp(name, "margin-bottom") ||
			 !strcmp(name, "padding-bottom"))
			side = 2;
		else if (!strcmp(name, "margin-left") ||
			 !strcmp(name, "padding-left"))
			side = 3;
		else
			side = 0;
		side += is_pad ? 4 : 0;
		css_mp_value(buf, cap,
			     side == 0 ? st.mt : side == 1 ? st.mr :
			     side == 2 ? st.mb : side == 3 ? st.ml :
			     side == 4 ? st.pt : side == 5 ? st.pr :
			     side == 6 ? st.pb : st.pl,
			     st.mp_unit[side], st.mp_calc_px[side],
			     st.font_px);
	} else if (!strcmp(name, "border-top-width") ||
		   !strcmp(name, "border-right-width") ||
		   !strcmp(name, "border-bottom-width") ||
		   !strcmp(name, "border-left-width")) {
		int side = name[7] == 't' ? 0 : name[7] == 'r' ? 1 :
			   name[7] == 'b' ? 2 : 3;
		snprintf(buf, cap, "%dpx", st.border_w[side]);
	} else if (!strcmp(name, "border-top-color") ||
		   !strcmp(name, "border-right-color") ||
		   !strcmp(name, "border-bottom-color") ||
		   !strcmp(name, "border-left-color")) {
		int side = name[7] == 't' ? 0 : name[7] == 'r' ? 1 :
			   name[7] == 'b' ? 2 : 3;
		if (st.border_w[side] && !st.border_t[side])
			css_rgb(st.border_c[side], buf, cap);
		else
			snprintf(buf, cap, "rgba(0, 0, 0, 0)");
	} else if (!strcmp(name, "background-image")) {
		if (st.bg_image)
			snprintf(buf, cap, "url(\"%s\")",
				 br_bg_image_url(st.bg_image - 1));
		else
			snprintf(buf, cap, "none");
	} else if (!strcmp(name, "background-repeat")) {
		static const char *rp[] = {
			"repeat", "no-repeat", "repeat-x", "repeat-y"
		};
		snprintf(buf, cap, "%s", rp[st.bg_repeat < 4 ?
					 st.bg_repeat : 0]);
	} else if (!strcmp(name, "background-position")) {
		if (st.bg_pos_x_kind == 1)
			snprintf(buf, cap, "%d%% %d%%", st.bg_pos_x,
				 st.bg_pos_y);
		else
			snprintf(buf, cap, "%dpx %dpx", st.bg_pos_x,
				 st.bg_pos_y);
	} else if (!strcmp(name, "background-size")) {
		if (st.bg_size_kind == 3)
			snprintf(buf, cap, "cover");
		else if (st.bg_size_kind == 4)
			snprintf(buf, cap, "contain");
		else if (st.bg_size_kind == 1)
			snprintf(buf, cap, "%dpx %dpx", st.bg_size_w,
				 st.bg_size_h);
		else if (st.bg_size_kind == 2)
			snprintf(buf, cap, "%d%% %d%%", st.bg_size_w,
				 st.bg_size_h);
		else
			snprintf(buf, cap, "auto");
	} else if (!strcmp(name, "transform")) {
		char tmp[128];
		unsigned int n = 0;

		if (!st.transform_set) {
			snprintf(buf, cap, "none");
		} else {
			tmp[0] = '\0';
			if (st.tx || st.ty) {
				snprintf(tmp + n, sizeof(tmp) - n,
					 "translate(%dpx, %dpx)", st.tx, st.ty);
				n = (unsigned int)strlen(tmp);
			}
			if (st.transform_scale) {
				snprintf(tmp + n, sizeof(tmp) - n,
					 "%sscale(%d.%02d, %d.%02d)",
					 n ? " " : "", st.scale_x / 100,
					 st.scale_x % 100, st.scale_y / 100,
					 st.scale_y % 100);
				n = (unsigned int)strlen(tmp);
				if (st.rotate_x100) {
					snprintf(tmp + n, sizeof(tmp) - n,
						 " rotate(%d.%02ddeg)",
						 st.rotate_x100 / 100,
						 st.rotate_x100 % 100);
				}
			} else if (st.rotate_x100) {
				snprintf(tmp + n, sizeof(tmp) - n,
					 "%srotate(%d.%02ddeg)",
					 n ? " " : "", st.rotate_x100 / 100,
					 st.rotate_x100 % 100);
			}
			snprintf(buf, cap, "%s", tmp[0] ? tmp : "none");
		}
	} else {
		return 0;
	}
	return buf[0] != '\0';
}

static int js_host_click(unsigned int node)
{
	char url[BR_URL_MAX];
	const char *href;

	if (node >= doc.nnode)
		return 0;
	if (form_is_control(node)) {
		form_click(node);       /* dispatches its own click event */
		return 1;
	}
	/* element.click() fires a bubbling, cancelable click before the
	 * default action, like a real click (delegated list handlers). */
	if (!js_browser_event(node, "click", 1, 1))
		return 1;
	if (link_fragment_nav(node))
		return 1;
	href = br_href(&doc, node);
	if (resolve_link(page_url, href, url, sizeof(url)) != 0)
		return 0;
	s_copy(pending_url, url, sizeof(pending_url));
	pending_action |= ACT_NAV;
	cancel_fetch = 1;
	ngui_invalidate(&ui);
	return 1;
}

static int fetch_script_text(const char *url, unsigned char **out,
			     unsigned int *outlen, char *err,
			     unsigned int errcap);

struct fetch_worker;
static struct fetch_worker *fetch_worker_alloc(const char *url);
static void fetch_worker_release(struct fetch_worker *w);
static int fetch_worker_submit(struct fetch_worker *w, const char *url,
			       unsigned int cap, const char *post,
			       unsigned int post_len, unsigned int node,
			       int bg, char *err, unsigned int errcap);
static int fetch_worker_wait(struct fetch_worker *w, char *err,
			     unsigned int errcap);
static int fetch_worker_read_body(struct fetch_worker *w,
				  unsigned char *plain,
				  unsigned int plaincap,
				  unsigned char *comp,
				  unsigned int compcap,
				  int *truncated, char *err,
				  unsigned int errcap);
static void fetch_workers_stop_all(void);
static int fetch_worker_submit_req(struct fetch_worker *w, const char *url,
				   unsigned int cap, const char *method,
				   const char *ctype, const char *post,
				   unsigned int post_len, unsigned int node,
				   int bg, unsigned int dec_w,
				   unsigned int dec_h, int download,
				   char *err, unsigned int errcap);
static int script_cache_has(const char *url);
static void script_cache_put(const char *url, const unsigned char *data,
			     unsigned int len);
static unsigned int script_cache_hash(const char *s);
static int fetch_worker_poll(struct fetch_worker *w, char *err,
			     unsigned int errcap);
static void fetch_workers_cancel_busy(void);
static void worker_wait_ui(void);
static int fetch_worker_status(const struct fetch_worker *w);
static void dl_poll(void);
static void dl_load(void);

/* ---- <audio> media glue ------------------------------------------------ *
 * The decoder and the PCM stream live in browser_audio.c; browser.c resolves
 * an element's source, fetches or reads the bytes (through the same
 * fetch-helper pool as pages and images), paints the inline player and maps
 * its clicks.  One track plays at a time, and it stops when the page goes
 * away.  The box rectangles of the last painted frame let the idle path
 * repaint only the progress without re-rendering the page. */
#define MEDIA_FILE_MAX   (12u * 1024u * 1024u)
#define MEDIA_BOX_H      34
#define MEDIA_MAX_BOXES  6
#define MEDIA_BTN_W      30

struct media_box {
	unsigned int node;
	int x, y, w, h;
};

static char media_url[BR_URL_MAX];      /* resolved URL of the loaded track */
static int media_busy;                  /* a media fetch is in flight */
static int media_prev_loaded, media_prev_paused = 1, media_prev_ended;
static int media_draw_playing = -1, media_draw_ended = -1;
/* volume/muted set before the track was loaded (a script fades in before
 * play()); applied once ba_load() has adopted the element. */
static unsigned int media_set_node;
static int media_set_vol = -1, media_set_muted = -1;
/* Last media failure, kept in the player box and re-shown in the status bar
 * for a few seconds: the image preloader and the page-load tail replace the
 * status right after an autoplay failure. */
static char media_err_text[80];
static unsigned int media_err_node;
static unsigned int media_err_until;
static unsigned int media_last_tu, media_last_paint;
static struct media_box media_boxes[MEDIA_MAX_BOXES];
static int media_box_n;

static void media_stop_all(void);
static void media_tick(void);
static void media_autoplay(void);
static int  media_repaint_due(void);
static void media_paint_progress(void);
static void media_paint_box(struct ngui *ui, int x, int y, int w, int h,
			    unsigned int node, int hot);
static void media_click(unsigned int node, int x, int y);
static int  media_is_audio_url(const char *url);
static char *media_page_html(const char *url, char *label,
			     unsigned int cap);
static int  js_host_media_play(unsigned int node);
static void js_host_media_pause(unsigned int node);
static void js_host_media_load(unsigned int node);
static int  js_host_media_seek(unsigned int node, unsigned int ms);
static void js_host_media_volume(unsigned int node, int vol, int muted);
static int  js_host_media_state(unsigned int node,
				struct js_media_state *out);
static void js_host_media_src_changed(unsigned int node);

/* Nonzero while JavaScript is suspended in a synchronous fetch()/XHR or a
 * module load: the wait must not pump input, or a click would dispatch DOM
 * events into the middle of the running script. */
static int fetch_wait_passive;

static void script_error(const char *what, const char *url, const char *why)
{
	char msg[192];
	unsigned int n = 0;

	s_append(msg, &n, what, sizeof(msg));
	if (url && url[0]) {
		s_append(msg, &n, " ", sizeof(msg));
		s_append(msg, &n, url, sizeof(msg));
	}
	if (why && why[0]) {
		s_append(msg, &n, ": ", sizeof(msg));
		s_append(msg, &n, why, sizeof(msg));
	}
	js_host_report(msg);
}

/* ---- fetch()/XHR, ES modules and Web Storage for js_browser.c ---- */

/* Largest fetch()/XHR response body (the helper's FETCH_MAX) and request
 * body (FETCH_POST_MAX in ucmd_curl.c). */
#define JS_HTTP_MAX      (2u * 1024u * 1024u)
#define JS_HTTP_POST_MAX (256u * 1024u)

static int file_size(const char *path);

/* Extra request headers for the synchronous fetch()/XHR request currently
 * being submitted (written to the worker's hdr file). */
static char fetch_req_headers[2048];
static int fetch_req_headers_on;

/* struct fetch_meta / fetch_worker internals come later in the file. */
static int js_worker_http(const char *method, const char *url,
			  const char *ctype, const char *body,
			  unsigned int body_len, const char *headers,
			  struct js_http_resp *r, char *err, int errcap);

static int js_host_http(const char *method, const char *url,
			const char *ctype, const char *body,
			unsigned int body_len, const char *headers,
			struct js_http_resp *r, char *err, int errcap)
{
	int rv;

	if (pending_action) {
		s_copy(err, "page is navigating", (unsigned int)errcap);
		return -1;
	}
	if (url[0] == '/') {
		/* Local file: GET only. */
		int fs = file_size(url);
		unsigned char *buf;

		if (fs > (int)JS_HTTP_MAX)
			fs = (int)JS_HTTP_MAX;
		buf = (unsigned char *)malloc(fs > 0 ? (unsigned int)fs + 1 : 1u);
		if (!buf) {
			s_copy(err, "out of memory", (unsigned int)errcap);
			return -1;
		}
		rv = fs > 0 ? u_syscall3(SYS_READ_FILE, (int)url, (int)buf, fs) :
		     fs;     /* missing (-1) or empty (0) */
		r->status = rv < 0 ? 404 : 200;
		r->len = rv < 0 ? 0 : (unsigned int)rv;
		buf[r->len] = '\0';
		r->body = (char *)buf;
		s_copy(r->url, url, sizeof(r->url));
		if (contains_ci(url, ".json"))
			s_copy(r->ctype, "application/json", sizeof(r->ctype));
		return 0;
	}
	if (!starts_with(url, "http://") && !starts_with(url, "https://")) {
		s_copy(err, "unsupported URL scheme", (unsigned int)errcap);
		return -1;
	}
	if (body_len > JS_HTTP_POST_MAX) {
		s_copy(err, "request body too large", (unsigned int)errcap);
		return -1;
	}
	s_copy(fetch_req_headers, headers ? headers : "",
	       sizeof(fetch_req_headers));
	fetch_req_headers_on = fetch_req_headers[0] != '\0';
	rv = js_worker_http(method, url, ctype, body, body_len, headers, r,
			    err, errcap);
	fetch_req_headers_on = 0;
	return rv;
}

/* Module source for the engine's loader: the boot script cache first, then
 * one blocking fetch with input pumping disabled (the loader runs inside
 * JavaScript). */
static char *js_host_load_script(const char *url, unsigned int *len)
{
	unsigned char *data = 0;
	char err[64];
	int rv;

	fetch_wait_passive++;
	set_status("Loading module...", 0, 0);
	rv = fetch_script_text(url, &data, len, err, sizeof(err));
	fetch_wait_passive--;
	if (rv != 0) {
		script_error("Cannot load module", url,
			     rv == FETCH_ABORT ? "navigation" : err);
		return 0;
	}
	return (char *)data;
}

/* document.cookie on the helpers' shared jar (/share/bcookies), so a cookie
 * a script sets (a consent choice, golem.de's cookie test) goes out with the
 * next request, and Set-Cookie responses are visible to scripts.  Re-read
 * for every access, since the helpers write the file.  The jar does not
 * record HttpOnly, so scripts also see those cookies.  Local pages have no
 * cookies. */
#define SHARE_COOKIES     "/share/bcookies"
static int is_http(const char *u);
static struct uhttp_jar js_cookie_jar;

static int js_host_cookie(const char *set, char *out, int cap)
{
	static struct uhttp_url u;
	int n;

	if (!is_http(page_url) || uhttp_parse_url(page_url, &u) != 0) {
		if (out && cap > 0)
			out[0] = '\0';
		return set ? -1 : 0;
	}
	n = u_syscall3(SYS_READ_FILE, (int)SHARE_COOKIES, (int)&js_cookie_jar,
		       (int)sizeof(js_cookie_jar));
	if (n != (int)sizeof(js_cookie_jar))
		uhttp_jar_init(&js_cookie_jar);
	if (set) {
		if (uhttp_jar_set(&js_cookie_jar, u.host, u.path, set) == 1)
			u_syscall3(SYS_WRITE_FILE, (int)SHARE_COOKIES,
				   (int)&js_cookie_jar,
				   (int)sizeof(js_cookie_jar));
		return 0;
	}
	if (!out || cap <= 0)
		return 0;
	return (int)uhttp_jar_header(&js_cookie_jar, u.host, u.path, u.secure,
				     out, (unsigned int)cap);
}

/* Web Storage lives in /share, outside the page heap that every navigation
 * resets: localStorage per origin for the boot, sessionStorage per origin
 * and browser window. */
#define JS_ORIGIN_MAX 160

/* scheme://host[:port] of the page (a local page's whole path). */
static void js_page_origin(char *origin, unsigned int cap)
{
	unsigned int i = 0, slashes = 0;

	while (page_url[i] && i + 1 < cap) {
		if (page_url[i] == '/' && ++slashes == 3)
			break;
		origin[i] = page_url[i];
		i++;
	}
	origin[i] = '\0';
}

static void js_origin_path(const char *origin, char *out, unsigned int cap)
{
	unsigned int n = 0;

	s_append(out, &n, "/share/bls", cap);
	s_append_dec(out, &n, script_cache_hash(origin), cap);
}

/* Size of a file in bytes, or -1 when it is missing or a directory: lets a
 * reader allocate what the file holds instead of its format's cap, which
 * matters when the page heap is nearly full (tagesschau.de). */
static int file_size(const char *path)
{
	struct sys_stat st;

	if (u_syscall2(SYS_FS_STAT, (int)path, (int)&st) != 0 || st.is_dir)
		return -1;
	return (int)st.size;
}

static void js_storage_path(int kind, char *out, unsigned int cap)
{
	char origin[JS_ORIGIN_MAX];
	unsigned int n = 0;

	js_page_origin(origin, sizeof(origin));
	if (!kind) {
		js_origin_path(origin, out, cap);
		return;
	}
	s_append(out, &n, "/share/bss", cap);
	if (kind) {
		s_append_dec(out, &n, (unsigned int)u_getpid(), cap);
		s_append(out, &n, "-", cap);
	}
	s_append_dec(out, &n, script_cache_hash(origin), cap);
}

static void persist_mark_origin(const char *origin);
static int persist_store_lookup(const char *origin, char *out, int cap);

static int js_host_storage(int kind, const char *set, char *out, int cap)
{
	char path[48], origin[JS_ORIGIN_MAX];
	int rv;

	js_storage_path(kind, path, sizeof(path));
	if (set) {
		if (kind) {
			if (!set[0] || !strcmp(set, "{}")) {
				u_syscall1(SYS_UNLINK, (int)path);
				return 0;
			}
		} else {
			/* localStorage keeps an explicit "{}" rather than no
			 * file: a missing /share file means "not loaded from
			 * /data yet", and a cleared store must not come back
			 * from the disk copy before it is flushed. */
			if (!set[0])
				set = "{}";
			js_page_origin(origin, sizeof(origin));
			persist_mark_origin(origin);
		}
		return u_syscall3(SYS_WRITE_FILE, (int)path, (int)set,
				  (int)strlen(set)) < 0 ? -1 : 0;
	}
	if (!out) {
		/* Size query: what a read needs, or -2 when the store is
		 * only on /data yet (the caller then uses its cap). */
		rv = file_size(path);
		if (rv >= 0)
			return rv + 1;
		return kind ? 0 : -2;
	}
	rv = u_syscall3(SYS_READ_FILE, (int)path, (int)out, cap - 1);
	if (rv < 0 && !kind) {
		/* First use this boot: the persistent copy on /data. */
		js_page_origin(origin, sizeof(origin));
		rv = persist_store_lookup(origin, out, cap);
		if (rv >= 0)
			u_syscall3(SYS_WRITE_FILE, (int)path, (int)out, rv);
	}
	if (rv < 0)
		return -1;
	out[rv] = '\0';
	return rv;
}

/* ---- persistence on /data ----
 *
 * /share is the working copy (RAM, shared by every helper and window); the
 * installed disk's /data volume keeps the cookie jar and localStorage
 * across reboots when it is mounted.  The browser owns the disk copies: at
 * start it restores the jar into /share, and its main loop writes back
 * whatever changed at most every PERSIST_MS, so a burst of cookie or
 * setItem updates costs one FAT write.  The helpers only touch /share (they
 * are killed on focus loss, so they cannot be trusted to flush).  Without a
 * /data mount every disk access simply fails.  Both files are plaintext
 * bearer credentials, like /data/CHAT.CFG.  sessionStorage stays in RAM. */
#define PERSIST_MS        3000u
#define DATA_COOKIES      "/data/BCOOKIES.BIN"
#define DATA_STORE        "/data/BSTORE.DAT"
#define DATA_STORE_MAGIC  "NBLS1\n"
#define DATA_STORE_MAX    (1024u * 1024u)
#define PERSIST_DIRTY_MAX 8

static unsigned int persist_due;
static unsigned int cookie_sum_saved;
static int cookie_sum_valid;
static char persist_dirty[PERSIST_DIRTY_MAX][JS_ORIGIN_MAX];
static int persist_ndirty;

static unsigned int persist_sum(const unsigned char *p, unsigned int n)
{
	unsigned int h = 2166136261u, i;

	for (i = 0; i < n; i++)
		h = (h ^ p[i]) * 16777619u;
	return h;
}

/* Called once at startup, before any helper runs. */
static void persist_restore(void)
{
	unsigned char *jar = (unsigned char *)malloc(sizeof(struct uhttp_jar));
	int n;

	if (!jar)
		return;
	n = u_syscall3(SYS_READ_FILE, (int)SHARE_COOKIES, (int)jar,
		       (int)sizeof(struct uhttp_jar));
	if (n != (int)sizeof(struct uhttp_jar)) {
		n = u_syscall3(SYS_READ_FILE, (int)DATA_COOKIES, (int)jar,
			       (int)sizeof(struct uhttp_jar));
		if (n == (int)sizeof(struct uhttp_jar)) {
			u_syscall3(SYS_WRITE_FILE, (int)SHARE_COOKIES,
				   (int)jar, n);
			cookie_sum_saved = persist_sum(jar, (unsigned int)n);
			cookie_sum_valid = 1;
		}
	}
	free(jar);
	persist_due = u_ticks_ms() + PERSIST_MS;
}

static void persist_mark_origin(const char *origin)
{
	int i;

	for (i = 0; i < persist_ndirty; i++)
		if (s_eq(persist_dirty[i], origin))
			return;
	if (persist_ndirty < PERSIST_DIRTY_MAX)
		s_copy(persist_dirty[persist_ndirty++], origin, JS_ORIGIN_MAX);
}

/* BSTORE.DAT: "NBLS1\n", then per origin "<origin>\n<length>\n<json>\n".
 * Walk it; returns 1 with the record's fields, 0 at the end. */
static int store_next(const char *buf, unsigned int len, unsigned int *pos,
		      unsigned int *o_off, unsigned int *o_len,
		      unsigned int *d_off, unsigned int *d_len,
		      unsigned int *rec_end)
{
	unsigned int p = *pos, v = 0;

	if (p >= len)
		return 0;
	*o_off = p;
	while (p < len && buf[p] != '\n')
		p++;
	if (p >= len)
		return 0;
	*o_len = p - *o_off;
	p++;
	while (p < len && buf[p] >= '0' && buf[p] <= '9')
		v = v * 10 + (unsigned int)(buf[p++] - '0');
	if (p >= len || buf[p] != '\n')
		return 0;
	p++;
	if (v > len - p)
		return 0;
	*d_off = p;
	*d_len = v;
	p += v;
	if (p < len && buf[p] == '\n')
		p++;
	*rec_end = p;
	*pos = p;
	return 1;
}

static int store_load(char **out)
{
	int n = file_size(DATA_STORE);
	char *buf;

	if (n < 0 || n > (int)DATA_STORE_MAX)
		n = n < 0 ? 0 : (int)DATA_STORE_MAX;
	buf = (char *)malloc((unsigned int)n + 1);
	*out = buf;
	if (!buf)
		return -1;
	n = u_syscall3(SYS_READ_FILE, (int)DATA_STORE, (int)buf, n);
	if (n < (int)s_len(DATA_STORE_MAGIC) ||
	    !starts_with(buf, DATA_STORE_MAGIC))
		return 0;
	return n;
}

static int persist_store_lookup(const char *origin, char *out, int cap)
{
	char *buf;
	unsigned int pos = s_len(DATA_STORE_MAGIC), oo, ol, d, dl, e;
	unsigned int olen = s_len(origin);
	int n = store_load(&buf), rv = -1;

	while (n > 0 && store_next(buf, (unsigned int)n, &pos, &oo, &ol, &d,
				   &dl, &e)) {
		if (ol == olen && !memcmp(buf + oo, origin, olen)) {
			if ((int)dl < cap) {
				memcpy(out, buf + d, dl);
				out[dl] = '\0';
				rv = (int)dl;
			}
			break;
		}
	}
	free(buf);
	return rv;
}

/* Rewrite BSTORE.DAT with the dirty origins' current /share copies. */
static void persist_store_flush(void)
{
	char *old, *nb, path[48];
	unsigned int pos = s_len(DATA_STORE_MAGIC), oo, ol, d, dl, e, nn = 0;
	int n = store_load(&old), i, w, sz[PERSIST_DIRTY_MAX];
	unsigned int cap = s_len(DATA_STORE_MAGIC) + (n > 0 ? (unsigned int)n : 0);
	char *data;

	/* Size the new file from the old one plus the dirty origins' files,
	 * not the 1 MB cap: this runs every few seconds on a busy page. */
	for (i = 0; i < persist_ndirty; i++) {
		js_origin_path(persist_dirty[i], path, sizeof(path));
		sz[i] = file_size(path);
		if (sz[i] > 0)
			cap += s_len(persist_dirty[i]) + (unsigned int)sz[i] + 24;
	}
	if (cap > DATA_STORE_MAX)
		cap = DATA_STORE_MAX;
	nb = (char *)malloc(cap + 1);
	if (n < 0 || !nb) {
		free(old);
		free(nb);
		return;
	}
	s_append(nb, &nn, DATA_STORE_MAGIC, cap);
	/* Untouched origins first, in their old order. */
	while (n > 0 && store_next(old, (unsigned int)n, &pos, &oo, &ol, &d,
				   &dl, &e)) {
		int dirty = 0;

		for (i = 0; i < persist_ndirty; i++)
			if (s_len(persist_dirty[i]) == ol &&
			    !memcmp(persist_dirty[i], old + oo, ol))
				dirty = 1;
		if (dirty || nn + (e - oo) > cap)
			continue;
		memcpy(nb + nn, old + oo, e - oo);
		nn += e - oo;
	}
	/* Then the changed ones (an emptied store is dropped). */
	for (i = 0; i < persist_ndirty; i++) {
		char num[12];
		unsigned int k = 0;

		if (sz[i] <= 2)     /* missing or "{}" */
			continue;
		js_origin_path(persist_dirty[i], path, sizeof(path));
		data = nn + s_len(persist_dirty[i]) + 24 + (unsigned int)sz[i] <=
		       cap ? (char *)malloc((unsigned int)sz[i] + 1) : 0;
		w = data ? u_syscall3(SYS_READ_FILE, (int)path, (int)data,
				      sz[i]) : -1;
		if (w <= 2) {
			free(data);
			if (!data)
				set_status("Saved site data is full; a site's "
					   "localStorage was not saved", 1,
					   6000);
			continue;
		}
		s_append_dec(num, &k, (unsigned int)w, sizeof(num));
		s_append(nb, &nn, persist_dirty[i], cap);
		nb[nn++] = '\n';
		s_append(nb, &nn, num, cap);
		nb[nn++] = '\n';
		memcpy(nb + nn, data, (unsigned int)w);
		nn += (unsigned int)w;
		nb[nn++] = '\n';
		free(data);
	}
	u_syscall3(SYS_WRITE_FILE, (int)DATA_STORE, (int)nb, (int)nn);
	persist_ndirty = 0;
	free(old);
	free(nb);
}

static void persist_cookies_flush(void)
{
	unsigned char *jar = (unsigned char *)malloc(sizeof(struct uhttp_jar));
	unsigned int sum;
	int n;

	if (!jar)
		return;
	n = u_syscall3(SYS_READ_FILE, (int)SHARE_COOKIES, (int)jar,
		       (int)sizeof(struct uhttp_jar));
	if (n == (int)sizeof(struct uhttp_jar)) {
		sum = persist_sum(jar, (unsigned int)n);
		if (!cookie_sum_valid || sum != cookie_sum_saved) {
			if (u_syscall3(SYS_WRITE_FILE, (int)DATA_COOKIES,
				       (int)jar, n) >= 0) {
				cookie_sum_saved = sum;
				cookie_sum_valid = 1;
			}
		}
	}
	free(jar);
}

/* ---- visit history (URL-bar autocomplete) ----
 *
 * Every page that finishes loading is recorded with its title, a visit
 * count and a stamp: a counter that only grows and travels with the file,
 * so it orders visits across windows and boots without a wall clock.  The
 * table lives in BSS, because the page heap is reset on every navigation.
 * The boot's browser windows share it through /share/bhist (rewritten on
 * every visit) and it is persisted to /data/BHIST.DAT from persist_tick()
 * at most every PERSIST_MS, like the cookie jar.  A save re-reads
 * /share/bhist and merges it first, so two windows add to one history
 * instead of overwriting each other.  File format: "NBHIST1\n", then
 * "<visits> <stamp> <url>\t<title>\n" per entry.  Plaintext, like the
 * other browser state on /data. */
#define HIST_MAX        128
#define HIST_URL_MAX    512
#define HIST_FILE_MAX   (HIST_MAX * (HIST_URL_MAX + BR_TITLE_MAX + 24) + 16)
#define HIST_MAGIC      "NBHIST1\n"
#define SHARE_HIST      "/share/bhist"
#define DATA_HIST       "/data/BHIST.DAT"
#define HIST_FORGET_MAX 16

struct hist_ent {
	unsigned int visits;
	unsigned int stamp;
	char url[HIST_URL_MAX];
	char title[BR_TITLE_MAX];
};

static struct hist_ent hist_tab[HIST_MAX];
static int hist_n;
static int hist_share_dirty, hist_data_dirty;
/* URLs removed in this process: a merge must not bring them back. */
static unsigned int hist_forgot[HIST_FORGET_MAX];
static int hist_nforgot;

static unsigned int hist_hash(const char *s)
{
	return persist_sum((const unsigned char *)s, s_len(s));
}

static int hist_is_forgotten(const char *url)
{
	unsigned int h = hist_hash(url);
	int i;

	for (i = 0; i < hist_nforgot; i++)
		if (hist_forgot[i] == h)
			return 1;
	return 0;
}

static int hist_find(const char *url)
{
	int i;

	for (i = 0; i < hist_n; i++)
		if (s_eq(hist_tab[i].url, url))
			return i;
	return -1;
}

static unsigned int hist_next_stamp(void)
{
	unsigned int m = 0;
	int i;

	for (i = 0; i < hist_n; i++)
		if (hist_tab[i].stamp > m)
			m = hist_tab[i].stamp;
	return m + 1;
}

/* Copy a title, turning tabs/newlines (the file separators) into spaces. */
static void hist_copy_title(char *d, const char *s, unsigned int n)
{
	unsigned int i;

	for (i = 0; i + 1 < BR_TITLE_MAX && i < n && s[i]; i++)
		d[i] = (unsigned char)s[i] < 0x20 ? ' ' : s[i];
	d[i] = '\0';
}

/* Insert or update an entry; the newer stamp wins the title, the larger
 * visit count is kept.  A full table evicts the least recent entry, unless
 * the new one is older still.  Returns NULL when nothing was stored. */
static struct hist_ent *hist_put(const char *url, const char *title,
				 unsigned int visits, unsigned int stamp)
{
	struct hist_ent *e;
	int i = hist_find(url);

	if (i < 0) {
		if (hist_n < HIST_MAX) {
			i = hist_n++;
		} else {
			int j;

			i = 0;
			for (j = 1; j < hist_n; j++)
				if (hist_tab[j].stamp < hist_tab[i].stamp)
					i = j;
			if (hist_tab[i].stamp >= stamp)
				return 0;
		}
		e = &hist_tab[i];
		e->visits = 0;
		e->stamp = 0;
		e->title[0] = '\0';
		s_copy(e->url, url, sizeof(e->url));
	}
	e = &hist_tab[i];
	if (visits > e->visits)
		e->visits = visits;
	if (stamp >= e->stamp) {
		e->stamp = stamp;
		if (title && title[0])
			hist_copy_title(e->title, title, BR_TITLE_MAX);
	} else if (!e->title[0] && title) {
		hist_copy_title(e->title, title, BR_TITLE_MAX);
	}
	return e;
}

static unsigned int hist_parse_dec(const char *b, int n, int *pos)
{
	unsigned int v = 0;

	while (*pos < n && b[*pos] >= '0' && b[*pos] <= '9')
		v = v * 10 + (unsigned int)(b[(*pos)++] - '0');
	return v;
}

static void hist_merge_buf(const char *b, int n)
{
	int pos = (int)s_len(HIST_MAGIC);
	char url[HIST_URL_MAX], title[BR_TITLE_MAX];

	if (n < pos || memcmp(b, HIST_MAGIC, (unsigned int)pos))
		return;
	while (pos < n) {
		unsigned int visits, stamp, ul = 0;
		int t0, t1;

		visits = hist_parse_dec(b, n, &pos);
		if (pos < n && b[pos] == ' ')
			pos++;
		stamp = hist_parse_dec(b, n, &pos);
		if (pos < n && b[pos] == ' ')
			pos++;
		while (pos < n && b[pos] != '\t' && b[pos] != '\n') {
			if (ul + 1 < sizeof(url))
				url[ul++] = b[pos];
			pos++;
		}
		url[ul] = '\0';
		t0 = t1 = pos < n && b[pos] == '\t' ? pos + 1 : pos;
		while (t1 < n && b[t1] != '\n')
			t1++;
		pos = t1 + 1;
		hist_copy_title(title, b + t0, (unsigned int)(t1 - t0));
		if (ul && ul + 1 < sizeof(url) && !hist_is_forgotten(url))
			hist_put(url, title, visits, stamp);
	}
}

static int hist_serialize(char *b, unsigned int cap)
{
	unsigned int n = 0;
	int i;

	s_append(b, &n, HIST_MAGIC, cap);
	for (i = 0; i < hist_n; i++) {
		struct hist_ent *e = &hist_tab[i];

		if (n + s_len(e->url) + s_len(e->title) + 26 >= cap)
			break;
		s_append_dec(b, &n, e->visits, cap);
		b[n++] = ' ';
		s_append_dec(b, &n, e->stamp, cap);
		b[n++] = ' ';
		s_append(b, &n, e->url, cap);
		b[n++] = '\t';
		s_append(b, &n, e->title, cap);
		b[n++] = '\n';
	}
	return (int)n;
}

/* Merge /share/bhist, then write it back (and /data when asked). */
static void hist_sync(int to_data)
{
	char *b = (char *)malloc(HIST_FILE_MAX + 1);
	int n;

	if (!b)
		return;
	n = u_syscall3(SYS_READ_FILE, (int)SHARE_HIST, (int)b,
		       (int)HIST_FILE_MAX);
	if (n > 0)
		hist_merge_buf(b, n);
	n = hist_serialize(b, HIST_FILE_MAX);
	u_syscall3(SYS_WRITE_FILE, (int)SHARE_HIST, (int)b, n);
	hist_share_dirty = 0;
	if (to_data) {
		/* No /data mount: the write fails, and there is nothing to
		 * retry until the next visit. */
		u_syscall3(SYS_WRITE_FILE, (int)DATA_HIST, (int)b, n);
		hist_data_dirty = 0;
	}
	free(b);
}

/* Startup: the boot's shared copy, else the saved one from /data. */
static void hist_load(void)
{
	char *b = (char *)malloc(HIST_FILE_MAX + 1);
	int n;

	if (!b)
		return;
	n = u_syscall3(SYS_READ_FILE, (int)SHARE_HIST, (int)b,
		       (int)HIST_FILE_MAX);
	if (n <= 0) {
		n = u_syscall3(SYS_READ_FILE, (int)DATA_HIST, (int)b,
			       (int)HIST_FILE_MAX);
		if (n > 0)
			u_syscall3(SYS_WRITE_FILE, (int)SHARE_HIST, (int)b, n);
	}
	if (n > 0)
		hist_merge_buf(b, n);
	free(b);
}

static void hist_visit(const char *url, const char *title)
{
	struct hist_ent *e;
	unsigned int i;

	if (!url[0] || starts_with(url, "about:") ||
	    s_len(url) >= HIST_URL_MAX)
		return;
	for (i = 0; url[i]; i++)
		if ((unsigned char)url[i] < 0x20)
			return;
	e = hist_put(url, title, 0, hist_next_stamp());
	if (!e)
		return;
	e->visits++;
	hist_data_dirty = 1;
	hist_sync(0);
}

static void hist_forget(int i)
{
	if (i < 0 || i >= hist_n)
		return;
	if (hist_nforgot < HIST_FORGET_MAX)
		hist_forgot[hist_nforgot++] = hist_hash(hist_tab[i].url);
	hist_n--;
	for (; i < hist_n; i++)
		hist_tab[i] = hist_tab[i + 1];
	hist_data_dirty = 1;
	hist_sync(0);
}

static void hist_tick(void)
{
	if (hist_share_dirty || hist_data_dirty)
		hist_sync(hist_data_dirty);
}

/* Main-loop hook: write back to /data at most every PERSIST_MS. */
static void persist_tick(void)
{
	unsigned int now = u_ticks_ms();

	if ((int)(now - persist_due) < 0)
		return;
	persist_due = now + PERSIST_MS;
	persist_cookies_flush();
	if (persist_ndirty)
		persist_store_flush();
	hist_tick();
}

/* <link rel="modulepreload">: download the page's module graph on all
 * helpers at once into the boot script cache, before any script runs.  The
 * engine's module loader is sequential (one blocking fetch per import), so
 * without this a Vite app with a dozen chunks pays every round trip in a
 * row.  Failures are ignored; the loader fetches what is missing. */
#define MODULE_PRELOAD_MAX 24

static void prefetch_module_preloads(void)
{
	static char urls[MODULE_PRELOAD_MAX][BR_URL_MAX];
	struct fetch_worker *slot[MODULE_PRELOAD_MAX];
	unsigned int count = 0, next = 0, done = 0, i;
	char err[64];

	for (i = 1; i < doc.nnode && count < MODULE_PRELOAD_MAX; i++) {
		struct br_node *nd = &doc.nodes[i];
		const char *rel, *href;

		if (nd->type != BR_NODE_ELEM || nd->tag != BR_TAG_LINK)
			continue;
		rel = br_rel(&doc, i);
		href = br_href(&doc, i);
		if (!rel || !href || !href[0] || !contains_ci(rel, "modulepreload"))
			continue;
		if (resolve_link(page_url, href, urls[count],
				 sizeof(urls[count])) != 0 ||
		    urls[count][0] == '/' || script_cache_has(urls[count]))
			continue;
		slot[count++] = 0;
	}
	if (!count)
		return;
	set_status("Loading modules...", 0, 0);
	while (done < count) {
		struct fetch_worker *w;

		while (next < count &&
		       (w = fetch_worker_alloc(urls[next])) != 0) {
			if (fetch_worker_submit(w, urls[next], BR_SCRIPT_MAX, 0,
						0, 0, 0, err,
						sizeof(err)) != 0) {
				fetch_worker_release(w);
				done++;
			} else {
				slot[next] = w;
			}
			next++;
		}
		worker_wait_ui();
		if (cancel_fetch || pending_action) {
			fetch_workers_cancel_busy();
			return;
		}
		for (i = 0; i < next; i++) {
			unsigned char *body;
			int rv, tr = 0;

			if (!slot[i])
				continue;
			rv = fetch_worker_poll(slot[i], err, sizeof(err));
			if (rv == 0)
				continue;
			body = rv == 1 && fetch_worker_status(slot[i]) == 200 ?
			       (unsigned char *)malloc(BR_SCRIPT_MAX + 1) : 0;
			if (body) {
				rv = fetch_worker_read_body(slot[i], body,
					BR_SCRIPT_MAX, image_io_buf,
					BR_PAGE_COMP_MAX, &tr, err,
					sizeof(err));
				if (rv > 0 && !tr)
					script_cache_put(urls[i], body,
							 (unsigned int)rv);
				free(body);
			}
			fetch_worker_release(slot[i]);
			slot[i] = 0;
			done++;
		}
		u_sleep_ms(10);
	}
}

/* Script prefetch state: one entry per <script> block.  Remote bodies are
 * submitted to helper workers ahead of time, but scripts still execute in
 * document order. */
#define SCRIPT_INLINE 0
#define SCRIPT_LOCAL  1
#define SCRIPT_REMOTE 2
#define SCRIPT_ERROR  3

static char (*script_urls)[BR_URL_MAX];   /* page heap, per run */
static unsigned char script_order[BR_MAX_SCRIPTS];
static unsigned int script_norder;
static unsigned char script_kind[BR_MAX_SCRIPTS];
static struct fetch_worker *script_slot[BR_MAX_SCRIPTS];

static void script_submit_window(unsigned int *next, char *err,
				 unsigned int errcap)
{
	while (*next < script_norder) {
		struct fetch_worker *w;
		unsigned int k = script_order[*next];

		if (script_kind[k] != SCRIPT_REMOTE || script_slot[k]) {
			(*next)++;
			continue;
		}
		w = fetch_worker_alloc(script_urls[k]);
		if (!w)
			return;
		if (fetch_worker_submit(w, script_urls[k], BR_SCRIPT_MAX,
					0, 0, 0, 0, err, errcap) != 0) {
			fetch_worker_release(w);
			script_kind[k] = SCRIPT_ERROR;
			(*next)++;
			continue;
		}
		script_slot[k] = w;
		(*next)++;
	}
}

/* Run the page's scripts in document order.  External bodies are prefetched
 * in parallel so downloading script N+1 overlaps executing script N; inline
 * bodies are copied because the engine needs NUL-terminated text. */
static void run_page_scripts(void)
{
	struct js_browser_host host;
	unsigned int i, oi, next = 0;
	int interactive = 0;
	char err[64], ferr[64];

	if (!doc.nscripts)
		return;
	host.status = js_host_status;
	host.report = js_host_report;
	host.navigate = js_host_navigate;
	host.changed = js_host_changed;
	host.paint_changed = js_host_paint_changed;
	host.rect = js_host_rect;
	host.visible_rect = js_host_visible_rect;
	host.form_value = js_host_form_value;
	host.form_checked = js_host_form_checked;
	host.form_selected = js_host_form_selected;
	host.form_set_value = js_host_form_set_value;
	host.form_set_checked = js_host_form_set_checked;
	host.form_set_selected = js_host_form_set_selected;
	host.form_elements = js_host_form_elements;
	host.form_submit = js_host_form_submit;
	host.form_reset = js_host_form_reset;
	host.click = js_host_click;
	host.computed = js_host_computed;
	host.http = js_host_http;
	host.load_script = js_host_load_script;
	host.cookie = js_host_cookie;
	host.scroll_get = js_host_scroll_get;
	host.scroll_set = js_host_scroll_set;
	host.scroll_into_view = js_host_scroll_into_view;
	host.storage = js_host_storage;
	host.set_hash = js_host_set_hash;
	host.history_update = js_host_history_update;
	host.history_go = js_host_history_go;
	host.history_length = js_host_history_length;
	host.history_state = js_host_history_state;
	host.clipboard_set = js_host_clipboard_set;
	host.clipboard_get = js_host_clipboard_get;
	host.media_play = js_host_media_play;
	host.media_pause = js_host_media_pause;
	host.media_load = js_host_media_load;
	host.media_seek = js_host_media_seek;
	host.media_volume = js_host_media_volume;
	host.media_state = js_host_media_state;
	host.media_src_changed = js_host_media_src_changed;
	host.page_url = page_url;
	/* The script viewport is the page area, not the whole browser
	 * window: window.inner* and documentElement.client* exclude the
	 * toolbar and status bar, matching getBoundingClientRect() and
	 * position:fixed.  Menus that measure innerHeight to flip upward
	 * were placed a toolbar+status bar too low. */
	host.width = page_rect.w > 0 ? page_rect.w : ui.w;
	host.height = page_rect.h > 0 ? page_rect.h :
		      (ui.h > BR_TOOLBAR_H + BR_STATUS_H ?
		       ui.h - BR_TOOLBAR_H - BR_STATUS_H : ui.h);
	if (js_browser_start(&doc, &host) != 0) {
		js_host_status("JavaScript: out of memory", 1);
		return;
	}
	resize_sent_w = -1;
	resize_pending = 0;
	script_urls = (char (*)[BR_URL_MAX])malloc(
		(unsigned int)doc.nscripts * BR_URL_MAX);
	if (!script_urls) {
		js_host_status("JavaScript: out of memory", 1);
		return;
	}
	/* Import maps first: they must be known before any module resolves
	 * a bare specifier. */
	for (i = 0; i < doc.nscripts; i++) {
		struct br_script *script = &doc.scripts[i];

		if ((script->flags & BR_SCRIPT_IMPORTMAP) && !script->src_off)
			js_browser_importmap(doc.script_src + script->off,
					     script->len, page_url);
	}
	prefetch_module_preloads();
	/* Execution order: parser-blocking classic scripts, then defer and
	 * module scripts, then async ones (all in document order).  The DOM is
	 * already complete, so only the relative order matters. */
	{
		unsigned int n = 0, pass;

		for (pass = 0; pass < 3; pass++)
			for (i = 0; i < doc.nscripts; i++) {
				struct br_script *sc = &doc.scripts[i];
				unsigned int ph;

				if (sc->flags & BR_SCRIPT_IMPORTMAP)
					continue;
				if ((sc->flags & BR_SCRIPT_ASYNC) &&
				    (sc->src_off || sc->module))
					ph = 2;
				else if (sc->module ||
					 ((sc->flags & BR_SCRIPT_DEFER) &&
					  sc->src_off))
					ph = 1;
				else
					ph = 0;
				if (ph == pass)
					script_order[n++] = (unsigned char)i;
			}
		script_norder = n;
	}

	for (i = 0; i < doc.nscripts; i++) {
		struct br_script *script = &doc.scripts[i];
		const char *src_attr = script->src_off ?
			doc.attrs + script->src_off : "";

		script_slot[i] = 0;
		if (!script->src_off) {
			script_kind[i] = SCRIPT_INLINE;
			continue;
		}
		if (!src_attr[0] ||
		    resolve_link(page_url, src_attr, script_urls[i],
				 sizeof(script_urls[i])) != 0) {
			script_urls[i][0] = '\0';
			script_kind[i] = SCRIPT_ERROR;
			continue;
		}
		if (script_urls[i][0] == '/' ||
		    script_cache_has(script_urls[i]))
			script_kind[i] = SCRIPT_LOCAL;
		else
			script_kind[i] = SCRIPT_REMOTE;
	}
	script_submit_window(&next, ferr, sizeof(ferr));

	for (oi = 0; oi < script_norder; oi++) {
		struct br_script *script;

		i = script_order[oi];
		script = &doc.scripts[i];
		/* Parser-blocking scripts are done: the document is now
		 * "interactive" for defer/module scripts (DOMContentLoaded
		 * comes after them). */
		if (!interactive && (script->module ||
		    (script->flags & (BR_SCRIPT_DEFER | BR_SCRIPT_ASYNC)))) {
			interactive = 1;
			js_browser_set_ready_state("interactive");
		}
		/* document.currentScript for classic scripts (null for modules) */
		js_browser_set_current_script(script->module ? 0 : script->node);
		if (script_kind[i] == SCRIPT_INLINE) {
			unsigned int off = script->off;
			unsigned int len = script->len;
			unsigned int k;
			char *src = (char *)malloc(len + 1);

			if (!src) {
				js_host_status("JavaScript: out of memory", 1);
				break;
			}
			for (k = 0; k < len; k++)
				src[k] = doc.script_src[off + k];
			src[len] = '\0';
			if (script->module) {
				/* A distinct module name per inline module
				 * (QuickJS registers modules by name); the
				 * fragment keeps relative imports resolving
				 * against the page. */
				char mname[BR_URL_MAX + 16];
				unsigned int mn = 0;

				s_append(mname, &mn, page_url, sizeof(mname));
				s_append(mname, &mn, "#module", sizeof(mname));
				s_append_dec(mname, &mn, i, sizeof(mname));
				js_browser_run_module(src, mname);
			} else {
				js_browser_run(src, page_url);
			}
			free(src);
		} else if (script->src_off) {
			const char *src_attr = doc.attrs + script->src_off;

			if (script_kind[i] == SCRIPT_ERROR) {
				script_error("Cannot load script", src_attr,
					     script_urls[i][0] ?
					     "network busy" :
					     "unsupported URL");
				continue;
			}
			if (script_kind[i] == SCRIPT_LOCAL) {
				unsigned char *data = 0;
				unsigned int len = 0;
				int rv;

				set_status("Loading script...", 0, 0);
				rv = fetch_script_text(script_urls[i], &data,
						       &len, err, sizeof(err));
				if (rv == FETCH_ABORT)
					break;
				if (rv != 0) {
					script_error("Cannot load script",
						     script_urls[i], err);
					continue;
				}
				if (script->module)
					js_browser_run_module(
						(const char *)data,
						script_urls[i]);
				else
					js_browser_run((const char *)data,
						       script_urls[i]);
				free(data);
			} else {
				struct fetch_worker *w = script_slot[i];
				unsigned char *body = 0;
				int tr = 0, rv;

				if (!w) {
					w = fetch_worker_alloc(script_urls[i]);
					if (!w)
						continue;
					if (fetch_worker_submit(w,
							script_urls[i],
							BR_SCRIPT_MAX,
							0, 0, 0, 0, err,
							sizeof(err)) != 0) {
						fetch_worker_release(w);
						script_kind[i] = SCRIPT_ERROR;
						if (oi == next)
							next++;
						continue;
					}
					script_slot[i] = w;
					if (oi == next)
						next++;
				}
				set_status("Loading script...", 0, 0);
				rv = fetch_worker_wait(w, err, sizeof(err));
				if (rv == FETCH_ABORT) {
					fetch_workers_stop_all();
					break;
				}
				/* The body gets its own buffer (scripts are up
				 * to 2 MB); image_io_buf takes the gzip
				 * stream. */
				body = rv == 0 ? script_scratch() : 0;
				if (body)
					rv = fetch_worker_read_body(w, body,
						BR_SCRIPT_MAX, image_io_buf,
						BR_PAGE_COMP_MAX, &tr, err,
						sizeof(err));
				else {
					if (rv == 0)
						s_copy(err, "out of memory",
						       sizeof(err));
					rv = -1;
				}
				fetch_worker_release(w);
				script_slot[i] = 0;
				script_submit_window(&next, ferr, sizeof(ferr));
				if (rv <= 0)
					script_error("Cannot load script",
						     script_urls[i], err);
				else if (tr || (unsigned int)rv >=
					 BR_SCRIPT_MAX)
					script_error("Cannot load script",
						     script_urls[i],
						     "script is too large");
				else {
					/* An exact copy: the script may load
					 * modules through the same scratch. */
					unsigned char *src = (unsigned char *)
						malloc((unsigned int)rv + 1);

					body[rv] = '\0';
					script_cache_put(script_urls[i], body,
							 (unsigned int)rv);
					if (src) {
						memcpy(src, body,
						       (unsigned int)rv + 1);
						if (script->module)
							js_browser_run_module(
								(const char *)src,
								script_urls[i]);
						else
							js_browser_run(
								(const char *)src,
								script_urls[i]);
						free(src);
					} else {
						script_error("Cannot run script",
							     script_urls[i],
							     "out of memory");
					}
				}
			}
		}
		if (pending_action)
			break;
	}
	js_browser_set_current_script(0);
	free(script_urls);
	script_urls = 0;
	/* The document lifecycle: DOMContentLoaded after the deferred scripts,
	 * then "complete" and window load (images keep loading lazily, so
	 * load does not wait for them). */
	if (!pending_action && js_browser_active()) {
		if (!interactive)
			js_browser_set_ready_state("interactive");
		js_browser_document_event("DOMContentLoaded");
	}
	if (!pending_action && js_browser_active()) {
		js_browser_set_ready_state("complete");
		js_browser_window_event("load");
		js_browser_window_event("pageshow");
	}
	/* Keep the state alive for setTimeout/ready callbacks; load_page() and
	 * load_home() stop it before the next navigation. */
	if (doc.scripts_truncated && !js_last_error)
		js_host_status("Page has more than 32 scripts; extra scripts skipped",
			       1);
}

/* ---- images ---- */

/* data: images that failed to decode (key = data_img_key()), so a layout
 * pass does not retry them on every frame. */
#define DATA_IMG_FAIL_MAX 32
static unsigned int data_img_fail[DATA_IMG_FAIL_MAX];
static int data_img_nfail;

static void image_reset(void)
{
	int i;

	for (i = 0; i < BR_MAX_IMAGES; i++) {
		images[i].state = 0;
		images[i].native_w = images[i].native_h = 0;
		images[i].err[0] = '\0';
		/* heap_clear() ran before us, so these pointers are stale: drop
		 * them without calling free(). */
		memset(&images[i].disp, 0, sizeof(images[i].disp));
		images[i].disp_pixels = 0;
		images[i].disp_last = 0;
	}
	image_count = 0;
	data_img_nfail = 0;
	image_pixels = 0;
	image_disp_pixels = 0;
	image_disp_clock = 0;
	memset(img_stat_log, 0, sizeof(img_stat_log));
	img_stat_log_len = 0;
	img_stat_start = 0;
	img_stat_wall = 0;
	img_stat_net = img_stat_open = img_stat_first = 0;
	img_stat_io = img_stat_dec = img_stat_scale = 0;
	img_stat_paint = img_stat_reflow = 0;
	img_stat_bytes = 0;
	img_stat_n = 0;
	img_last_dec_ms = img_last_scale_ms = 0;
	img_repaint_ms = 0;
	img_repaint_pending = 0;
	preload_active = 0;
	preload_pending = 0;
	preload_wait = 0;
	preload_node = 0;
	preload_loaded = 0;
}

/* Ask for a repaint, but not more often than BR_IMG_REPAINT_MS while images
 * are arriving.  The main loop draws once per dirty frame; without this a
 * page of N images did N full layout+paint passes. */
static void image_repaint(void)
{
	unsigned int now = u_ticks_ms();

	if (!img_repaint_ms || (now - img_repaint_ms) >= BR_IMG_REPAINT_MS) {
		img_repaint_ms = now;
		img_repaint_pending = 0;
		ngui_invalidate(&ui);
	} else {
		img_repaint_pending = 1;
	}
}

static void image_disp_drop(struct br_image *bi)
{
	if (bi->disp.px)
		free(bi->disp.px);
	if (bi->disp.alpha)
		free(bi->disp.alpha);
	memset(&bi->disp, 0, sizeof(bi->disp));
	if (bi->disp_pixels) {
		if (image_disp_pixels >= bi->disp_pixels)
			image_disp_pixels -= bi->disp_pixels;
		bi->disp_pixels = 0;
	}
}

/* Free the least recently used display caches until need pixels fit.  The
 * source bitmap (bi->img) is never evicted; a later draw rescales it again. */
static int image_disp_room(unsigned int need)
{
	while (image_disp_pixels + need > BR_IMG_DISP_BUDGET) {
		unsigned int oldest = ~0u;
		int i, victim = -1;

		for (i = 0; i < image_count; i++) {
			if (!images[i].disp.px)
				continue;
			if (images[i].disp_last < oldest) {
				oldest = images[i].disp_last;
				victim = i;
			}
		}
		if (victim < 0)
			return -1;
		image_disp_drop(&images[victim]);
	}
	return 0;
}

/* Return a bitmap at exactly dw x dh, building it once from the capped source
 * bitmap.  Callers then draw with scale 1 and img_draw's copy fast path. */
static struct img_image *image_display_get(struct br_image *bi, int dw, int dh)
{
	struct img_blit b;
	unsigned int px;

	if (!bi || bi->state != 1 || !bi->img.px || dw < 1 || dh < 1)
		return 0;
	if (dw == (int)bi->img.w && dh == (int)bi->img.h)
		return &bi->img;
	if (dw > 4096 || dh > 4096)
		return &bi->img;
	if (bi->disp.px && bi->disp.w == (unsigned int)dw &&
	    bi->disp.h == (unsigned int)dh) {
		bi->disp_last = ++image_disp_clock;
		return &bi->disp;
	}
	px = (unsigned int)dw * (unsigned int)dh;
	if (px > BR_IMG_DISP_BUDGET || image_disp_room(px) != 0)
		return &bi->img;
	image_disp_drop(bi);
	bi->disp.px = (unsigned short *)malloc(px * 2u);
	if (!bi->disp.px)
		return &bi->img;
	if (bi->img.alpha) {
		bi->disp.alpha = (unsigned char *)malloc(px);
		if (!bi->disp.alpha) {
			free(bi->disp.px);
			bi->disp.px = 0;
			return &bi->img;
		}
	}
	bi->disp.w = (unsigned int)dw;
	bi->disp.h = (unsigned int)dh;
	bi->disp.format = bi->img.format;
	bi->disp.flags = 0;
	memset(&b, 0, sizeof(b));
	b.dst = bi->disp.px;
	b.dst_w = dw;
	b.dst_h = dh;
	b.clip_w = dw;
	b.clip_h = dh;
	b.scale = ((unsigned int)dw << 16) / bi->img.w;
	b.dst_a = bi->disp.alpha;
	b.flags = bi->disp.alpha ? IMG_BLIT_SAVE_ALPHA : 0;
	img_draw(&bi->img, &b);
	bi->disp_pixels = px;
	image_disp_pixels += px;
	bi->disp_last = ++image_disp_clock;
	return &bi->disp;
}

/* Decode into the shared arena, then copy/scale the result into a display
 * bitmap of at most BR_IMG_LAYOUT_W pixels wide.  The arena is reused by the
 * next image, so the per-image cost is its scaled bitmap, not full 4K RGBA
 * pixels.  Transparent edges are composited over white. */
/* One decode scratch arena per page, reused across images.  Allocating and
 * freeing a multi-megabyte arena per image fragmented the first-fit heap:
 * each small display bitmap landed in the hole the previous arena left, so
 * the next arena no longer fit and the heap ratcheted up until an app
 * store's 200 icons ran out of memory.  Arenas above DECODE_ARENA_KEEP are
 * still released right after their one image. */
#define DECODE_ARENA_KEEP (8u * 1024u * 1024u)

static unsigned char *decode_arena_get(unsigned int bytes)
{
	if (decode_arena && decode_arena_size >= bytes)
		return decode_arena;
	free(decode_arena);
	decode_arena = (unsigned char *)malloc(bytes);
	decode_arena_size = decode_arena ? bytes : 0;
	return decode_arena;
}

static void decode_arena_put(void)
{
	if (decode_arena_size > DECODE_ARENA_KEEP) {
		free(decode_arena);
		decode_arena = 0;
		decode_arena_size = 0;
	}
}

/* box_w/box_h: the laid-out box a background image paints, or 0.  The
 * bitmap then only needs to cover that box (an app-store icon is 48 px), not
 * BR_IMG_LAYOUT_W, which keeps hundreds of small images inside the budget. */
static int svg_text_sniff(const unsigned char *d, unsigned int len);
static int svg_decode_image(const unsigned char *data, unsigned int len,
			    struct br_image *bi, int box_w, int box_h);

static int decode_image_data(const unsigned char *data, unsigned int len,
			     struct br_image *bi, int box_w, int box_h,
			     int fit_w, int fit_h)
{
	struct img_info info;
	struct img_options opt;
	struct img_mem mem;
	struct img_image decoded;
	unsigned char *arena;
	unsigned int est, bytes, i;
	unsigned int t0;
	unsigned short *px;
	unsigned char *alpha = 0;
	int dw, dh, r;

	bi->url_hash = 0;
	img_last_dec_ms = 0;
	img_last_scale_ms = 0;
	if (img_sniff(data, len, &info) != 0) {
		if (svg_text_sniff(data, len))
			return svg_decode_image(data, len, bi,
				box_w > 0 && box_h > 0 ? box_w : fit_w,
				box_w > 0 && box_h > 0 ? box_h : fit_h);
		s_copy(bi->err, "unknown image format", sizeof(bi->err));
		return -1;
	}
	est = img_estimate(&info);
	if (est == 0xFFFFFFFFu || est > BR_IMG_ARENA_MAX) {
		s_copy(bi->err, "image too large", sizeof(bi->err));
		return -1;
	}
	arena = decode_arena_get(est);
	if (!arena) {
		s_copy(bi->err, "out of memory", sizeof(bi->err));
		return -1;
	}
	img_mem_init(&mem, arena, est);
	opt.max_pixels = BR_IMG_PIX_MAX;
	opt.max_w = fit_w > 0 ? (unsigned int)fit_w :
		    (box_w > 0 ? (unsigned int)box_w : 0);
	opt.max_h = fit_h > 0 ? (unsigned int)fit_h :
		    (box_h > 0 ? (unsigned int)box_h : 0);
	t0 = u_ticks_ms();
	r = img_decode(data, len, &opt, &mem, &decoded);
	img_last_dec_ms = u_ticks_ms() - t0;
	if (r != 0) {
		s_copy(bi->err, img_error_string(r), sizeof(bi->err));
		goto fail;
	}
	if (decoded.w == 0 || decoded.h == 0) {
		s_copy(bi->err, "empty image", sizeof(bi->err));
		goto fail;
	}
	/* The JPEG decoder may have reduced the IDCT output; the layout still
	 * needs the intrinsic dimensions from the header. */
	bi->native_w = info.width ? (int)info.width : (int)decoded.w;
	bi->native_h = info.height ? (int)info.height : (int)decoded.h;

	dw = (int)decoded.w;
	dh = (int)decoded.h;
	/* An <img> with a CSS/attribute box only ever needs a bitmap that big:
	 * decoding 1200x800 and then box-filtering it to 1000x666, only to
	 * paint it at 400x267, doubled the decode-time scaling work.  cap both
	 * axes with one scale so the aspect ratio is preserved. */
	if (fit_w > 0 || fit_h > 0) {
		unsigned int scw = fit_w > 0 ?
			((unsigned int)fit_w << 16) / decoded.w : ~0u;
		unsigned int sch = fit_h > 0 ?
			((unsigned int)fit_h << 16) / decoded.h : ~0u;
		unsigned int sc = scw < sch ? scw : sch;

		if (sc < 0x10000u) {
			dw = (int)((decoded.w * sc + 0xFFFFu) >> 16);
			dh = (int)((decoded.h * sc + 0xFFFFu) >> 16);
			if (dw < 1)
				dw = 1;
			if (dh < 1)
				dh = 1;
		}
	}
	if (box_w > 0 && box_h > 0) {
		/* cover: scale so both box sides are filled, never up */
		unsigned int sw = ((unsigned int)box_w << 16) / decoded.w;
		unsigned int sh = ((unsigned int)box_h << 16) / decoded.h;
		unsigned int sc = sw > sh ? sw : sh;

		if (sc < 0x10000u) {
			dw = (int)((decoded.w * sc + 0xFFFFu) >> 16);
			dh = (int)((decoded.h * sc + 0xFFFFu) >> 16);
		}
	}
	if (dw > BR_IMG_LAYOUT_W) {
		dh = (int)((unsigned int)dh * BR_IMG_LAYOUT_W / (unsigned int)dw);
		dw = BR_IMG_LAYOUT_W;
	}
	if (dh < 1)
		dh = 1;
	if (dw < 1)
		dw = 1;
	if (image_pixels + (unsigned int)dw * (unsigned int)dh >
	    BR_IMG_PIXEL_BUDGET) {
		s_copy(bi->err, "image budget exhausted", sizeof(bi->err));
		goto fail;
	}
	bytes = (unsigned int)dw * (unsigned int)dh * 2u;
	px = (unsigned short *)malloc(bytes);
	if (!px) {
		s_copy(bi->err, "out of memory", sizeof(bi->err));
		goto fail;
	}
	/* Keep the alpha plane for the scaled image so transparent logos and
	 * icons composite over the page instead of the browser's dark theme
	 * background.  Very large alpha images stay flattened to bound the
	 * heap use. */
	if (decoded.alpha && (unsigned int)dw * (unsigned int)dh <= (1u << 20)) {
		alpha = (unsigned char *)malloc((unsigned int)dw *
						(unsigned int)dh);
		if (alpha) {
			for (i = 0; i < (unsigned int)dw * (unsigned int)dh; i++)
				alpha[i] = 255;
		}
	}
	/* With an alpha plane the colour under transparent pixels only shows
	 * through partially covered edge pixels of the downscale: use white,
	 * as documented above, not the dark browser theme (which left a dark
	 * fringe around scaled app icons). */
	for (i = 0; i < (unsigned int)dw * (unsigned int)dh; i++)
		px[i] = alpha ? 0xFFFF : ui.theme.bg;

	{
		struct img_blit b;

		b.dst = px;
		b.dst_w = dw;
		b.dst_h = dh;
		b.clip_x = 0;
		b.clip_y = 0;
		b.clip_w = dw;
		b.clip_h = dh;
		b.x = 0;
		b.y = 0;
		b.scale = ((unsigned int)dw << 16) / decoded.w;
		b.bg = alpha ? 0xFFFF : ui.theme.bg;
		b.bg2 = b.bg;
		b.dst_a = alpha;
		b.flags = alpha ? IMG_BLIT_SAVE_ALPHA : IMG_BLIT_OVER_DST;
		t0 = u_ticks_ms();
		img_draw(&decoded, &b);
		img_last_scale_ms = u_ticks_ms() - t0;
	}

	bi->img.format = decoded.format;
	bi->img.w = (unsigned int)dw;
	bi->img.h = (unsigned int)dh;
	bi->img.px = px;
	bi->img.alpha = alpha;
	bi->img.flags = 0;
	bi->state = 1;
	image_pixels += (unsigned int)dw * (unsigned int)dh;
	decode_arena_put();
	return 0;

fail:
	decode_arena_put();
	return -1;
}

/* ---- URL / local path handling ---- */

static int is_http(const char *s)
{
	return starts_with(s, "http://") || starts_with(s, "https://");
}

/* Collapse "/./", "/../" and duplicate slashes in an absolute path. */
static int normalize_abs(const char *in, char *out, unsigned int cap)
{
	char seg[64];
	unsigned int i = 0, o = 1;
	int depth = 0;
	int trailing;

	if (!in || in[0] != '/' || cap < 2)
		return -1;
	trailing = 0;
	{
		unsigned int n = s_len(in);
		if (n > 1 && in[n - 1] == '/')
			trailing = 1;
	}
	out[0] = '/';
	while (in[i]) {
		unsigned int n = 0;

		while (in[i] == '/')
			i++;
		while (in[i] && in[i] != '/' && in[i] != '?' && in[i] != '#') {
			if (n + 1 < sizeof(seg))
				seg[n++] = in[i];
			i++;
		}
		seg[n] = '\0';
		if (n == 0)
			break;
		if (s_eq(seg, "."))
			continue;
		if (s_eq(seg, "..")) {
			if (depth > 0) {
				while (o > 1 && out[o - 1] != '/')
					o--;
				if (o > 1)
					o--;
				depth--;
			}
			continue;
		}
		if (o > 1) {
			if (o + 1 >= cap)
				return -1;
			out[o++] = '/';
		}
		if (o + n + 1 >= cap)
			return -1;
		{
			unsigned int j;
			for (j = 0; j < n; j++)
				out[o++] = seg[j];
		}
		depth++;
	}
	if (trailing && o > 1 && in[i] != '?' && in[i] != '#') {
		if (o + 1 >= cap)
			return -1;
		out[o++] = '/';
	}
	/* Keep the query/fragment suffix for form GET and in-page anchors. */
	if (in[i] == '?' || in[i] == '#') {
		while (in[i]) {
			if (o + 1 >= cap)
				return -1;
			out[o++] = in[i++];
		}
	}
	out[o] = '\0';
	return 0;
}

static void make_abs_local(const char *in, char *out, unsigned int cap)
{
	char joined[BR_URL_MAX];

	if (!in || !in[0]) {
		s_copy(out, cwd[0] ? cwd : "/", cap);
		return;
	}
	if (in[0] == '/') {
		if (normalize_abs(in, out, cap) != 0)
			s_copy(out, in, cap);
		return;
	}
	{
		unsigned int n = 0;
		s_append(joined, &n, cwd[0] ? cwd : "/", sizeof(joined));
		s_append(joined, &n, "/", sizeof(joined));
		s_append(joined, &n, in, sizeof(joined));
	}
	if (normalize_abs(joined, out, cap) != 0)
		s_copy(out, joined, cap);
}

/* ---- canonical origin cache ---- *
 *
 * Sites commonly redirect http://host to https://host and then to
 * https://www.host.  Remember the final scheme/host of the last navigation so
 * a bare domain typed again goes straight there instead of paying for two
 * more connections and TLS handshakes.  Only default-port requests are
 * rewritten; explicit ports are left alone. */
#define ORIGIN_CACHE_MAX 8
#define ORIGIN_FILE      "/share/borigins"
#define ORIGIN_BUF_SIZE  (ORIGIN_CACHE_MAX * (UHTTP_HOST_MAX + 16 + \
			   UHTTP_HOST_MAX + 2))

struct origin_cache_entry {
	char host[UHTTP_HOST_MAX];
	char origin[UHTTP_HOST_MAX + 16];
};
static struct origin_cache_entry origins[ORIGIN_CACHE_MAX];
static int origin_count;
static char origin_buf[ORIGIN_BUF_SIZE];

static int default_port(const struct uhttp_url *u)
{
	return u->secure ? u->port == 443 : u->port == 80;
}

static void url_origin(const struct uhttp_url *u, char *out,
		       unsigned int cap)
{
	unsigned int n = 0;

	s_append(out, &n, u->secure ? "https://" : "http://", cap);
	s_append(out, &n, u->host, cap);
	if (!default_port(u)) {
		s_append(out, &n, ":", cap);
		s_append_dec(out, &n, u->port, cap);
	}
}

static void origin_cache_apply(char *url, unsigned int cap)
{
	struct uhttp_url u;
	char out[BR_URL_MAX];
	unsigned int n = 0;
	int i;

	if (uhttp_parse_url(url, &u) != 0 || !default_port(&u))
		return;
	for (i = 0; i < origin_count; i++) {
		if (!s_eq(u.host, origins[i].host))
			continue;
		s_append(out, &n, origins[i].origin, sizeof(out));
		s_append(out, &n, u.path, sizeof(out));
		s_copy(url, out, cap);
		return;
	}
}

static void origin_cache_save(void)
{
	unsigned int n = 0;
	int i;

	for (i = 0; i < origin_count; i++) {
		s_append(origin_buf, &n, origins[i].host, sizeof(origin_buf));
		s_append(origin_buf, &n, " ", sizeof(origin_buf));
		s_append(origin_buf, &n, origins[i].origin, sizeof(origin_buf));
		s_append(origin_buf, &n, "\n", sizeof(origin_buf));
	}
	if (n)
		u_syscall3(SYS_WRITE_FILE, (int)ORIGIN_FILE,
			   (int)origin_buf, (int)n);
}

static void origin_cache_load(void)
{
	char *p;
	int rn;

	rn = u_syscall3(SYS_READ_FILE, (int)ORIGIN_FILE, (int)origin_buf,
			(int)(sizeof(origin_buf) - 1));
	if (rn <= 0)
		return;
	origin_buf[rn] = '\0';
	p = origin_buf;
	while (*p && origin_count < ORIGIN_CACHE_MAX) {
		char *line = p, *origin;

		while (*p && *p != '\n')
			p++;
		if (*p)
			*p++ = '\0';
		if (!line[0])
			continue;
		origin = line;
		while (*origin && *origin != ' ')
			origin++;
		if (!*origin)
			continue;
		*origin++ = '\0';
		if (!line[0] || !is_http(origin))
			continue;
		{
			struct uhttp_url uo;

			if (uhttp_parse_url(origin, &uo) != 0 ||
			    !s_eq(uo.path, "/"))
				continue;
		}
		s_copy(origins[origin_count].host, line,
		       sizeof(origins[origin_count].host));
		s_copy(origins[origin_count].origin, origin,
		       sizeof(origins[origin_count].origin));
		origin_count++;
	}
}

static int host_is_www_of(const char *host, const char *base)
{
	return host[0] == 'w' && host[1] == 'w' && host[2] == 'w' &&
	       host[3] == '.' && s_eq(host + 4, base);
}

static void origin_cache_learn(const char *requested, const char *final)
{
	struct uhttp_url from, to;
	char origin[UHTTP_HOST_MAX + 16];
	int i;

	if (!is_http(requested) || !is_http(final))
		return;
	if (uhttp_parse_url(requested, &from) != 0 ||
	    uhttp_parse_url(final, &to) != 0)
		return;
	if (!default_port(&from))
		return;
	if (s_eq(from.host, to.host) && from.secure == to.secure &&
	    from.port == to.port)
		return;
	/* Only remember origin-level canonicalisation: the same path, and
	 * either the same host or its www./apex sibling.  A path- or
	 * host-specific redirect (a shortener, a login page) must not poison
	 * every request to the typed host. */
	if (!s_eq(from.path, to.path))
		return;
	if (!s_eq(from.host, to.host) &&
	    !host_is_www_of(to.host, from.host) &&
	    !host_is_www_of(from.host, to.host))
		return;
	url_origin(&to, origin, sizeof(origin));
	for (i = 0; i < origin_count; i++) {
		if (s_eq(origins[i].host, from.host)) {
			if (!s_eq(origins[i].origin, origin)) {
				s_copy(origins[i].origin, origin,
				       sizeof(origins[i].origin));
				origin_cache_save();
			}
			return;
		}
	}
	i = origin_count < ORIGIN_CACHE_MAX ? origin_count++ : 0;
	s_copy(origins[i].host, from.host, sizeof(origins[i].host));
	s_copy(origins[i].origin, origin, sizeof(origins[i].origin));
	origin_cache_save();
}

static int path_dir(const char *path, char *out, unsigned int cap)
{
	unsigned int i, last = 0;

	for (i = 0; path[i]; i++)
		if (path[i] == '/')
			last = i;
	if (last == 0) {
		if (cap < 2)
			return -1;
		out[0] = '/';
		out[1] = '\0';
		return 0;
	}
	if (last + 1 >= cap)
		return -1;
	{
		unsigned int j;
		for (j = 0; j < last; j++)
			out[j] = path[j];
		out[last] = '\0';
	}
	return 0;
}

/* Resolve an href against the current page. 0 = ok, -1 = ignore. */
static int resolve_link(const char *base, const char *href, char *out,
			unsigned int cap)
{
	static char joined[BR_URL_MAX];   /* leaf: off the stack */

	if (base == page_url && base_url[0])
		base = base_url;
	if (!href || !href[0] || href[0] == '#')
		return -1;
	if (starts_with(href, "mailto:") || starts_with(href, "javascript:") ||
	    starts_with(href, "data:") || starts_with(href, "tel:"))
		return -1;
	if (starts_with(href, "about:")) {
		s_copy(out, href, cap);
		return 0;
	}
	if (is_http(href)) {
		s_copy(out, href, cap);
		return 0;
	}
	if (starts_with(href, "//")) {
		if (is_http(base)) {
			unsigned int n = 0;
			s_append(out, &n, starts_with(base, "https:") ?
				 "https:" : "http:", cap);
			s_append(out, &n, href, cap);
			return 0;
		}
		return -1;
	}
	if (is_http(base)) {
		return uhttp_resolve(base, href, out, cap) == 0 ? 0 : -1;
	}
	/* local page */
	if (href[0] == '/') {
		if (normalize_abs(href, out, cap) != 0)
			return -1;
		return 0;
	}
	{
		static char dir[BR_URL_MAX];
		unsigned int n = 0;

		if (s_eq(base, "about:home"))
			s_copy(dir, cwd[0] ? cwd : "/", sizeof(dir));
		else if (path_dir(base, dir, sizeof(dir)) != 0)
			s_copy(dir, "/", sizeof(dir));
		s_append(joined, &n, dir, sizeof(joined));
		if (n == 0 || joined[n - 1] != '/')
			s_append(joined, &n, "/", sizeof(joined));
		s_append(joined, &n, href, sizeof(joined));
	}
	return normalize_abs(joined, out, cap) == 0 ? 0 : -1;
}

/* Best-effort decompression: keep the first `cap` bytes and discard the
 * rest instead of failing when a page or stylesheet is larger than the
 * buffer.  The stream is still walked to the end, so a normal page is
 * verified; a truncated compressed input still returns whatever was decoded
 * so far. */
struct trunc_buf {
	unsigned char *dst;
	unsigned int cap, pos;
	int full;
};

static int trunc_write(void *ctx, const unsigned char *data, unsigned int len)
{
	struct trunc_buf *m = (struct trunc_buf *)ctx;

	if (len > m->cap - m->pos) {
		unsigned int room = m->cap - m->pos;

		if (room) {
			unsigned int i;

			for (i = 0; i < room; i++)
				m->dst[m->pos + i] = data[i];
			m->pos += room;
		}
		m->full = 1;
		return 0;
	}
	{
		unsigned int i;

		for (i = 0; i < len; i++)
			m->dst[m->pos + i] = data[i];
	}
	m->pos += len;
	return 0;
}

static void worker_wait_ui(void);

static void inflate_ui_pump(void *ctx)
{
	static unsigned int last;
	unsigned int now = u_ticks_ms();

	(void)ctx;
	if ((int)(now - last) >= 50) {
		last = now;
		worker_wait_ui();
	}
}

static int inflate_trunc(const unsigned char *src, unsigned int len,
			 unsigned char *dst, unsigned int cap,
			 unsigned int *outlen, int gzip, int *truncated)
{
	struct inflate_src in;
	struct inflate_sink sink;
	struct trunc_buf m;
	unsigned int got = 0;
	int r;

	/* A complete body that fits decodes with the table-driven whole-buffer
	 * inflater, several times faster than the streaming one (GitHub's
	 * script bundles spent most of their CSS/JS phase CPU here).  The
	 * streaming path below stays for truncated input and bodies over
	 * `cap`, where it keeps the prefix it could decode. */
	if ((gzip ? inflate_gzip_mem(src, len, dst, cap, &got,
				     &image_inflate_ws) :
		    inflate_zlib_mem(src, len, dst, cap, &got,
				     &image_inflate_ws)) == 0) {
		*outlen = got;
		*truncated = 0;
		return 0;
	}
	got = 0;
	in.p = src;
	in.len = len;
	in.more = 0;
	in.ctx = 0;
	m.dst = dst;
	m.cap = cap;
	m.pos = 0;
	m.full = 0;
	sink.write = trunc_write;
	sink.ctx = &m;
	inflate_init(&image_inflate_ws, &in, &sink);
	image_inflate_ws.progress = inflate_ui_pump;
	image_inflate_ws.progress_ctx = 0;
	r = gzip ? inflate_gzip(&image_inflate_ws, &got) :
		   inflate_zlib(&image_inflate_ws, &got);
	*outlen = m.pos;
	*truncated = m.full || r != 0;
	if (r != 0 && m.pos == 0)
		return -1;
	return 0;
}

/* ---- headless fetch workers ------------------------------------------ *
 *
 * Network I/O runs in separate ring-3 processes (`curl __serve <slot>`): each
 * writes the raw response, a small metadata file and a done marker under
 * /share.  Up to FETCH_WORKERS jobs run at once, so a slow DNS/TLS handshake
 * or a multi-megabyte body never freezes the UI and images download in
 * parallel.
 */

struct fetch_meta {
	int status;
	int error;
	int trunc;
	unsigned int len;
	unsigned int open_ms;
	unsigned int first_ms;
	unsigned int total_ms;
	/* Optional decoded bitmap produced by the helper (image jobs). */
	unsigned int dw, dh, nw, nh;
	unsigned int alpha;
	unsigned int px_len;
	unsigned int dec_ms;
	int dec_err;
	char encoding[16];
	char ctype[64];
	char final[BR_URL_MAX];
};

static void draw(unsigned int *action);
static void handle_keys(unsigned int *action);
static void handle_page_click(unsigned int *action);

#define FETCH_WORKERS 4
#define FETCH_PATH_MAX 32

/* One long-lived curl __serve helper per worker.  Each worker has its own
 * request/body/meta/done files under /share so several downloads can be in
 * flight at once; the keep-alive connection stays in the helper process, so
 * tls.c's per-process state remains valid. */
struct fetch_worker {
	int pid;
	int slot;
	int busy;
	int ready;
	int image_job;
	unsigned int seq;
	unsigned int deadline;
	int retried;
	unsigned int dec_w, dec_h;
	int dec_retried;
	char req[FETCH_PATH_MAX];
	char body[FETCH_PATH_MAX];
	char hdr[FETCH_PATH_MAX];
	char meta[FETCH_PATH_MAX];
	char done[FETCH_PATH_MAX];
	char post[FETCH_PATH_MAX];
	char px[FETCH_PATH_MAX];
	char prog[FETCH_PATH_MAX];
	/* Optional preload job attached to this worker. */
	unsigned int node;
	int bg;
	char url[BR_URL_MAX];
	/* scheme://host[:port] the helper's kept-alive connection goes to
	 * (the last request's final URL), "" when it has none. */
	char origin[128];
	struct fetch_meta m;
};

static struct fetch_worker fetch_workers[FETCH_WORKERS];
/* One extra helper, outside the page pool, so a download survives a
 * navigation that kills the image jobs. */
static struct fetch_worker dl_worker;
static int fetch_tty = -2;
static void fetch_tty_drain(void);
static unsigned int fetch_session;
static unsigned int fetch_seq;
static struct fetch_meta fetch_meta;
/* UHTTP_ERR_* of the last failed fetch_remote(), 0 when the failure was not
 * an HTTP-level error (helper died, timeout in the browser, ...). */
static int fetch_last_error;

static unsigned int meta_uint(char **pp)
{
	char *p = *pp;
	unsigned int v = 0;

	while (*p >= '0' && *p <= '9') {
		v = v * 10 + (unsigned int)(*p - '0');
		p++;
	}
	while (*p && *p != '\n')
		p++;
	if (*p == '\n')
		p++;
	*pp = p;
	return v;
}

static void meta_str(char **pp, char *out, unsigned int cap)
{
	char *p = *pp;
	unsigned int n = 0;

	while (*p && *p != '\n' && n + 1 < cap)
		out[n++] = *p++;
	out[n] = '\0';
	while (*p && *p != '\n')
		p++;
	if (*p == '\n')
		p++;
	*pp = p;
}

static void worker_wait_ui(void)
{
	unsigned int action = 0;

	ba_pump();
	dl_poll();
	if (!ngui_begin(&ui))
		return;
	draw(&action);
	handle_keys(&action);
	handle_page_click(&action);
	if (action & ACT_WAIT_NAV) {
		pending_action |= action & ACT_WAIT_NAV;
		if ((action & ACT_NAV) && click_url[0])
			s_copy(pending_url, click_url, sizeof(pending_url));
		click_url[0] = '\0';
		cancel_fetch = 1;
	}
	if (!ngui_focus(&ui) &&
	    (inner_scroll_keys(&ui) || ngui_scroll_keys(&ui, &page_scroll)))
		ngui_invalidate(&ui);
	ngui_end(&ui);
}

static void fetch_path(char *out, unsigned int cap, const char *kind,
		       unsigned int session, int slot)
{
	unsigned int n = 0;

	s_append(out, &n, "/share/bf", cap);
	s_append_dec(out, &n, session, cap);
	s_append(out, &n, "_", cap);
	s_append_dec(out, &n, (unsigned int)slot, cap);
	s_append(out, &n, kind, cap);
}

static void fetch_pool_init(void)
{
	static int ready;
	int i;

	if (ready)
		return;
	ready = 1;
	fetch_session = ((unsigned int)u_getpid() << 16) ^
			(u_ticks_ms() & 0xFFFFu);
	if (!fetch_session)
		fetch_session = 1;
	for (i = 0; i < FETCH_WORKERS; i++) {
		struct fetch_worker *w = &fetch_workers[i];

		w->pid = -1;
		w->slot = i;
		fetch_path(w->req, sizeof(w->req), "req", fetch_session, i);
		fetch_path(w->body, sizeof(w->body), "body", fetch_session, i);
		fetch_path(w->hdr, sizeof(w->hdr), "hdr", fetch_session, i);
		fetch_path(w->meta, sizeof(w->meta), "meta", fetch_session, i);
		fetch_path(w->done, sizeof(w->done), "done", fetch_session, i);
		fetch_path(w->post, sizeof(w->post), "post", fetch_session, i);
		fetch_path(w->px, sizeof(w->px), "px", fetch_session, i);
		fetch_path(w->prog, sizeof(w->prog), "prog", fetch_session, i);
	}
	dl_worker.pid = -1;
	dl_worker.slot = FETCH_WORKERS;
	fetch_path(dl_worker.req, sizeof(dl_worker.req), "req",
		   fetch_session, FETCH_WORKERS);
	fetch_path(dl_worker.body, sizeof(dl_worker.body), "body",
		   fetch_session, FETCH_WORKERS);
	fetch_path(dl_worker.hdr, sizeof(dl_worker.hdr), "hdr",
		   fetch_session, FETCH_WORKERS);
	fetch_path(dl_worker.meta, sizeof(dl_worker.meta), "meta",
		   fetch_session, FETCH_WORKERS);
	fetch_path(dl_worker.done, sizeof(dl_worker.done), "done",
		   fetch_session, FETCH_WORKERS);
	fetch_path(dl_worker.post, sizeof(dl_worker.post), "post",
		   fetch_session, FETCH_WORKERS);
	fetch_path(dl_worker.px, sizeof(dl_worker.px), "px",
		   fetch_session, FETCH_WORKERS);
	fetch_path(dl_worker.prog, sizeof(dl_worker.prog), "prog",
		   fetch_session, FETCH_WORKERS);
}

static void fetch_worker_stop(struct fetch_worker *w)
{
	int i;

	/* An abandoned image job leaves its node loadable again. */
	if (w->busy && w->image_job && w->node < doc.nnode) {
		if (w->bg && doc.nodes[w->node].bg_img_index == -3)
			doc.nodes[w->node].bg_img_index = -1;
		else if (!w->bg && doc.nodes[w->node].img_index == -3)
			doc.nodes[w->node].img_index = -1;
	}

	if (w->pid > 0) {
		u_kill((unsigned int)w->pid);
		for (i = 0; i < 40 && u_alive((unsigned int)w->pid); i++)
			u_sleep_ms(5);
		/* Let the reaper close the socket before we reuse the slot. */
		u_sleep_ms(10);
	}
	w->pid = -1;
	w->busy = 0;
	w->ready = 0;
	w->image_job = 0;
	w->origin[0] = '\0';
	if (w->req[0]) {
		u_syscall1(SYS_UNLINK, (int)w->done);
		u_syscall1(SYS_UNLINK, (int)w->meta);
		u_syscall1(SYS_UNLINK, (int)w->body);
		u_syscall1(SYS_UNLINK, (int)w->hdr);
		u_syscall1(SYS_UNLINK, (int)w->post);
		u_syscall1(SYS_UNLINK, (int)w->req);
		u_syscall1(SYS_UNLINK, (int)w->prog);
	}
}

static void fetch_workers_stop_all(void)
{
	int i;

	for (i = 0; i < FETCH_WORKERS; i++)
		fetch_worker_stop(&fetch_workers[i]);
}

/* Abandon the transfers of the current page but keep idle helpers and their
 * TCP/TLS connections warm for the next navigation.  A busy helper is killed
 * because its response would otherwise land in a reused /share slot. */
static void fetch_workers_cancel_busy(void)
{
	int i;

	for (i = 0; i < FETCH_WORKERS; i++)
		if (fetch_workers[i].busy)
			fetch_worker_stop(&fetch_workers[i]);
}

static void fetch_workers_prepare_nav(const char *url)
{
	int i;

	(void)url;
	for (i = 0; i < FETCH_WORKERS; i++) {
		struct fetch_worker *w = &fetch_workers[i];

		if (w->pid <= 0)
			continue;
		/* Only an in-flight transfer must be aborted.  Idle helpers
		 * stay warm across origins: there are just FETCH_WORKERS of
		 * them, and uhttp_open drops the old connection when the
		 * next job is for another host.  Killing and respawning all
		 * four on every navigation churned processes and sockets
		 * while images were still loading. */
		if (w->busy)
			fetch_worker_stop(w);
	}
}

/* The browser is no longer the active window and no fetch is running: give
 * the NIC back so raw commands (ping/netrecv/websrv) can acquire it. */
static void fetch_workers_stop_if_unfocused(void)
{
	int i;

	fetch_tty_drain();
	if (ui.focused || page_loading || preload_active)
		return;
	for (i = 0; i < FETCH_WORKERS; i++)
		if (fetch_workers[i].pid > 0) {
			fetch_workers_stop_all();
			return;
		}
}

/* The helpers (and this process, since u_tty_create() rebinds our own
 * output) write their DNS/TLS/[js] log lines to fetch_tty.  Nobody renders
 * it, and a full 4 KB tty ring blocks its writers: after a page that opened
 * a dozen TLS connections every helper hung in its next log line, so the
 * following cross-origin navigation sat at "Loading..." until it timed out.
 * Drain and discard it from every wait/poll loop. */
static void fetch_tty_drain(void)
{
	char sink[512];
	int i;

	if (fetch_tty <= 0)
		return;
	for (i = 0; i < 16; i++)
		if (u_tty_read(fetch_tty, sink, sizeof(sink)) <= 0)
			break;
}

static int fetch_worker_start(struct fetch_worker *w, char *err,
			      unsigned int errcap)
{
	char arg[40];
	unsigned int n = 0;

	if (w->pid > 0 && u_alive((unsigned int)w->pid))
		return 0;
	w->pid = -1;
	w->origin[0] = '\0';
	fetch_pool_init();
	if (fetch_tty == -2) {
		int t = u_tty_create();

		fetch_tty = t > 0 ? t : 0;
	}
	s_append(arg, &n, "__serve ", sizeof(arg));
	s_append_dec(arg, &n, fetch_session, sizeof(arg));
	s_append(arg, &n, " ", sizeof(arg));
	s_append_dec(arg, &n, (unsigned int)w->slot, sizeof(arg));
	w->pid = u_spawn("/ramfs/bin/curl", arg, fetch_tty, "/");
	if (w->pid <= 0) {
		w->pid = -1;
		s_copy(err, "cannot start network helper", errcap);
		return -1;
	}
	return 0;
}

/* Length of the scheme://host[:port] prefix of an absolute URL, 0 when it
 * has none. */
static unsigned int url_origin_len(const char *url)
{
	const char *p = url, *q;

	while (*p && *p != ':' && *p != '/')
		p++;
	if (p[0] != ':' || p[1] != '/' || p[2] != '/')
		return 0;
	q = p + 3;
	while (*q && *q != '/' && *q != '?' && *q != '#')
		q++;
	return (unsigned int)(q - url);
}

static int origin_is(const char *origin, const char *url)
{
	unsigned int n = url_origin_len(url), i;

	if (!n || !origin[0])
		return 0;
	for (i = 0; i < n; i++) {
		char a = origin[i], b = url[i];

		if (a >= 'A' && a <= 'Z')
			a = (char)(a + 32);
		if (b >= 'A' && b <= 'Z')
			b = (char)(b + 32);
		if (!a || a != b)
			return 0;
	}
	return origin[n] == '\0';
}

static void worker_set_origin(struct fetch_worker *w, const char *url)
{
	unsigned int n = url ? url_origin_len(url) : 0;

	if (!n || n >= sizeof(w->origin)) {
		w->origin[0] = '\0';
		return;
	}
	memcpy(w->origin, url, n);
	w->origin[n] = '\0';
}

/* While set, image jobs leave the helper that is connected to the page's
 * origin alone (when another one is idle): it fetches the page's own
 * scripts next, and taking it for an image made the first script pay a
 * new TCP/TLS handshake. */
static int fetch_keep_page_conn;

/* An idle helper for `url` (0 = any): first one whose kept-alive
 * connection already goes to that origin, then one with no connection to
 * lose, then any idle one (its connection is dropped).  Each helper keeps
 * a single connection, so the choice decides whether the request pays a
 * TCP/TLS handshake -- several round trips, and on the target seconds of
 * X25519/P-256 arithmetic. */
static struct fetch_worker *fetch_worker_alloc(const char *url)
{
	struct fetch_worker *best = 0;
	int i, best_score = -1;

	fetch_pool_init();
	for (i = 0; i < FETCH_WORKERS; i++) {
		struct fetch_worker *c = &fetch_workers[i];
		int score;

		if (c->busy)
			continue;
		if (url && origin_is(c->origin, url))
			score = 3;
		else if (c->pid <= 0 || !c->origin[0])
			score = 2;
		else
			score = 1;
		if (fetch_keep_page_conn && c->origin[0] &&
		    origin_is(c->origin, page_url))
			score = 0;
		if (score > best_score) {
			best = c;
			best_score = score;
		}
	}
	return best;
}

/* A worker for a synchronous foreground fetch (the page, a module, a
 * script's fetch()/XHR).  When image prefetches hold every helper, the
 * newest image job (least progress) is abandoned: fetch_worker_stop()
 * re-arms its node, so a later scan loads it again.  Failing instead made
 * cloudron.io's catalogue XHR return status 0 while its icons loaded. */
static struct fetch_worker *fetch_worker_alloc_fg(const char *url)
{
	struct fetch_worker *w = fetch_worker_alloc(url), *victim = 0;
	int i;

	if (w)
		return w;
	for (i = 0; i < FETCH_WORKERS; i++) {
		struct fetch_worker *c = &fetch_workers[i];

		if (c->busy && c->image_job &&
		    (!victim || (int)(c->seq - victim->seq) > 0))
			victim = c;
	}
	if (victim)
		fetch_worker_stop(victim);
	return victim;
}

static int fetch_worker_submit_req(struct fetch_worker *w, const char *url,
				   unsigned int cap, const char *method,
				   const char *ctype, const char *post,
				   unsigned int post_len, unsigned int node,
				   int bg, unsigned int dec_w,
				   unsigned int dec_h, int download,
				   char *err, unsigned int errcap);

static int fetch_worker_submit(struct fetch_worker *w, const char *url,
			       unsigned int cap, const char *post,
			       unsigned int post_len, unsigned int node,
			       int bg, char *err, unsigned int errcap)
{
	/* A body pointer with no bytes is still a POST: the classic request
	 * line would turn it into a GET. */
	if (post && !post_len)
		return fetch_worker_submit_req(w, url, cap, "POST",
			"application/x-www-form-urlencoded", post, 0, node,
			bg, 0, 0, 0, err, errcap);
	return fetch_worker_submit_req(w, url, cap, 0, 0, post, post_len,
				       node, bg, 0, 0, 0, err, errcap);
}

/* Image job: ask the helper to decode at these display bounds as well. */
static int fetch_worker_submit_image(struct fetch_worker *w, const char *url,
				     unsigned int cap, unsigned int node,
				     int bg, unsigned int dec_w,
				     unsigned int dec_h, char *err,
				     unsigned int errcap)
{
	return fetch_worker_submit_req(w, url, cap, 0, 0, 0, 0, node, bg,
				       dec_w, dec_h, 0, err, errcap);
}

/* `method` NULL keeps the classic GET / form-POST request line; otherwise
 * the helper gets "X <method> <len> <content type> <url>" (fetch()/XHR). */
static int fetch_worker_submit_req(struct fetch_worker *w, const char *url,
				   unsigned int cap, const char *method,
				   const char *ctype, const char *post,
				   unsigned int post_len, unsigned int node,
				   int bg, unsigned int dec_w,
				   unsigned int dec_h, int download,
				   char *err, unsigned int errcap)
{
	static char req[BR_URL_MAX + 256];
	unsigned int n = 0;

	fetch_seq++;
	if (!fetch_seq)
		fetch_seq = 1;
	w->seq = fetch_seq;
	w->ready = 0;
	w->image_job = 0;
	w->retried = 0;
	w->m.error = 0;
	w->node = node;
	w->bg = bg;
	w->dec_w = dec_w;
	w->dec_h = dec_h;
	w->dec_retried = 0;
	if (fetch_req_headers_on && fetch_req_headers[0])
		u_syscall3(SYS_WRITE_FILE, (int)w->hdr,
			   (int)fetch_req_headers,
			   (int)strlen(fetch_req_headers));
	else
		u_syscall1(SYS_UNLINK, (int)w->hdr);
	s_copy(w->url, url, sizeof(w->url));
	worker_set_origin(w, url);

	s_append_dec(req, &n, w->seq, sizeof(req));
	s_append(req, &n, " ", sizeof(req));
	s_append_dec(req, &n, cap, sizeof(req));
	s_append(req, &n, " ", sizeof(req));
	if (dec_w || dec_h) {
		s_append(req, &n, "D ", sizeof(req));
		s_append_dec(req, &n, dec_w, sizeof(req));
		s_append(req, &n, " ", sizeof(req));
		s_append_dec(req, &n, dec_h, sizeof(req));
		s_append(req, &n, " ", sizeof(req));
	} else if (method) {
		unsigned int k;

		s_append(req, &n, "X ", sizeof(req));
		s_append(req, &n, method, sizeof(req));
		s_append(req, &n, " ", sizeof(req));
		s_append_dec(req, &n, post_len, sizeof(req));
		s_append(req, &n, " ", sizeof(req));
		if (!ctype || !ctype[0])
			s_append(req, &n, "-", sizeof(req));
		/* One token on the request line: drop the spaces
		 * ("application/json; charset=utf-8" stays valid). */
		for (k = 0; ctype && ctype[k] && n + 2 < sizeof(req); k++)
			if (ctype[k] != ' ')
				req[n++] = ctype[k];
		req[n] = '\0';
		s_append(req, &n, " ", sizeof(req));
	} else if (post_len) {
		s_append(req, &n, "POST ", sizeof(req));
		s_append_dec(req, &n, post_len, sizeof(req));
		s_append(req, &n, " ", sizeof(req));
	}
	if (download)
		s_append(req, &n, "DL ", sizeof(req));
	s_append(req, &n, url, sizeof(req));
	s_append(req, &n, "\n", sizeof(req));

	if (post_len && u_syscall3(SYS_WRITE_FILE, (int)w->post,
				   (int)post, (int)post_len) < 0) {
		s_copy(err, "cannot queue form body", errcap);
		return -1;
	}
	u_syscall1(SYS_UNLINK, (int)w->done);
	u_syscall1(SYS_UNLINK, (int)w->meta);
	if (u_syscall3(SYS_WRITE_FILE, (int)w->req, (int)req, (int)n) < 0) {
		s_copy(err, "cannot queue network request", errcap);
		return -1;
	}
	if (fetch_worker_start(w, err, errcap) != 0)
		return -1;
	w->busy = 1;
	w->deadline = u_ticks_ms() + UHTTP_TOTAL_TIMEOUT_MS + 5000;
	return 0;
}

/* Read and parse w->meta after w->done matched.  Returns 0 when ready. */
static int fetch_worker_read_meta(struct fetch_worker *w, char *err,
				  unsigned int errcap)
{
	static char meta[BR_URL_MAX + 1024];
	char *p;
	int rn, mseq;

	rn = u_syscall3(SYS_READ_FILE, (int)w->meta, (int)meta,
			(int)(sizeof(meta) - 1));
	if (rn <= 0) {
		s_copy(err, "network helper failed", errcap);
		return -1;
	}
	meta[rn] = '\0';
	p = meta;
	mseq = (int)meta_uint(&p);
	if (mseq != (int)w->seq) {
		s_copy(err, "stale network response", errcap);
		return -1;
	}
	w->m.status = (int)meta_uint(&p);
	w->m.error = (int)meta_uint(&p);
	w->m.trunc = (int)meta_uint(&p);
	meta_str(&p, w->m.encoding, sizeof(w->m.encoding));
	meta_str(&p, w->m.ctype, sizeof(w->m.ctype));
	meta_str(&p, w->m.final, sizeof(w->m.final));
	w->m.len = meta_uint(&p);
	w->m.open_ms = 0;
	w->m.first_ms = 0;
	w->m.total_ms = 0;
	if (*p) {
		w->m.open_ms = meta_uint(&p);
		w->m.first_ms = meta_uint(&p);
		w->m.total_ms = meta_uint(&p);
	}
	w->m.dw = w->m.dh = w->m.nw = w->m.nh = 0;
	w->m.alpha = w->m.px_len = w->m.dec_ms = 0;
	w->m.dec_err = 0;
	if (*p) {
		w->m.dw = meta_uint(&p);
		w->m.dh = meta_uint(&p);
		w->m.nw = meta_uint(&p);
		w->m.nh = meta_uint(&p);
		w->m.alpha = meta_uint(&p);
		w->m.px_len = meta_uint(&p);
		w->m.dec_err = (int)meta_uint(&p);
		w->m.dec_ms = meta_uint(&p);
	}
	if (w->m.error) {
		w->origin[0] = '\0';
		s_copy(err, uhttp_error_string(w->m.error), errcap);
		return -1;
	}
	/* After a redirect the connection is to the final host. */
	if (w->m.final[0])
		worker_set_origin(w, w->m.final);
	w->ready = 1;
	return 0;
}

/* Non-blocking poll: 1 ready, 0 still running, -1 failed. */
static int fetch_worker_poll(struct fetch_worker *w, char *err,
			     unsigned int errcap)
{
	static char done[24];
	char *p;
	int rn, mseq;

	fetch_tty_drain();
	if (!w->busy)
		return -1;
	if (w->ready)
		return 1;

	rn = u_syscall3(SYS_READ_FILE, (int)w->done, (int)done,
			(int)(sizeof(done) - 1));
	if (rn > 0) {
		done[rn] = '\0';
		p = done;
		mseq = (int)meta_uint(&p);
		if (mseq == (int)w->seq) {
			if (fetch_worker_read_meta(w, err, errcap) != 0) {
				fetch_worker_stop(w);
				return -1;
			}
			return 1;
		}
	}
	if (!u_alive((unsigned int)w->pid)) {
		w->pid = -1;
		if (!w->retried && fetch_worker_start(w, err, errcap) == 0) {
			w->retried = 1;
			return 0;
		}
		s_copy(err, "network helper stopped", errcap);
		fetch_worker_stop(w);
		return -1;
	}
	if ((int)(u_ticks_ms() - w->deadline) >= 0) {
		s_copy(err, "network request timed out", errcap);
		fetch_worker_stop(w);
		return -1;
	}
	return 0;
}

/* Copy the completed body, inflating it if the server ignored our identity
 * request.  Mirrors the old fetch_remote body path. */
static int fetch_worker_read_body(struct fetch_worker *w,
				  unsigned char *plain,
				  unsigned int plaincap,
				  unsigned char *comp,
				  unsigned int compcap,
				  int *truncated, char *err,
				  unsigned int errcap)
{
	int rv, zr, was_trunc;

	if (contains_ci(w->m.encoding, "gzip") ||
	    contains_ci(w->m.encoding, "deflate")) {
		unsigned int comp_len = 0, plen = 0;

		rv = u_syscall3(SYS_READ_FILE, (int)w->body, (int)comp,
				(int)compcap);
		if (rv < 0) {
			s_copy(err, "empty response", errcap);
			return -1;
		}
		comp_len = (unsigned int)rv;
		if (comp_len < w->m.len) {
			s_copy(err, "compressed response is too large", errcap);
			return -1;
		}
		if (contains_ci(w->m.encoding, "deflate"))
			zr = inflate_trunc(comp, comp_len, plain, plaincap,
					   &plen, 0, &was_trunc);
		else
			zr = inflate_trunc(comp, comp_len, plain, plaincap,
					   &plen, 1, &was_trunc);
		if (zr != 0) {
			s_copy(err, "compressed response is corrupt", errcap);
			return -1;
		}
		*truncated = w->m.trunc || was_trunc;
		return (int)plen;
	}
	rv = u_syscall3(SYS_READ_FILE, (int)w->body, (int)plain, (int)plaincap);
	if (rv < 0) {
		s_copy(err, "empty response", errcap);
		return -1;
	}
	*truncated = w->m.trunc || ((unsigned int)rv < w->m.len);
	return rv;
}

static void fetch_worker_release(struct fetch_worker *w)
{
	u_syscall1(SYS_UNLINK, (int)w->done);
	u_syscall1(SYS_UNLINK, (int)w->meta);
	u_syscall1(SYS_UNLINK, (int)w->body);
	u_syscall1(SYS_UNLINK, (int)w->hdr);
	u_syscall1(SYS_UNLINK, (int)w->post);
	u_syscall1(SYS_UNLINK, (int)w->px);
	u_syscall1(SYS_UNLINK, (int)w->req);
	u_syscall1(SYS_UNLINK, (int)w->prog);
	w->busy = 0;
	w->ready = 0;
	w->image_job = 0;
	w->dec_w = 0;
	w->dec_h = 0;
	w->dec_retried = 0;
}


/* Blocking wait used by page/CSS/script fetches; keeps the UI alive. */
/* Milliseconds the page load spent blocked in fetch_worker_wait(): the
 * network share of the css/js phases in the "Loaded in" line. */
static unsigned int prof_wait_ms;

static int fetch_worker_wait(struct fetch_worker *w, char *err,
			     unsigned int errcap)
{
	unsigned int t0 = u_ticks_ms();

	for (;;) {
		int rv;

		if (!fetch_wait_passive)
			worker_wait_ui();
		if (cancel_fetch || pending_action) {
			fetch_workers_cancel_busy();
			return FETCH_ABORT;
		}
		rv = fetch_worker_poll(w, err, errcap);
		if (rv != 0) {
			prof_wait_ms += u_ticks_ms() - t0;
			return rv == 1 ? 0 : -1;
		}
		u_sleep_ms(10);
	}
}

static int fetch_remote(const char *url, unsigned int cap,
			const char *post, unsigned int post_len,
			unsigned char *plain, unsigned int plaincap,
			unsigned char *comp, unsigned int compcap,
			struct fetch_meta *m, int *truncated,
			char *err, unsigned int errcap)
{
	struct fetch_worker *w = fetch_worker_alloc_fg(url);
	int rv;

	fetch_last_error = 0;
	if (!w) {
		s_copy(err, "network busy", errcap);
		return -1;
	}
	if (fetch_worker_submit(w, url, cap, post, post_len, 0, 0,
				err, errcap) != 0) {
		fetch_worker_release(w);
		return -1;
	}
	rv = fetch_worker_wait(w, err, errcap);
	if (rv == FETCH_ABORT) {
		fetch_worker_release(w);
		return FETCH_ABORT;
	}
	if (rv != 0) {
		fetch_last_error = w->m.error;
		fetch_worker_release(w);
		return -1;
	}
	*m = w->m;
	rv = fetch_worker_read_body(w, plain, plaincap, comp, compcap,
				    truncated, err, errcap);
	fetch_worker_release(w);
	if (rv >= 0 && (cancel_fetch || pending_action))
		return FETCH_ABORT;
	return rv;
}

static int fetch_worker_status(const struct fetch_worker *w)
{
	return w->m.status;
}

/* ---- download manager ------------------------------------------------- */

static char dl_dir[DL_PATH_MAX];
static unsigned int dl_last_prog_ms;

/* 8.3-safe uppercase name: FAT's directory reader also accepts these. */
static void dl_clean(char *dst, unsigned int cap, const char *src,
		     unsigned int len)
{
	unsigned int i, n = 0;

	for (i = 0; i < len && n + 1 < cap; i++) {
		unsigned char c = (unsigned char)src[i];

		if (c >= 'a' && c <= 'z')
			c = (unsigned char)(c - 'a' + 'A');
		if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
		      c == '-' || c == '_'))
			c = '_';
		dst[n++] = (char)c;
	}
	dst[n] = '\0';
}

static const char *dl_ctype_ext(const char *ctype, char out[4])
{
	static const struct {
		const char *needle;
		const char *ext;
	} map[] = {
		{ "html", "HTM" }, { "xml", "XML" }, { "json", "JSN" },
		{ "javascript", "JS" }, { "css", "CSS" },
		{ "jpeg", "JPG" }, { "png", "PNG" }, { "gif", "GIF" },
		{ "bmp", "BMP" }, { "webp", "WBP" }, { "svg", "SVG" },
		{ "tiff", "TIF" }, { "pdf", "PDF" }, { "zip", "ZIP" },
		{ "mpeg", "MPG" }, { "mp4", "MP4" }, { "audio", "MP3" },
		{ "plain", "TXT" }, { "text", "TXT" },
	};
	unsigned int i;

	out[0] = '\0';
	for (i = 0; ctype && i < sizeof(map) / sizeof(map[0]); i++)
		if (contains_ci(ctype, map[i].needle)) {
			s_copy(out, map[i].ext, 4);
			break;
		}
	return out;
}

/* Derive BASE[.EXT] from the URL basename.  A URL that ends in '/' (or a
 * host-only URL) uses the host as the base and lets the MIME type supply
 * the extension. */
static void dl_url_name(const char *url, const char *ctype, char *base,
			unsigned int basecap, char *ext, unsigned int extcap)
{
	const char *p = url, *host = 0, *end, *dot = 0, *slash;
	char raw[96];
	unsigned int n;
	int from_host = 0;

	slash = strstr(url, "://");
	if (slash) {
		host = slash + 3;
		p = strrchr(host, '/');
		if (!p) {
			p = host;
			from_host = 1;
		} else {
			p++;
		}
	} else {
		slash = strrchr(url, '/');
		if (slash)
			p = slash + 1;
	}
	end = p;
	while (*end && *end != '?' && *end != '#')
		end++;
	if (end == p && host) {
		p = host;
		end = p;
		while (*end && *end != '/' && *end != '?' && *end != '#')
			end++;
		from_host = 1;
	}
	n = (unsigned int)(end - p);
	if (n >= sizeof(raw))
		n = sizeof(raw) - 1;
	memcpy(raw, p, n);
	raw[n] = '\0';
	if (from_host) {
		char *dot = strchr(raw, '.');

		if (dot)
			*dot = '\0';
		n = (unsigned int)strlen(raw);
	}
	if (!from_host) {
		dot = strrchr(raw, '.');
		if (dot == raw)
			dot = 0;
	}
	if (dot) {
		dl_clean(ext, extcap, dot + 1,
			 (unsigned int)strlen(dot + 1));
		if (!ext[0])
			dot = 0;
	}
	if (!dot)
		dl_ctype_ext(ctype, ext);
	dl_clean(base, basecap, raw, dot ? (unsigned int)(dot - raw) : n);
	if (!base[0])
		s_copy(base, "DOWNLOAD", basecap);
}

static int dl_path_taken(const char *path)
{
	struct sys_stat st;

	return u_syscall2(SYS_FS_STAT, (int)path, (int)&st) == 0;
}

static int dl_prepare_dir(void)
{
	struct sys_stat st;
	const char *want;

	if (u_syscall2(SYS_FS_STAT, (int)"/data", (int)&st) == 0 && st.is_dir)
		want = DL_DIR_DATA;
	else
		want = DL_DIR_SHARE;
	s_copy(dl_dir, want, sizeof(dl_dir));
	if (u_syscall2(SYS_FS_STAT, (int)dl_dir, (int)&st) == 0 && st.is_dir)
		return 0;
	u_syscall1(SYS_MKDIR, (int)dl_dir);
	if (u_syscall2(SYS_FS_STAT, (int)dl_dir, (int)&st) == 0 && st.is_dir)
		return 0;
	if (strcmp(want, DL_DIR_DATA) == 0) {
		s_copy(dl_dir, DL_DIR_SHARE, sizeof(dl_dir));
		if (u_syscall2(SYS_FS_STAT, (int)dl_dir, (int)&st) == 0 &&
		    st.is_dir)
			return 0;
		u_syscall1(SYS_MKDIR, (int)dl_dir);
		if (u_syscall2(SYS_FS_STAT, (int)dl_dir, (int)&st) == 0 &&
		    st.is_dir)
			return 0;
	}
	return -1;
}

/* Pick an unused 8.3 name in dl_dir; fills name and path. */
static int dl_make_path(const char *url, const char *ctype, char *name,
			unsigned int namecap, char *path,
			unsigned int pathcap)
{
	char base[16], ext[8], cand[DL_NAME_MAX];
	unsigned int k, n = 0;

	dl_url_name(url, ctype, base, sizeof(base), ext, sizeof(ext));
	if (s_len(base) > 8)
		base[8] = '\0';
	if (s_len(ext) > 3)
		ext[3] = '\0';
	for (k = 0; k < 100; k++) {
		int keep = k < 10 ? 6 : 5;

		if (k == 0) {
			if (ext[0])
				snprintf(cand, sizeof(cand), "%s.%s", base, ext);
			else
				s_copy(cand, base, sizeof(cand));
		} else {
			char b[9];

			s_copy(b, base, sizeof(b));
			if (s_len(b) > (unsigned int)keep)
				b[keep] = '\0';
			if (ext[0])
				snprintf(cand, sizeof(cand), "%s~%u.%s", b,
					 k, ext);
			else
				snprintf(cand, sizeof(cand), "%s~%u", b, k);
		}
		n = 0;
		s_append(path, &n, dl_dir, pathcap);
		s_append(path, &n, "/", pathcap);
		s_append(path, &n, cand, pathcap);
		if (!dl_path_taken(path)) {
			s_copy(name, cand, namecap);
			return 0;
		}
	}
	return -1;
}

static void dl_ensure_name(struct dl_ent *e)
{
	char base[16], ext[8];

	if (e->name[0] || !e->url[0])
		return;
	dl_url_name(e->url, "", base, sizeof(base), ext, sizeof(ext));
	if (s_len(base) > 8)
		base[8] = '\0';
	if (s_len(ext) > 3)
		ext[3] = '\0';
	if (ext[0])
		snprintf(e->name, sizeof(e->name), "%s.%s", base, ext);
	else
		s_copy(e->name, base, sizeof(e->name));
}

static void dl_write_list(void)
{
	static char buf[6144];
	unsigned int n = 0, last = 0;
	int out, i;

	s_append(buf, &n, "NBDL1\n", sizeof(buf));
	for (out = 0; out < DL_MAX; out++) {
		int best = -1;

		for (i = 0; i < DL_MAX; i++) {
			struct dl_ent *e = &dl_tab[i];

			if (!e->used || e->stamp <= last ||
			    (e->state != DL_DONE && e->state != DL_FAILED))
				continue;
			if (best < 0 || e->stamp < dl_tab[best].stamp)
				best = i;
		}
		if (best < 0)
			break;
		last = dl_tab[best].stamp;
		s_append_dec(buf, &n, dl_tab[best].state, sizeof(buf));
		s_append(buf, &n, "\n", sizeof(buf));
		s_append_dec(buf, &n, dl_tab[best].size, sizeof(buf));
		s_append(buf, &n, "\n", sizeof(buf));
		s_append(buf, &n, dl_tab[best].name, sizeof(buf));
		s_append(buf, &n, "\n", sizeof(buf));
		s_append(buf, &n, dl_tab[best].path, sizeof(buf));
		s_append(buf, &n, "\n", sizeof(buf));
	}
	u_syscall3(SYS_WRITE_FILE, (int)DL_SHARE_LIST, (int)buf, (int)n);
	u_syscall3(SYS_WRITE_FILE, (int)DL_DATA_LIST, (int)buf, (int)n);
}

static void dl_load(void)
{
	static char buf[6144];
	char *p;
	int rn, i = 0;

	rn = u_syscall3(SYS_READ_FILE, (int)DL_SHARE_LIST, (int)buf,
			(int)(sizeof(buf) - 1));
	if (rn < 6 || memcmp(buf, "NBDL1\n", 6) != 0)
		rn = u_syscall3(SYS_READ_FILE, (int)DL_DATA_LIST, (int)buf,
				(int)(sizeof(buf) - 1));
	if (rn < 6 || memcmp(buf, "NBDL1\n", 6) != 0)
		return;
	buf[rn] = '\0';
	p = buf + 6;
	while (i < DL_MAX && *p) {
		unsigned int state = meta_uint(&p);
		unsigned int size = meta_uint(&p);
		char name[DL_NAME_MAX], path[DL_PATH_MAX];

		meta_str(&p, name, sizeof(name));
		meta_str(&p, path, sizeof(path));
		if ((state != DL_DONE && state != DL_FAILED) || !name[0])
			continue;
		dl_tab[i].used = 1;
		dl_tab[i].state = (unsigned char)state;
		dl_tab[i].size = size;
		dl_tab[i].got = size;
		dl_tab[i].total = size;
		dl_tab[i].stamp = dl_stamp++;
		s_copy(dl_tab[i].name, name, sizeof(dl_tab[i].name));
		s_copy(dl_tab[i].path, path, sizeof(dl_tab[i].path));
		i++;
	}
}

static struct dl_ent *dl_active_ent(void)
{
	return dl_active >= 0 ? &dl_tab[dl_active] : 0;
}

static int dl_percent(void)
{
	struct dl_ent *e = dl_active_ent();

	if (!e)
		return -1;
	if (e->state == DL_SAVING || e->state == DL_DONE)
		return 100;
	if (!e->total)
		return -1;
	if (e->got >= e->total)
		return 100;
	return (int)((unsigned long long)e->got * 100 / e->total);
}

static int dl_history_count(void)
{
	int i, n = 0;

	for (i = 0; i < DL_MAX; i++)
		if (dl_tab[i].used && (dl_tab[i].state == DL_DONE ||
				       dl_tab[i].state == DL_FAILED))
			n++;
	return n;
}

static void dl_start_next(void);

static void dl_fail(int idx, const char *why, int stop_helper)
{
	struct dl_ent *e = &dl_tab[idx];
	char msg[DL_ERR_MAX + 24];
	unsigned int n = 0;

	e->state = DL_FAILED;
	s_copy(e->err, why && why[0] ? why : "download failed",
	       sizeof(e->err));
	dl_ensure_name(e);
	e->got = 0;
	if (stop_helper)
		fetch_worker_stop(&dl_worker);
	dl_active = -1;
	s_append(msg, &n, "Download failed: ", sizeof(msg));
	s_append(msg, &n, e->err, sizeof(msg));
	set_status(msg, 1, 6000);
	if (!dl_panel_open)
		dl_unseen++;
	dl_write_list();
	ngui_invalidate(&ui);
	dl_start_next();
}

static int dl_commit(int idx, const unsigned char *data, unsigned int len,
		     const char *ctype, int release_helper)
{
	struct dl_ent *e = &dl_tab[idx];
	char name[DL_NAME_MAX], path[DL_PATH_MAX];
	int wr;

	if (dl_prepare_dir() != 0) {
		dl_fail(idx, "no writable download folder", release_helper);
		return -1;
	}
	if (dl_make_path(e->url, ctype, name, sizeof(name), path,
			 sizeof(path)) != 0) {
		dl_fail(idx, "cannot choose a file name", release_helper);
		return -1;
	}
	if (release_helper) {
		/* Keep the helper process, but drop its request files. */
		fetch_worker_release(&dl_worker);
	}
	wr = u_syscall3(SYS_WRITE_FILE, (int)path, (int)data, (int)len);
	if (wr < 0) {
		dl_fail(idx, "cannot write the file", 0);
		return -1;
	}
	e->state = DL_DONE;
	e->size = len;
	e->got = len;
	e->total = len;
	s_copy(e->name, name, sizeof(e->name));
	s_copy(e->path, path, sizeof(e->path));
	dl_active = -1;
	if (!dl_panel_open)
		dl_unseen++;
	dl_write_list();
	{
		char msg[DL_PATH_MAX + 16];
		unsigned int n = 0;

		s_append(msg, &n, "Saved ", sizeof(msg));
		s_append(msg, &n, e->path, sizeof(msg));
		set_status(msg, 0, 5000);
	}
	ngui_invalidate(&ui);
	dl_start_next();
	return 0;
}

static void dl_local_read(int idx)
{
	struct dl_ent *e = &dl_tab[idx];
	struct sys_stat st;
	unsigned char *buf;
	int rn;

	if (u_syscall2(SYS_FS_STAT, (int)e->url, (int)&st) != 0 || st.is_dir) {
		dl_fail(idx, "not a readable file", 0);
		return;
	}
	if (st.size > DL_FILE_MAX) {
		dl_fail(idx, "file is over the 4 MB limit", 0);
		return;
	}
	buf = (unsigned char *)malloc(st.size + 512);
	if (!buf) {
		dl_fail(idx, "out of memory", 0);
		return;
	}
	rn = u_syscall3(SYS_READ_FILE, (int)e->url, (int)buf,
			(int)(st.size ? st.size : 1));
	if (rn < 0) {
		free(buf);
		dl_fail(idx, "cannot read the file", 0);
		return;
	}
	e->got = e->total = (unsigned int)rn;
	e->state = DL_SAVING;
	dl_commit(idx, buf, (unsigned int)rn, "", 0);
	free(buf);
}

static void dl_remote_read(int idx)
{
	struct dl_ent *e = &dl_tab[idx];
	unsigned char *buf;
	int rn;

	if (dl_worker.m.status < 200 || dl_worker.m.status >= 300) {
		char why[32];
		unsigned int n = 0;

		s_append(why, &n, "HTTP ", sizeof(why));
		s_append_dec(why, &n, (unsigned int)dl_worker.m.status,
			     sizeof(why));
		dl_fail(idx, why, 1);
		return;
	}
	if (dl_worker.m.trunc) {
		dl_fail(idx, "file is over the 4 MB limit", 1);
		return;
	}
	e->got = e->total = dl_worker.m.len;
	e->state = DL_SAVING;
	if (dl_worker.m.len > DL_FILE_MAX) {
		dl_fail(idx, "file is over the 4 MB limit", 1);
		return;
	}
	buf = (unsigned char *)malloc(dl_worker.m.len + 512);
	if (!buf) {
		dl_fail(idx, "out of memory", 1);
		return;
	}
	rn = dl_worker.m.len ? u_syscall3(SYS_READ_FILE,
					  (int)dl_worker.body, (int)buf,
					  (int)dl_worker.m.len) : 0;
	if (rn < 0 || (unsigned int)rn < dl_worker.m.len) {
		free(buf);
		dl_fail(idx, "cannot read the response body", 1);
		return;
	}
	dl_commit(idx, buf, dl_worker.m.len, dl_worker.m.ctype, 1);
	free(buf);
}

static void dl_read_progress(void)
{
	static char buf[96];
	char *p;
	unsigned int seq;
	struct dl_ent *e = dl_active_ent();
	int rn;

	if (!e || e->url[0] == '/')
		return;
	rn = u_syscall3(SYS_READ_FILE, (int)dl_worker.prog, (int)buf,
			(int)(sizeof(buf) - 1));
	if (rn <= 0)
		return;
	buf[rn] = '\0';
	p = buf;
	seq = meta_uint(&p);
	if (seq != dl_worker.seq)
		return;
	e->got = meta_uint(&p);
	e->total = meta_uint(&p);
	ngui_invalidate(&ui);
}

static void dl_start_next(void)
{
	int i, pick = -1;
	struct dl_ent *e;
	char err[64];

	if (dl_active >= 0)
		return;
	for (i = 0; i < DL_MAX; i++) {
		if (!dl_tab[i].used || dl_tab[i].state != DL_QUEUED)
			continue;
		if (pick < 0 || dl_tab[i].stamp < dl_tab[pick].stamp)
			pick = i;
	}
	if (pick < 0)
		return;
	dl_active = pick;
	e = &dl_tab[pick];
	e->state = DL_RUNNING;
	e->err[0] = '\0';
	e->got = e->total = 0;
	dl_last_prog_ms = u_ticks_ms();
	ngui_invalidate(&ui);
	if (e->url[0] == '/')
		return;         /* dl_poll reads local files */
	err[0] = '\0';
	if (fetch_worker_submit_req(&dl_worker, e->url, DL_FILE_MAX,
				    0, 0, 0, 0, 0, 0, 0, 0, 1,
				    err, sizeof(err)) != 0) {
		dl_fail(pick, err[0] ? err : "cannot start the download", 1);
	}
}

static void dl_poll(void)
{
	struct dl_ent *e;
	unsigned int now;
	char err[64];
	int rv;

	if (dl_active < 0) {
		dl_start_next();
		return;
	}
	e = &dl_tab[dl_active];
	if (e->url[0] == '/') {
		dl_local_read(dl_active);
		return;
	}
	now = u_ticks_ms();
	if ((unsigned int)(now - dl_last_prog_ms) >= 100) {
		dl_last_prog_ms = now;
		dl_read_progress();
	}
	err[0] = '\0';
	rv = fetch_worker_poll(&dl_worker, err, sizeof(err));
	if (rv == 0)
		return;
	if (rv < 0) {
		dl_fail(dl_active, err[0] ? err : "download failed", 1);
		return;
	}
	dl_remote_read(dl_active);
}

static int dl_queue(const char *url)
{
	int i, pick = -1;
	struct dl_ent *e;

	if (!url || !url[0] || s_len(url) >= DL_URL_MAX) {
		set_status("Cannot download: bad URL", 1, 4000);
		return -1;
	}
	if (!is_http(url) && url[0] != '/') {
		set_status("Cannot download this URL", 1, 4000);
		return -1;
	}
	for (i = 0; i < DL_MAX; i++)
		if (!dl_tab[i].used) {
			pick = i;
			break;
		}
	if (pick < 0) {
		for (i = 0; i < DL_MAX; i++)
			if (dl_tab[i].state == DL_DONE ||
			    dl_tab[i].state == DL_FAILED) {
				if (pick < 0 ||
				    dl_tab[i].stamp < dl_tab[pick].stamp)
					pick = i;
			}
		if (pick < 0) {
			set_status("Download list is full", 1, 4000);
			return -1;
		}
	}
	e = &dl_tab[pick];
	memset(e, 0, sizeof(*e));
	e->used = 1;
	e->state = DL_QUEUED;
	e->stamp = dl_stamp++;
	s_copy(e->url, url, sizeof(e->url));
	dl_ensure_name(e);
	set_status("Download started", 0, 3000);
	ngui_invalidate(&ui);
	dl_start_next();
	return 0;
}

static void dl_clear_history(void)
{
	int i;

	for (i = 0; i < DL_MAX; i++)
		if (dl_tab[i].used && (dl_tab[i].state == DL_DONE ||
				       dl_tab[i].state == DL_FAILED))
			dl_tab[i].used = 0;
	dl_unseen = 0;
	dl_write_list();
	ngui_invalidate(&ui);
}

/* fetch()/XHR through a helper: one request, the status and body come back
 * whatever the HTTP status (a 401 is an answer, not a network error). */
static int js_worker_http(const char *method, const char *url,
			  const char *ctype, const char *body,
			  unsigned int body_len, const char *headers,
			  struct js_http_resp *r, char *err, int errcap)
{
	struct fetch_worker *w = fetch_worker_alloc_fg(url);
	unsigned char *plain;
	unsigned int cap;
	int rv, tr = 0;

	(void)headers;
	if (!w) {
		s_copy(err, "network busy", (unsigned int)errcap);
		return -1;
	}
	if (fetch_worker_submit_req(w, url, JS_HTTP_MAX, method, ctype, body,
				    body_len, 0, 0, 0, 0, 0, err,
				    (unsigned int)errcap) != 0) {
		fetch_worker_release(w);
		return -1;
	}
	fetch_wait_passive++;
	rv = fetch_worker_wait(w, err, (unsigned int)errcap);
	fetch_wait_passive--;
	if (rv != 0) {
		if (rv == FETCH_ABORT)
			s_copy(err, "page is navigating", (unsigned int)errcap);
		fetch_worker_release(w);
		return -1;
	}
	r->status = w->m.status;
	s_copy(r->ctype, w->m.ctype, sizeof(r->ctype));
	s_copy(r->url, w->m.final[0] ? w->m.final : url, sizeof(r->url));
	/* A plain body is exactly the helper's file; a compressed one is
	 * inflated into the full cap and trimmed afterwards. */
	cap = JS_HTTP_MAX;
	if (!contains_ci(w->m.encoding, "gzip") &&
	    !contains_ci(w->m.encoding, "deflate")) {
		int fs = w->m.len ? file_size(w->body) : 0;

		if (fs >= 0 && (unsigned int)fs < cap)
			cap = (unsigned int)fs;
	}
	plain = (unsigned char *)malloc(cap + 1);
	if (!plain) {
		fetch_worker_release(w);
		s_copy(err, "out of memory", (unsigned int)errcap);
		return -1;
	}
	if (w->m.len == 0) {
		rv = 0;     /* 204, an empty 200: no body file */
	} else {
		rv = fetch_worker_read_body(w, plain, cap,
					    image_io_buf, BR_PAGE_COMP_MAX,
					    &tr, err, (unsigned int)errcap);
	}
	fetch_worker_release(w);
	if (rv < 0) {
		free(plain);
		return -1;
	}
	plain[rv] = '\0';
	if ((unsigned int)rv < cap) {
		unsigned char *fit = (unsigned char *)realloc(plain,
							      (unsigned int)rv + 1);

		if (fit)
			plain = fit;
	}
	r->body = (char *)plain;
	r->len = (unsigned int)rv;
	return 0;
}

/* ---- HTTP / file fetch ---- */

static void read_url_free(unsigned char *buf)
{
	if (buf != read_url_scratch)
		free(buf);
}

static int read_url(const char *url, unsigned int cap, unsigned char **out,
		    unsigned int *outlen, int *is_local, char *ctype,
		    unsigned int ctcap, char *final, unsigned int finalcap,
		    char *err, unsigned int errcap, int *truncated,
		    const char *post, unsigned int post_len)
{
	unsigned char *buf;
	unsigned int len;
	int tr = 0;
	int rv;

	*out = 0;
	*outlen = 0;
	*truncated = 0;
	if (final && finalcap)
		final[0] = '\0';
	if (ctype && ctcap)
		ctype[0] = '\0';

	if (url[0] == '/') {
		char pathbuf[BR_URL_MAX];
		const char *open_url = url;
		unsigned int i = 0;

		/* A local form GET keeps ?query in the address bar but the
		 * file lookup uses the path alone, like a real browser. */
		while (url[i] && url[i] != '?' && url[i] != '#')
			i++;
		if (url[i]) {
			s_copy(pathbuf, url, i + 1);
			open_url = pathbuf;
		}
		buf = read_url_scratch ? read_url_scratch :
		      (unsigned char *)malloc(cap);
		if (!buf) {
			s_copy(err, "out of memory", errcap);
			return -1;
		}
		rv = u_syscall3(SYS_READ_FILE, (int)open_url, (int)buf, (int)cap);
		if (rv < 0) {
			read_url_free(buf);
			s_copy(err, "file not found", errcap);
			return -1;
		}
		*out = buf;
		*outlen = (unsigned int)rv;
		*is_local = 1;
		if (ctype)
			s_copy(ctype, "text/html", ctcap);
		if (final)
			s_copy(final, url, finalcap);
		if ((unsigned int)rv == cap)
			*truncated = 1;
		return 0;
	}

	buf = read_url_scratch ? read_url_scratch :
	      (unsigned char *)malloc(cap);
	if (!buf) {
		s_copy(err, "out of memory", errcap);
		return -1;
	}
	rv = fetch_remote(url, cap, post, post_len, buf, cap, image_io_buf,
			  BR_PAGE_COMP_MAX, &fetch_meta, &tr, err, errcap);
	if (rv == FETCH_ABORT) {
		read_url_free(buf);
		return FETCH_ABORT;
	}
	if (rv < 0) {
		read_url_free(buf);
		return -1;
	}
	len = (unsigned int)rv;
	if (len == 0) {
		read_url_free(buf);
		s_copy(err, "empty response", errcap);
		return -1;
	}
	if (ctype)
		s_copy(ctype, fetch_meta.ctype, ctcap);
	if (final && fetch_meta.final[0])
		s_copy(final, fetch_meta.final, finalcap);
	*is_local = 0;
	*out = buf;
	*outlen = len;
	*truncated = tr;
	return 0;
}

static unsigned int css_cache_hash(const char *s);

/* Remote fonts are cached under /share for the current boot like the
 * stylesheets, as the raw response (a WOFF stays compressed). */
static int font_cache_count;

static void font_cache_path(const char *url, char *out, unsigned int cap)
{
	unsigned int n = 0;

	s_append(out, &n, "/share/" FONT_CACHE_PREFIX, cap);
	s_append_dec(out, &n, css_cache_hash(url), cap);
}

static void font_cache_init(void)
{
	struct sys_dirent d;
	int i;

	font_cache_count = 0;
	for (i = 0; u_syscall3(SYS_LIST_DIR, (int)"/share", i,
			       (int)&d) == 1; i++)
		if (starts_with(d.name, FONT_CACHE_PREFIX))
			font_cache_count++;
}

/* Read one font file (local path, boot cache or network) into a fresh
 * malloc'ed buffer.  Returns its length, or -1. */
/* Web font bodies fetched in parallel before the faces are opened (one at
 * a time they cost a round trip each: cloudron.io's four Font Awesome
 * files took ~0.5 s).  font_fetch() takes a body from here; a failed one
 * is reported there without asking the network again. */
#define FONT_PRE_MAX BR_MAX_FACES
static struct font_pre {
	unsigned int hash;
	unsigned int urllen;
	unsigned char *buf;     /* malloc'd, with 512 bytes of slack */
	int len;                /* > 0 body, < 0 failed */
	char err[40];
} font_pre[FONT_PRE_MAX];

static void font_prefetch_free(void)
{
	int i;

	for (i = 0; i < font_npre; i++)
		if (font_pre[i].buf)
			free(font_pre[i].buf);
	font_npre = 0;
}

static struct font_pre *font_pre_find(const char *abs)
{
	unsigned int h = css_cache_hash(abs), n = s_len(abs);
	int i;

	for (i = 0; i < font_npre; i++)
		if (font_pre[i].hash == h && font_pre[i].urllen == n)
			return &font_pre[i];
	return 0;
}

static int font_fetch(const char *abs, unsigned char **out)
{
	unsigned char *buf;
	char path[96];
	int rv;
	struct font_pre *pre;

	*out = 0;
	pre = is_http(abs) ? font_pre_find(abs) : 0;
	if (pre && pre->len < 0) {
		u_puts("[font] failed: ");
		u_puts(abs);
		u_puts(" ");
		u_puts(pre->err);
		u_putc('\n');
		return -1;
	}
	if (pre && pre->buf) {
		buf = pre->buf;
		rv = pre->len;
		pre->buf = 0;
		font_cache_path(abs, path, sizeof(path));
		if (font_cache_count < FONT_CACHE_MAX &&
		    u_syscall3(SYS_WRITE_FILE, (int)path, (int)buf, rv) >= 0)
			font_cache_count++;
		*out = buf;
		return rv;
	}
	buf = (unsigned char *)malloc(UFONT_MAX_FILE + 512u);
	if (!buf)
		return -1;
	if (abs[0] == '/') {
		struct sys_stat st;

		/* FAT reads may write past the length: the 512 bytes of
		 * slack above cover the final partial sector. */
		if (u_stat(abs, &st) != 0 || st.is_dir || st.size == 0 ||
		    st.size > UFONT_MAX_FILE) {
			free(buf);
			return -1;
		}
		rv = u_syscall3(SYS_READ_FILE, (int)abs, (int)buf,
				(int)st.size);
		if (rv != (int)st.size) {
			free(buf);
			return -1;
		}
		*out = buf;
		return rv;
	}
	if (!is_http(abs)) {
		free(buf);
		return -1;
	}
	font_cache_path(abs, path, sizeof(path));
	rv = u_syscall3(SYS_READ_FILE, (int)path, (int)buf,
			(int)UFONT_MAX_FILE);
	if (rv > 0 && (unsigned int)rv < UFONT_MAX_FILE) {
		*out = buf;
		return rv;
	}
	{
		char err[64];
		int tr = 0;

		rv = fetch_remote(abs, UFONT_MAX_FILE, 0, 0, buf,
				  UFONT_MAX_FILE, image_io_buf,
				  BR_PAGE_COMP_MAX, &fetch_meta, &tr, err,
				  sizeof(err));
		/* An error page is not a font: never parse or cache it. */
		if (rv > 0 && !tr && fetch_meta.status >= 300) {
			snprintf(err, sizeof(err), "HTTP %d", fetch_meta.status);
			rv = 0;
		}
		if (rv <= 0 || tr) {
			u_puts("[font] failed: ");
			u_puts(abs);
			u_puts(rv <= 0 ? " " : " truncated ");
			u_puts(rv <= 0 ? err : "");
			u_putc('\n');
			free(buf);
			return -1;
		}
	}
	if (font_cache_count < FONT_CACHE_MAX &&
	    u_syscall3(SYS_WRITE_FILE, (int)path, (int)buf, rv) >= 0)
		font_cache_count++;
	*out = buf;
	return rv;
}

/* Open one @font-face entry: fetch, unwrap WOFF 1.0/WOFF 2.0, parse into
 * the ufont arena.  The face's second supported `src` entry is tried when
 * the first one cannot be fetched or decoded (a WOFF2 whose Brotli or glyf
 * transform this decoder refuses still has its TrueType sibling).  A CFF
 * (OTTO) file is reported and left unloaded. */
static struct ufont_face *font_open_entry(int id)
{
	const char *url = br_font_face_url(id);
	const char *alt = br_font_face_url2(id);
	const char *base = br_font_face_base(id);
	char abs[BR_URL_MAX];
	struct ufont_face *f = 0;
	const char *why = 0;
	int n, attempt;

	abs[0] = '\0';
	for (attempt = 0; attempt < 2 && !f; attempt++) {
		const char *cand = attempt ? alt : url;
		unsigned char *buf = 0, *sfnt;
		unsigned int slen;

		if (!cand || !cand[0])
			continue;
		abs[0] = '\0';
		if (resolve_link(base && base[0] ? base : page_url, cand, abs,
				 sizeof(abs)) != 0)
			continue;
		why = 0;
		n = font_fetch(abs, &buf);
		if (n <= 0)
			continue;
		sfnt = buf;
		slen = (unsigned int)n;
		if (ufont_is_woff2(buf, slen)) {
			sfnt = ufont_woff2_decode(buf, slen, &slen);
			if (!sfnt)
				why = "bad WOFF2";
		} else if (ufont_is_woff(buf, slen)) {
			sfnt = ufont_woff_decode(buf, slen, &slen);
			if (!sfnt)
				why = "bad WOFF";
		}
		if (!why) {
			f = ufont_face_open_mem(sfnt, slen);
			if (!f)
				why = (slen >= 4 && sfnt[0] == 'O' &&
				       sfnt[1] == 'T' && sfnt[2] == 'T' &&
				       sfnt[3] == 'O') ?
					"CFF outlines not supported" :
					"not a TrueType font or arena full";
		}
		if (sfnt && sfnt != buf)
			free(sfnt);
		free(buf);
	}
	u_puts(f ? "[font] loaded " : "[font] skipped ");
	u_puts(br_font_face_family(id));
	u_puts(": ");
	u_puts(abs);
	if (why) {
		u_puts(" (");
		u_puts(why);
		u_putc(')');
	}
	u_putc('\n');
	return f;
}

/* Distance of a face from the requested weight: 0 inside its range.  A
 * bold request prefers heavier faces and a normal one lighter faces, as
 * the CSS font-matching steps do. */
static unsigned int font_weight_dist(const struct br_font_face_info *fi,
				     unsigned int want)
{
	if (want >= fi->wmin && want <= fi->wmax)
		return 0;
	if (want > fi->wmax)
		return (want - fi->wmax) * 2u + (want >= 500 ? 1u : 0u);
	return (fi->wmin - want) * 2u + (want < 500 ? 1u : 0u);
}

/* Load the @font-face entries a font-family declaration named: per family
 * the regular face first, then bold, italic and the rest, so a full arena
 * drops the least common variants.  Then precompute, for every family and
 * (bold, italic) combination, the loaded face CSS font matching picks;
 * layout reads only that table.  A family with no loaded face keeps
 * font_pick 0, and its text uses the built-in set. */
/* Fetch the bodies of the used remote @font-face files on all helpers at
 * once (the boot cache and local files need no network). */
static void font_prefetch(int n)
{
	static char urls[FONT_PRE_MAX][BR_URL_MAX];
	struct fetch_worker *slot[FONT_PRE_MAX];
	int cnt = 0, id, next = 0, i;
	char err[64];

	font_prefetch_free();
	for (id = 1; id <= n && cnt < FONT_PRE_MAX; id++) {
		struct br_font_face_info fi;
		const char *url = br_font_face_url(id);
		const char *base = br_font_face_base(id);
		char path[96];
		struct sys_stat st;
		int k, dup = 0;

		if (br_font_face_info(id, &fi) != 0 || !fi.used || !url ||
		    !url[0] ||
		    resolve_link(base && base[0] ? base : page_url, url,
				 urls[cnt], sizeof(urls[cnt])) != 0 ||
		    !is_http(urls[cnt]))
			continue;
		font_cache_path(urls[cnt], path, sizeof(path));
		if (u_stat(path, &st) == 0 && !st.is_dir && st.size > 0)
			continue;
		for (k = 0; k < cnt; k++)
			if (s_eq(urls[k], urls[cnt]))
				dup = 1;
		if (dup)
			continue;
		font_pre[cnt].hash = css_cache_hash(urls[cnt]);
		font_pre[cnt].urllen = s_len(urls[cnt]);
		font_pre[cnt].buf = 0;
		font_pre[cnt].len = 0;
		font_pre[cnt].err[0] = '\0';
		slot[cnt] = 0;
		cnt++;
	}
	font_npre = cnt;
	if (cnt < 2)
		return;         /* nothing to overlap: font_fetch() asks */
	for (i = 0; i < cnt; i++) {
		struct fetch_worker *w;
		int rv, tr = 0;

		/* Keep every idle helper busy with the next fonts. */
		for (; next < cnt; next++) {
			struct fetch_worker *nw = fetch_worker_alloc(urls[next]);

			if (!nw)
				break;
			if (fetch_worker_submit(nw, urls[next], UFONT_MAX_FILE,
						0, 0, 0, 0, err,
						sizeof(err)) != 0) {
				fetch_worker_release(nw);
				break;
			}
			slot[next] = nw;
		}
		w = slot[i];
		if (!w)
			continue;       /* font_fetch() fetches it itself */
		rv = fetch_worker_wait(w, err, sizeof(err));
		if (rv == FETCH_ABORT) {
			fetch_worker_release(w);
			for (i++; i < next; i++)
				if (slot[i])
					fetch_worker_release(slot[i]);
			return;
		}
		if (rv == 0 && fetch_worker_status(w) >= 300) {
			snprintf(font_pre[i].err, sizeof(font_pre[i].err),
				 "HTTP %d", fetch_worker_status(w));
			font_pre[i].len = -1;
		} else if (rv == 0) {
			unsigned char *buf =
				(unsigned char *)malloc(UFONT_MAX_FILE + 512u);

			if (buf) {
				rv = fetch_worker_read_body(w, buf,
						UFONT_MAX_FILE, image_io_buf,
						BR_PAGE_COMP_MAX, &tr, err,
						sizeof(err));
				if (rv > 0 && !tr) {
					/* Shrinks in place in the arena. */
					unsigned char *fit = (unsigned char *)
						realloc(buf, (unsigned int)rv +
							512u);

					font_pre[i].buf = fit ? fit : buf;
					font_pre[i].len = rv;
				} else {
					free(buf);
				}
			}
		}
		fetch_worker_release(w);
		slot[i] = 0;
	}
}

static void load_font_faces(void)
{
	int n = br_font_face_count(), pass, id;

	memset(font_faces, 0, sizeof(font_faces));
	memset(font_pick, 0, sizeof(font_pick));
	memset(font_pick_synth, 0, sizeof(font_pick_synth));
	if (n > BR_MAX_FACES)
		n = BR_MAX_FACES;
	font_prefetch(n);
	for (pass = 0; pass < 5; pass++) {
		for (id = 1; id <= n; id++) {
			struct br_font_face_info fi;
			int cls;

			if (br_font_face_info(id, &fi) != 0 || !fi.used)
				continue;
			if (!fi.italic && fi.wmin <= 400 && fi.wmax >= 400)
				cls = 0;
			else if (!fi.italic && fi.wmin <= 500 &&
				 fi.wmax >= 500)
				cls = 1;
			else if (!fi.italic && fi.wmin <= 700 &&
				 fi.wmax >= 700)
				cls = 2;
			else if (fi.italic && fi.wmin <= 400 &&
				 fi.wmax >= 400)
				cls = 3;
			else
				cls = 4;
			if (cls == pass)
				font_faces[id - 1] = font_open_entry(id);
		}
	}
	for (id = 1; id <= n; id++) {
		struct br_font_face_info fam;
		int combo;

		if (br_font_face_info(id, &fam) != 0 || fam.family_id != id)
			continue;
		for (combo = 0; combo < 6; combo++) {
			unsigned int cls = (unsigned int)(combo >> 1);
			unsigned int want = cls == 1 ? 700u :
					    cls == 2 ? 500u : 400u;
			int italic = combo & 1, k, best = 0;
			unsigned int best_score = 0;

			for (k = 1; k <= n; k++) {
				struct br_font_face_info fi;
				unsigned int score;

				if (!font_faces[k - 1] ||
				    br_font_face_info(k, &fi) != 0 ||
				    fi.family_id != id)
					continue;
				score = font_weight_dist(&fi, want) +
					((fi.italic != 0) != (italic != 0) ?
					 100000u : 0u);
				if (!best || score < best_score) {
					best = k;
					best_score = score;
				}
			}
			font_pick[id - 1][combo] = (unsigned char)best;
			if (best && want >= 600) {
				struct br_font_face_info picked;

				if (br_font_face_info(best, &picked) == 0 &&
				    picked.wmax < 600)
					font_pick_synth[id - 1][combo] = 1;
			}
		}
	}
	font_prefetch_free();    /* bodies of faces that were not opened */
}

/* Remote scripts are cached under /share for the current boot, like the
 * stylesheet cache, so reloads and later visits skip the network. */
static int script_cache_count;

static unsigned int script_cache_hash(const char *s)
{
	unsigned int h = 2166136261u;

	while (*s) {
		h ^= (unsigned char)*s++;
		h *= 16777619u;
	}
	return h;
}

static void script_cache_path(const char *url, char *out, unsigned int cap)
{
	unsigned int n = 0;

	s_append(out, &n, "/share/" SCRIPT_CACHE_PREFIX, cap);
	s_append_dec(out, &n, script_cache_hash(url), cap);
}

static void script_cache_clear(void)
{
	struct sys_dirent d;
	char path[96];

	for (;;) {
		int i, found = 0;

		for (i = 0; u_syscall3(SYS_LIST_DIR, (int)"/share", i,
				       (int)&d) == 1; i++) {
			unsigned int n = 0;

			if (!starts_with(d.name, SCRIPT_CACHE_PREFIX))
				continue;
			s_append(path, &n, "/share/", sizeof(path));
			s_append(path, &n, d.name, sizeof(path));
			if (u_syscall1(SYS_UNLINK, (int)path) < 0)
				return;
			found = 1;
			break;
		}
		if (!found)
			break;
	}
	script_cache_count = 0;
}

static void script_cache_init(void)
{
	struct sys_dirent d;
	int i, count = 0;

	for (i = 0; u_syscall3(SYS_LIST_DIR, (int)"/share", i,
			       (int)&d) == 1; i++)
		if (starts_with(d.name, SCRIPT_CACHE_PREFIX))
			count++;
	if (count >= SCRIPT_CACHE_MAX) {
		script_cache_clear();
		return;
	}
	script_cache_count = count;
}

static int script_cache_get(const char *url, unsigned char **out,
			    unsigned int *outlen)
{
	char path[96];
	struct sys_stat st;
	unsigned char *buf;
	int rn;

	script_cache_path(url, path, sizeof(path));
	if (u_stat(path, &st) != 0 || st.is_dir || st.size == 0 ||
	    st.size >= SCRIPT_CACHE_FILE_MAX)
		return 0;
	buf = (unsigned char *)malloc(st.size + 1);
	if (!buf)
		return 0;
	rn = u_syscall3(SYS_READ_FILE, (int)path, (int)buf, (int)st.size);
	if (rn != (int)st.size) {
		free(buf);
		return 0;
	}
	buf[st.size] = '\0';
	*out = buf;
	*outlen = st.size;
	return 1;
}

static void script_cache_put(const char *url, const unsigned char *data,
			     unsigned int len)
{
	char path[96];

	if (script_cache_count >= SCRIPT_CACHE_MAX || len == 0 ||
	    len >= SCRIPT_CACHE_FILE_MAX)
		return;
	script_cache_path(url, path, sizeof(path));
	if (u_syscall3(SYS_WRITE_FILE, (int)path, (int)data,
		       (int)len) >= 0)
		script_cache_count++;
}

static int script_cache_has(const char *url)
{
	char path[96];
	struct sys_stat st;

	script_cache_path(url, path, sizeof(path));
	return u_stat(path, &st) == 0 && !st.is_dir && st.size > 0 &&
	       st.size < SCRIPT_CACHE_FILE_MAX;
}

/* Fetch one external script into a heap buffer and NUL-terminate it. */
static int fetch_script_text(const char *url, unsigned char **out,
			     unsigned int *outlen, char *err,
			     unsigned int errcap)
{
	unsigned char *buf;
	unsigned int len;
	int local, truncated = 0;
	char ctype[64], final[BR_URL_MAX];
	int rv;

	*out = 0;
	*outlen = 0;
	if (url[0] != '/' && script_cache_get(url, out, outlen))
		return 0;
	read_url_scratch = script_scratch();
	rv = read_url(url, BR_SCRIPT_MAX, &buf, &len, &local, ctype,
		      sizeof(ctype), final, sizeof(final), err, errcap,
		      &truncated, 0, 0);
	read_url_scratch = 0;
	if (rv != 0)
		return rv;
	if (truncated || len >= BR_SCRIPT_MAX) {
		if (buf != script_scratch_buf)
			free(buf);
		s_copy(err, "script is too large", errcap);
		return -1;
	}
	buf[len] = '\0';
	if (!local)
		script_cache_put(url, buf, len);
	/* Hand back an exact-size copy; the read buffer is the page's
	 * script scratch (or, without one, a malloc that is freed whole). */
	{
		unsigned char *fit = (unsigned char *)malloc(len + 1);

		if (fit) {
			memcpy(fit, buf, len + 1);
			if (buf != script_scratch_buf)
				free(buf);
			buf = fit;
		} else if (buf == script_scratch_buf) {
			s_copy(err, "out of memory", errcap);
			return -1;
		}
	}
	*out = buf;
	*outlen = len;
	return 0;
}

/* Fetch an image into the fixed scratch buffers.  The scaled bitmaps live on
 * the heap, so images must not allocate their file body from it as well. */
static int fetch_image(const char *url, unsigned int cap,
		       unsigned char **out, unsigned int *outlen,
		       char *err, unsigned int errcap)
{
	unsigned int len;
	int tr = 0;
	int rv;

	*out = 0;
	*outlen = 0;
	if (cap > BR_IMG_FILE_MAX)
		cap = BR_IMG_FILE_MAX;
	if (url[0] == '/') {
		rv = u_syscall3(SYS_READ_FILE, (int)url, (int)image_file_buf,
				(int)cap);
		if (rv < 0) {
			s_copy(err, "file not found", errcap);
			return -1;
		}
		*out = image_file_buf;
		*outlen = (unsigned int)rv;
		return 0;
	}
	rv = fetch_remote(url, cap, 0, 0, image_file_buf, cap, image_comp_buf,
			  BR_IMG_FILE_MAX, &fetch_meta, &tr, err, errcap);
	if (rv == FETCH_ABORT)
		return FETCH_ABORT;
	if (rv < 0)
		return -1;
	len = (unsigned int)rv;
	if (len == 0) {
		s_copy(err, "empty image", errcap);
		return -1;
	}
	*out = image_file_buf;
	*outlen = len;
	return 0;
}


/* Remote stylesheets are immutable enough for the current boot: keep
 * successful responses under /share so a reload, a second visit or a fresh
 * browser launch does not fetch the same five sheets over the network again.
 * /share is cleared by reboot/kexec; when the cache fills up it is reset. */
static int css_cache_count;

static unsigned int css_cache_hash(const char *s)
{
	unsigned int h = 2166136261u;

	while (*s) {
		h ^= (unsigned char)*s++;
		h *= 16777619u;
	}
	return h;
}

static void css_cache_path(const char *url, char *out, unsigned int cap)
{
	unsigned int n = 0;

	s_append(out, &n, "/share/" CSS_CACHE_PREFIX, cap);
	s_append_dec(out, &n, css_cache_hash(url), cap);
}

static void css_cache_clear(void)
{
	struct sys_dirent d;
	char path[96];

	for (;;) {
		int i, found = 0;

		for (i = 0; u_syscall3(SYS_LIST_DIR, (int)"/share", i,
				       (int)&d) == 1; i++) {
			unsigned int n = 0;

			if (!starts_with(d.name, CSS_CACHE_PREFIX))
				continue;
			s_append(path, &n, "/share/", sizeof(path));
			s_append(path, &n, d.name, sizeof(path));
			if (u_syscall1(SYS_UNLINK, (int)path) < 0)
				return;
			found = 1;
			break;
		}
		if (!found)
			break;
	}
	css_cache_count = 0;
}

static void css_cache_init(void)
{
	struct sys_dirent d;
	int i, count = 0;

	for (i = 0; u_syscall3(SYS_LIST_DIR, (int)"/share", i,
			       (int)&d) == 1; i++)
		if (starts_with(d.name, CSS_CACHE_PREFIX))
			count++;
	if (count >= CSS_CACHE_MAX) {
		css_cache_clear();
		return;
	}
	css_cache_count = count;
}

static int css_cache_get(const char *url, unsigned char **out,
			 unsigned int *outlen)
{
	char path[96];
	int rn;

	css_cache_path(url, path, sizeof(path));
	rn = u_syscall3(SYS_READ_FILE, (int)path, (int)image_io_buf,
			(int)CSS_CACHE_FILE_MAX);
	if (rn <= 0 || (unsigned int)rn >= CSS_CACHE_FILE_MAX)
		return 0;
	*out = image_io_buf;
	*outlen = (unsigned int)rn;
	return 1;
}

static void css_cache_put(const char *url, const unsigned char *data,
			  unsigned int len)
{
	char path[96];

	if (css_cache_count >= CSS_CACHE_MAX || len == 0 ||
	    len >= CSS_CACHE_FILE_MAX)
		return;
	css_cache_path(url, path, sizeof(path));
	if (u_syscall3(SYS_WRITE_FILE, (int)path, (int)data,
		       (int)len) >= 0)
		css_cache_count++;
}

static int css_cache_has(const char *url)
{
	char path[96];
	struct sys_stat st;

	css_cache_path(url, path, sizeof(path));
	return u_stat(path, &st) == 0 && !st.is_dir && st.size > 0 &&
	       st.size < CSS_CACHE_FILE_MAX;
}

/* Read one stylesheet into the shared static buffer.  CSS is parsed
 * immediately, so it does not need the page heap; this leaves the heap for
 * the 2 MB page body, the rules and the scaled image bitmaps. */
static int fetch_css(const char *url, unsigned char **out, unsigned int *outlen,
		     char *err, unsigned int errcap)
{
	unsigned int len;
	int tr = 0;
	int rv;

	*out = 0;
	*outlen = 0;
	if (url[0] == '/') {
		rv = u_syscall3(SYS_READ_FILE, (int)url, (int)image_io_buf,
				(int)BR_CSS_MAX);
		if (rv < 0) {
			s_copy(err, "stylesheet not found", errcap);
			return -1;
		}
		*out = image_io_buf;
		*outlen = (unsigned int)rv;
		return 0;
	}
	if (css_cache_get(url, out, outlen))
		return 0;
	rv = fetch_remote(url, BR_CSS_MAX, 0, 0, image_io_buf, BR_CSS_MAX,
			  image_io_buf + BR_CSS_MAX, BR_CSS_COMP_MAX,
			  &fetch_meta, &tr, err, errcap);
	if (rv == FETCH_ABORT)
		return FETCH_ABORT;
	if (rv < 0)
		return -1;
	len = (unsigned int)rv;
	if (len == 0) {
		s_copy(err, "empty stylesheet", errcap);
		return -1;
	}
	*out = image_io_buf;
	*outlen = len;
	css_cache_put(url, image_io_buf, len);
	return 0;
}

static void redraw_now(void);

static char error_page[1024];

/* A status whose response body is usually a challenge or a machine
 * response rather than a page.  A 404/410 keeps the site's own page: those
 * bodies can be useful, while a 403 challenge body just turns blank once
 * its script replaces the message with an unsupported iframe. */
static int page_status_blocks(int status)
{
	return status == 403 || status == 429 || status == 451 ||
	       status >= 500;
}

static void show_error(const char *title, const char *detail)
{
	char *page = error_page;
	unsigned int n = 0;

	s_append(page, &n, "<html><body><h2>", sizeof(error_page));
	s_append(page, &n, title, sizeof(error_page));
	s_append(page, &n, "</h2><p>", sizeof(error_page));
	{
		const char *p = detail;
		while (*p && n + 1 < sizeof(error_page)) {
			if (*p == '<') s_append(page, &n, "&lt;", sizeof(error_page));
			else if (*p == '>') s_append(page, &n, "&gt;", sizeof(error_page));
			else if (*p == '&') s_append(page, &n, "&amp;", sizeof(error_page));
			else page[n++] = *p;
			p++;
		}
	}
	page[n] = '\0';
	s_append(page, &n, "</p><p>", sizeof(error_page));
	s_append(page, &n, page_url, sizeof(error_page));
	s_append(page, &n, "</p><p><a href=\"/\">home</a></p></body></html>",
		 sizeof(error_page));
	br_parse(&doc, page, n);
	layout_valid = 0;
	preload_active = 0;
	preload_pending = 0;
	preload_wait = 0;
	fetch_workers_cancel_busy();
	s_copy(page_title, title, sizeof(page_title));
	page_loading = 0;
	set_status(title, 1, 0);
	ngui_invalidate(&ui);
}

static int decode_direct_image(const unsigned char *data, unsigned int len,
			       unsigned int node)
{
	if (image_count >= BR_MAX_IMAGES)
		return -1;
	if (decode_image_data(data, len, &images[0], 0, 0, 0, 0) != 0)
		return -1;
	doc.nodes[node].img_index = 0;
	image_count = 1;
	return 0;
}

static int ancestor_is(unsigned int node, unsigned int tag)
{
	unsigned int p = doc.nodes[node].parent;

	while (p) {
		if (doc.nodes[p].tag == tag)
			return 1;
		p = doc.nodes[p].parent;
	}
	return 0;
}

/* Fetch and parse the page's stylesheets.  Remote bodies are downloaded in
 * parallel but parsed in document order, so the cascade is unchanged. */
static int load_stylesheets(void)
{
	static char urls[BR_MAX_SHEETS][BR_URL_MAX];
	static unsigned char remote[BR_MAX_SHEETS];
	struct fetch_worker *slot[BR_MAX_SHEETS];
	unsigned int i, n = 0, next = 0, k;
	char err[64];

	for (i = 0; i < doc.nnode && n < BR_MAX_SHEETS; i++) {
		struct br_node *nd = &doc.nodes[i];
		const char *rel, *href;
		char url[BR_URL_MAX];
		int dup = 0;

		if (nd->type != BR_NODE_ELEM || nd->tag != BR_TAG_LINK)
			continue;
		rel = br_rel(&doc, i);
		if (!contains_ci(rel, "stylesheet") ||
		    contains_ci(rel, "alternate") ||
		    br_find_attr(&doc, i, "disabled"))
			continue;
		/* media="print", a dark-scheme-only sheet, ...: skip sheets
		 * whose media list does not match this screen. */
		{
			const char *media = br_find_attr(&doc, i, "media");

			if (media && media[0] && !br_media_matches(media))
				continue;
		}
		href = br_href(&doc, i);
		if (!href[0])
			continue;
		if (resolve_link(page_url, href, url, sizeof(url)) != 0)
			continue;
		for (k = 0; k < n; k++)
			if (s_eq(urls[k], url)) {
				dup = 1;
				break;
			}
		if (dup)
			continue;
		s_copy(urls[n], url, BR_URL_MAX);
		remote[n] = url[0] != '/' && !css_cache_has(url);
		n++;
	}

	for (i = 0; i < BR_MAX_SHEETS; i++)
		slot[i] = 0;

	/* Start as many remote sheets as there are free workers. */
	for (; next < n; next++) {
		struct fetch_worker *w;

		if (!remote[next])
			continue;
		w = fetch_worker_alloc(urls[next]);
		if (!w)
			break;
		if (fetch_worker_submit(w, urls[next], BR_CSS_MAX, 0, 0, 0, 0,
					err, sizeof(err)) != 0) {
			fetch_worker_release(w);
			remote[next] = 0;
			continue;
		}
		slot[next] = w;
	}

	for (i = 0; i < n; i++) {
		unsigned char *data = 0;
		unsigned int len = 0;
		int rv;

		if (!remote[i]) {
			rv = fetch_css(urls[i], &data, &len, err, sizeof(err));
			if (rv == FETCH_ABORT) {
				fetch_workers_stop_all();
				return FETCH_ABORT;
			}
			if (rv != 0 || !len)
				continue;
		} else {
			struct fetch_worker *w = slot[i];
			int tr = 0;

			if (!w) {
				w = fetch_worker_alloc(urls[i]);
				if (!w) {
					rv = -1;
					goto css_failed;
				}
				if (fetch_worker_submit(w, urls[i], BR_CSS_MAX,
							0, 0, 0, 0, err,
							sizeof(err)) != 0) {
					fetch_worker_release(w);
					remote[i] = 0;
					if (i == next)
						next++;
					continue;
				}
				slot[i] = w;
				if (i == next)
					next++;
			}
			rv = fetch_worker_wait(w, err, sizeof(err));
			if (rv == FETCH_ABORT) {
				fetch_workers_stop_all();
				return FETCH_ABORT;
			}
			if (rv == 0)
				rv = fetch_worker_read_body(w, image_io_buf,
						BR_CSS_MAX,
						image_io_buf + BR_CSS_MAX,
						BR_CSS_COMP_MAX, &tr,
						err, sizeof(err));
			else
				rv = -1;
			fetch_worker_release(w);
			slot[i] = 0;

			/* Refill the worker window before parsing this sheet. */
			for (; next < n; next++) {
				struct fetch_worker *nw;

				if (!remote[next])
					continue;
				nw = fetch_worker_alloc(urls[next]);
				if (!nw)
					break;
				if (fetch_worker_submit(nw, urls[next],
						BR_CSS_MAX, 0, 0, 0, 0,
						err, sizeof(err)) != 0) {
					fetch_worker_release(nw);
					remote[next] = 0;
					continue;
				}
				slot[next] = nw;
			}
css_failed:
			if (rv <= 0) {
				/* One synchronous retry: a dropped sheet leaves the
				 * whole page unstyled (seen intermittently on
				 * arstechnica's CDN). */
				u_puts("[css] retry ");
				u_puts(urls[i]);
				u_puts(": ");
				u_puts(err[0] ? err : "no worker/empty body");
				u_putc('\n');
				err[0] = '\0';
				rv = fetch_css(urls[i], &data, &len, err,
					       sizeof(err));
				if (rv == FETCH_ABORT) {
					fetch_workers_stop_all();
					return FETCH_ABORT;
				}
				if (rv != 0 || !len) {
					u_puts("[css] failed: ");
					u_puts(err);
					u_putc('\n');
					continue;
				}
			} else {
				len = (unsigned int)rv;
				data = image_io_buf;
				css_cache_put(urls[i], data, len);
			}
		}
		if (len) {
			br_set_font_base(urls[i]);
			br_parse_css_text(&doc, (const char *)data, len);
		}
	}
	br_set_font_base(page_url);
	br_parse_inline_css(&doc);
	if (doc.nrules >= doc.rule_cap || doc.ndecls + BR_DECLS > doc.decl_cap) {
		u_puts("[css] rule table full (");
		u_putdec(doc.nrules);
		u_puts(" rules); later rules dropped\n");
	}
	load_font_faces();
	page_theme_set(doc.nrules > 0);
	br_reset_styles(&doc);
	layout_valid = 0;
	return 0;
}

static void preload_begin(void)
{
	preload_active = 1;
	preload_pending = 0;
	preload_wait = 1;
	preload_max_jobs = FETCH_WORKERS;
	preload_node = 0;
	preload_loaded = 0;
	preload_scroll = 0;
	preload_scroll_gen = scroll_generation;
	img_stat_start = u_ticks_ms();
	img_stat_wall = 0;
	img_stat_net = img_stat_open = img_stat_first = 0;
	img_stat_io = img_stat_dec = img_stat_scale = 0;
	img_stat_paint = img_stat_reflow = 0;
	img_stat_bytes = 0;
	img_stat_n = 0;
	img_stat_log_len = 0;
	if (img_stat_log[0])
		img_stat_log[0] = '\0';
	img_repaint_ms = 0;
	img_repaint_pending = 0;
}

/* Styles are computed top-down during layout, but images inside a hidden
 * menu/carousel are never laid out.  Without this check the preloader walks
 * the DOM in node order and spends the whole image budget on logos and
 * off-canvas thumbnails the reader cannot see. */
static struct br_style base_style(void);

static int node_hidden(unsigned int node)
{
	unsigned int path[32], n = 0, p = node, i;
	struct br_style st, parent;

	while (p && n < sizeof(path) / sizeof(path[0])) {
		path[n++] = p;
		p = doc.nodes[p].parent;
	}
	/* Node 0 is the <html> element when the page starts with one: it
	 * is an ancestor too.  Styles are cached per node, so the chain
	 * must start from the same base as style_for_node(); seeding it
	 * with a zeroed style left <body> cached with black text and no
	 * line-height once an image job ran (docs.cloudron.io). */
	if (!p && n && n < sizeof(path) / sizeof(path[0]) &&
	    doc.nodes[0].type == BR_NODE_ELEM &&
	    doc.nodes[0].tag == BR_TAG_HTML &&
	    !(doc.nodes[path[n - 1]].flags & BR_NODE_DETACHED))
		path[n++] = 0;
	parent = base_style();
	for (i = n; i > 0; i--) {
		br_style_for(&doc, path[i - 1], &parent, &st);
		if (st.display == BR_DISPLAY_NONE || st.vis_hidden ||
		    st.opacity_hidden)
			return 1;
		parent = st;
	}
	return 0;
}

static struct br_style base_style(void);
static int style_width_px(const struct br_style *st, int base);
static int style_height_px(const struct br_style *st, int base);

static void style_for_node(unsigned int node, struct br_style *out)
{
	unsigned int p = doc.nodes[node].parent;
	struct br_style parent;

	/* Parent index 0 is ambiguous: it is the <html> element when the page
	 * starts with one (see root_style()), but also the parent field of a
	 * detached subtree root. */
	if (p || (node != 0 && doc.nodes[0].type == BR_NODE_ELEM &&
		  doc.nodes[0].tag == BR_TAG_HTML &&
		  !(doc.nodes[node].flags & BR_NODE_DETACHED))) {
		style_for_node(p, &parent);
		br_style_for(&doc, node, &parent, out);
	} else {
		parent = base_style();
		br_style_for(&doc, node, &parent, out);
	}
}

/* ---- parallel image preloading ---- *
 *
 * Up to FETCH_WORKERS image downloads run in separate curl helpers at once.
 * preload_step() only starts jobs and harvests completed ones; the browser
 * main loop keeps drawing between calls, instead of blocking on one fetch.
 */

static int preload_active_jobs(void)
{
	int i, n = 0;

	for (i = 0; i < FETCH_WORKERS; i++)
		if (fetch_workers[i].busy && fetch_workers[i].image_job)
			n++;
	return n;
}

static void preload_job_error(struct fetch_worker *w)
{
	if (w->node < doc.nnode) {
		if (w->bg)
			doc.nodes[w->node].bg_img_index = -2;
		else
			doc.nodes[w->node].img_index = -2;
		image_repaint();
	}
}

/* Is the image's box anywhere near the visible page?  A decode below the
 * fold changes the layout (scroll extent) but not a single on-screen pixel,
 * so it does not need a repaint.  top/h come from the last layout; treat an
 * unknown box as visible to stay safe. */
static int image_preload_visible(unsigned int node, int bg)
{
	int m[4] = {0, 160, 0, 160};
	int x, y, w, h;

	(void)bg;
	if (node >= BR_MAX_NODES || node >= doc.nnode || page_rect.h <= 0)
		return 1;
	/* An unlaid-out box (hit display, a script-built node before its first
	 * layout) stays eligible, as before. */
	if (!layout_boxes[node].valid)
		return 1;
	/* Respect the viewport and every clipping ancestor: an image inside
	 * an inner scroll container loads when the pane shows it, not when
	 * its unshifted document y happens to be near the fold. */
	return browser_visible_rect(node, ~0u, m, &x, &y, &w, &h);
}

/* Upper bounds for the bitmap an <img> will paint.  Zero means "unbounded";
 * decode_image_data applies one scale to both axes so the aspect ratio is
 * preserved.  This is what keeps a 1200x800 photo that CSS paints at 400 px
 * from being decoded and box-filtered to the 1000 px layout cap first. */
static void image_fit_size(unsigned int node, int *out_w, int *out_h)
{
	struct br_style st;
	struct br_node *nd;
	unsigned int p;
	int cw, w = 0, h = 0;

	*out_w = *out_h = 0;
	if (node >= doc.nnode)
		return;
	nd = &doc.nodes[node];
	style_for_node(node, &st);
	cw = page_rect.w > 24 ? page_rect.w - 24 : 0;
	p = doc.nodes[node].parent;
	if (p && p < BR_MAX_NODES && layout_boxes[p].valid &&
	    layout_boxes[p].w > 0 && layout_boxes[p].w < cw)
		cw = layout_boxes[p].w;
	if (st.width_kind)
		w = style_width_px(&st, cw);
	else if (nd->width_attr)
		w = nd->width_pct ? cw * (int)nd->width_attr / 100 :
		    (int)nd->width_attr;
	if (st.height_kind)
		h = style_height_px(&st, cw);
	else if (nd->height_attr)
		h = nd->height_pct ? cw * (int)nd->height_attr / 100 :
		    (int)nd->height_attr;
	if (st.max_width_kind) {
		int mw = st.max_width_kind == 3 ?
			 cw * st.max_width_calc_pct / 100 +
			 st.max_width_calc_px :
			 st.max_width_kind == 2 ?
			 cw * (int)st.max_width / 100 :
			 (int)st.max_width;

		if (mw > 0 && (w == 0 || w > mw))
			w = mw;
	}
	if (st.max_height_kind) {
		int mh = st.max_height_kind == 3 ?
			 cw * st.max_height_calc_pct / 100 +
			 st.max_height_calc_px :
			 st.max_height_kind == 2 ?
			 cw * (int)st.max_height / 100 :
			 (int)st.max_height;

		if (mh > 0 && (h == 0 || h > mh))
			h = mh;
	}
	if (w > BR_IMG_LAYOUT_W)
		w = BR_IMG_LAYOUT_W;
	if (h > 4096)
		h = 4096;
	if (w < 0)
		w = 0;
	if (h < 0)
		h = 0;
	*out_w = w;
	*out_h = h;
}

static void preload_accept_image(unsigned int node, int bg, const char *url)
{
	/* An <img> bitmap only depends on its URL, so the next <img> with the
	 * same source reuses it (heise repeats one comment icon 85 times).
	 * Backgrounds are scaled to their box and are not shared. */
	images[image_count].url_hash =
		!bg && url ? script_cache_hash(url) | 1u : 0;
	if (bg)
		doc.nodes[node].bg_img_index = (short)image_count;
	else
		doc.nodes[node].img_index = (short)image_count;
	image_count++;
	preload_loaded++;
	/* A background bitmap never changes its box, so keep the (expensive)
	 * measured layout and only repaint the pixels. */
	if (bg)
		page_cache_valid = 0;
	else
		layout_valid = 0;
	if (image_preload_visible(node, bg))
		image_repaint();
}

/* Install a bitmap decoded by the fetch helper.  The helper already applied
 * the display bounds (and the JPEG reduced IDCT), so this is a read + copy
 * on the UI thread instead of a decode. */
static int preload_store_helper(unsigned int node, int bg,
				unsigned char *px, unsigned int pxlen,
				unsigned int dw, unsigned int dh,
				int alpha, unsigned int nw, unsigned int nh,
				const char *url)
{
	struct br_image *bi;
	unsigned int npx;

	if (image_count >= BR_MAX_IMAGES || !px || !dw || !dh ||
	    dw > 4096 || dh > 4096) {
		free(px);
		return -1;
	}
	npx = dw * dh;
	if (image_pixels + npx > BR_IMG_PIXEL_BUDGET ||
	    pxlen < npx * 2u + (alpha ? npx : 0)) {
		free(px);
		return -1;
	}
	bi = &images[image_count];
	bi->img.format = 0;
	bi->img.w = dw;
	bi->img.h = dh;
	bi->img.px = (unsigned short *)px;
	bi->img.alpha = alpha ? px + npx * 2u : 0;
	bi->img.flags = 0;
	bi->native_w = nw ? (int)nw : (int)dw;
	bi->native_h = nh ? (int)nh : (int)dh;
	bi->state = 1;
	image_pixels += npx;
	preload_accept_image(node, bg, url);
	return 0;
}

static void preload_decode(unsigned int node, int bg,
			   const unsigned char *data, unsigned int len,
			   const char *url)
{
	int fit_w = 0, fit_h = 0;

	if (image_count >= BR_MAX_IMAGES) {
		if (bg)
			doc.nodes[node].bg_img_index = -2;
		else
			doc.nodes[node].img_index = -2;
		return;
	}
	if (!bg)
		image_fit_size(node, &fit_w, &fit_h);
	if (decode_image_data(data, len, &images[image_count],
			      bg && node < BR_MAX_NODES &&
			      layout_boxes[node].valid ? layout_boxes[node].w : 0,
			      bg && node < BR_MAX_NODES &&
			      layout_boxes[node].valid ? layout_boxes[node].h : 0,
			      fit_w, fit_h) == 0) {
		preload_accept_image(node, bg, url);
	} else {
		if (bg)
			doc.nodes[node].bg_img_index = -2;
		else
			doc.nodes[node].img_index = -2;
		layout_valid = 0;
	}
	if (image_preload_visible(node, bg))
		image_repaint();
}


/* ---- data: URLs ----
 *
 * `data:[<type>][;base64],<payload>` decoded to bytes from the page heap
 * (the caller frees them).  The payload is percent-decoded, then base64-
 * decoded when the header says so.  Infima's menu chevron and many icon
 * fonts' fallbacks are inline SVGs written this way. */
static int b64_val(int c)
{
	if (c >= 'A' && c <= 'Z') return c - 'A';
	if (c >= 'a' && c <= 'z') return c - 'a' + 26;
	if (c >= '0' && c <= '9') return c - '0' + 52;
	if (c == '+' || c == '-') return 62;
	if (c == '/' || c == '_') return 63;
	return -1;
}

static int hex_val(int c)
{
	if (c >= '0' && c <= '9') return c - '0';
	c |= 32;
	if (c >= 'a' && c <= 'f') return c - 'a' + 10;
	return -1;
}

static int data_url_decode(const char *url, unsigned char **out,
			   unsigned int *out_len)
{
	const char *comma, *p;
	unsigned int n = 0, len, i;
	unsigned char *buf;
	int base64 = 0;

	*out = 0;
	*out_len = 0;
	if (!starts_with(url, "data:"))
		return -1;
	comma = url + 5;
	while (*comma && *comma != ',')
		comma++;
	if (!*comma)
		return -1;
	for (p = url + 5; p + 7 <= comma; p++)
		if (!strncmp(p, ";base64", 7))
			base64 = 1;
	len = s_len(comma + 1);
	buf = (unsigned char *)malloc(len + 1);
	if (!buf)
		return -1;
	for (i = 0, p = comma + 1; i < len; i++) {
		int c = (unsigned char)p[i];

		if (c == '%' && i + 2 < len &&
		    hex_val(p[i + 1]) >= 0 && hex_val(p[i + 2]) >= 0) {
			c = hex_val(p[i + 1]) * 16 + hex_val(p[i + 2]);
			i += 2;
		}
		buf[n++] = (unsigned char)c;
	}
	if (base64) {
		unsigned int acc = 0, o = 0;
		int bits = 0;

		for (i = 0; i < n; i++) {
			int v = b64_val(buf[i]);

			if (v < 0)
				continue;       /* padding, whitespace */
			acc = (acc << 6) | (unsigned int)v;
			bits += 6;
			if (bits >= 8) {
				bits -= 8;
				buf[o++] = (unsigned char)(acc >> bits);
			}
		}
		n = o;
	}
	buf[n] = 0;
	*out = buf;
	*out_len = n;
	return 0;
}

static unsigned int data_img_key(const char *url, int w, int h)
{
	return (script_cache_hash(url) ^ ((unsigned int)w * 2654435761u) ^
		((unsigned int)h * 40503u)) | 1u;
}

/* The image index of a data: URL decoded for a w x h box (an SVG is
 * rasterized at that size), decoding it on first use; -1 on failure.
 * Decoded bitmaps are found again through url_hash, which is distinct
 * from the <img> sharing hash because it mixes in the size. */
static int data_url_image(const char *url, int w, int h)
{
	unsigned int key, len;
	unsigned char *data;
	int i;

	if (!starts_with(url, "data:") || w <= 0 || h <= 0)
		return -1;
	key = data_img_key(url, w, h);
	for (i = 0; i < image_count; i++)
		if (images[i].state == 1 && images[i].url_hash == key)
			return i;
	for (i = 0; i < data_img_nfail; i++)
		if (data_img_fail[i] == key)
			return -1;
	if (image_count < BR_MAX_IMAGES &&
	    data_url_decode(url, &data, &len) == 0) {
		int r = decode_image_data(data, len, &images[image_count],
					  w, h, w, h);

		free(data);
		if (r == 0) {
			images[image_count].url_hash = key;
			return image_count++;
		}
	}
	if (data_img_nfail < DATA_IMG_FAIL_MAX)
		data_img_fail[data_img_nfail++] = key;
	return -1;
}

/* A local file image bypasses the helpers: count its decode so a page opened
 * from /share or /data still produces the same timing breakdown. */
static void img_stat_local(int before, unsigned int bytes, unsigned int io_ms)
{
	img_stat_n++;
	img_stat_bytes += bytes;
	img_stat_io += io_ms;
	if (image_count > before) {
		struct br_image *bi = &images[image_count - 1];

		img_stat_dec += img_last_dec_ms;
		img_stat_scale += img_last_scale_ms;
		if (img_stat_log_len + 100 < sizeof(img_stat_log)) {
			unsigned int n = img_stat_log_len;

			s_append(img_stat_log, &n, "local ", sizeof(img_stat_log));
			s_append_dec(img_stat_log, &n, bytes,
				     sizeof(img_stat_log));
			s_append(img_stat_log, &n, " ", sizeof(img_stat_log));
			s_append_dec(img_stat_log, &n, img_last_dec_ms,
				     sizeof(img_stat_log));
			s_append(img_stat_log, &n, " ", sizeof(img_stat_log));
			s_append_dec(img_stat_log, &n, img_last_scale_ms,
				     sizeof(img_stat_log));
			s_append(img_stat_log, &n, " ", sizeof(img_stat_log));
			s_append_dec(img_stat_log, &n,
				     (unsigned int)bi->native_w,
				     sizeof(img_stat_log));
			s_append(img_stat_log, &n, "x", sizeof(img_stat_log));
			s_append_dec(img_stat_log, &n,
				     (unsigned int)bi->native_h,
				     sizeof(img_stat_log));
			s_append(img_stat_log, &n, " ", sizeof(img_stat_log));
			s_append_dec(img_stat_log, &n, bi->img.w,
				     sizeof(img_stat_log));
			s_append(img_stat_log, &n, "x", sizeof(img_stat_log));
			s_append_dec(img_stat_log, &n, bi->img.h,
				     sizeof(img_stat_log));
			s_append(img_stat_log, &n, " a", sizeof(img_stat_log));
			s_append_dec(img_stat_log, &n,
				     bi->img.alpha ? 1u : 0u,
				     sizeof(img_stat_log));
			s_append(img_stat_log, &n, "\n", sizeof(img_stat_log));
			img_stat_log_len = n;
		}
	}
}

/* Harvest one completed worker.  Returns 1 when a job was finished. */
static int preload_finish_worker(struct fetch_worker *w)
{
	char err[64];
	int rv, tr = 0;
	unsigned int t0, io_ms;
	int before;
	int used_px = 0;

	rv = fetch_worker_poll(w, err, sizeof(err));
	if (rv < 0) {
		/* A helper from an older pack does not understand the image
		 * decode request; retry once without it and decode in-process. */
		if (w->image_job && w->dec_w && !w->dec_retried &&
		    fetch_worker_submit_req(w, w->url, BR_IMG_FILE_MAX,
					    0, 0, 0, 0, w->node, w->bg,
					    0, 0, 0, err, sizeof(err)) == 0) {
			w->image_job = 1;
			w->dec_retried = 1;
			w->deadline = u_ticks_ms() + BR_IMG_JOB_TIMEOUT_MS;
			return 0;
		}
		preload_job_error(w);
		if (img_stat_log_len + 64 < sizeof(img_stat_log)) {
			unsigned int n = img_stat_log_len;
			char u[48];

			s_copy(u, w->url, sizeof(u));
			s_append(img_stat_log, &n, u, sizeof(img_stat_log));
			s_append(img_stat_log, &n, " error\n",
				 sizeof(img_stat_log));
			img_stat_log_len = n;
		}
		img_stat_n++;
		fetch_worker_release(w);
		return 1;
	}
	if (rv == 0)
		return 0;

	t0 = u_ticks_ms();
	rv = -1;
	before = image_count;
	if (w->m.px_len && !w->m.dec_err && w->m.dw && w->m.dh &&
	    w->m.px_len <= 8u * 1024u * 1024u) {
		unsigned char *px = (unsigned char *)malloc(w->m.px_len);
		int pr = -1;

		if (px)
			pr = u_syscall3(SYS_READ_FILE, (int)w->px, (int)px,
					(int)w->m.px_len);
		if (pr == (int)w->m.px_len) {
			if (preload_store_helper(w->node, w->bg, px,
						 w->m.px_len, w->m.dw,
						 w->m.dh, (int)w->m.alpha,
						 w->m.nw, w->m.nh,
						 w->url) == 0) {
				rv = (int)w->m.len;
				img_last_dec_ms = w->m.dec_ms;
				img_last_scale_ms = 0;
				used_px = 1;
			} else {
				px = 0;     /* the helper freed it */
			}
		}
		if (px && !(pr == (int)w->m.px_len))
			free(px);
	}
	io_ms = u_ticks_ms() - t0;
	if (rv < 0) {
		t0 = u_ticks_ms();
		rv = fetch_worker_read_body(w, image_file_buf, BR_IMG_FILE_MAX,
					    image_comp_buf, BR_IMG_FILE_MAX,
					    &tr, err, sizeof(err));
		io_ms += u_ticks_ms() - t0;
		before = image_count;
		if (rv >= 0)
			preload_decode(w->node, w->bg, image_file_buf,
				       (unsigned int)rv, w->url);
		else
			preload_job_error(w);
	}

	img_stat_n++;
	img_stat_net += w->m.total_ms;
	img_stat_open += w->m.open_ms;
	img_stat_first += w->m.first_ms;
	img_stat_io += io_ms;
	img_stat_bytes += rv > 0 ? (unsigned int)rv : 0;
	img_stat_dec += w->m.dec_ms;
	if (rv >= 0 && !used_px) {
		img_stat_dec += img_last_dec_ms;
		img_stat_scale += img_last_scale_ms;
	}
	if (img_stat_log_len + 160 < sizeof(img_stat_log)) {
		unsigned int n = img_stat_log_len;
		char u[48];

		s_copy(u, w->url, sizeof(u));
		s_append(img_stat_log, &n, u, sizeof(img_stat_log));
		s_append(img_stat_log, &n, " ", sizeof(img_stat_log));
		s_append_dec(img_stat_log, &n,
			     rv > 0 ? (unsigned int)rv : 0,
			     sizeof(img_stat_log));
		s_append(img_stat_log, &n, " ", sizeof(img_stat_log));
		s_append_dec(img_stat_log, &n, w->m.open_ms,
			     sizeof(img_stat_log));
		s_append(img_stat_log, &n, " ", sizeof(img_stat_log));
		s_append_dec(img_stat_log, &n, w->m.first_ms,
			     sizeof(img_stat_log));
		s_append(img_stat_log, &n, " ", sizeof(img_stat_log));
		s_append_dec(img_stat_log, &n, w->m.total_ms,
			     sizeof(img_stat_log));
		s_append(img_stat_log, &n, " ", sizeof(img_stat_log));
		s_append_dec(img_stat_log, &n, io_ms, sizeof(img_stat_log));
		s_append(img_stat_log, &n, " ", sizeof(img_stat_log));
		s_append_dec(img_stat_log, &n,
			     rv >= 0 ? img_last_dec_ms : 0,
			     sizeof(img_stat_log));
		s_append(img_stat_log, &n, " ", sizeof(img_stat_log));
		s_append_dec(img_stat_log, &n,
			     rv >= 0 ? img_last_scale_ms : 0,
			     sizeof(img_stat_log));
		if (image_count > before) {
			struct br_image *bi = &images[image_count - 1];

			s_append(img_stat_log, &n, " ", sizeof(img_stat_log));
			s_append_dec(img_stat_log, &n,
				     (unsigned int)bi->native_w,
				     sizeof(img_stat_log));
			s_append(img_stat_log, &n, "x", sizeof(img_stat_log));
			s_append_dec(img_stat_log, &n,
				     (unsigned int)bi->native_h,
				     sizeof(img_stat_log));
			s_append(img_stat_log, &n, " ", sizeof(img_stat_log));
			s_append_dec(img_stat_log, &n, bi->img.w,
				     sizeof(img_stat_log));
			s_append(img_stat_log, &n, "x", sizeof(img_stat_log));
			s_append_dec(img_stat_log, &n, bi->img.h,
				     sizeof(img_stat_log));
			s_append(img_stat_log, &n, " a", sizeof(img_stat_log));
			s_append_dec(img_stat_log, &n,
				     bi->img.alpha ? 1u : 0u,
				     sizeof(img_stat_log));
		}
		s_append(img_stat_log, &n, "\n", sizeof(img_stat_log));
		img_stat_log_len = n;
	}
	fetch_worker_release(w);
	return 1;
}

/* Fill free workers from the DOM, scanning past ineligible nodes.  Returns
 * the number of jobs started. */
static int preload_fill_jobs(void)
{
	int started = 0;
	char err[64];

	while (preload_active && preload_node < doc.nnode) {
		unsigned int i = preload_node;
		struct br_node *nd = &doc.nodes[i];
		const char *src;
		char url[BR_URL_MAX];
		struct fetch_worker *w;

		if (preload_active_jobs() >= preload_max_jobs)
			break;

		if (nd->type != BR_NODE_ELEM) {
			preload_node++;
			continue;
		}

		if (nd->tag != BR_TAG_IMG) {
			if (nd->bg_img_index == -1) {
				struct br_style bs;

				style_for_node(i, &bs);
				if (bs.display != BR_DISPLAY_NONE &&
				    !bs.vis_hidden && bs.bg_image) {
					const char *bsrc =
						br_bg_image_url(bs.bg_image - 1);

					/* Lazy like <img>: a background box
					 * below the viewport (or not laid
					 * out yet) waits for the next scan. */
					if (bsrc[0] &&
					    !image_preload_visible(i, 1)) {
						preload_pending = 1;
						preload_node++;
						continue;
					}
					if (starts_with(bsrc, "data:")) {
						/* Inline image: decode now,
						 * no fetch helper. */
						unsigned char *data;
						unsigned int len;

						preload_node = i + 1;
						if (data_url_decode(bsrc, &data,
								    &len) == 0) {
							preload_decode(i, 1, data,
								       len, 0);
							free(data);
						} else {
							nd->bg_img_index = -2;
						}
						continue;
					}
					if (bsrc[0] &&
					    resolve_link(page_url, bsrc, url,
							 sizeof(url)) == 0) {
						if (image_count +
						    preload_active_jobs() >=
						    BR_MAX_IMAGES) {
							preload_node = doc.nnode;
							break;
						}
						if (url[0] == '/') {
							unsigned char *data = 0;
							unsigned int len = 0;
							unsigned int t0;
							int before;

							preload_node = i + 1;
							before = image_count;
							t0 = u_ticks_ms();
							if (fetch_image(url,
									BR_IMG_FILE_MAX,
									&data, &len,
									err,
									sizeof(err)) == 0) {
								preload_decode(i, 1, data, len, 0);
								img_stat_local(before, len,
									u_ticks_ms() - t0);
							} else {
								nd->bg_img_index = -2;
							}
							continue;
						}
						w = fetch_worker_alloc(url);
						if (!w)
							return started;
						preload_node = i + 1;
						if (fetch_worker_submit(w, url,
									BR_IMG_FILE_MAX,
									0, 0, i, 1,
									err,
									sizeof(err)) != 0) {
							nd->bg_img_index = -2;
							fetch_worker_release(w);
							continue;
						}
						w->image_job = 1;
						w->deadline = u_ticks_ms() +
							BR_IMG_JOB_TIMEOUT_MS;
						/* in flight: rescans skip it */
						nd->bg_img_index = -3;
						started++;
						continue;
					}
				}
				nd->bg_img_index = -2;
			}
			preload_node++;
			continue;
		}

		if (nd->img_index != -1) {
			preload_node++;
			continue;
		}
		if (ancestor_is(i, BR_TAG_NOSCRIPT) || node_hidden(i)) {
			preload_node++;
			continue;
		}
		src = br_src(&doc, i);
		if (starts_with(src, "data:")) {
			unsigned char *data;
			unsigned int len;

			unsigned int uh = script_cache_hash(src) | 1u;
			int k;

			preload_node = i + 1;
			/* Share like a remote source: a news front page
			 * repeats a few placeholder SVGs hundreds of times
			 * (Spiegel: 286 <img>, 27 distinct), and one slot
			 * each used up BR_MAX_IMAGES. */
			for (k = 0; k < image_count; k++)
				if (images[k].state == 1 &&
				    images[k].url_hash == uh)
					break;
			if (k < image_count) {
				nd->img_index = (short)k;
				layout_valid = 0;
				image_repaint();
				continue;
			}
			if (data_url_decode(src, &data, &len) == 0) {
				preload_decode(i, 0, data, len, src);
				free(data);
			} else {
				doc.nodes[i].img_index = -2;
			}
			continue;
		}
		if (!src[0]) {
			preload_node++;
			continue;
		}
		if (resolve_link(page_url, src, url, sizeof(url)) != 0) {
			preload_node++;
			continue;
		}
		if (image_count + preload_active_jobs() >= BR_MAX_IMAGES) {
			preload_node = doc.nnode;
			break;
		}
		/* Do not stop at the first below-fold image: DOM order is
		 * not visual order, and a footer/ad image early in the DOM
		 * used to hide every later article image from the loader. */
		if (!image_preload_visible(i, 0)) {
			preload_pending = 1;
			preload_node++;
			continue;
		}

		{
			unsigned int uh = script_cache_hash(url) | 1u;
			int k;

			for (k = 0; k < image_count; k++)
				if (images[k].state == 1 &&
				    images[k].url_hash == uh)
					break;
			if (k < image_count) {
				nd->img_index = (short)k;
				layout_valid = 0;
				preload_node = i + 1;
				image_repaint();
				continue;
			}
		}
		if (url[0] == '/') {
			unsigned char *data = 0;
			unsigned int len = 0;
			unsigned int t0;
			int before;

			preload_node = i + 1;
			before = image_count;
			t0 = u_ticks_ms();
			if (fetch_image(url, BR_IMG_FILE_MAX, &data, &len,
					err, sizeof(err)) == 0) {
				preload_decode(i, 0, data, len, url);
				img_stat_local(before, len, u_ticks_ms() - t0);
			} else {
				nd->img_index = -2;
			}
			continue;
		}

		w = fetch_worker_alloc(url);
		if (!w)
			return started;
		preload_node = i + 1;
		{
			char msg[64];
			unsigned int n = 0;

			s_append(msg, &n, "Loading images ", sizeof(msg));
			s_append_dec(msg, &n,
				     (unsigned int)preload_loaded + 1,
				     sizeof(msg));
			s_append(msg, &n, "...", sizeof(msg));
			set_status_quiet(msg);
			image_repaint();
		}
		{
			int fit_w = 0, fit_h = 0;

			image_fit_size(i, &fit_w, &fit_h);
			if (!fit_w)
				fit_w = BR_IMG_LAYOUT_W;
			if (fetch_worker_submit_image(w, url, BR_IMG_FILE_MAX,
						      i, 0,
						      (unsigned int)fit_w,
						      (unsigned int)fit_h,
						      err, sizeof(err)) != 0) {
				nd->img_index = -2;
				fetch_worker_release(w);
				continue;
			}
		}
		w->image_job = 1;
		w->deadline = u_ticks_ms() + BR_IMG_JOB_TIMEOUT_MS;
		nd->img_index = -3;     /* in flight: rescans skip it */
		started++;
	}
	return started;
}

/* Report where the image batch spent its time: status bar for the headline,
 * /share/IMGSTAT for the per-image breakdown (cat it from a terminal). */
static void img_stats_report(void)
{
	char msg[80];
	static char out[BR_IMG_STAT_LOG + 512];
	unsigned int n = 0, o = 0;

	if (!img_stat_n)
		return;
	img_stat_wall = img_stat_start ?
		u_ticks_ms() - img_stat_start : 1;
	if (!img_stat_wall)
		img_stat_wall = 1;
	/* Compact on-screen form; /share/IMGSTAT has the full breakdown. */
	s_append(msg, &n, "img ", sizeof(msg));
	s_append_dec(msg, &n, (unsigned int)img_stat_n, sizeof(msg));
	s_append(msg, &n, " ", sizeof(msg));
	s_append_dec(msg, &n, img_stat_wall, sizeof(msg));
	s_append(msg, &n, "ms net ", sizeof(msg));
	s_append_dec(msg, &n, img_stat_net, sizeof(msg));
	s_append(msg, &n, " dec ", sizeof(msg));
	s_append_dec(msg, &n, img_stat_dec, sizeof(msg));
	s_append(msg, &n, " sc ", sizeof(msg));
	s_append_dec(msg, &n, img_stat_scale, sizeof(msg));
	s_append(msg, &n, " paint ", sizeof(msg));
	s_append_dec(msg, &n, img_stat_paint, sizeof(msg));
	/* Keep the page's phase breakdown and append the image summary when
	 * it fits; never hide a JS error or a truncation notice. */
	if (!post_status_error && !contains_ci(post_status_text, "truncated")) {
		unsigned int plen = s_len(post_status_text);

		if (!plen) {
			s_copy(post_status_text, msg, sizeof(post_status_text));
		} else if (plen + s_len(msg) + 4 < sizeof(post_status_text)) {
			unsigned int pn = plen;

			s_append(post_status_text, &pn, " | ",
				 sizeof(post_status_text));
			s_append(post_status_text, &pn, msg,
				 sizeof(post_status_text));
		} else {
			s_copy(post_status_text, msg, sizeof(post_status_text));
		}
		post_status_ttl = 12000;
	}

	s_append(out, &o, "browser image stats\n", sizeof(out));
	s_append(out, &o, "n=", sizeof(out));
	s_append_dec(out, &o, (unsigned int)img_stat_n, sizeof(out));
	s_append(out, &o, " wall=", sizeof(out));
	s_append_dec(out, &o, img_stat_wall, sizeof(out));
	s_append(out, &o, " net=", sizeof(out));
	s_append_dec(out, &o, img_stat_net, sizeof(out));
	s_append(out, &o, " open=", sizeof(out));
	s_append_dec(out, &o, img_stat_open, sizeof(out));
	s_append(out, &o, " first=", sizeof(out));
	s_append_dec(out, &o, img_stat_first, sizeof(out));
	s_append(out, &o, " io=", sizeof(out));
	s_append_dec(out, &o, img_stat_io, sizeof(out));
	s_append(out, &o, " dec=", sizeof(out));
	s_append_dec(out, &o, img_stat_dec, sizeof(out));
	s_append(out, &o, " scale=", sizeof(out));
	s_append_dec(out, &o, img_stat_scale, sizeof(out));
	s_append(out, &o, " paint=", sizeof(out));
	s_append_dec(out, &o, img_stat_paint, sizeof(out));
	s_append(out, &o, " reflow=", sizeof(out));
	s_append_dec(out, &o, img_stat_reflow, sizeof(out));
	s_append(out, &o, " bytes=", sizeof(out));
	s_append_dec(out, &o, img_stat_bytes, sizeof(out));
	s_append(out, &o, "\nurl bytes open first total io dec scale native bitmap\n",
		 sizeof(out));
	s_append(out, &o, img_stat_log, sizeof(out));
	u_syscall3(SYS_WRITE_FILE, (int)"/share/IMGSTAT", (int)out,
		   (int)s_len(out));
}

static void preload_step(void)
{
	int i;
	unsigned int t0;

	if (!preload_active)
		return;
	if (cancel_fetch || pending_action) {
		preload_active = 0;
		preload_pending = 0;
		fetch_workers_cancel_busy();
		return;
	}

	preload_fill_jobs();

	/* Decode completed images in a short batch instead of one per pass.
	 * A pass used to decode one image and then sleep 10 ms, so a page of
	 * small icons trickled in at the decode rate.  The budget keeps a
	 * single huge JPEG from monopolising the UI while small images
	 * finish together. */
	t0 = u_ticks_ms();
	for (i = 0; i < FETCH_WORKERS; i++) {
		if (!fetch_workers[i].busy)
			continue;
		if (preload_finish_worker(&fetch_workers[i]) &&
		    u_ticks_ms() - t0 >= BR_IMG_DECODE_BUDGET_MS)
			break;
	}

	if (preload_active && preload_node >= doc.nnode &&
	    preload_active_jobs() == 0) {
		preload_active = 0;
		if (preload_pending) {
			preload_scroll = page_scroll.offset;
			preload_scroll_gen = scroll_generation;
		} else {
			preload_pending = 0;
		}
		/* Keep the now idle helpers and their connections; a later
		 * navigation reuses them.  They exit after ten idle seconds,
		 * and losing window focus stops them at once. */
		if (img_repaint_pending) {
			img_repaint_pending = 0;
			ngui_invalidate(&ui);
		}
		img_stats_report();
		set_status(post_status_text, post_status_error, post_status_ttl);
		ngui_invalidate(&ui);
	}
}

/* Set by navigate() when it turned a typed bare host into https://; the next
 * load_page() consumes it and may retry over http. */
static int nav_https_upgraded;

/* Errors that mean "https is not served here" rather than "the site is
 * down": a refused/reset/unanswered port 443 or a failed TLS handshake. */
static int https_fallback_error(int e)
{
	return e == UHTTP_ERR_REFUSED || e == UHTTP_ERR_TIMEOUT ||
	       e == UHTTP_ERR_TLS || e == UHTTP_ERR_CONNECT ||
	       e == UHTTP_ERR_RESET;
}

static void history_push(const char *url)
{
	if (!url || !url[0])
		return;
	if (hist_len > 0 && hist_pos >= 0 && hist_pos < hist_len &&
	    s_eq(history[hist_pos].url, url))
		return;
	if (hist_len > 0 && hist_pos + 1 < hist_len)
		hist_len = hist_pos + 1;
	if (hist_len < BR_HISTORY) {
		hist_pos = hist_len;
		hist_len++;
	} else {
		int i;

		for (i = 1; i < BR_HISTORY; i++)
			history[i - 1] = history[i];
		hist_pos = BR_HISTORY - 1;
	}
	s_copy(history[hist_pos].url, url, BR_URL_MAX);
	history[hist_pos].state[0] = '\0';
	history[hist_pos].doc = doc_gen;
}

/* History API pushState/replaceState: update the current entry's URL and
 * serialized state in place without loading, and reflect the new URL in the
 * page and address bar. */
static int history_update(const char *url, const char *state, int replace)
{
	unsigned int slen = state ? (unsigned int)strlen(state) : 0;

	if (!url || !url[0] || s_len(url) >= BR_URL_MAX)
		return -1;
	if (slen >= BR_HIST_STATE_MAX)
		return -1;
	if (hist_len <= 0 || hist_pos < 0 || hist_pos >= hist_len) {
		hist_len = 1;
		hist_pos = 0;
		history[0].url[0] = '\0';
		history[0].state[0] = '\0';
		history[0].doc = doc_gen;
	}
	if (!replace) {
		if (hist_pos + 1 < hist_len)
			hist_len = hist_pos + 1;
		if (hist_len < BR_HISTORY) {
			hist_pos = hist_len;
			hist_len++;
		} else {
			int i;

			for (i = 1; i < BR_HISTORY; i++)
				history[i - 1] = history[i];
			hist_pos = BR_HISTORY - 1;
		}
		history[hist_pos].state[0] = '\0';
	}
	s_copy(history[hist_pos].url, url, BR_URL_MAX);
	s_copy(history[hist_pos].state, state ? state : "",
	       BR_HIST_STATE_MAX);
	history[hist_pos].doc = doc_gen;
	s_copy(page_url, url, sizeof(page_url));
	s_copy(url_in.text, page_url, NGUI_INPUT_MAX);
	url_in.len = s_len(url_in.text);
	url_in.cursor = url_in.len;
	url_in.scroll = 0;
	ngui_invalidate(&ui);
	return 0;
}

static const char *fragment_of(const char *u)
{
	while (*u && *u != '#')
		u++;
	return u;
}

static void load_page(const char *url, int local, int push)
{
	unsigned char *body = 0;
	unsigned int len = 0;
	int truncated = 0;
	struct img_info image_info;
	char ctype[64];
	char final[BR_URL_MAX];
	char err[80];
	const char *detail = 0;
	const char *post = pending_post_is ? pending_post : 0;
	unsigned int post_len = pending_post_len;
	unsigned int page_open_ms = 0, page_first_ms = 0, page_total_ms = 0;
	/* Phase timings for the status line: where a slow load spends it. */
	unsigned int t_start = u_ticks_ms(), t_fetch = 0, t_parse = 0;
	unsigned int t_css = 0, t_paint = 0, t_js = 0, t_mark;
	unsigned int w_css = 0, w_js = 0;
	int upgraded = nav_https_upgraded;
	int retried = 0;
	int media_page = 0;
	char media_label[96];
	char *media_html = 0;
	unsigned int media_html_len = 0;
	int page_status = 0;
	int rv;

	nav_https_upgraded = 0;
	final[0] = '\0';
	pending_post_len = 0;
	pending_post_is = 0;
	cancel_fetch = 0;
	preload_active = 0;
	preload_pending = 0;
	media_stop_all();
	fetch_workers_prepare_nav(url);

	js_browser_stop();
	js_last_status[0] = '\0';
	js_last_error = 0;
	heap_clear();
	image_reset();
	form_reset_state();
	layout_valid = 0;
	page_scroll.offset = 0;
	page_scroll.dragging = 0;
	fragment_scrolled = 0;
	page_title[0] = '\0';
	page_loading = 1;
	page_is_local = local;
	s_copy(page_url, url, sizeof(page_url));
	s_copy(url_in.text, page_url, NGUI_INPUT_MAX);
	url_in.len = s_len(url_in.text);
	url_in.cursor = url_in.len;
	url_in.scroll = 0;
	ngui_set_focus(&ui, 0);
	if (final[0])
		final[0] = '\0';
	doc_gen++;
	if (!push && hist_len > 0 && hist_pos >= 0 && hist_pos < hist_len)
		history[hist_pos].doc = doc_gen;
	if (push)
		history_push(url);
	set_status("Loading...", 0, 0);
	ngui_invalidate(&ui);
	/* heap_clear() detaches the fonts, so attach them again before the
	 * first frame or the URL bar flashes in the 8x16 bitmap fallback. */
	if (heap_start() != 0) {
		show_error("Out of memory", "Cannot allocate the page buffer");
		return;
	}
	base_url[0] = '\0';
	br_parse_plain(&doc, "", 0);    /* blank while loading */
	ngui_font_attach(&ui);
	redraw_now();
	browser_rules_alloc();
	rv = 0;
	if (media_is_audio_url(url)) {
		/* A direct audio link: synthesize the player page here and let
		 * the engine fetch/read the track, because an audio file is
		 * far larger than the 2 MB page cap. */
		media_html = media_page_html(url, media_label,
					     sizeof(media_label));
		if (!media_html) {
			show_error("Out of memory",
				   "Cannot open the audio file");
			return;
		}
		media_page = 1;
		media_html_len = (unsigned int)s_len(media_html);
		body = (unsigned char *)media_html;
		len = media_html_len;
		local = url[0] == '/';
		s_copy(ctype, "text/html", sizeof(ctype));
		s_copy(final, url, sizeof(final));
	} else {
		rv = read_url(url, BR_PAGE_MAX, &body, &len, &local, ctype,
			      sizeof(ctype), final, sizeof(final), err,
			      sizeof(err), &truncated, post, post_len);
	}
	if (rv != 0 && rv != FETCH_ABORT && !local && !retried &&
	    fetch_last_error == UHTTP_ERR_DNS) {
		/* A busy previous page can leave the receiver ring full just
		 * long enough to lose a DNS reply.  Tear the old helpers down
		 * and try once more before giving up. */
		retried = 1;
		fetch_workers_stop_all();
		u_sleep_ms(500);
		rv = read_url(url, BR_PAGE_MAX, &body, &len, &local, ctype,
			     sizeof(ctype), final, sizeof(final), err,
			     sizeof(err), &truncated, post, post_len);
	}
	if (rv == FETCH_ABORT)
		return;
	/* The body stays for the page's lifetime (inline <script> bodies are
	 * offsets into it, doc.script_src); give the unused rest of its
	 * BR_PAGE_MAX buffer back to the page heap. */
	if (rv == 0 && body && len + 1 < BR_PAGE_MAX) {
		unsigned char *fit = (unsigned char *)realloc(body, len + 1);

		if (fit)
			body = fit;
	}
	t_fetch = u_ticks_ms() - t_start;
	/* Capture the page timing before CSS/script/image fetches overwrite the
	 * shared fetch_meta block. */
	if (rv == 0 && !local) {
		page_status = fetch_meta.status;
		page_open_ms = fetch_meta.open_ms;
		page_first_ms = fetch_meta.first_ms;
		page_total_ms = fetch_meta.total_ms;
	}
	if (rv != 0 && upgraded && !local && starts_with(url, "https://") &&
	    https_fallback_error(fetch_last_error)) {
		char http_url[BR_URL_MAX];
		unsigned int n = 0;

		s_append(http_url, &n, "http://", sizeof(http_url));
		s_append(http_url, &n, url + 8, sizeof(http_url));
		/* Replace the https entry instead of adding a second one. */
		if (push && hist_pos >= 0 && hist_pos < hist_len &&
		    s_eq(history[hist_pos].url, url))
			s_copy(history[hist_pos].url, http_url, BR_URL_MAX);
		load_page(http_url, 0, 0);
		return;
	}
	if (rv != 0) {
		detail = err;
		show_error("Cannot load this page", detail);
		s_copy(url_in.text, page_url, NGUI_INPUT_MAX);
		url_in.len = s_len(url_in.text);
		url_in.cursor = url_in.len;
		url_in.scroll = 0;
		return;
	}
	if (!local)
		origin_cache_learn(url, final[0] ? final : url);
	page_is_local = local;
	if (final[0]) {
		s_copy(page_url, final, sizeof(page_url));
		s_copy(url_in.text, page_url, NGUI_INPUT_MAX);
		url_in.len = s_len(url_in.text);
		url_in.cursor = url_in.len;
		url_in.scroll = 0;
	}
	if (!local && page_status_blocks(page_status)) {
		char title[24];
		char status_detail[128];

		snprintf(title, sizeof(title), "HTTP %d", page_status);
		snprintf(status_detail, sizeof(status_detail),
			 "The site refused the request%s.",
			 page_status == 403 ? " (possibly bot protection)" : "");
		read_url_free(body);
		body = 0;
		show_error(title, status_detail);
		return;
	}

	/* A server that labels an extensionless URL as audio: replace the
	 * (truncated) page body with the same player page the direct-link
	 * path builds.  The engine fetches the track itself. */
	if (!media_page && contains_ci(ctype, "audio/") && body) {
		char *html = media_page_html(final[0] ? final : url,
					     media_label,
					     sizeof(media_label));

		if (html) {
			media_page = 1;
			body = (unsigned char *)html;
			len = (unsigned int)s_len(html);
			s_copy(ctype, "text/html", sizeof(ctype));
		}
	}

	page_theme_set(0);
	if (contains_ci(ctype, "text/plain")) {
		br_parse_plain(&doc, (const char *)body, len);

	} else if (contains_ci(ctype, "image/") ||
		   (!contains_ci(ctype, "text/html") &&
		    img_sniff(body, len, &image_info) == 0)) {
		unsigned int node = br_parse_image_doc(&doc, page_url);
		if (node)
			decode_direct_image(body, len, node);
		s_copy(page_title, "Image", sizeof(page_title));
	} else {
		br_set_viewport(ui.w);
		t_mark = u_ticks_ms();
		br_parse(&doc, (const char *)body, len);
		t_parse = u_ticks_ms() - t_mark;
		/* The first <base href> sets the document base URL. */
		{
			unsigned int bi;

			for (bi = 1; bi < doc.nnode; bi++)
				if (doc.nodes[bi].type == BR_NODE_ELEM &&
				    doc.nodes[bi].tag == BR_TAG_BASE &&
				    br_href(&doc, bi)[0]) {
					char tmp[BR_URL_MAX];

					if (resolve_link(page_url,
							 br_href(&doc, bi), tmp,
							 sizeof(tmp)) == 0)
						s_copy(base_url, tmp,
						       sizeof(base_url));
					break;
				}
		}
		s_copy(page_title, doc.title[0] ? doc.title : page_url,
		       sizeof(page_title));
		t_mark = u_ticks_ms();
		w_css = prof_wait_ms;
		if (load_stylesheets() == FETCH_ABORT)
			return;
		t_css = u_ticks_ms() - t_mark;
		w_css = prof_wait_ms - w_css;
		if (pending_action)
			return;
	}
	preload_begin();
	page_loading = 0;
	hist_visit(page_url, page_title);
	s_copy(url_in.text, page_url, NGUI_INPUT_MAX);
	url_in.len = s_len(url_in.text);
	url_in.cursor = url_in.len;
	url_in.scroll = 0;
	ngui_set_focus(&ui, 0);

	/* Paint the parsed page before fetching/running scripts.  A slow
	 * remote <script src> then does not hide the page behind the loading
	 * screen; the fetch helper pumps this UI while it waits. */
	set_status("Loading scripts...", 0, 0);
	t_mark = u_ticks_ms();
	redraw_now();
	t_paint = u_ticks_ms() - t_mark;
	/* Start <audio autoplay> once the player box has a laid-out rect and
	 * a painted frame.  A failed or cancelled load leaves the page as it
	 * is; the status bar names the reason. */
	media_autoplay();
	if (pending_action)
		return;
	/* Start one image download before the scripts.  The other workers
	 * fetch the external script bodies in parallel, and the remaining
	 * images start as soon as the script phase ends. */
	preload_max_jobs = 1;
	fetch_keep_page_conn = 1;
	preload_fill_jobs();
	fetch_keep_page_conn = 0;
	preload_wait = 0;
	t_mark = u_ticks_ms();
	w_js = prof_wait_ms;
	run_page_scripts();
	t_js = u_ticks_ms() - t_mark;
	w_js = prof_wait_ms - w_js;
	preload_max_jobs = FETCH_WORKERS;
	if (pending_action)
		return;

	/* "Loaded in 2410 ms: page 84 (headers 69), parse 40, css 310 (net
	 * 250), paint 220, js 1750 (net 900)" -- the phases of this load, and
	 * how much of the css/js phases was spent waiting for the network. */
	load_timing[0] = '\0';
	if (page_total_ms) {
		unsigned int n = 0;
		static const char *const names[] = {
			", parse ", ", css ", ", paint ", ", js "
		};
		unsigned int vals[4], nets[4];
		int k;

		vals[0] = t_parse;
		vals[1] = t_css;
		vals[2] = t_paint;
		vals[3] = t_js;
		nets[0] = nets[2] = 0;
		nets[1] = w_css;
		nets[3] = w_js;
		(void)page_first_ms;
		if (starts_with(page_url, "https://"))
			s_append(load_timing, &n, "HTTPS (not verified), ",
				 sizeof(load_timing));
		s_append(load_timing, &n, "Loaded in ", sizeof(load_timing));
		s_append_dec(load_timing, &n, u_ticks_ms() - t_start,
			     sizeof(load_timing));
		s_append(load_timing, &n, " ms: page ", sizeof(load_timing));
		s_append_dec(load_timing, &n, t_fetch, sizeof(load_timing));
		s_append(load_timing, &n, " (headers ", sizeof(load_timing));
		s_append_dec(load_timing, &n, page_open_ms,
			     sizeof(load_timing));
		s_append(load_timing, &n, ")", sizeof(load_timing));
		for (k = 0; k < 4; k++) {
			s_append(load_timing, &n, names[k],
				 sizeof(load_timing));
			s_append_dec(load_timing, &n, vals[k],
				     sizeof(load_timing));
			if (nets[k]) {
				s_append(load_timing, &n, " (net ",
					 sizeof(load_timing));
				s_append_dec(load_timing, &n, nets[k],
					     sizeof(load_timing));
				s_append(load_timing, &n, ")",
					 sizeof(load_timing));
			}
		}
		/* The same line on the private tty: browser-linux prints it,
		 * NebOS drains and discards it. */
		u_puts("[load] ");
		u_puts(load_timing);
		u_puts("\n");
	}

	post_status_text[0] = '\0';
	post_status_error = 0;
	post_status_ttl = 0;
	if (js_last_status[0]) {
		s_copy(post_status_text, js_last_status,
		       sizeof(post_status_text));
		post_status_error = js_last_error;
		post_status_ttl = 8000;
	} else if (truncated) {
		s_copy(post_status_text, "Page truncated at the buffer limit",
		       sizeof(post_status_text));
		post_status_ttl = 6000;
	} else if (doc.truncated) {
		s_copy(post_status_text, "Page truncated by the parser",
		       sizeof(post_status_text));
		post_status_ttl = 6000;
	} else if (load_timing[0]) {
		s_copy(post_status_text, load_timing,
		       sizeof(post_status_text));
		post_status_ttl = 12000;
	} else if (starts_with(page_url, "https://")) {
		s_copy(post_status_text, "HTTPS: certificate NOT verified",
		       sizeof(post_status_text));
		post_status_ttl = 6000;
	}
	set_status(post_status_text, post_status_error, post_status_ttl);
	ngui_invalidate(&ui);
}

static void load_home(int push)
{
	pending_post_len = 0;
	pending_post_is = 0;
	cancel_fetch = 0;
	preload_active = 0;
	preload_pending = 0;
	media_stop_all();
	js_browser_stop();
	js_last_status[0] = '\0';
	js_last_error = 0;
	heap_clear();
	image_reset();
	form_reset_state();
	layout_valid = 0;
	page_scroll.offset = 0;
	page_scroll.dragging = 0;
	fragment_scrolled = 0;
	page_loading = 1;
	page_is_local = 0;
	s_copy(page_url, "about:home", sizeof(page_url));
	s_copy(url_in.text, page_url, NGUI_INPUT_MAX);
	url_in.len = s_len(url_in.text);
	url_in.cursor = url_in.len;
	url_in.scroll = 0;
	ngui_set_focus(&ui, 0);
	doc_gen++;
	if (!push && hist_len > 0 && hist_pos >= 0 && hist_pos < hist_len)
		history[hist_pos].doc = doc_gen;
	if (push)
		history_push(page_url);
	ngui_invalidate(&ui);
	/* See load_page(): reattach the fonts before the first redraw. */
	if (heap_start() != 0) {
		show_error("Out of memory", "Cannot allocate the browser heap");
		return;
	}
	base_url[0] = '\0';
	br_parse_plain(&doc, "", 0);
	ngui_font_attach(&ui);
	redraw_now();
	browser_rules_alloc();
	{
		static const char home[] =
			"<html><head><title>NebOS Browser</title><style>"
			"body { margin: 10px; color: #e4e6f0; }"
			"h1 { color: #7fb0ff; }"
			".box { background-color: #262b3a; margin: 12px; "
			"padding: 10px; }"
			"a { color: #7fb0ff; }"
			"pre { background-color: #32384a; }"
			"</style></head><body>"
			"<h1>NebOS Browser</h1>"
			"<p>A small HTML/CSS browser built on <b>ngui</b>, the "
			"shared HTTP client and the image library.</p>"
			"<div class=\"box\"><b>Try:</b>"
			"<ul><li><a href=\"/floppy1/DEMO.HTM\">/"
			"floppy1/DEMO.HTM</a> on the root floppy</li>"
			"<li><a href=\"/floppy1/JS.HTM\">/"
			"floppy1/JS.HTM</a> inline JavaScript demo</li>"
			"<li><a href=\"http://10.0.2.2:8000/\">"
			"http://10.0.2.2:8000/</a> on the QEMU host</li>"
			"<li><a href=\"https://example.com/\">"
			"https://example.com/</a> (TLS, not verified)</li>"
			"</ul></div>"
			"<p>Type a URL or a search term in the bar above.  Esc closes the "
			"window, Ctrl+L selects the address bar.</p>"
			"<pre>javascript: inline + external scripts (limited DOM)\nforms: not supported"
			"\nimages: PNG JPEG GIF BMP TGA PNM ICO</pre>"
			"</body></html>";
		br_set_viewport(ui.w);
		br_parse(&doc, home, sizeof(home) - 1);
		page_theme_set(0);
		br_parse_inline_css(&doc);
		br_reset_styles(&doc);
		s_copy(page_title, doc.title, sizeof(page_title));
	}
	post_status_text[0] = '\0';
	post_status_error = 0;
	post_status_ttl = 0;
	page_loading = 0;
	set_status("", 0, 0);
	s_copy(url_in.text, page_url, NGUI_INPUT_MAX);
	url_in.len = s_len(url_in.text);
	url_in.cursor = url_in.len;
	url_in.scroll = 0;
	ngui_set_focus(&ui, 0);
	ngui_invalidate(&ui);
}

/* Extensions the browser opens from the local filesystem.  A dotted input
 * with one of these still resolves relative to the cwd. */
static int local_file_ext(const char *s)
{
	static const char *const exts[] = {
		"htm", "html", "txt", "text", "md", "css", "js", "json", "xml",
		"png", "jpg", "jpeg", "gif", "bmp", "tga", "ppm", "pgm", "pbm",
		"ico", "cur", "pam", "svg", "elf", "bin", "ttf", "log", "ini",
		"cfg", "conf", 0
	};
	unsigned int i = 0, start = 0, len = 0, e;

	while (s[i] && s[i] != '/' && s[i] != ':' && s[i] != '?' &&
	       s[i] != '#') {
		if (s[i] == '.') {
			start = i + 1;
			len = 0;
		} else if (start) {
			len++;
		}
		i++;
	}
	if (!len)
		return 0;
	for (e = 0; exts[e]; e++) {
		const char *x = exts[e];
		unsigned int xn = s_len(x), k;

		if (xn != len)
			continue;
		for (k = 0; k < len; k++) {
			char a = s[start + k];

			if (a >= 'A' && a <= 'Z')
				a = (char)(a - 'A' + 'a');
			if (a != x[k])
				break;
		}
		if (k == len)
			return 1;
	}
	return 0;
}

/* A dotted first component (cloudron.io) is a hostname, not a local file.
 * Skipping the VFS stat keeps a slow FAT/floppy lookup off the path from
 * Enter to the first network request. */
static int looks_like_host(const char *s)
{
	unsigned int i = 0;
	int dot = 0;

	while (s[i] && s[i] != '/' && s[i] != '?' && s[i] != '#' &&
	       s[i] != ':') {
		char c = s[i];

		if (c == '.') {
			dot = 1;
		} else if (!((c >= 'a' && c <= 'z') ||
			     (c >= 'A' && c <= 'Z') ||
			     (c >= '0' && c <= '9') ||
			     c == '-' || c == '_')) {
			return 0;
		}
		i++;
	}
	return dot && i > 0 && !local_file_ext(s);
}

static void load_remote(const char *url, int push)
{
	char canon[BR_URL_MAX];

	s_copy(canon, url, sizeof(canon));
	origin_cache_apply(canon, sizeof(canon));
	load_page(canon, 0, push);
}

/* Address-bar input that is not a URL, a local file or a host is a search
 * term.  Marginalia Search answers a plain GET with server-rendered results
 * (no JavaScript, no account, an independent index); the big engines either
 * need a script to fetch their results or answer a server with a CAPTCHA.
 * form_url_append() (a form helper below) is the query encoder. */
#define BR_SEARCH_PREFIX "https://marginalia-search.com/search?query="

static void form_url_append(char *dst, unsigned int *n, unsigned int cap,
			    const char *s);

/* A phrase is always a search term: no host name can contain a space.  A
 * single word is one too unless it is a dotted host (cloudron.io) or a
 * host:port pair (localhost:8080), which stay navigation targets. */
static int looks_like_search(const char *s)
{
	unsigned int i;
	int colon = 0;

	for (i = 0; s[i]; i++) {
		if (s[i] == ' ' || s[i] == '\t')
			return 1;
		if (s[i] == ':')
			colon = 1;
	}
	return !colon && !looks_like_host(s);
}

static void search_for(const char *q, int push)
{
	char url[BR_URL_MAX];
	unsigned int n = 0;

	s_append(url, &n, BR_SEARCH_PREFIX, sizeof(url));
	form_url_append(url, &n, sizeof(url), q);
	load_remote(url, push);
}

static void navigate(const char *input, int push)
{
	char target[BR_URL_MAX];
	char *t;

	if (!input)
		return;
	ctx_open = 0;
	dl_panel_open = 0;
	s_copy(target, input, sizeof(target));
	t = trim(target);
	if (!t[0])
		return;
	if (s_eq(t, "about:home")) {
		load_home(push);
		return;
	}
	if (starts_with(t, "file://")) {
		make_abs_local(t + 7, target, sizeof(target));
		load_page(target, 1, push);
		return;
	}
	if (is_http(t)) {
		load_remote(t, push);
		return;
	}
	if (t[0] == '/') {
		make_abs_local(t, target, sizeof(target));
		load_page(target, 1, push);
		return;
	}
	if (!looks_like_host(t)) {
		struct sys_stat st;

		if (u_stat(t, &st) == 0 && !st.is_dir) {
			make_abs_local(t, target, sizeof(target));
			load_page(target, 1, push);
			return;
		}
		if (looks_like_search(t)) {
			search_for(t, push);
			return;
		}
	}
	{
		/* A typed bare host tries https first: nearly every site
		 * redirects http -> https anyway, and that hop costs a whole
		 * extra connection.  load_page() falls back to http when the
		 * https connection itself fails. */
		char with_scheme[BR_URL_MAX];
		unsigned int n = 0;
		s_append(with_scheme, &n, "https://", sizeof(with_scheme));
		s_append(with_scheme, &n, t, sizeof(with_scheme));
		nav_https_upgraded = 1;
		load_remote(with_scheme, push);
	}
}

/* Move to another session-history entry.  Entries created in the current
 * document (pushState/replaceState, fragment navigations) update the URL,
 * state and page in place and fire popstate; entries from an earlier
 * document load normally (the new document sees its saved history.state). */
static void history_traverse_to(int np)
{
	char old[BR_URL_MAX];
	const char *oldfrag, *newfrag;
	int frag_changed;

	if (np < 0 || np >= hist_len || np == hist_pos)
		return;
	s_copy(old, page_url, sizeof(old));
	hist_pos = np;
	if (history[hist_pos].doc == doc_gen) {
		oldfrag = fragment_of(old);
		newfrag = fragment_of(history[hist_pos].url);
		frag_changed = !s_eq(oldfrag, newfrag);
		page_set_fragment(history[hist_pos].url, 0);
		if (js_browser_active()) {
			js_browser_history_event(history[hist_pos].state);
			if (frag_changed)
				js_browser_hashchange();
		}
	} else {
		navigate(history[hist_pos].url, 0);
	}
}

static void history_traverse_delta(int delta)
{
	int np;

	if (delta == 0) {
		if (s_eq(page_url, "about:home"))
			load_home(0);
		else
			navigate(page_url, 0);
		return;
	}
	np = hist_pos + delta;
	if (np < 0 || np >= hist_len)
		return;
	history_traverse_to(np);
}

/* ---- layout ---- */

static struct ufont_face *face_for(unsigned int family, int bold, int italic)
{
	unsigned int id;

	if (!family || family > BR_MAX_FACES)
		return 0;
	{
		int cls = bold == 2 ? 2 : bold ? 1 : 0;

		id = font_pick[family - 1][(cls * 2) | (italic ? 1 : 0)];
	}
	return id ? font_faces[id - 1] : 0;
}

static struct ufont_face *style_face(const struct br_style *st)
{
	return st ? face_for(st->font_face, st->bold, st->italic) : 0;
}

static struct ufont_face *run_face(const struct lay_run *r)
{
	return face_for(r->font_face, r->bold, r->italic);
}

static int face_synth_bold(unsigned int family, int bold, int italic)
{
	int cls;

	if (!family || family > BR_MAX_FACES || bold != 1)
		return 0;
	cls = 1;
	return font_pick_synth[family - 1][(cls * 2) | (italic ? 1 : 0)];
}

static int style_synth_bold(const struct br_style *st)
{
	return st ? face_synth_bold(st->font_face, st->bold, st->italic) : 0;
}

static int run_synth_bold(const struct lay_run *r)
{
	return r ? face_synth_bold(r->font_face, r->bold, r->italic) : 0;
}

static unsigned int face_text_width(struct ngui *gui,
				    const struct br_style *st,
				    const char *s, unsigned int n)
{
	return ngui_text_width_face_utf8(gui, style_face(st), s, n,
					 st->font_px, st->bold == 1, st->italic,
					 st->mono);
}

static int face_line_height(struct ngui *gui, const struct br_style *st)
{
	return ngui_text_line_height_face(gui, style_face(st), st->font_px,
					  st->mono);
}

static unsigned int run_text_width(struct ngui *gui,
				   const struct lay_run *r,
				   const char *s, unsigned int n)
{
	return ngui_text_width_face_utf8(gui, run_face(r), s, n, r->font_px,
					 r->bold == 1, r->italic, r->mono);
}

static int run_line_height(struct ngui *gui, const struct lay_run *r)
{
	return ngui_text_line_height_face(gui, run_face(r), r->font_px,
					  r->mono);
}

static int run_ascent(struct ngui *gui, const struct lay_run *r)
{
	return ngui_text_ascent_face(gui, run_face(r), r->font_px, r->mono);
}

/* A page with author CSS gets the canvas a normal browser gives it: black
 * text on white, links blue, a light <pre> panel.  Its stylesheet was
 * written against that default (BBC sets no body colour and paints dark
 * text and a white header over it, which left dark text on the dark NebOS
 * canvas).  A page without any CSS keeps the dark theme. */
static int page_light;

static void page_theme_set(int light)
{
	page_light = light;
	if (light)
		br_set_theme(0x0000, 0xFFFF, 0xEF5D, 0x001B);
	else
		br_set_theme(ui.theme.text, ui.theme.bg, ui.theme.panel,
			     ui.theme.accent);
}

static struct br_style base_style(void)
{
	struct br_style s = { 0 };

	s.color = page_light ? 0x0000 : ui.theme.text;
	s.bg = page_light ? 0xFFFF : ui.theme.bg;
	s.has_bg = 0;
	for (int i = 0; i < 4; i++) {
		s.border_c[i] = 0;
		s.border_w[i] = 0;
		s.border_s[i] = BR_BORDER_SOLID;
	}
	s.font_px = 16;
	s.bold = 0;
	s.italic = 0;
	s.mono = 0;
	s.underline = 0;
	s.strike = 0;
	s.overline = 0;
	s.align = BR_ALIGN_LEFT;
	s.display = BR_DISPLAY_BLOCK;
	s.no_bullet = 0;
	s.list_style = BR_LIST_AUTO;
	s.uppercase = 0;
	s.width_kind = s.max_width_kind = s.min_width_kind = 0;
	s.height_kind = s.min_height_kind = s.max_height_kind = 0;
	s.width = s.max_width = s.min_width = 0;
	s.height = s.min_height = s.max_height = 0;
	s.box_sizing = 0;
	s.ml_auto = s.mr_auto = 0;
	s.line_h_pct = 0;
	s.line_h_px = 0;
	s.mt = s.mb = s.ml = s.mr = 0;
	s.pt = s.pb = s.pl = s.pr = 0;
	return s;
}

/* The style node 0's children inherit.  Node 0 is the first parsed node:
 * a minified page that starts `<!doctype html><html ...>` makes it the
 * <html> element itself, and the layout walks only its children, so its
 * own cascade (html { color; font } -- Docusaurus/Infima put the page
 * colour and font there) used to be skipped and the theme defaults showed
 * through.  Only inherited properties are taken: the root's box (margins,
 * display, background) is not a container style for its children here. */
static struct br_style root_style(void)
{
	struct br_style base = base_style(), st;

	if (!doc.nnode || doc.nodes[doc.root].type != BR_NODE_ELEM ||
	    doc.nodes[doc.root].tag != BR_TAG_HTML)
		return base;
	br_style_for(&doc, doc.root, &base, &st);
	base.color = st.color;
	base.font_px = st.font_px;
	base.bold = st.bold;
	base.italic = st.italic;
	base.mono = st.mono;
	base.font_face = st.font_face;
	base.align = st.align;
	base.line_h_pct = st.line_h_pct;
	base.line_h_px = st.line_h_px;
	base.nowrap = st.nowrap;
	base.uppercase = st.uppercase;
	base.cursor = st.cursor;
	base.vis_hidden = st.vis_hidden;
	base.fill_mode = st.fill_mode;
	base.fill = st.fill;
	base.stroke_mode = st.stroke_mode;
	base.stroke = st.stroke;
	base.stroke_w = st.stroke_w;
	base.fill_evenodd = st.fill_evenodd;
	return base;
}

/* Resolve a margin/padding raw value.  Percentages use the containing
 * block width for all four sides, as CSS specifies. */
static int css_mp_px(const struct br_style *st, int v, int unit, int base)
{
	if (unit == 1)
		return base * v / 10000;
	if (unit == 2)
		return st->font_px * v / 100;
	if (unit == 3)
		return (int)br_root_font_px() * v / 100;
	if (unit == 4)
		return 0;
	return v;
}

static int mp_px(const struct br_style *st, int side, int base)
{
	int raw;

	switch (side) {
	case 0: raw = st->mt; break;
	case 1: raw = st->mr; break;
	case 2: raw = st->mb; break;
	case 3: raw = st->ml; break;
	case 4: raw = st->pt; break;
	case 5: raw = st->pr; break;
	case 6: raw = st->pb; break;
	default: raw = st->pl; break;
	}
	if (st->mp_unit[side] == 5)
		raw = base * raw / 100 + st->mp_calc_px[side];
	else
		raw = css_mp_px(st, raw, st->mp_unit[side], base);
	/* Padding is never negative (CSS drops such a value; a calc() that
	 * only turns negative at this width clamps).  LWN's centring calc
	 * otherwise pushed its whole column off the left edge. */
	if (side >= 4 && raw < 0)
		raw = 0;
	return raw;
}

static int style_width_px(const struct br_style *st, int base)
{
	if (st->width_kind == 1)
		return st->width;
	if (st->width_kind == 2)
		return base * (int)st->width / 100;
	if (st->width_kind == 3)
		return base * st->width_calc_pct / 100 + st->width_calc_px;
	return 0;
}

/* Position offsets: 0 left, 1 top, 2 right, 3 bottom.  Percentage values
 * are stored in hundredths of a percent and resolve against the containing
 * block width (left/right) or height (top/bottom) during layout. */
static int style_offset_px(const struct br_style *st, int which, int base)
{
	int v;
	unsigned char pct;

	switch (which) {
	case 0: v = st->left; pct = st->left_pct; break;
	case 1: v = st->top; pct = st->top_pct; break;
	case 2: v = st->right; pct = st->right_pct; break;
	default: v = st->bottom; pct = st->bottom_pct; break;
	}
	return pct ? base * v / 10000 : v;
}

static int style_height_px(const struct br_style *st, int base)
{
	if (st->height_kind == 1)
		return st->height;
	if (st->height_kind == 2)
		return base * (int)st->height / 100;
	if (st->height_kind == 3)
		return base * st->height_calc_pct / 100 + st->height_calc_px;
	return 0;
}

static int css_size(unsigned char kind, int val, int base)
{
	if (kind == 1)
		return val;
	if (kind == 2)
		return base * val / 100;
	return -1;
}

static void draw_border_side(struct ngui *ui, int x, int y, int len,
			     int thick, int horizontal, unsigned short color,
			     unsigned char style)
{
	int pos;

	if (len <= 0 || thick <= 0)
		return;
	if (style != BR_BORDER_DASHED && style != BR_BORDER_DOTTED) {
		if (horizontal)
			ngui_fill_rect(ui, (struct ngui_rect){
				x, y, len, thick}, color);
		else
			ngui_fill_rect(ui, (struct ngui_rect){
				x, y, thick, len}, color);
		return;
	}
	for (pos = 0; pos < len; pos += style == BR_BORDER_DASHED ? 7 : 5) {
		int seg = len - pos;

		if (seg > (style == BR_BORDER_DASHED ? 4 : 2))
			seg = style == BR_BORDER_DASHED ? 4 : 2;
		if (horizontal)
			ngui_fill_rect(ui, (struct ngui_rect){
				x + pos, y, seg, thick}, color);
		else
			ngui_fill_rect(ui, (struct ngui_rect){
				x, y + pos, thick, seg}, color);
	}
}

static void draw_border_box(struct ngui *ui, struct ngui_rect r,
			    const struct br_style *st)
{
	int top = st->border_w[0], right = st->border_w[1];
	int bottom = st->border_w[2], left = st->border_w[3];

	if (r.w <= 0 || r.h <= 0)
		return;
	if (top >= r.h || bottom >= r.h || left >= r.w || right >= r.w) {
		int i;

		for (i = 0; i < 4; i++)
			if (st->border_w[i] && !st->border_t[i]) {
				ngui_fill_rect(ui, r, st->border_c[i]);
				break;
			}
		return;
	}
	if (top && !st->border_t[0])
		draw_border_side(ui, r.x, r.y, r.w, top, 1,
				 st->border_c[0], st->border_s[0]);
	if (bottom && !st->border_t[2])
		draw_border_side(ui, r.x, r.y + r.h - bottom, r.w, bottom, 1,
				 st->border_c[2], st->border_s[2]);
	if (left && !st->border_t[3])
		draw_border_side(ui, r.x, r.y + top, r.h - top - bottom,
				 left, 0, st->border_c[3], st->border_s[3]);
	if (right && !st->border_t[1])
		draw_border_side(ui, r.x + r.w - right, r.y + top,
				 r.h - top - bottom, right, 0,
				 st->border_c[1], st->border_s[1]);
}

static void transform_origin(const struct br_style *st, int w, int h,
			    int *ox, int *oy)
{
	*ox = st->origin_x_kind ? w * st->origin_x / 100 : st->origin_x;
	*oy = st->origin_y_kind ? h * st->origin_y / 100 : st->origin_y;
}

static unsigned short blend_rgb565(unsigned short d, unsigned short s,
				   unsigned int a)
{
	unsigned int dr, dg, db, sr, sg, sb;

	if (a >= 255)
		return s;
	dr = (d >> 11) & 31;
	dg = (d >> 5) & 63;
	db = d & 31;
	sr = (s >> 11) & 31;
	sg = (s >> 5) & 63;
	sb = s & 31;
	dr = (dr * (255 - a) + sr * a) / 255;
	dg = (dg * (255 - a) + sg * a) / 255;
	db = (db * (255 - a) + sb * a) / 255;
	return (unsigned short)((dr << 11) | (dg << 5) | db);
}

/* Paint a solid box through scale()/rotate() around transform-origin.  This
 * transforms the element's own background box; text and descendants keep
 * their layout (documented approximation). */
static void fill_transformed_rect(struct ngui *gui, struct ngui_rect box,
				  unsigned short color,
				  const struct br_style *st)
{
	double sx = st->scale_x / 100.0;
	double sy = st->scale_y / 100.0;
	double th = st->rotate_x100 / 100.0 * 3.14159265358979 / 180.0;
	double c = cos(th), sn = sin(th);
	int ox, oy, minx, miny, maxx, maxy, x, y;
	double ax, ay;
	double px[4], py[4];
	int cx1, cy1, cx2, cy2, i;

	if (sx == 0)
		sx = 0.01;
	if (sy == 0)
		sy = 0.01;
	transform_origin(st, box.w, box.h, &ox, &oy);
	ax = box.x + ox;
	ay = box.y + oy;
	px[0] = -ox; py[0] = -oy;
	px[1] = box.w - ox; py[1] = -oy;
	px[2] = box.w - ox; py[2] = box.h - oy;
	px[3] = -ox; py[3] = box.h - oy;
	minx = miny = 1000000;
	maxx = maxy = -1000000;
	for (i = 0; i < 4; i++) {
		double rx = (px[i] * sx) * c - (py[i] * sy) * sn;
		double ry = (px[i] * sx) * sn + (py[i] * sy) * c;
		int dx = (int)(ax + rx), dy = (int)(ay + ry);

		if (dx < minx) minx = dx;
		if (dx > maxx) maxx = dx;
		if (dy < miny) miny = dy;
		if (dy > maxy) maxy = dy;
	}
	cx1 = page_rect.x > 0 ? page_rect.x : 0;
	cy1 = page_rect.y > 0 ? page_rect.y : 0;
	cx2 = page_rect.x + page_rect.w - page_gutter;
	cy2 = page_rect.y + page_rect.h;
	if (cx2 > gui->w) cx2 = gui->w;
	if (cy2 > gui->h) cy2 = gui->h;
	if (minx < cx1) minx = cx1;
	if (miny < cy1) miny = cy1;
	if (maxx > cx2 - 1) maxx = cx2 - 1;
	if (maxy > cy2 - 1) maxy = cy2 - 1;
	for (y = miny; y <= maxy; y++) {
		for (x = minx; x <= maxx; x++) {
			double dx = x + 0.5 - ax, dy = y + 0.5 - ay;
			double rx = dx * c + dy * sn;
			double ry = -dx * sn + dy * c;
			double bx = rx / sx + ox;
			double by = ry / sy + oy;

			if (bx >= 0 && bx < box.w && by >= 0 && by < box.h)
				gui->px[y * gui->w + x] = color;
		}
	}
}

static void draw_image_transformed(struct ngui *gui,
				   const struct img_image *im,
				   int x, int y, int w, int h,
				   int sx100, int sy100, int rot100,
				   int origin_x, int origin_y,
				   int origin_x_kind, int origin_y_kind)
{
	double sx = sx100 / 100.0, sy = sy100 / 100.0;
	double th = rot100 / 100.0 * 3.14159265358979 / 180.0;
	double c = cos(th), sn = sin(th);
	int ox, oy, minx, miny, maxx, maxy, px, py, i;
	double ax, ay;
	double bx[4], by[4];
	int cx1, cy1, cx2, cy2;

	if (!im || !im->px || w <= 0 || h <= 0 || sx == 0 || sy == 0)
		return;
	ox = origin_x_kind ? w * origin_x / 100 : origin_x;
	oy = origin_y_kind ? h * origin_y / 100 : origin_y;
	ax = x + ox;
	ay = y + oy;
	bx[0] = -ox; by[0] = -oy;
	bx[1] = w - ox; by[1] = -oy;
	bx[2] = w - ox; by[2] = h - oy;
	bx[3] = -ox; by[3] = h - oy;
	minx = miny = 1000000;
	maxx = maxy = -1000000;
	for (i = 0; i < 4; i++) {
		double rx = (bx[i] * sx) * c - (by[i] * sy) * sn;
		double ry = (bx[i] * sx) * sn + (by[i] * sy) * c;
		int dx = (int)(ax + rx), dy = (int)(ay + ry);

		if (dx < minx) minx = dx;
		if (dx > maxx) maxx = dx;
		if (dy < miny) miny = dy;
		if (dy > maxy) maxy = dy;
	}
	cx1 = page_rect.x > 0 ? page_rect.x : 0;
	cy1 = page_rect.y > 0 ? page_rect.y : 0;
	cx2 = page_rect.x + page_rect.w - page_gutter;
	cy2 = page_rect.y + page_rect.h;
	if (cx2 > gui->w) cx2 = gui->w;
	if (cy2 > gui->h) cy2 = gui->h;
	if (minx < cx1) minx = cx1;
	if (miny < cy1) miny = cy1;
	if (maxx > cx2 - 1) maxx = cx2 - 1;
	if (maxy > cy2 - 1) maxy = cy2 - 1;
	for (py = miny; py <= maxy; py++) {
		for (px = minx; px <= maxx; px++) {
			double dx = px + 0.5 - ax, dy = py + 0.5 - ay;
			double rx = dx * c + dy * sn;
			double ry = -dx * sn + dy * c;
			double fx = rx / sx + ox;
			double fy = ry / sy + oy;
			int ix, iy;
			unsigned int si, a;
			unsigned short src;

			if (fx < 0 || fx >= w || fy < 0 || fy >= h)
				continue;
			ix = (int)(fx * (double)im->w / w);
			iy = (int)(fy * (double)im->h / h);
			if (ix < 0 || ix >= (int)im->w ||
			    iy < 0 || iy >= (int)im->h)
				continue;
			si = (unsigned int)iy * im->w + (unsigned int)ix;
			src = im->px[si];
			a = im->alpha ? im->alpha[si] : 255;
			gui->px[py * gui->w + px] =
				a >= 255 ? src :
				blend_rgb565(gui->px[py * gui->w + px],
					     src, a);
		}
	}
}

/* img_draw() takes its own clip rectangle; fold the browser's active
 * clip stack into it so images inside an overflow:hidden/auto box (a
 * directory row, a scroll pane) are clipped like every other draw. */
static void img_clip_ui(struct ngui *ui, struct img_blit *b)
{
	if (ui && ui->nclip > 0) {
		struct ngui_rect c = ui->clip[ui->nclip - 1];
		int x0 = b->clip_x, y0 = b->clip_y;
		int x1 = b->clip_x + b->clip_w;
		int y1 = b->clip_y + b->clip_h;

		if (x0 < c.x)
			x0 = c.x;
		if (y0 < c.y)
			y0 = c.y;
		if (x1 > c.x + c.w)
			x1 = c.x + c.w;
		if (y1 > c.y + c.h)
			y1 = c.y + c.h;
		b->clip_x = x0;
		b->clip_y = y0;
		b->clip_w = x1 > x0 ? x1 - x0 : 0;
		b->clip_h = y1 > y0 ? y1 - y0 : 0;
	}
}

static void draw_bg_image(struct lay *l, struct ngui_rect box,
			  unsigned int node, const struct br_style *st);

/* draw_bg_image() clipped to rounded corners: the corner squares are saved
 * first and every pixel outside a corner's arc is restored afterwards. */
#define BG_ROUND_MAX 64
static unsigned short bg_round_save[4][BG_ROUND_MAX * BG_ROUND_MAX];

static void draw_bg_image_round(struct lay *l, struct ngui_rect box,
				unsigned int node, const struct br_style *st,
				int rtl, int rtr, int rbr, int rbl)
{
	struct ngui *ui = l->ui;
	struct ngui_rect clip = { 0, 0, ui->w, ui->h };
	int r[4] = { rtl, rtr, rbr, rbl }, c, dx, dy;

	if (ui->nclip > 0)
		clip = ui->clip[ui->nclip - 1];
	for (c = 0; c < 4; c++) {
		if (r[c] > BG_ROUND_MAX)
			r[c] = BG_ROUND_MAX;
		if (r[c] > box.w / 2)
			r[c] = box.w / 2;
		if (r[c] > box.h / 2)
			r[c] = box.h / 2;
	}
	for (c = 0; c < 4; c++) {
		int ox = (c == 1 || c == 2) ? box.x + box.w - r[c] : box.x;
		int oy = (c >= 2) ? box.y + box.h - r[c] : box.y;

		for (dy = 0; dy < r[c]; dy++)
			for (dx = 0; dx < r[c]; dx++) {
				int px = ox + dx, py = oy + dy;

				if (px >= clip.x && py >= clip.y &&
				    px < clip.x + clip.w && py < clip.y + clip.h)
					bg_round_save[c][dy * BG_ROUND_MAX + dx] =
						ui->px[py * ui->w + px];
			}
	}
	draw_bg_image(l, box, node, st);
	for (c = 0; c < 4; c++) {
		int ox = (c == 1 || c == 2) ? box.x + box.w - r[c] : box.x;
		int oy = (c >= 2) ? box.y + box.h - r[c] : box.y;
		/* arc centre, in corner-square coordinates */
		int cx = (c == 1 || c == 2) ? 0 : r[c];
		int cy = (c >= 2) ? 0 : r[c];

		for (dy = 0; dy < r[c]; dy++)
			for (dx = 0; dx < r[c]; dx++) {
				int px = ox + dx, py = oy + dy;
				int ex = 2 * dx + 1 - 2 * cx, ey = 2 * dy + 1 - 2 * cy;

				if (ex * ex + ey * ey <= 4 * r[c] * r[c])
					continue;
				if (px >= clip.x && py >= clip.y &&
				    px < clip.x + clip.w && py < clip.y + clip.h)
					ui->px[py * ui->w + px] =
						bg_round_save[c][dy * BG_ROUND_MAX + dx];
			}
	}
}

static void draw_bg_image(struct lay *l, struct ngui_rect box,
			  unsigned int node, const struct br_style *st)
{
	struct br_image *bi;
	struct img_blit b;
	int tw, th, x, y, rep_x, rep_y, posx, posy;
	unsigned int scale = 65536;
	int legacy, tiles = 0, rows = 0;
	int cx1, cy1, cx2, cy2;

	if (!st->bg_image || box.w <= 0 || box.h <= 0)
		return;
	if (doc.nodes[node].bg_img_index < 0 ||
	    doc.nodes[node].bg_img_index >= image_count)
		return;
	bi = &images[doc.nodes[node].bg_img_index];
	if (bi->state != 1 || bi->img.w <= 0 || bi->img.h <= 0)
		return;

	legacy = st->bg_size_kind == 0 && st->bg_repeat == 0 &&
		 st->bg_pos_x_kind == 0 && st->bg_pos_x == 0 &&
		 st->bg_pos_y_kind == 0 && st->bg_pos_y == 0;
	if (legacy) {
		scale = ((unsigned int)box.w << 16) / bi->img.w;
		tw = box.w;
		th = (int)(((unsigned int)bi->img.h * scale) >> 16);
		x = box.x;
		y = box.y;
		rep_x = rep_y = 0;
	} else {
		if (st->bg_size_kind == 3 || st->bg_size_kind == 4) {
			unsigned int sx = ((unsigned int)box.w << 16) /
					  bi->img.w;
			unsigned int sy = ((unsigned int)box.h << 16) /
					  bi->img.h;

			scale = st->bg_size_kind == 3 ?
				(sx > sy ? sx : sy) : (sx < sy ? sx : sy);
		} else if (st->bg_size_kind == 1 ||
			   st->bg_size_kind == 2) {
			int w = st->bg_size_w;
			int h = st->bg_size_h;

			if (st->bg_size_kind == 2) {
				if (w)
					w = box.w * w / 100;
				if (h)
					h = box.h * h / 100;
			}
			if (w)
				scale = ((unsigned int)w << 16) / bi->img.w;
			else if (h)
				scale = ((unsigned int)h << 16) / bi->img.h;
		}
		tw = (int)(((unsigned int)bi->img.w * scale) >> 16);
		th = (int)(((unsigned int)bi->img.h * scale) >> 16);
		if (tw < 1)
			tw = 1;
		if (th < 1)
			th = 1;
		posx = st->bg_pos_x_kind == 1 ?
			(box.w - tw) * st->bg_pos_x / 100 : st->bg_pos_x;
		posy = st->bg_pos_y_kind == 1 ?
			(box.h - th) * st->bg_pos_y / 100 : st->bg_pos_y;
		x = box.x + posx;
		y = box.y + posy;
		rep_x = st->bg_repeat == 0 || st->bg_repeat == 2;
		rep_y = st->bg_repeat == 0 || st->bg_repeat == 3;
		if (rep_x) {
			int m = (x - box.x) % tw;

			if (m > 0)
				m -= tw;
			x = box.x + m;
		}
		if (rep_y) {
			int m = (y - box.y) % th;

			if (m > 0)
				m -= th;
			y = box.y + m;
		}
	}

	cx1 = box.x > page_rect.x ? box.x : page_rect.x;
	cy1 = box.y > page_rect.y ? box.y : page_rect.y;
	cx2 = box.x + box.w;
	cy2 = box.y + box.h;
	if (cx2 > page_rect.x + page_rect.w - page_gutter)
		cx2 = page_rect.x + page_rect.w - page_gutter;
	if (cy2 > page_rect.y + page_rect.h)
		cy2 = page_rect.y + page_rect.h;
	if (cx1 >= cx2 || cy1 >= cy2)
		return;

	b.dst = l->ui->px;
	b.dst_w = l->ui->w;
	b.dst_h = l->ui->h;
	b.clip_x = cx1;
	b.clip_y = cy1;
	b.clip_w = cx2 - cx1;
	b.clip_h = cy2 - cy1;
	img_clip_ui(l->ui, &b);
	b.bg = ui.theme.bg;
	b.bg2 = ui.theme.bg;
	b.dst_a = 0;

	{
		struct img_image *src = image_display_get(bi, tw, th);
		int row_x;

		if (!src)
			src = &bi->img;
		b.scale = ((unsigned int)tw << 16) / src->w;
		b.flags = src->alpha ? IMG_BLIT_OVER_DST : 0;
		row_x = x;
		for (;;) {
			for (;;) {
				b.x = x;
				b.y = y;
				img_draw(src, &b);
				if (!rep_x || ++tiles > 512)
					break;
				x += tw;
				if (x >= box.x + box.w)
					break;
			}
			if (!rep_y || ++rows > 64)
				break;
			y += th;
			if (y >= box.y + box.h)
				break;
			x = row_x;
		}
	}
}

/* The containing block's definite height for svg_size() (0 = none);
 * set by the layout callers, which know it. */
static int svg_cb_h;
static void svg_size(unsigned int node, const struct br_style *st, int cw,
		     int *out_w, int *out_h);
static void svg_paint_box(struct ngui *ui, unsigned int node,
			  const struct br_style *st, int x, int y, int w,
			  int h);

/* Run kinds besides text: img >= 0 an <img> bitmap, -2 a button label,
 * RUN_SVG an inline <svg> icon (its node in off), RUN_PBOX an empty
 * ::before/::after box with a background (Infima's menu chevrons). */
#define RUN_SVG (-3)
#define RUN_PBOX (-4)
#define RUN_IBOX (-5)

static int run_width(const struct lay_run *r)
{
	if (r->img >= 0)
		return r->iw;
	if (r->img == -2 || r->img == RUN_SVG || r->img == RUN_PBOX ||
	    r->img == RUN_IBOX)
		return r->iw;
	return (int)r->w;
}

static void start_line(struct lay *l, const struct br_style *st)
{
	(void)st;
	if (l->nruns == 0) {
		l->line_y = l->y;
		l->line_h = 0;
	}
	l->line_left = l->left;
	l->line_right = l->right;
	if (l->float_active && l->line_y < l->float_bottom) {
		if (l->float_left > l->line_left)
			l->line_left = l->float_left;
		if (l->float_right < l->line_right)
			l->line_right = l->float_right;
	}
	if (l->line_right < l->line_left + 8)
		l->line_right = l->line_left + 8;
	l->line_x = l->line_left;
	l->run_x = l->line_left;
}

static void inline_box_add(const struct lay *l, unsigned int owner, int x,
			   int w)
{
	int y = l->line_y;
	int h = l->line_h ? l->line_h : 16;
	int depth = 0;
	int lw = l->right - l->left;

	if (lw < 8)
		lw = 8;
	while (owner && owner <= BR_MAX_NODES && depth++ < 16) {
		unsigned int node = owner - 1;
		struct br_layout_box *b = &layout_boxes[node];
		struct br_style st;
		int bx = x, bw = w, by = y, bh = h;

		style_for_node(node, &st);
		{
			int ldeco = st.border_w[3] + mp_px(&st, 7, lw);
			int rdeco = st.border_w[1] + mp_px(&st, 5, lw);
			int tdeco = st.border_w[0] + mp_px(&st, 4, lw);
			int bdeco = st.border_w[2] + mp_px(&st, 6, lw);

			if (ldeco || rdeco || tdeco || bdeco) {
				int fl = face_line_height(l->ui, &st);

				bx -= ldeco;
				bw += ldeco + rdeco;
				by = l->line_y + (h - fl) / 2 - tdeco;
				bh = fl + tdeco + bdeco;
			}
		}
		if (b->valid && inline_box_pass[node] == inline_box_pass_id &&
		    (inline_box_flush[node] == inline_box_flush_id ||
		     inline_box_y[node] < by)) {
			int x1 = b->x + b->w, y1 = b->y + b->h;

			if (bx < b->x)
				b->x = bx;
			if (by < b->y)
				b->y = by;
			if (bx + bw > x1)
				x1 = bx + bw;
			if (by + bh > y1)
				y1 = by + bh;
			b->w = x1 - b->x;
			b->h = y1 - b->y;
		} else {
			b->x = bx;
			b->y = by;
			b->w = bw;
			b->h = bh;
			b->valid = 1;
		}
		inline_box_pass[node] = inline_box_pass_id;
		inline_box_flush[node] = inline_box_flush_id;
		inline_box_y[node] = by;
		owner = inline_box_parent[node];
	}
}

/* Exact line height in 1/100 px for a style / laid-out text run.  CSS
 * line-height values like 1.5 at 13px are fractional (19.5px); keeping the
 * remainder in lay.line_frac makes long blocks (code, sidebar rows) track
 * the browser instead of drifting a pixel every other line. */
static int style_line_h100(struct lay *l, const struct br_style *st)
{
	int face = face_line_height(l->ui, st);
	int h100 = face * 100;

	if (st->line_h_px)
		h100 = st->line_h_px * 100;
	else if (st->line_h_pct)
		h100 = st->font_px * st->line_h_pct;
	if (h100 < 100)
		h100 = 100;
	return h100;
}

static int run_line_h100(struct lay *l, const struct lay_run *r)
{
	int face = ngui_text_line_height_face(l->ui, run_face(r),
					      r->font_px, r->mono);
	int h100 = face * 100;

	if (r->lh_px)
		h100 = r->lh_px * 100;
	else if (r->lh_pct)
		h100 = r->font_px * r->lh_pct;
	if (h100 < 100)
		h100 = 100;
	(void)face;
	return h100;
}

static int run_half_lead(struct lay *l, const struct lay_run *r)
{
	int face = run_line_height(l->ui, r);
	int lead = run_line_h100(l, r) - face * 100;

	if (lead == 0)
		return 0;
	if (lead > 0)
		return (lead / 2 + 50) / 100;
	lead = -lead;
	return -((lead / 2 + 50) / 100);
}

static void lay_advance_h100(struct lay *l, int h100)
{
	int tot = l->y * 100 + l->line_frac + h100;

	l->y = tot / 100;
	l->line_frac = tot % 100;
}

static void flush_line(struct lay *l)
{
	int total, x, i, vis;

	inline_box_flush_id++;
	if (!l->nruns && l->line_x == l->line_left) {
		l->line_h = 0;
		return;
	}
	/* Align inline runs on a shared baseline: replaced boxes (images,
	 * inline SVG, controls) sit with their bottom on the text baseline,
	 * and text shifts down when a taller image shares the line (the
	 * Pankow wordmark `ankow` sits at the bottom-right of the P logo).
	 * Text-only lines keep their existing line-height exactly. */
	if (l->nruns > 0) {
		int base_asc = 0, base_desc = 0, k;

		for (k = 0; k < l->nruns; k++) {
			struct lay_run *r = &l->runs[k];
			int asc, desc;

			if (r->img == -1) {
				int face = run_line_height(l->ui, r);
				int half = run_half_lead(l, r);

				asc = run_ascent(l->ui, r) + half;
				desc = face - run_ascent(l->ui, r) + half;
				if (desc < 0)
					desc = 0;
			} else if (r->img == RUN_IBOX) {
				asc = (int)r->pb_y;
				desc = (int)r->ih - asc;
				if (desc < 0)
					desc = 0;
			} else {
				asc = (int)r->dy + (int)r->ih;
				desc = 0;
			}
			if (asc > base_asc)
				base_asc = asc;
			if (desc > base_desc)
				base_desc = desc;
		}
		for (k = 0; k < l->nruns; k++) {
			struct lay_run *r = &l->runs[k];

			if (r->img == -1)
				r->dy = (signed short)(base_asc -
						       run_ascent(l->ui, r));
			else if (r->img == RUN_IBOX)
				r->dy = (signed short)(base_asc -
						       (int)r->pb_y);
			else
				r->dy = (signed short)(base_asc - (int)r->ih);
		}
		if (base_asc + base_desc > l->line_h)
			l->line_h = base_asc + base_desc;
	}
	total = l->line_x - l->line_left;
	x = l->line_left;
	vis = 1;
	if (l->draw) {
		int lh = l->line_h ? l->line_h : 16;

		vis = l->line_y + lh >= page_rect.y &&
		      l->line_y <= page_rect.y + page_rect.h;
	}
	if (l->align == BR_ALIGN_CENTER)
		x += (l->line_right - l->line_left - total) / 2;
	else if (l->align == BR_ALIGN_RIGHT)
		x = l->line_right - total;
	if (x < l->line_left)
		x = l->line_left;
	if (l->draw && vis && l->nruns > 0) {
		/* Paint backgrounds/borders of inline boxes under the
		 * line's text (Pankow's inline code chips, badges).  One
		 * fragment per inline box on this line, outer boxes first. */
		static unsigned int fnode[48];
		static int fx0[48], fx1[48], ford[48];
		int nf = 0, fx = x, fi, fj;

		for (i = 0; i < l->nruns; i++) {
			struct lay_run *r = &l->runs[i];
			unsigned int owner = r->box;
			int rw = run_width(r), chain = 0;

			fx += r->gap;
			while (owner && owner <= BR_MAX_NODES) {
				unsigned int node = owner - 1;
				int found = -1;

				for (fi = 0; fi < nf; fi++)
					if (fnode[fi] == node) {
						found = fi;
						break;
					}
				if (found < 0 && nf < 48) {
					found = nf++;
					fnode[found] = node;
					fx0[found] = fx;
					fx1[found] = fx + rw;
					ford[found] = chain;
				} else if (found >= 0) {
					if (fx < fx0[found])
						fx0[found] = fx;
					if (fx + rw > fx1[found])
						fx1[found] = fx + rw;
					if (chain > ford[found])
						ford[found] = chain;
				}
				owner = inline_box_parent[node];
				chain++;
			}
			fx += rw;
		}
		/* Outer boxes (higher chain depth) first. */
		for (fi = 1; fi < nf; fi++) {
			unsigned int kn = fnode[fi];
			int k0 = fx0[fi], k1 = fx1[fi], kd = ford[fi];
			int pos = fi;

			while (pos > 0 && ford[pos - 1] < kd) {
				fnode[pos] = fnode[pos - 1];
				fx0[pos] = fx0[pos - 1];
				fx1[pos] = fx1[pos - 1];
				ford[pos] = ford[pos - 1];
				pos--;
			}
			fnode[pos] = kn;
			fx0[pos] = k0;
			fx1[pos] = k1;
			ford[pos] = kd;
		}
		(void)fj;
		for (fi = 0; fi < nf; fi++) {
			struct br_style ist;
			unsigned int node = fnode[fi];
			int lw = l->right - l->left;
			int pl, pr, pt, pb, bl, br, bt, bb, lh;
			struct ngui_rect box;

			if (lw < 8)
				lw = 8;
			style_for_node(node, &ist);
			if (!ist.has_bg && !ist.bg_image &&
			    !ist.border_w[0] && !ist.border_w[1] &&
			    !ist.border_w[2] && !ist.border_w[3])
				continue;
			pl = mp_px(&ist, 7, lw);
			pr = mp_px(&ist, 5, lw);
			pt = mp_px(&ist, 4, lw);
			pb = mp_px(&ist, 6, lw);
			bl = ist.border_w[3];
			br = ist.border_w[1];
			bt = ist.border_w[0];
			bb = ist.border_w[2];
			lh = face_line_height(l->ui, &ist);
			box.x = fx0[fi] - pl - bl;
			box.w = (fx1[fi] - fx0[fi]) + pl + pr + bl + br;
			box.y = l->line_y + (l->line_h - lh) / 2 - pt - bt;
			box.h = lh + pt + pb + bt + bb;
			form_paint_author(l->ui, box, &ist, 0);
			/* Keep the shape order deterministic by painting
			 * nested boxes here in document order; the common
			 * inline code chip is a single box. */
			(void)fj;
		}
	}
	for (i = 0; i < l->nruns; i++) {
		struct lay_run *r = &l->runs[i];
		int w = run_width(r);
		int ry = l->line_y + r->dy;

		x += r->gap;
		if (l->draw && vis) {
			if (r->form) {
				unsigned int node = r->form - 1;
				struct form_state *fs = form_get(node, 1);
				int hh = r->ih ? r->ih : 20;
				int focused = form_focus == node;
				int disabled = r->form_disabled;
				unsigned short bg = l->ui->theme.panel_alt;
				unsigned short fg = disabled ? 0x8410 : r->color;
				struct ngui_rect box = {x, ry, w, hh};

				if (r->form_kind == FORM_CHECKBOX ||
				    r->form_kind == FORM_RADIO) {
					struct br_style chk;

					style_for_node(node, &chk);
					if (form_author_styled(&chk)) {
						form_paint_author(l->ui, box, &chk,
								  focused);
						if (fs && fs->checked) {
							unsigned short ink =
								0xFFFF;
							if (r->form_kind ==
								    FORM_RADIO) {
								int d = w < hh ? w : hh;
								int dr = d * 9 / 19;
								if (dr < 2)
									dr = 2;
								ngui_fill_round_rect(
									l->ui,
									(struct ngui_rect){
										x + (w - dr) / 2,
										ry + (hh - dr) / 2,
										dr, dr},
									dr / 2, dr / 2,
									dr / 2, dr / 2,
									ink);
							} else {
								int sw = w * 2 / 19;
								int x0, y0, x1, y1, x2, y2;
								if (sw < 1)
									sw = 1;
								x0 = x + w * 5 / 19;
								y0 = ry + hh * 10 / 19;
								x1 = x + w * 8 / 19;
								y1 = ry + hh * 13 / 19;
								x2 = x + w * 14 / 19;
								y2 = ry + hh * 5 / 19;
								ngui_line(l->ui, x0, y0,
									  x1, y1, ink);
								ngui_line(l->ui, x0 + 1,
									  y0, x1 + 1,
									  y1, ink);
								ngui_line(l->ui, x1, y1,
									  x2, y2, ink);
								ngui_line(l->ui, x1 + 1,
									  y1, x2 + 1,
									  y2, ink);
								(void)sw;
							}
						}
					} else {
						ngui_fill_rect(l->ui, box, bg);
						ngui_frame(l->ui, box,
							   focused ?
							   l->ui->theme.accent :
							   l->ui->theme.border);
						if (fs && fs->checked) {
							struct ngui_rect dot = {
								x + 4, ry + 4,
								w > 8 ? w - 8 : 1,
								hh > 8 ? hh - 8 : 1
							};

							if (r->form_kind ==
							    FORM_RADIO)
								ngui_fill_round_rect(
									l->ui, dot, 4,
									4, 4, 4,
									l->ui->theme.accent);
							else
								ngui_fill_rect(l->ui,
									dot,
									l->ui->theme.accent);
						}
					}
				} else if (r->form_kind == FORM_RANGE) {
					struct br_style rst;
					int mn = 0, mx = 100, step = 1;
					int val, accent, track_bg;
					int thumb_r, track_h, cy, cx, tx0, tx1;

					style_for_node(node, &rst);
					accent = rst.accent_set ? rst.accent :
						 l->ui->theme.accent;
					track_bg = 0xEF7D;
					if (disabled) {
						accent = 0x8C71;
						track_bg = 0xD69A;
					}
					val = form_range_value(node, fs, &mn, &mx,
							       &step);
					cy = ry + hh / 2;
					thumb_r = hh >= 16 ? 8 : hh / 2;
					if (thumb_r < 2)
						thumb_r = 2;
					track_h = thumb_r * 2 > 8 ? 8 :
						  thumb_r * 2;
					if (track_h < 2)
						track_h = 2;
					tx0 = x;
					tx1 = x + w;
					if (tx1 - tx0 < thumb_r * 2)
						tx1 = tx0 + thumb_r * 2;
					ngui_fill_round_rect(l->ui,
						(struct ngui_rect){tx0,
							cy - track_h / 2,
							tx1 - tx0, track_h},
						track_h / 2, track_h / 2,
						track_h / 2, track_h / 2,
						track_bg);
					if (mx > mn && tx1 - tx0 > thumb_r * 2) {
						long long num =
							(long long)(val - mn) *
							(tx1 - tx0 -
							 thumb_r * 2);

						cx = tx0 + thumb_r +
						     (int)((num + (mx - mn) / 2) /
							   (mx - mn));
					} else {
						cx = (tx0 + tx1) / 2;
					}
					if (cx < tx0 + thumb_r)
						cx = tx0 + thumb_r;
					if (cx > tx1 - thumb_r)
						cx = tx1 - thumb_r;
					if (cx > tx0)
						ngui_fill_round_rect(l->ui,
							(struct ngui_rect){
								tx0,
								cy - track_h / 2,
								cx - tx0,
								track_h},
							track_h / 2,
							track_h / 2,
							track_h / 2,
							track_h / 2,
							accent);
					ngui_fill_round_rect(l->ui,
						(struct ngui_rect){cx - thumb_r,
							cy - thumb_r,
							thumb_r * 2,
							thumb_r * 2},
						thumb_r, thumb_r, thumb_r,
						thumb_r, accent);
				} else {
					int editable =
						r->form_kind == FORM_TEXT ||
						r->form_kind == FORM_PASSWORD ||
						r->form_kind == FORM_TEXTAREA;
					int scroll = 0;
					/* Editable fields draw the live value
					 * (r->lit is a short copy). */
					static char shown[FORM_VALUE_MAX + 1];
					const char *txt = r->lit;
					unsigned int tl = s_len(r->lit);

					if (editable && fs && fs->len) {
						unsigned int k;

						if (r->form_kind == FORM_PASSWORD) {
							for (k = 0; k < fs->len; k++)
								shown[k] = '*';
							shown[k] = '\0';
							txt = shown;
						} else {
							txt = fs->value;
						}
						tl = fs->len;
					}
					struct br_style fst;
					int author, tx = x + 6, pr = 6;

					style_for_node(node, &fst);
					author = form_author_styled(&fst);
					if (author) {
						/* The page styled the control:
						 * its background, border, radius
						 * and text colour. */
						form_paint_author(l->ui, box, &fst,
								  focused);
						tx = x + fst.border_w[3] +
						     mp_px(&fst, 7, w);
						pr = fst.border_w[1] +
						     mp_px(&fst, 5, w);
						if (tx < x + 2 && !editable)
							tx = x + 2;
						if (!disabled)
							fg = editable && fs &&
							     !fs->len ?
							     0x8410 : fst.color;
						if (!editable) {
							int tw0 = (int)
							    run_text_width(l->ui,
								r, txt, tl);

							tx = x + (w - tw0) / 2;
						}
					} else {
					/* The box is drawn in theme colours, so
					 * the text is too: the page's CSS colour
					 * (dark on a light page) would vanish on
					 * the dark field. */
					if (!disabled)
						fg = editable && fs && !fs->len ?
						     l->ui->theme.text_dim :
						     l->ui->theme.text;
					ngui_fill_rect(l->ui, box, bg);
					ngui_frame(l->ui, box,
						   focused ? l->ui->theme.accent :
						   l->ui->theme.border);
					}
					/* A value wider than the field shows its
					 * tail (where typing happens). */
					if (editable && fs && fs->len &&
					    w > (tx - x) + pr) {
						int tw = (int)run_text_width(l->ui,
							r, txt, tl);
						int room = w - (tx - x) - pr;

						if (tw > room)
							scroll = tw - room;
					}
					ngui_push_clip(l->ui, (struct ngui_rect){
						x + 1, ry + 1,
						w > 2 ? w - 2 : 1,
						hh > 2 ? hh - 2 : 1 });
					ngui_text_px_face_utf8_ex(l->ui,
							       run_face(r),
							       tx - scroll,
							       ry + (hh - r->font_px) / 2 - 1,
							       txt, tl, fg,
							       r->font_px,
							       r->bold == 1, r->italic,
							       r->mono,
							       run_synth_bold(r));
					if (focused && fs && editable) {
						int cw = 0;

						if (fs->len && fs->caret)
							cw = (int)run_text_width(
								l->ui, r, txt,
								fs->caret < fs->len ?
								fs->caret : fs->len);
						ngui_fill_rect(l->ui,
							(struct ngui_rect){
								tx + cw - scroll,
								ry + 4, 1,
								hh > 8 ? hh - 8 : 1
							},
							l->ui->theme.accent);
					}
					ngui_pop_clip(l->ui);
					if (r->form_kind == FORM_SELECT) {
						ngui_text_px(l->ui, x + w - 12,
							     ry + 2, "v", 1, fg,
							     r->font_px, 0, 0, 0);
					}
				}
			} else if (r->img == RUN_IBOX) {
				struct br_style bst;

				style_for_node(r->off, &bst);
				inline_box_paint(r->off, &bst, x, w,
						 ry, r->href);
			} else if (r->img == RUN_PBOX) {
				struct ngui_rect bx = { x, ry, w, r->ih };

				ngui_push_clip(l->ui, bx);
				if (r->pb_has_bg)
					ngui_fill_rect(l->ui, bx, r->pb_bg);
				if (r->pb_img >= 0 && r->pb_img < image_count &&
				    images[r->pb_img].state == 1) {
					/* Rotate about the box centre: the
					 * image is centred in it here. */
					draw_image_transformed(l->ui,
						&images[r->pb_img].img,
						x + r->pb_x, ry + r->pb_y,
						r->pb_w, r->pb_h,
						r->transform_scale ?
						r->scale_x : 100,
						r->transform_scale ?
						r->scale_y : 100,
						r->transform_scale ?
						r->rotate_x100 : 0,
						50, 50, 1, 1);
				}
				ngui_pop_clip(l->ui);
			} else if (r->img == RUN_SVG) {
				struct br_style sst;

				style_for_node(r->off, &sst);
				svg_paint_box(l->ui, r->off, &sst, x, ry, w,
					      r->ih);
			} else if (r->img == -2) {
				int hh = r->ih ? r->ih : 20;

				ngui_fill_rect(l->ui,
					(struct ngui_rect){x, ry, w, hh},
					l->ui->theme.panel_alt);
				ngui_frame(l->ui,
					(struct ngui_rect){x, ry, w, hh},
					l->ui->theme.border);
				ngui_text_px_face_utf8_ex(l->ui, run_face(r),
						       x + 6, ry + 2, r->lit,
						       s_len(r->lit), r->color,
						       r->font_px, r->bold == 1,
						       r->italic, r->mono,
						       run_synth_bold(r));
			} else if (r->img >= 0) {
				struct br_image *bi = &images[r->img];
				if (bi->state == 1 && r->transform_scale) {
					draw_image_transformed(l->ui, &bi->img,
						x, ry, r->iw, r->ih,
						r->scale_x, r->scale_y,
						r->rotate_x100, r->origin_x,
						r->origin_y, r->origin_x_kind,
						r->origin_y_kind);
				} else if (bi->state == 1) {
					struct img_image *src =
						image_display_get(bi, r->iw, r->ih);
					struct img_blit b;

					if (!src)
						src = &bi->img;
					b.dst = l->ui->px;
					b.dst_w = l->ui->w;
					b.dst_h = l->ui->h;
					b.clip_x = page_rect.x;
					b.clip_y = page_rect.y;
					b.clip_w = page_rect.w - page_gutter;
					b.clip_h = page_rect.h;
					img_clip_ui(l->ui, &b);
					b.x = x;
					b.y = ry;
					b.scale = ((unsigned int)r->iw << 16) /
						  src->w;
					b.bg = ui.theme.bg;
					b.bg2 = ui.theme.bg;
					b.dst_a = 0;
					b.flags = src->alpha ?
						IMG_BLIT_OVER_DST : 0;
					img_draw(src, &b);
				}
			} else {
				const char *s = r->has_lit ? r->lit :
						doc.text + r->off;
				unsigned int n = r->has_lit ? s_len(r->lit) :
						r->len;
				ngui_text_px_face_utf8_ex(l->ui, run_face(r), x,
						       ry, s, n, r->color,
						       r->font_px, r->bold == 1,
						       r->italic, r->mono,
						       run_synth_bold(r));
				if (r->underline)
					ngui_fill_rect(l->ui,
						(struct ngui_rect){x,
						 ry + run_ascent(l->ui, r) + 2,
						 w, 1}, r->color);
				if (r->strike)
					ngui_fill_rect(l->ui,
						(struct ngui_rect){x,
						 ry + run_ascent(l->ui, r) -
						 (r->font_px > 3 ?
						  r->font_px / 3 : 1),
						 w, 1}, r->color);
				if (r->overline)
					ngui_fill_rect(l->ui,
						(struct ngui_rect){x, ry,
						 w, 1}, r->color);
			}
			if (r->form || r->href) {
				if (nhits < HIT_MAX) {
					struct hit *h = &hits[nhits];
					unsigned int target = r->form ?
						r->form - 1 : r->href;
					int hh = (r->form || r->img >= 0 ||
						  r->img == RUN_SVG) ?
						 r->ih :
						 run_line_height(l->ui, r);
					int merge = nhits > 0 &&
						hits[nhits - 1].node == target &&
						hits[nhits - 1].y == ry &&
						hits[nhits - 1].h == hh &&
						x <= hits[nhits - 1].x +
						     hits[nhits - 1].w + 2;
					if (merge) {
						struct hit *p = &hits[nhits - 1];
						int end = x + w;
						if (end > p->x + p->w)
							p->w = end - p->x;
					} else {
						h->x = x;
						h->y = ry;
						h->w = w;
						h->h = hh;
						h->node = (unsigned short)target;
						h->occl = 0;
						nhits++;
					}
				}
			}
		}
		if (r->box)
			inline_box_add(l, r->box, x, w);
		x += w;
	}
	{
		int h100 = l->line_h * 100;

		for (i = 0; i < l->nruns; i++)
			if (l->runs[i].img == -1) {
				int rh = run_line_h100(l, &l->runs[i]);

				if (rh > h100)
					h100 = rh;
			}
		lay_advance_h100(l, h100);
	}
	if (l->float_active && l->y >= l->float_bottom)
		l->float_active = 0;
	l->nruns = 0;
	l->line_x = l->left;
	l->run_x = l->left;
	l->line_left = l->left;
	l->line_right = l->right;
	l->line_h = 0;
	l->space_pending = 0;
}

static void add_run(struct lay *l, unsigned int off, unsigned short len,
		    const struct br_style *st, unsigned short href,
		    const char *lit)
{
	unsigned int n = lit ? s_len(lit) : len;
	const char *tp = lit ? lit : doc.text + off;
	int w = (int)face_text_width(l->ui, st, tp, n);

	if (l->nruns >= (int)(sizeof(l->runs) / sizeof(l->runs[0])))
		flush_line(l);
	/* A newline followed by indentation in <pre> advanced line_x; only
	 * start a fresh line when it has no content yet, or start_line()
	 * would wipe that indent. */
	if (l->nruns == 0 && l->line_x <= l->line_left) {
		l->line_y = l->y;
		l->line_h = 0;
		start_line(l, st);
	}
	{
		struct lay_run *r = &l->runs[l->nruns++];
		int gap = l->line_x - l->run_x;

		if (gap < -32768)
			gap = -32768;
		if (gap > 32767)
			gap = 32767;
		r->box = l->box_owner;
		r->gap = (short)gap;
		r->off = off;
		r->len = len;
		r->color = st->color;
		r->href = href;
		r->dy = 0;
		r->has_lit = 0;
		r->form = 0;
		r->form_kind = 0;
		r->form_disabled = 0;
		r->lit[0] = '\0';
		if (lit && lit[0]) {
			unsigned int i;
			for (i = 0; i + 1 < sizeof(r->lit) && lit[i]; i++)
				r->lit[i] = lit[i];
			r->lit[i] = '\0';
			r->has_lit = 1;
		}
		r->img = -1;
		r->iw = r->ih = 0;
		r->font_px = st->font_px;
		r->bold = st->bold;
		r->italic = st->italic;
		r->mono = st->mono;
		r->font_face = st->font_face;
		r->lh_pct = st->line_h_pct;
		r->lh_px = st->line_h_px;
		/* A control with its own background is a button, not body copy;
		 * an inherited link underline would strike through the fill. */
		r->underline = st->underline && !st->has_bg;
		r->strike = st->strike && !st->has_bg;
		r->overline = st->overline && !st->has_bg;
		r->w = (unsigned short)w;
		if (r->has_lit)
			r->w = (unsigned short)run_text_width(
				l->ui, r, r->lit, s_len(r->lit));
		w = r->w;
	}
	l->line_x += w;
	l->run_x = l->line_x;
	{
		int lh = face_line_height(l->ui, st);

		if (st->line_h_px)
			lh = st->line_h_px;
		else if (st->line_h_pct)
			lh = st->font_px * st->line_h_pct / 100;
		if (lh < 1)
			lh = 1;
		if (l->line_h < lh)
			l->line_h = lh;
	}
}

static void add_image_run(struct lay *l, unsigned int node,
			  const struct br_style *st, unsigned short href)
{
	struct br_image *bi = 0;
	int idx = doc.nodes[node].img_index;
	int dw, dh, maxw;

	if (idx >= 0 && idx < image_count && images[idx].state == 1)
		bi = &images[idx];
	if (l->nruns == 0 && l->line_x <= l->line_left)
		start_line(l, st);
	if (l->space_pending &&
	    (l->nruns > 0 || l->line_x > l->line_left)) {
		int sp = (int)face_text_width(l->ui, st, " ", 1);
		if (l->line_x + sp <= l->line_right)
			l->line_x += sp;
	}
	l->space_pending = 0;
	if (!bi) {
		const char *alt = br_alt(&doc, node);
		struct br_style gs = *st;
		char tmp[96];
		unsigned int n = 0;
		int w;

		gs.color = BR_GRAY;
		gs.underline = 0;
		s_append(tmp, &n, "[", sizeof(tmp));
		s_append(tmp, &n, alt[0] ? alt : "image", sizeof(tmp));
		s_append(tmp, &n, "]", sizeof(tmp));
		w = (int)face_text_width(l->ui, &gs, tmp, n);
		if (l->line_x + w > l->line_right &&
		    (l->nruns > 0 || l->line_x > l->line_left))
			flush_line(l);
		add_run(l, 0, 0, &gs, href, tmp);
		return;
	}
	maxw = l->line_right - l->line_left;
	if (maxw < 8)
		maxw = 8;
	{
		int iw = bi->native_w, ih = bi->native_h;
		int have_w = 0, have_h = 0, css_w = 0, css_h = 0;

		if (iw <= 0 || ih <= 0) {
			iw = (int)bi->img.w;
			ih = (int)bi->img.h;
		}

		dw = iw;
		dh = ih;
		if (doc.nodes[node].width_attr) {
			int want = doc.nodes[node].width_attr;
			dw = doc.nodes[node].width_pct ? maxw * want / 100 : want;
			have_w = 1;
		}
		if (doc.nodes[node].height_attr) {
			int want = doc.nodes[node].height_attr;
			dh = doc.nodes[node].height_pct ? maxw * want / 100 : want;
			have_h = 1;
		}
		if (have_w && !have_h)
			dh = ih ? ih * dw / iw : 0;
		if (have_h && !have_w)
			dw = iw ? iw * dh / ih : 0;

		if (st->width_kind) {
			css_w = 1;
			if (st->width_kind == 3)
				dw = maxw * st->width_calc_pct / 100 +
				     st->width_calc_px;
			else
				dw = st->width_kind == 2 ?
					maxw * (int)st->width / 100 :
					(int)st->width;
		}
		/* Percentage heights resolve against the containing block's
		 * definite height (Docusaurus' logo: `.navbar__logo { height:
		 * 2rem }` holding an `img { height: 100% }`), and are auto
		 * when it has none; they used to use the width. */
		if (st->height_kind == 1 ||
		    ((st->height_kind == 2 || st->height_kind == 3) &&
		     l->cb_h > 0)) {
			css_h = 1;
			if (st->height_kind == 3)
				dh = l->cb_h * st->height_calc_pct / 100 +
				     st->height_calc_px;
			else
				dh = st->height_kind == 2 ?
					l->cb_h * (int)st->height / 100 :
					(int)st->height;
		}
		if (css_w && !css_h)
			dh = ih ? ih * dw / iw : 0;
		if (css_h && !css_w)
			dw = iw ? iw * dh / ih : 0;

		if (st->max_width_kind) {
			int mw = st->max_width_kind == 3 ?
				 maxw * st->max_width_calc_pct / 100 +
				 st->max_width_calc_px :
				 st->max_width_kind == 2 ?
				 maxw * (int)st->max_width / 100 :
				 (int)st->max_width;
			if (mw > 0 && dw > mw) {
				dh = iw ? ih * mw / iw : 0;
				dw = mw;
			}
		}
	}
	if (dw < 8)
		dw = 8;
	if (dh < 8)
		dh = 8;
	if (dw > maxw) {
		dh = dw ? dh * maxw / dw : dh;
		dw = maxw;
	}
	if (l->line_x + dw > l->line_right && (l->nruns > 0 ||
						l->line_x > l->line_left))
		flush_line(l);
	if (l->nruns >= (int)(sizeof(l->runs) / sizeof(l->runs[0])))
		flush_line(l);
	if (l->nruns == 0 && l->line_x <= l->line_left) {
		l->line_y = l->y;
		l->line_h = 0;
		start_line(l, st);
	}
	{
		struct lay_run *r = &l->runs[l->nruns++];
		int gap = l->line_x - l->run_x;

		if (gap < -32768)
			gap = -32768;
		if (gap > 32767)
			gap = 32767;
		r->box = l->box_owner;
		r->gap = (short)gap;
		r->off = 0;
		r->len = 0;
		r->color = 0;
		r->href = href;
		r->form = 0;
		r->form_kind = 0;
		r->form_disabled = 0;
		/* Inline replaced elements honour their vertical margins; this
		 * is how Bootstrap's negative logo margins centre the wordmark. */
		{
			int idy = mp_px(st, 0, l->right - l->left);

			if (idy < -2048)
				idy = -2048;
			if (idy > 2048)
				idy = 2048;
			r->dy = (signed short)idy;
		}
		r->has_lit = 0;
		r->lit[0] = '\0';
		r->img = (short)idx;
		r->iw = (unsigned short)dw;
		r->ih = (unsigned short)dh;
		r->w = (unsigned short)dw;
		r->font_px = st->font_px;
		r->bold = st->bold;
		r->italic = st->italic;
		r->mono = st->mono;
		r->font_face = st->font_face;
		r->transform_scale = st->transform_scale;
		r->scale_x = st->scale_x;
		r->scale_y = st->scale_y;
		r->rotate_x100 = st->rotate_x100;
		r->origin_x = st->origin_x;
		r->origin_y = st->origin_y;
		r->origin_x_kind = st->origin_x_kind;
		r->origin_y_kind = st->origin_y_kind;
		r->underline = 0;
	}
	if (node < BR_MAX_NODES) {
		layout_boxes[node].x = l->line_x;
		layout_boxes[node].y = l->line_y +
			mp_px(st, 0, l->right - l->left);
		layout_boxes[node].w = dw;
		layout_boxes[node].h = dh;
		layout_boxes[node].valid = 1;
	}
	l->line_x += dw;
	l->run_x = l->line_x;
	if (l->line_h < dh)
		l->line_h = dh;
}

/* An inline (or inline-block) <svg> is a replaced element in the text
 * line, like an <img>: comment bubbles and arrows sit next to their label
 * instead of starting a block of their own. */
static void add_svg_run(struct lay *l, unsigned int node,
			const struct br_style *st, unsigned short href)
{
	struct lay_run *r;
	int lw = l->line_right - l->line_left, cw, dw, dh, ml, mr;

	if (lw < 8)
		lw = 8;
	cw = st->width_kind ? style_width_px(st, lw) : lw;
	if (cw < 1)
		cw = 1;
	svg_cb_h = l->cb_h;
	svg_size(node, st, cw, &dw, &dh);
	svg_cb_h = 0;
	if (dw > lw)
		dw = lw;
	ml = mp_px(st, 3, lw);
	mr = mp_px(st, 1, lw);
	if (ml < 0)
		ml = 0;
	if (mr < 0)
		mr = 0;
	if (l->line_x + ml + dw > l->line_right &&
	    (l->nruns > 0 || l->line_x > l->line_left))
		flush_line(l);
	if (l->nruns >= (int)(sizeof(l->runs) / sizeof(l->runs[0])))
		flush_line(l);
	if (l->nruns == 0 && l->line_x <= l->line_left) {
		l->line_y = l->y;
		l->line_h = 0;
		start_line(l, st);
	}
	l->line_x += ml;
	r = &l->runs[l->nruns++];
	memset(r, 0, sizeof(*r));
	r->box = l->box_owner;
	r->gap = (short)(l->line_x - l->run_x);
	r->off = node;
	r->color = st->color;
	r->href = href;
	r->img = RUN_SVG;
	r->iw = (unsigned short)dw;
	r->ih = (unsigned short)dh;
	r->w = (unsigned short)dw;
	r->font_px = st->font_px;
	if (node < BR_MAX_NODES) {
		layout_boxes[node].x = l->line_x;
		layout_boxes[node].y = l->line_y;
		layout_boxes[node].w = dw;
		layout_boxes[node].h = dh;
		layout_boxes[node].valid = 1;
	}
	l->line_x += dw + mr;
	l->run_x = l->line_x;
	if (l->line_h < dh)
		l->line_h = dh;
}

/* An inline-flex box (Pankow buttons, multiselects, button groups) stays
 * in the text line as one replaced-style run.  A separate layout state
 * paints/measures its subtree at the run's box without disturbing the
 * parent line's run array. */
static struct lay inline_box_state;

static void inline_box_run_layout(unsigned int node,
				  const struct br_style *st, int x, int w,
				  int y, int draw, unsigned short href)
{
	struct lay *il = &inline_box_state;
	int sav_ovf = layout_overflow_y;

	memset(il, 0, sizeof(*il));
	il->draw = draw;
	il->ui = &ui;
	il->left = x;
	il->right = x + w;
	il->y = y;
	il->line_left = il->line_x = il->run_x = x;
	il->line_right = x + w;
	il->line_y = y;
	il->line_h = 0;
	il->parent_top = y;
	il->cb_left = x;
	il->cb_right = x + w;
	il->cb_top = y;
	il->cb_bottom = y + (node < BR_MAX_NODES && block_h[node] ?
			     (int)block_h[node] : 0);
	il->align = st->align;
	il->depth = 0;
	il->space_pending = 0;
	layout_block(il, node, st, 0, href);
	layout_overflow_y = sav_ovf;
}

static void inline_box_paint(unsigned int node, const struct br_style *st,
			      int x, int w, int y, unsigned short href)
{
	inline_box_run_layout(node, st, x, w, y, 1, href);
}

static void add_inline_box_run(struct lay *l, unsigned int node,
			       const struct br_style *st, unsigned short href)
{
	struct lay_run *r;
	int lw = l->line_right - l->line_left;
	int ml, mr, mt, mb, w, box_h, h, ascent;

	if (lw < 8)
		lw = 8;
	w = flex_clamp_w(st, flex_item_width(l, node, st, lw), lw);
	if (w < 8)
		w = 8;
	ml = mp_px(st, 3, lw);
	mr = mp_px(st, 1, lw);
	mt = mp_px(st, 0, lw);
	mb = mp_px(st, 2, lw);
	if (ml < 0) ml = 0;
	if (mr < 0) mr = 0;
	if (mt < 0) mt = 0;
	if (mb < 0) mb = 0;
	if (!l->draw || block_h[node] == 0)
		inline_box_run_layout(node, st, l->line_x, w, 0, 0, href);
	box_h = block_h[node];
	if (box_h <= 0)
		box_h = st->font_px + 12;
	h = box_h + mt + mb;
	ascent = ngui_text_ascent_face(l->ui, style_face(st),
				       st->font_px, st->mono);
	if (ascent < 1)
		ascent = st->font_px * 4 / 5;
	ascent += mt + st->border_w[0] + mp_px(st, 4, lw);
	if (l->line_x + ml + w > l->line_right &&
	    (l->nruns > 0 || l->line_x > l->line_left))
		flush_line(l);
	if (l->nruns >= (int)(sizeof(l->runs) / sizeof(l->runs[0])))
		flush_line(l);
	if (l->nruns == 0 && l->line_x <= l->line_left) {
		l->line_y = l->y;
		l->line_h = 0;
		start_line(l, st);
	}
	l->line_x += ml;
	r = &l->runs[l->nruns++];
	memset(r, 0, sizeof(*r));
	r->box = l->box_owner;
	r->gap = (short)(l->line_x - l->run_x);
	r->off = node;
	r->color = st->color;
	r->href = href;
	r->img = RUN_IBOX;
	r->iw = (unsigned short)w;
	r->ih = (unsigned short)h;
	r->w = (unsigned short)w;
	r->pb_y = (short)ascent;
	r->font_px = st->font_px;
	if (node < BR_MAX_NODES) {
		layout_boxes[node].x = l->line_x;
		layout_boxes[node].y = l->line_y;
		layout_boxes[node].w = w;
		layout_boxes[node].h = box_h;
		layout_boxes[node].valid = 1;
	}
	l->line_x += w + mr;
	l->run_x = l->line_x;
	if (l->line_h < h)
		l->line_h = h;
}

static int text_width(struct lay *l, const char *s, unsigned int n,
		      const struct br_style *st)
{
	return (int)face_text_width(l->ui, st, s, n);
}

/* Longest prefix that fits in maxw, at least one byte. */
static unsigned int fit_prefix(struct lay *l, const char *s, unsigned int n,
			       const struct br_style *st, int maxw)
{
	unsigned int take = 0;

	while (take < n) {
		if (text_width(l, s, take + 1, st) > maxw)
			break;
		take++;
	}
	return take ? take : 1;
}

static void emit_word(struct lay *l, const char *s, unsigned int start,
		      unsigned int n, unsigned int base,
		      const struct br_style *st, unsigned short href)
{
	int avail;
	int w = text_width(l, s + start, n, st);
	unsigned int off = start;

	if (l->nruns == 0 && l->line_x <= l->line_left)
		start_line(l, st);
	avail = l->line_right - l->line_left;
	if (st->nowrap) {
		if (n)
			add_run(l, base + start,
				(unsigned short)n, st, href, 0);
		return;
	}
	/* A padded/bordered one-word button can be a few pixels wider than
	 * the content box; keep it on one line instead of splitting it. */
	if (l->nruns == 0 && st->has_bg && w > avail && w <= avail + 8) {
		add_run(l, base + start,
			(unsigned short)n, st, href, 0);
		return;
	}
	/* Text runs carry integer pixel widths; Chrome lays words out with
	 * fractional advances, so a long line can measure a few pixels
	 * longer here.  Allow 4 px of slack before breaking a word, or lines
	 * near the right edge wrap earlier than in the browser. */
	if (l->line_x + w > l->line_right + 4 &&
	    (l->nruns > 0 || l->line_x > l->line_left)) {
		flush_line(l);
		start_line(l, st);
		avail = l->line_right - l->line_left;
	}
	if (w <= avail) {
		if (n)
			add_run(l, base + start,
				(unsigned short)n, st, href, 0);
		return;
	}
	while (n > 0) {
		unsigned int take = fit_prefix(l, s + off, n, st, avail);

		add_run(l, base + off,
			(unsigned short)take, st, href, 0);
		off += take;
		n -= take;
		if (n) {
			flush_line(l);
			start_line(l, st);
			avail = l->line_right - l->line_left;
		}
	}
}

static void emit_text(struct lay *l, const char *s, unsigned int len,
		      const struct br_style *st, unsigned short href, int pre)
{
	unsigned int i = 0;
	unsigned int base;
	int space_w = (int)face_text_width(l->ui, st, " ", 1);

	if (!s || !len)
		return;
	if (space_w <= 0)
		space_w = 8;
	if (l->nruns == 0 && l->line_x <= l->line_left)
		start_line(l, st);
	base = (unsigned int)(s - doc.text);
	if (st->uppercase) {
		char *p = (char *)s;
		unsigned int j;

		for (j = 0; j < len; j++)
			if (p[j] >= 'a' && p[j] <= 'z')
				p[j] = (char)(p[j] - 'a' + 'A');
	}
	if (pre) {
		while (i < len) {
			unsigned int start;

			if (s[i] == '\n' || s[i] == '\r') {
				if (s[i] == '\r' && i + 1 < len &&
				    s[i + 1] == '\n')
					i++;
				if (l->nruns == 0 &&
				    l->line_x <= l->line_left) {
					/* An empty line in <pre> still takes a line box
					 * (flush_line() returns without advancing). */
					lay_advance_h100(l,
						style_line_h100(l, st));
					l->line_y = l->y;
					l->line_h = 0;
					start_line(l, st);
				} else {
					flush_line(l);
					start_line(l, st);
				}
				i++;
				continue;
			}
			if (s[i] == ' ') {
				if (l->line_x + space_w > l->line_right &&
				    (l->nruns > 0 || l->line_x > l->line_left)) {
					flush_line(l);
					start_line(l, st);
				} else {
					l->line_x += space_w;
				}
				i++;
				continue;
			}
			start = i;
			while (i < len && s[i] != ' ' && s[i] != '\n')
				i++;
			emit_word(l, s, start, i - start, base, st, href);
		}
		return;
	}
	while (i < len) {
		unsigned int start, n;

		if (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' ||
		    s[i] == '\r' || s[i] == '\f') {
			l->space_pending = 1;
			i++;
			continue;
		}
		start = i;
		while (i < len && s[i] != ' ' && s[i] != '\t' &&
		       s[i] != '\n' && s[i] != '\r' && s[i] != '\f')
			i++;
		n = i - start;
		if (l->space_pending &&
		    (l->nruns > 0 || l->line_x > l->line_left)) {
			if (st->nowrap ||
			    l->line_x + space_w <= l->line_right)
				l->line_x += space_w;
		}
		l->space_pending = 0;
		emit_word(l, s, start, n, base, st, href);
	}
}

static int list_index(unsigned int parent, unsigned int node)
{
	unsigned int n = 0, i;

	for (i = doc.nodes[parent].first; i && i != node;
	     i = doc.nodes[i].next)
		if (doc.nodes[i].tag == BR_TAG_LI)
			n++;
	return (int)n + 1;
}

static void list_roman(char *m, unsigned int *n, int v, int upper,
		       unsigned int cap)
{
	static const int val[] = { 1000, 900, 500, 400, 100, 90,
				   50, 40, 10, 9, 5, 4, 1 };
	static const char *lo[] = { "m", "cm", "d", "cd", "c", "xc",
				    "l", "xl", "x", "ix", "v", "iv", "i" };
	static const char *up[] = { "M", "CM", "D", "CD", "C", "XC",
				    "L", "XL", "X", "IX", "V", "IV", "I" };
	unsigned int i;

	for (i = 0; i < sizeof(val) / sizeof(val[0]); i++) {
		while (v >= val[i] && *n + 1 < cap) {
			const char *s = upper ? up[i] : lo[i];

			while (*s && *n + 1 < cap)
				m[(*n)++] = *s++;
			v -= val[i];
		}
	}
}

static void list_marker_text(char *m, unsigned int cap, int style, int idx)
{
	unsigned int n = 0;

	if (style == BR_LIST_DISC) {
		/* U+2022 BULLET: the page font has it (the ASCII dash looked
		 * wrong next to Chrome's round bullets). */
		m[n++] = (char)0xE2;
		m[n++] = (char)0x80;
		m[n++] = (char)0xA2;
	} else if (style == BR_LIST_CIRCLE) {
		m[n++] = 'o';
	} else if (style == BR_LIST_SQUARE) {
		m[n++] = '+';
	} else if (style == BR_LIST_LOWER_ALPHA ||
		   style == BR_LIST_UPPER_ALPHA) {
		if (idx >= 1 && idx <= 26)
			m[n++] = (char)((style == BR_LIST_UPPER_ALPHA ?
					 'A' : 'a') + idx - 1);
		else
			m[n++] = '?';
		m[n++] = '.';
	} else if (style == BR_LIST_LOWER_ROMAN ||
		   style == BR_LIST_UPPER_ROMAN) {
		list_roman(m, &n, idx, style == BR_LIST_UPPER_ROMAN, cap);
		if (n + 1 < cap)
			m[n++] = '.';
	} else {
		s_append_dec(m, &n, (unsigned int)idx, cap);
		if (n + 1 < cap)
			m[n++] = '.';
	}
	m[n] = '\0';
}

/* A control the page styled itself (background, border or radius in author
 * CSS -- `background:transparent;border:none` counts) is painted with that
 * style, sized from its padding/height and keeps the page's text colour.
 * Unstyled controls keep the ngui theme look. */
static int form_author_styled(const struct br_style *st)
{
	int i;

	if (st->bg_set)
		return 1;
	for (i = 0; i < 4; i++)
		if (st->border_w[i] || st->radius[i])
			return 1;
	return 0;
}

/* Set by the layout when the control is stretched to its line: a flex item
 * (its box width was assigned by the flex row) or a child of a flex column,
 * whose default align-items: stretch makes inputs full width. */
static int form_fill_line;

/* Chrome's intrinsic content width for a text input (20 characters of the
 * system font at the control's font size; Pankow's SettingsItem relies on
 * it for the flex row's left column width). */
static int default_input_content_width(const struct br_style *st,
				       unsigned node)
{
	const char *ty = br_type(&doc, node);

	if (ty && s_eq(ty, "number") &&
	    (br_find_attr(&doc, node, "min") ||
	     br_find_attr(&doc, node, "max")))
		return 95;
	return st->font_px * 145 / 10;
}

static int control_line_height(struct lay *l, const struct br_style *st)
{
	int lh = face_line_height(l->ui, st);

	if (st->line_h_px)
		lh = st->line_h_px;
	else if (st->line_h_pct)
		lh = (st->font_px * st->line_h_pct + 50) / 100;
	if (lh < 1)
		lh = st->font_px;
	return lh;
}

static void add_form_run(struct lay *l, unsigned int node,
			 const struct br_style *st, unsigned short href)
{
	struct form_state *fs = form_get(node, 1);
	char shown[FORM_VALUE_MAX + 1];
	char opt[64];
	const char *text = "";
	struct lay_run *r;
	int kind = form_kind_of(node);
	int disabled = form_disabled(node);
	int author = form_author_styled(st);
	int tw, w = 120, h = 20, i, line_w, pad_x, pad_y;
	int ml = 0, mr = 0, mt = 0, mb = 0;

	if (!fs)
		return;
	if (l->nruns == 0 && l->line_x <= l->line_left)
		start_line(l, st);
	if (kind == FORM_CHECKBOX || kind == FORM_RADIO) {
		text = "";
		w = 16;
		h = 16;
	} else if (kind == FORM_SELECT) {
		if (!form_option_text(node, fs->selected, opt, sizeof(opt)))
			s_copy(opt, "Select", sizeof(opt));
		text = opt;
		w = 120;
	} else if (kind == FORM_BUTTON || kind == FORM_SUBMIT ||
		   kind == FORM_RESET) {
		if (fs->len)
			text = fs->value;
		else if (doc.nodes[node].tag == BR_TAG_BUTTON)
			/* A <button>'s label is its content: an empty one
			 * (Docusaurus' sidebar caret, drawn by a CSS
			 * ::before icon) shows none.  Only <input> buttons
			 * get the UA's default label. */
			text = "";
		else
			text = kind == FORM_SUBMIT ? "Submit" :
			       kind == FORM_RESET ? "Reset" : "Button";
	} else if (kind == FORM_PASSWORD) {
		for (i = 0; i < fs->len; i++)
			shown[i] = '*';
		shown[fs->len] = '\0';
		text = fs->len ? shown : br_placeholder(&doc, node);
	} else if (kind == FORM_RANGE) {
		text = "";
		w = 120;
		h = 16;
	} else {
		if (fs->len)
			text = fs->value;
		else
			text = br_placeholder(&doc, node);
		if (kind == FORM_TEXTAREA) {
			w = 180;
			h = 40;
		}
	}
	tw = (int)face_text_width(l->ui, st, text, s_len(text));
	line_w = l->line_right - l->line_left;
	pad_x = mp_px(st, 7, line_w) + mp_px(st, 5, line_w) +
		st->border_w[1] + st->border_w[3];
	pad_y = mp_px(st, 4, line_w) + mp_px(st, 6, line_w) +
		st->border_w[0] + st->border_w[2];
	if (kind == FORM_CHECKBOX || kind == FORM_RADIO) {
		if (st->width_kind)
			w = style_width_px(st, line_w) +
			    (st->box_sizing ? 0 : pad_x);
		if (st->height_kind == 1)
			h = st->height + (st->box_sizing ? 0 : pad_y);
	}
	if (kind == FORM_BUTTON || kind == FORM_SUBMIT || kind == FORM_RESET) {
		/* Buttons are border-box in every UA stylesheet: an
		 * explicit width/height is the whole box. */
		if (author || pad_x) {
			w = tw + pad_x;
		} else {
			w = tw + 18;
			if (w < 64)
				w = 64;
		}
		if (st->width_kind)
			w = style_width_px(st, line_w);
		if (st->min_width_kind == 1 && w < (int)st->min_width)
			w = st->min_width;
		if (st->height_kind == 1)
			h = st->height;
		else if (author)
			h = control_line_height(l, st) + pad_y;
		else
			h = 22;
	} else if (kind == FORM_TEXT || kind == FORM_PASSWORD ||
		   kind == FORM_TEXTAREA) {
		int fill = form_fill_line || st->display == BR_DISPLAY_BLOCK ||
			   st->display == BR_DISPLAY_FLEX;
		int boxed = st->box_sizing ? 0 : pad_x;

		if (st->width_kind)
			w = style_width_px(st, line_w) + boxed;
		else if (fill)
			w = line_w - (l->line_x - l->line_left);
		else if (author && kind != FORM_TEXTAREA)
			w = default_input_content_width(st, node) +
			    mp_px(st, 7, line_w) + mp_px(st, 5, line_w) +
			    st->border_w[1] + st->border_w[3];
		else
			w = kind == FORM_TEXTAREA ? 180 : 120;
		if (kind == FORM_TEXTAREA) {
			const char *ra = br_find_attr(&doc, node, "rows");
			int rows = 0;
			int lh = control_line_height(l, st);

			while (ra && *ra >= '0' && *ra <= '9')
				rows = rows * 10 + (*ra++ - '0');
			if (rows < 1 || rows > 40)
				rows = 2;
			h = author ? rows * lh + pad_y : 40;
		} else if (author) {
			h = control_line_height(l, st) + pad_y;
		} else if (st->font_px + 8 > h) {
			/* Taller fields for large text (min-height/padding
			 * on login pages): keep the box around the glyphs. */
			h = st->font_px + 8;
		}
		if (st->height_kind == 1)
			h = st->height + (st->box_sizing ? 0 : pad_y);
		if (st->min_height_kind == 1 && h < (int)st->min_height)
			h = st->min_height;
	} else if (kind == FORM_SELECT) {
		w = st->width_kind == 1 ? st->width : 120;
	} else if (kind == FORM_RANGE) {
		int boxed = st->box_sizing ? 0 : pad_x;

		h = 16;
		if (st->width_kind)
			w = style_width_px(st, line_w) + boxed;
		else if (form_fill_line)
			w = line_w - (l->line_x - l->line_left);
		else
			w = 120;
		if (st->height_kind == 1)
			h = st->height + (st->box_sizing ? 0 : pad_y);
	}
	if (author) {
		/* Inline margins (Google's `margin:11px 4px` between its
		 * two submit buttons). */
		ml = mp_px(st, 3, line_w);
		mr = mp_px(st, 1, line_w);
		mt = mp_px(st, 0, line_w);
		mb = mp_px(st, 2, line_w);
		if (ml < 0 || ml > 64) ml = 0;
		if (mr < 0 || mr > 64) mr = 0;
		if (mt < 0 || mt > 64) mt = 0;
		if (mb < 0 || mb > 64) mb = 0;
	}
	if (w > line_w - ml - mr)
		w = line_w - ml - mr;
	if (w < 8)
		w = 8;
	if (h > 400)
		h = 400;
	if (l->line_x + ml + w > l->line_right &&
	    (l->nruns > 0 || l->line_x > l->line_left))
		flush_line(l);
	if (l->nruns >= 96)
		return;
	if (l->nruns == 0 && l->line_x <= l->line_left) {
		l->line_y = l->y;
		l->line_h = 0;
		start_line(l, st);
	}
	l->line_x += ml;
	r = &l->runs[l->nruns++];
	r->box = l->box_owner;
	r->gap = (short)(l->line_x - l->run_x);
	r->off = r->len = 0;
	r->color = st->color;
	r->href = href;
	r->dy = (signed short)mt;
	r->has_lit = 1;
	for (i = 0; i + 1 < (int)sizeof(r->lit) && text[i]; i++)
		r->lit[i] = text[i];
	r->lit[i] = '\0';
	r->img = -2;
	r->iw = (unsigned short)w;
	r->ih = (unsigned short)h;
	r->w = (unsigned short)w;
	r->font_px = st->font_px;
	r->bold = st->bold;
	r->italic = st->italic;
	r->mono = st->mono;
	r->font_face = st->font_face;
	r->underline = 0;
	r->form = node + 1;
	r->form_kind = (unsigned char)kind;
	r->form_disabled = (unsigned char)disabled;
	if (node < BR_MAX_NODES) {
		layout_boxes[node].x = l->line_x;
		layout_boxes[node].y = l->line_y + mt;
		layout_boxes[node].w = w;
		layout_boxes[node].h = h;
		layout_boxes[node].valid = 1;
	}
	l->line_x += w;
	l->run_x = l->line_x;
	l->line_x += mr;
	if (l->line_h < h + mt + mb)
		l->line_h = h + mt + mb;
}

static unsigned short blend565(unsigned short dst, unsigned short src,
				int a)
{
	int dr, dg, db, sr, sg, sb, r, g, b;

	if (a <= 0)
		return dst;
	if (a >= 255)
		return src;
	dr = (dst >> 11) & 31;
	dg = (dst >> 5) & 63;
	db = dst & 31;
	sr = (src >> 11) & 31;
	sg = (src >> 5) & 63;
	sb = src & 31;
	r = (sr * a + dr * (255 - a) + 127) / 255;
	g = (sg * a + dg * (255 - a) + 127) / 255;
	b = (sb * a + db * (255 - a) + 127) / 255;
	return (unsigned short)((r << 11) | (g << 5) | b);
}

static void fill_rect_alpha(struct ngui *ui, struct ngui_rect r,
			    unsigned short color, int a)
{
	int x, y, x0, y0, x1, y1;

	if (!ui || !ui->px || !ui->w || !ui->h || a <= 0 || r.w <= 0 ||
	    r.h <= 0)
		return;
	if (a >= 255) {
		ngui_fill_rect(ui, r, color);
		return;
	}
	x0 = r.x; y0 = r.y; x1 = r.x + r.w; y1 = r.y + r.h;
	if (ui->nclip > 0) {
		struct ngui_rect c = ui->clip[ui->nclip - 1];

		if (x0 < c.x) x0 = c.x;
		if (y0 < c.y) y0 = c.y;
		if (x1 > c.x + c.w) x1 = c.x + c.w;
		if (y1 > c.y + c.h) y1 = c.y + c.h;
	}
	if (x0 < 0) x0 = 0;
	if (y0 < 0) y0 = 0;
	if (x1 > ui->w) x1 = ui->w;
	if (y1 > ui->h) y1 = ui->h;
	for (y = y0; y < y1; y++) {
		unsigned short *row = ui->px + (unsigned int)y * ui->w;

		for (x = x0; x < x1; x++)
			row[x] = blend565(row[x], color, a);
	}
}

static void fill_round_rect_alpha(struct ngui *ui, struct ngui_rect r,
				  int tl, int tr, int br, int bl,
				  unsigned short color, int a)
{
	int x, y, x0, y0, x1, y1;

	if (!ui || !ui->px || !ui->w || !ui->h || a <= 0 || r.w <= 0 ||
	    r.h <= 0)
		return;
	if (!tl && !tr && !br && !bl) {
		fill_rect_alpha(ui, r, color, a);
		return;
	}
	x0 = r.x; y0 = r.y; x1 = r.x + r.w; y1 = r.y + r.h;
	if (ui->nclip > 0) {
		struct ngui_rect c = ui->clip[ui->nclip - 1];

		if (x0 < c.x) x0 = c.x;
		if (y0 < c.y) y0 = c.y;
		if (x1 > c.x + c.w) x1 = c.x + c.w;
		if (y1 > c.y + c.h) y1 = c.y + c.h;
	}
	if (x0 < 0) x0 = 0;
	if (y0 < 0) y0 = 0;
	if (x1 > ui->w) x1 = ui->w;
	if (y1 > ui->h) y1 = ui->h;
	for (y = y0; y < y1; y++) {
		unsigned short *row = ui->px + (unsigned int)y * ui->w;

		for (x = x0; x < x1; x++) {
			int cov = ngui_round_coverage(r, tl, tr, br, bl, x, y);
			int aa;

			if (!cov)
				continue;
			aa = a >= 255 ? cov * 255 / 32 :
			     a * cov / 32;
			row[x] = blend565(row[x], color, aa);
		}
	}
}

static int border_sides_differ(const struct br_style *st)
{
	int i, col = -1;

	for (i = 0; i < 4; i++) {
		if (!st->border_w[i])
			continue;
		if (col < 0)
			col = st->border_c[i];
		else if (st->border_c[i] != col)
			return 1;
	}
	return 0;
}

/* Per-side border colours on a rounded box (Pankow's spinner: top/right
 * opaque, bottom/left translucent).  The ring between the outer and inner
 * rounded rects is split along the corner diagonals, as CSS does. */
static int round_border_side_at(const struct ngui_rect *r, int tl, int tr,
				int br, int bl, int bw[4], int x, int y)
{
	int x2 = x - r->x, y2 = y - r->y;
	int lx = x2 * 2 + 1, ly = y2 * 2 + 1;
	int W = r->w * 2, H = r->h * 2;

	if (lx < tl * 2 && ly < tl * 2)
		return ly < lx ? 0 : 3;
	if (lx > W - tr * 2 && ly < tr * 2)
		return ly < (W - lx) ? 0 : 1;
	if (lx > W - br * 2 && ly > H - br * 2)
		return (W - lx) < (H - ly) ? 1 : 2;
	if (lx < bl * 2 && ly > H - bl * 2)
		return lx < (H - ly) ? 3 : 2;
	if (ly < bw[0] * 2)
		return 0;
	if (ly > H - bw[2] * 2)
		return 2;
	if (lx < bw[3] * 2)
		return 3;
	if (lx > W - bw[1] * 2)
		return 1;
	{
		int dt = y2, db = r->h - 1 - y2;
		int dl = x2, dxr = r->w - 1 - x2;
		int m = dt, s = 0;

		if (db < m) { m = db; s = 2; }
		if (dl < m) { m = dl; s = 3; }
		if (dxr < m) { s = 1; }
		return s;
	}
}

static void draw_round_border_sides(struct ngui *ui, struct ngui_rect r,
				    int tl, int tr, int br, int bl,
				    const struct br_style *st)
{
	int x, y, x0, y0, x1, y1, bw[4];
	struct ngui_rect in;
	int itl, itr, ibr, ibl;

	if (!ui || !ui->px || r.w <= 0 || r.h <= 0)
		return;
	bw[0] = st->border_w[0]; bw[1] = st->border_w[1];
	bw[2] = st->border_w[2]; bw[3] = st->border_w[3];
	in.x = r.x + bw[3]; in.y = r.y + bw[0];
	in.w = r.w - bw[3] - bw[1]; in.h = r.h - bw[0] - bw[2];
	itl = tl - (bw[0] > bw[3] ? bw[0] : bw[3]); if (itl < 0) itl = 0;
	itr = tr - (bw[0] > bw[1] ? bw[0] : bw[1]); if (itr < 0) itr = 0;
	ibr = br - (bw[2] > bw[1] ? bw[2] : bw[1]); if (ibr < 0) ibr = 0;
	ibl = bl - (bw[2] > bw[3] ? bw[2] : bw[3]); if (ibl < 0) ibl = 0;
	x0 = r.x; y0 = r.y; x1 = r.x + r.w; y1 = r.y + r.h;
	if (ui->nclip > 0) {
		struct ngui_rect c = ui->clip[ui->nclip - 1];

		if (x0 < c.x) x0 = c.x;
		if (y0 < c.y) y0 = c.y;
		if (x1 > c.x + c.w) x1 = c.x + c.w;
		if (y1 > c.y + c.h) y1 = c.y + c.h;
	}
	if (x0 < 0) x0 = 0;
	if (y0 < 0) y0 = 0;
	if (x1 > ui->w) x1 = ui->w;
	if (y1 > ui->h) y1 = ui->h;
	for (y = y0; y < y1; y++) {
		unsigned short *row = ui->px + (unsigned int)y * ui->w;

		for (x = x0; x < x1; x++) {
			int outer = ngui_round_coverage(r, tl, tr, br, bl,
							x, y);
			int inner = 0, cov, side, aa;

			if (in.w > 0 && in.h > 0)
				inner = ngui_round_coverage(in, itl, itr,
							    ibr, ibl, x, y);
			cov = outer > inner ? outer - inner : 0;
			if (!cov)
				continue;
			side = round_border_side_at(&r, tl, tr, br, bl,
						    bw, x, y);
			aa = cov * 255 / 32;
			row[x] = blend565(row[x], st->border_c[side], aa);
		}
	}
}

/* Background, border and corner radius of an author-styled control, the
 * same decoration rules as a block box. */
static void form_paint_author(struct ngui *ui, struct ngui_rect box,
			      const struct br_style *st, int focused)
{
	int rtl = css_radius(st, 0, box.w, box.h);
	int rtr = css_radius(st, 1, box.w, box.h);
	int rbr = css_radius(st, 2, box.w, box.h);
	int rbl = css_radius(st, 3, box.w, box.h);
	int bw = st->border_t[0] ? 0 : st->border_w[0];

	(void)focused;
	if (box.w <= 0 || box.h <= 0)
		return;
	if (rtl || rtr || rbr || rbl) {
		int multi = border_sides_differ(st);

		if (multi) {
			if (st->has_bg)
				fill_round_rect_alpha(ui, box, rtl, rtr, rbr,
						       rbl, st->bg,
						       st->bg_alpha);
			if (st->border_w[0] || st->border_w[1] ||
			    st->border_w[2] || st->border_w[3])
				draw_round_border_sides(ui, box, rtl, rtr,
							rbr, rbl, st);
		} else if (bw > 0 && st->has_bg && st->border_c[0] != st->bg &&
		    box.w > bw * 2 && box.h > bw * 2) {
			struct ngui_rect in = { box.x + bw, box.y + bw,
						box.w - bw * 2,
						box.h - bw * 2 };

			ngui_fill_round_rect(ui, box, rtl, rtr, rbr, rbl,
					     st->border_c[0]);
			fill_round_rect_alpha(ui, in,
					       rtl > bw ? rtl - bw : 0,
					       rtr > bw ? rtr - bw : 0,
					       rbr > bw ? rbr - bw : 0,
					       rbl > bw ? rbl - bw : 0, st->bg,
					       st->bg_alpha);
		} else if (st->has_bg) {
			fill_round_rect_alpha(ui, box, rtl, rtr, rbr, rbl,
					       st->bg, st->bg_alpha);
		} else if (bw > 0) {
			ngui_frame_round(ui, box, rtl, rtr, rbr, rbl, bw,
					 st->border_c[0]);
		}
		return;
	}
	if (st->has_bg)
		fill_rect_alpha(ui, box, st->bg, st->bg_alpha);
	if (st->border_w[0] || st->border_w[1] || st->border_w[2] ||
	    st->border_w[3])
		draw_border_box(ui, box, st);
}

/* A poster wrapper is absolutely positioned over the media slot; the
 * measured height of its picture is normally added back to the flow.  When a
 * loading-skeleton sibling already reserves that slot, adding both doubles
 * the media height and pushes the article text a full screen down. */
static int has_skeleton_sibling(unsigned int node)
{
	unsigned int p = doc.nodes[node].parent, c;

	for (c = doc.nodes[p].first; c; c = doc.nodes[c].next) {
		if (c == node || doc.nodes[c].type != BR_NODE_ELEM)
			continue;
		if (doc.nodes[c].class_off &&
		    contains_ci(doc.attrs + doc.nodes[c].class_off,
				"skeleton"))
			return 1;
	}
	return 0;
}

static void layout_children(struct lay *l, unsigned int parent,
			    const struct br_style *pst, int depth,
			    unsigned short link);
static void layout_flex_children(struct lay *l, unsigned int parent,
				 const struct br_style *pst, int depth,
				 unsigned short link);
static int pseudo_box_w(unsigned int node, const struct br_style *st, int pe,
			struct br_style *ps, int base);
static void emit_pseudo_box(struct lay *l, const struct br_style *parent,
			    const struct br_style *ps, unsigned short link);
static void layout_grid(struct lay *l, unsigned int parent,
			const struct br_style *pst, int depth,
			unsigned short link);
/* Set while render_page() redraws the flow over negative z-index boxes:
 * the html/body background is the canvas fill and must not cover them. */
static int skip_root_bg;
static int node_is_ancestor(unsigned int anc, unsigned int n);
static int flex_item_width(struct lay *l, unsigned int n,
			   const struct br_style *cs, int avail);
static int flex_clamp_w(const struct br_style *cs, int w, int avail);
static unsigned int layout_inline_blocks(struct lay *l, unsigned int first,
					 const struct br_style *pst, int depth,
					 unsigned short link);
static void layout_table_row(struct lay *l, unsigned int row,
			     const struct br_style *pst, int depth,
			     unsigned short link);
static int table_has_rowspan(unsigned int table);
static void layout_table(struct lay *l, unsigned int table,
			 const struct br_style *st, int depth,
			 unsigned short link);

/* A flex container whose items are only inline spans is usually just a
 * heading/icon pair.  Our flex row positions such items without emitting
 * their inline text in some deep page contexts; normal inline flow renders
 * the same content correctly. */
static int layout_out_of_flow(struct lay *l, unsigned int n,
			      const struct br_style *cs, int depth,
			      unsigned short lk);
static void layout_flex_column(struct lay *l, unsigned int parent,
			       const struct br_style *pst, int depth,
			       unsigned short link);
static void emit_pseudo(struct lay *l, unsigned int node,
			const struct br_style *st, int pe, unsigned short link);

static int flex_wants_row(unsigned int parent, const struct br_style *pst)
{
	unsigned int c;
	int items = 0;

	for (c = doc.nodes[parent].first; c; c = doc.nodes[c].next) {
		struct br_node *nd = &doc.nodes[c];
		struct br_style cs;

		if (nd->type == BR_NODE_TEXT)
			continue;
		br_style_for(&doc, c, pst, &cs);
		if (cs.display == BR_DISPLAY_NONE)
			continue;
		/* `justify-content: space-between` spreads even two plain
		 * inline items (a "Password ... Reset password" label row)
		 * across the line; inline flow would set them side by side.
		 * A single inline child still needs the flex formatting
		 * context when alignment/justification is set (the avatar
		 * initials in a centred inline-flex circle). */
		if (++items >= 2 && pst->justify >= 3)
			return 1;
		if (pst->justify || pst->align_items)
			return 1;
		if (cs.display != BR_DISPLAY_INLINE || cs.flex_grow ||
		    cs.width_kind || cs.has_bg ||
		    cs.border_w[0] || cs.border_w[1] ||
		    cs.border_w[2] || cs.border_w[3] ||
		    nd->tag == BR_TAG_IMG || nd->tag == BR_TAG_SVG)
			return 1;
	}
	return 0;
}

static int css_radius(const struct br_style *st, int corner,
		      int w, int h)
{
	int r = st->radius[corner];
	int m = w < h ? w : h;

	if (st->radius_pct[corner] > 0) {
		r = (m * st->radius_pct[corner] + 50) / 100;
		if (r > m / 2)
			r = m / 2;
		return r;
	}
	if (r <= 0)
		return 0;
	if (r > w / 2)
		r = w / 2;
	if (r > h / 2)
		r = h / 2;
	return r;
}

/* ---- inline SVG ----
 *
 * An inline <svg> is rendered once per size into an RGB565 + alpha layer by
 * svg_raster.c (filled/stroked geometry: every path command, rect, circle,
 * ellipse, line, polyline, polygon, <g>/<a>/<use>/<symbol>, transforms,
 * opacity and solid paint; a gradient paints the average of its stops) and
 * the layer is blitted on every repaint.  <text> is drawn per frame on top. */

#define SVG_CACHE_MAX 48
#define SVG_CACHE_PIXELS (640 * 1024)
#define SVG_MAX_POINTS 24576

struct svg_cache_ent {
	unsigned int node;
	int w, h;
	unsigned short *px;
	unsigned char *a;
	unsigned int stamp;
};

static struct svg_cache_ent svg_cache[SVG_CACHE_MAX];
static unsigned int svg_cache_pixels, svg_cache_clock;
static struct svgr svg_geom;
static void *svg_geom_buf;
/* Current viewport in user units: percentage lengths resolve against it
 * (the viewBox size, not the device pixels). */
static double svg_vp_w = 300, svg_vp_h = 150;

/* The layers live in the page heap: forget them before heap_reset(). */
static void svg_cache_clear(void)
{
	memset(svg_cache, 0, sizeof(svg_cache));
	svg_cache_pixels = 0;
	svg_geom_buf = 0;
}

static int svg_name_is(const char *a, const char *b)
{
	while (*a && *b) {
		char x = *a, y = *b;

		if (x >= 'A' && x <= 'Z')
			x = (char)(x - 'A' + 'a');
		if (x != y)
			return 0;
		a++;
		b++;
	}
	return *a == *b;
}

static const char *svg_elem_name(unsigned int node)
{
	const struct br_node *nd = &doc.nodes[node];

	if (nd->name_off)
		return doc.attrs + nd->name_off;
	return br_tag_name(nd->tag);
}

/* A numeric attribute; a percentage resolves against `base`. */
static double svg_attr_num(unsigned int node, const char *name, double def,
			   double base)
{
	const char *v = br_find_attr(&doc, node, name);
	const char *p = v;
	int ok = 0;
	double x;

	if (!v)
		return def;
	x = svgr_num(&p, &ok);
	if (!ok)
		return def;
	if (*p == '%')
		x = x * base / 100.0;
	return x;
}

/* viewBox="minx miny w h"; 0 when absent or invalid. */
static int svg_viewbox4(unsigned int node, double vb[4])
{
	const char *v = br_find_attr(&doc, node, "viewbox");
	const char *p = v;
	int i, ok = 1;

	if (!v)
		return 0;
	for (i = 0; i < 4 && ok; i++)
		vb[i] = svgr_num(&p, &ok);
	return ok && vb[2] > 0 && vb[3] > 0;
}

/* Map a viewBox into a w x h viewport (preserveAspectRatio: default
 * xMidYMid meet, "none" stretches, xMin/xMax and slice are honoured). */
static void svg_viewport_matrix(unsigned int node, const double vb[4],
				double w, double h, double m[6])
{
	const char *par = br_find_attr(&doc, node, "preserveaspectratio");
	double sx = w / vb[2], sy = h / vb[3], s, tx, ty;
	int ax = 1, ay = 1;

	if (par && contains_ci(par, "none")) {
		m[0] = sx; m[1] = 0; m[2] = 0; m[3] = sy;
		m[4] = -vb[0] * sx;
		m[5] = -vb[1] * sy;
		return;
	}
	if (par) {
		if (contains_ci(par, "xmin"))
			ax = 0;
		else if (contains_ci(par, "xmax"))
			ax = 2;
		if (contains_ci(par, "ymin"))
			ay = 0;
		else if (contains_ci(par, "ymax"))
			ay = 2;
	}
	s = (par && contains_ci(par, "slice")) ? (sx > sy ? sx : sy) :
	    (sx < sy ? sx : sy);
	tx = (w - vb[2] * s) * ax / 2.0;
	ty = (h - vb[3] * s) * ay / 2.0;
	m[0] = s; m[1] = 0; m[2] = 0; m[3] = s;
	m[4] = tx - vb[0] * s;
	m[5] = ty - vb[1] * s;
}

/* Resolve url(#id) on the nearest element (self or an ancestor) carrying
 * the paint attribute, then average the gradient's stops. */
static int svg_url_paint(unsigned int node, const char *attr,
			 unsigned short *color, unsigned int *alpha)
{
	const char *v = 0, *h;
	char id[64];
	unsigned int k, n = 0, g, c, sr = 0, sg = 0, sb = 0, sa = 0, cnt = 0;

	for (k = 0; node && k < 32 && !v; k++) {
		v = br_find_attr(&doc, node, attr);
		if (!v) {
			const char *style = br_find_attr(&doc, node, "style");

			if (style && contains_ci(style, "url(#"))
				v = strstr(style, "url(#");
		}
		if (v && !contains_ci(v, "url("))
			v = 0;
		node = doc.nodes[node].parent;
	}
	if (!v || !(h = strstr(v, "#")))
		return 0;
	h++;
	while (*h && *h != ')' && *h != '"' && *h != '\'' && n + 1 < sizeof(id))
		id[n++] = *h++;
	id[n] = '\0';
	g = br_find_id(&doc, id);
	/* Follow href chains (a gradient that only references another one's
	 * stops), at most a few hops. */
	for (k = 0; g && k < 4; k++) {
		unsigned int gi = g - 1;
		const char *ref;

		for (c = doc.nodes[gi].first; c; c = doc.nodes[c].next) {
			const char *nm, *sc, *so;
			unsigned short col = 0;
			double op = 1;

			if (doc.nodes[c].type != BR_NODE_ELEM)
				continue;
			nm = svg_elem_name(c);
			if (!svg_name_is(nm, "stop"))
				continue;
			sc = br_find_attr(&doc, c, "stop-color");
			so = br_find_attr(&doc, c, "stop-opacity");
			{
				const char *st = br_find_attr(&doc, c, "style");
				const char *q;

				if (st && (q = strstr(st, "stop-color:")) != 0)
					sc = q + 11;
				if (st && (q = strstr(st, "stop-opacity:")) != 0)
					so = q + 13;
			}
			if (sc) {
				unsigned int L = 0;

				while (sc[L] && sc[L] != ';' && sc[L] != '"')
					L++;
				if (!br_parse_color(sc, L, &col))
					col = 0;
			}
			if (so) {
				const char *p = so;
				int ok = 0;
				double x = svgr_num(&p, &ok);

				if (ok)
					op = x < 0 ? 0 : x > 1 ? 1 : x;
			}
			sr += (col >> 11) & 31;
			sg += (col >> 5) & 63;
			sb += col & 31;
			sa += (unsigned int)(op * 255);
			cnt++;
		}
		if (cnt)
			break;
		ref = br_find_attr(&doc, gi, "href");
		if (!ref)
			ref = br_find_attr(&doc, gi, "xlink:href");
		if (!ref || ref[0] != '#')
			break;
		g = br_find_id(&doc, ref + 1);
	}
	if (!cnt)
		return 0;
	*color = (unsigned short)(((sr / cnt) << 11) | ((sg / cnt) << 5) |
				  (sb / cnt));
	*alpha = sa / cnt;
	return 1;
}

static int svg_paint(unsigned int node, const struct br_style *st, int fill,
		     unsigned short *color, unsigned int *alpha)
{
	int mode = fill ? st->fill_mode : st->stroke_mode;
	const char *op = br_find_attr(&doc, node,
				      fill ? "fill-opacity" : "stroke-opacity");

	*alpha = 255;
	switch (mode) {
	case BR_PAINT_UNSET:
		if (!fill)
			return 0;
		*color = 0;
		break;
	case BR_PAINT_COLOR:
		*color = fill ? st->fill : st->stroke;
		break;
	case BR_PAINT_CURRENT:
		*color = st->color;
		break;
	case BR_PAINT_URL:
		if (!svg_url_paint(node, fill ? "fill" : "stroke", color,
				   alpha))
			return 0;
		break;
	default:
		return 0;
	}
	if (op) {
		const char *p = op;
		int ok = 0;
		double x = svgr_num(&p, &ok);

		if (ok)
			*alpha = (unsigned int)(*alpha *
						(x < 0 ? 0 : x > 1 ? 1 : x));
	}
	return *alpha > 0;
}

static void svg_draw_node(struct svgr_layer *L, unsigned int node,
			  const double m[6], const struct br_style *pst,
			  unsigned int alpha, int depth);

static void svg_draw_children(struct svgr_layer *L, unsigned int node,
			      const double m[6], const struct br_style *st,
			      unsigned int alpha, int depth)
{
	unsigned int c;

	for (c = doc.nodes[node].first; c; c = doc.nodes[c].next)
		if (doc.nodes[c].type == BR_NODE_ELEM)
			svg_draw_node(L, c, m, st, alpha, depth + 1);
}


/* Masks are not rendered.  A mask drawn with a gradient or pattern is a
 * fade (nodejs.org's hexagon backdrop): drawing its content at full
 * strength covers the page, so such content is skipped.  A mask of plain
 * shapes (a logo's full-size luminance mask) is drawn unmasked. */
static int svg_mask_fades_in(unsigned int n, int depth)
{
	unsigned int c;
	const char *f;

	if (depth > 8)
		return 0;
	f = br_find_attr(&doc, n, "fill");
	if (f && strstr(f, "url("))
		return 1;
	f = br_find_attr(&doc, n, "style");
	if (f && strstr(f, "url("))
		return 1;
	for (c = doc.nodes[n].first; c; c = doc.nodes[c].next)
		if (doc.nodes[c].type == BR_NODE_ELEM &&
		    svg_mask_fades_in(c, depth + 1))
			return 1;
	return 0;
}

static int svg_mask_fades(unsigned int node)
{
	const char *m = br_find_attr(&doc, node, "mask");
	unsigned int tgt;
	char id[64];
	unsigned int k = 0;

	if (!m || strncmp(m, "url(", 4))
		return 0;
	m += 4;
	while (*m == ' ' || *m == '"' || *m == '\'')
		m++;
	if (*m == '#')
		m++;
	while (*m && *m != ')' && *m != '"' && *m != '\'' && k + 1 < sizeof(id))
		id[k++] = *m++;
	id[k] = '\0';
	tgt = k ? br_find_id(&doc, id) : 0;
	if (!tgt)
		return 1;       /* an unknown mask: treat as a fade */
	return svg_mask_fades_in(tgt - 1, 0);
}

static void svg_draw_node(struct svgr_layer *L, unsigned int node,
			  const double pm[6], const struct br_style *pst,
			  unsigned int alpha, int depth)
{
	struct br_style st;
	const char *nm = svg_elem_name(node);
	const char *tf;
	double m[6];
	unsigned short color;
	unsigned int pa;
	int shape = 0, fillable = 1;

	if (depth > 24 || !nm)
		return;
	if (svg_name_is(nm, "defs") || svg_name_is(nm, "clippath") ||
	    svg_name_is(nm, "mask") || svg_name_is(nm, "symbol") ||
	    svg_name_is(nm, "lineargradient") ||
	    svg_name_is(nm, "radialgradient") || svg_name_is(nm, "pattern") ||
	    svg_name_is(nm, "filter") || svg_name_is(nm, "marker") ||
	    svg_name_is(nm, "style") || svg_name_is(nm, "script") ||
	    svg_name_is(nm, "title") || svg_name_is(nm, "desc") ||
	    svg_name_is(nm, "metadata") || svg_name_is(nm, "text") ||
	    svg_name_is(nm, "foreignobject"))
		return;
	if (svg_mask_fades(node))
		return;
	br_style_for(&doc, node, pst, &st);
	if (st.display == BR_DISPLAY_NONE)
		return;
	memcpy(m, pm, sizeof(m));
	tf = br_find_attr(&doc, node, "transform");
	if (tf)
		svgr_transform(m, tf);
	{
		const char *op = br_find_attr(&doc, node, "opacity");

		if (op) {
			const char *p = op;
			int ok = 0;
			double x = svgr_num(&p, &ok);

			if (ok)
				alpha = (unsigned int)(alpha *
						       (x < 0 ? 0 :
							x > 1 ? 1 : x));
		}
	}
	if (!alpha)
		return;
	if (svg_name_is(nm, "g") || svg_name_is(nm, "a") ||
	    svg_name_is(nm, "switch")) {
		svg_draw_children(L, node, m, &st, alpha, depth);
		return;
	}
	if (svg_name_is(nm, "svg")) {
		double vb[4], x = svg_attr_num(node, "x", 0, 0),
		       y = svg_attr_num(node, "y", 0, 0);
		double t[6] = { 1, 0, 0, 1, 0, 0 };

		t[4] = x;
		t[5] = y;
		svgr_mat_mul(m, m, t);
		double ow = svg_vp_w, oh = svg_vp_h;

		if (svg_viewbox4(node, vb)) {
			double w = svg_attr_num(node, "width", vb[2], ow);
			double h = svg_attr_num(node, "height", vb[3], oh);
			double vm[6];

			svg_viewport_matrix(node, vb, w, h, vm);
			svgr_mat_mul(m, m, vm);
			svg_vp_w = vb[2];
			svg_vp_h = vb[3];
		}
		svg_draw_children(L, node, m, &st, alpha, depth);
		svg_vp_w = ow;
		svg_vp_h = oh;
		return;
	}
	if (svg_name_is(nm, "use")) {
		const char *ref = br_find_attr(&doc, node, "href");
		unsigned int tgt;
		double t[6] = { 1, 0, 0, 1, 0, 0 };

		if (!ref)
			ref = br_find_attr(&doc, node, "xlink:href");
		if (!ref || ref[0] != '#')
			return;
		tgt = br_find_id(&doc, ref + 1);
		if (!tgt || tgt - 1 == node)
			return;
		tgt--;
		t[4] = svg_attr_num(node, "x", 0, 0);
		t[5] = svg_attr_num(node, "y", 0, 0);
		svgr_mat_mul(m, m, t);
		if (svg_name_is(svg_elem_name(tgt), "symbol")) {
			double vb[4];

			double ow = svg_vp_w, oh = svg_vp_h;

			if (svg_viewbox4(tgt, vb)) {
				/* A <use> without width/height sizes the
				 * symbol to 100% of the viewport: Docusaurus'
				 * 13.5px external-link icon references a
				 * 24-unit symbol and showed only its corner. */
				double w = svg_attr_num(node, "width",
							ow > 0 ? ow : vb[2], ow);
				double h = svg_attr_num(node, "height",
							oh > 0 ? oh : vb[3], oh);
				double vm[6];

				svg_viewport_matrix(tgt, vb, w, h, vm);
				svgr_mat_mul(m, m, vm);
				svg_vp_w = vb[2];
				svg_vp_h = vb[3];
			}
			svg_draw_children(L, tgt, m, &st, alpha, depth);
			svg_vp_w = ow;
			svg_vp_h = oh;
		} else {
			svg_draw_node(L, tgt, m, &st, alpha, depth + 1);
		}
		return;
	}

	svgr_reset(&svg_geom, m);
	if (svg_name_is(nm, "path")) {
		const char *d = br_find_attr(&doc, node, "d");

		if (d) {
			svgr_path(&svg_geom, d);
			shape = 1;
		}
	} else if (svg_name_is(nm, "rect")) {
		double w = svg_attr_num(node, "width", 0, svg_vp_w);
		double h = svg_attr_num(node, "height", 0, svg_vp_h);
		double rx = svg_attr_num(node, "rx", -1, w);
		double ry = svg_attr_num(node, "ry", -1, h);

		if (rx < 0)
			rx = ry < 0 ? 0 : ry;
		if (ry < 0)
			ry = rx;
		svgr_rect(&svg_geom, svg_attr_num(node, "x", 0, svg_vp_w),
			  svg_attr_num(node, "y", 0, svg_vp_h), w, h, rx, ry);
		shape = 1;
	} else if (svg_name_is(nm, "circle")) {
		double r = svg_attr_num(node, "r", 0, svg_vp_w);

		svgr_ellipse(&svg_geom, svg_attr_num(node, "cx", 0, svg_vp_w),
			     svg_attr_num(node, "cy", 0, svg_vp_h), r, r);
		shape = 1;
	} else if (svg_name_is(nm, "ellipse")) {
		svgr_ellipse(&svg_geom, svg_attr_num(node, "cx", 0, svg_vp_w),
			     svg_attr_num(node, "cy", 0, svg_vp_h),
			     svg_attr_num(node, "rx", 0, svg_vp_w),
			     svg_attr_num(node, "ry", 0, svg_vp_h));
		shape = 1;
	} else if (svg_name_is(nm, "line")) {
		svgr_move(&svg_geom, svg_attr_num(node, "x1", 0, svg_vp_w),
			  svg_attr_num(node, "y1", 0, svg_vp_h));
		svgr_line(&svg_geom, svg_attr_num(node, "x2", 0, svg_vp_w),
			  svg_attr_num(node, "y2", 0, svg_vp_h));
		shape = 1;
		fillable = 0;
	} else if (svg_name_is(nm, "polyline") ||
		   svg_name_is(nm, "polygon")) {
		const char *pts = br_find_attr(&doc, node, "points");

		if (pts) {
			svgr_points(&svg_geom, pts,
				    svg_name_is(nm, "polygon"));
			shape = 1;
		}
	}
	if (!shape)
		return;
	if (fillable && svg_paint(node, &st, 1, &color, &pa))
		svgr_fill(&svg_geom, L, color, pa * alpha / 255,
			  st.fill_evenodd);
	if (svg_paint(node, &st, 0, &color, &pa)) {
		double sw = st.stroke_w ? st.stroke_w / 16.0 : 1.0;
		double sc = sqrt(fabs(m[0] * m[3] - m[1] * m[2]));

		svgr_stroke(&svg_geom, L, sw * sc, color, pa * alpha / 255);
	}
}

/* <text> elements: drawn straight onto the page every frame (the glyph
 * renderer targets the ngui canvas, not a layer).  x/y map through the
 * accumulated transform; the font size scales with it. */
static void svg_draw_text(struct ngui *ui, unsigned int node,
			  const double pm[6], const struct br_style *pst,
			  int ox, int oy, int depth)
{
	unsigned int c;

	if (depth > 24)
		return;
	for (c = doc.nodes[node].first; c; c = doc.nodes[c].next) {
		struct br_style st;
		const char *nm, *tf;
		double m[6];

		if (doc.nodes[c].type != BR_NODE_ELEM)
			continue;
		nm = svg_elem_name(c);
		if (!nm || svg_name_is(nm, "defs") ||
		    svg_name_is(nm, "symbol") || svg_name_is(nm, "mask") ||
		    svg_name_is(nm, "clippath") || svg_mask_fades(c))
			continue;
		br_style_for(&doc, c, pst, &st);
		if (st.display == BR_DISPLAY_NONE)
			continue;
		memcpy(m, pm, sizeof(m));
		tf = br_find_attr(&doc, c, "transform");
		if (tf)
			svgr_transform(m, tf);
		if (svg_name_is(nm, "text")) {
			unsigned int t = doc.nodes[c].first;
			const char *s;
			unsigned int n, tw;
			double x = svg_attr_num(c, "x", 0, 0),
			       y = svg_attr_num(c, "y", 0, 0);
			double sc = sqrt(fabs(m[0] * m[3] - m[1] * m[2]));
			int px = (int)((st.font_px ? st.font_px : 16) * sc + 0.5);
			int tx, ty, anchor;
			unsigned short col;
			unsigned int pa;

			if (!t || doc.nodes[t].type != BR_NODE_TEXT)
				continue;
			if (px < 6)
				px = 6;
			if (px > 72)
				px = 72;
			if (!svg_paint(c, &st, 1, &col, &pa))
				continue;
			s = doc.text + doc.nodes[t].text_off;
			n = doc.nodes[t].text_len;
			st.font_px = (unsigned char)px;
			tw = face_text_width(ui, &st, s, n);
			tx = ox + (int)(m[0] * x + m[2] * y + m[4]);
			ty = oy + (int)(m[1] * x + m[3] * y + m[5]) -
			     ngui_text_ascent_face(ui, style_face(&st), px,
						   st.mono);
			anchor = st.align;
			if (doc.nodes[c].attr_flags & BR_ATTR_ANCHOR_MIDDLE)
				anchor = BR_ALIGN_CENTER;
			else if (doc.nodes[c].attr_flags & BR_ATTR_ANCHOR_END)
				anchor = BR_ALIGN_RIGHT;
			if (anchor == BR_ALIGN_CENTER)
				tx -= (int)tw / 2;
			else if (anchor == BR_ALIGN_RIGHT)
				tx -= (int)tw;
			ngui_text_px_face_utf8_ex(ui, style_face(&st), tx, ty,
					       s, n, col, px, st.bold == 1,
					       st.italic, st.mono,
					       style_synth_bold(&st));
		} else {
			svg_draw_text(ui, c, m, &st, ox, oy, depth + 1);
		}
	}
}

static void svg_root_matrix(unsigned int node, int w, int h, double m[6])
{
	double vb[4];

	if (svg_viewbox4(node, vb)) {
		svg_viewport_matrix(node, vb, w, h, m);
	} else {
		m[0] = 1; m[1] = 0; m[2] = 0; m[3] = 1; m[4] = 0; m[5] = 0;
	}
}

static struct svg_cache_ent *svg_layer(unsigned int node, int w, int h,
				       const struct br_style *st)
{
	struct svg_cache_ent *e = 0;
	struct svgr_layer L;
	double m[6];
	unsigned int i, need = (unsigned int)w * (unsigned int)h;

	svg_cache_clock++;
	for (i = 0; i < SVG_CACHE_MAX; i++)
		if (svg_cache[i].px && svg_cache[i].node == node &&
		    svg_cache[i].w == w && svg_cache[i].h == h) {
			svg_cache[i].stamp = svg_cache_clock;
			return &svg_cache[i];
		}
	if (need > SVG_CACHE_PIXELS)
		return 0;
	/* Evict least recently used layers until this one fits. */
	for (;;) {
		struct svg_cache_ent *lru = 0, *free_slot = 0;

		for (i = 0; i < SVG_CACHE_MAX; i++) {
			if (!svg_cache[i].px) {
				if (!free_slot)
					free_slot = &svg_cache[i];
			} else if (!lru || svg_cache[i].stamp < lru->stamp) {
				lru = &svg_cache[i];
			}
		}
		if (free_slot && svg_cache_pixels + need <= SVG_CACHE_PIXELS) {
			e = free_slot;
			break;
		}
		if (!lru)
			return 0;
		svg_cache_pixels -= (unsigned int)(lru->w * lru->h);
		free(lru->px);
		free(lru->a);
		memset(lru, 0, sizeof(*lru));
	}
	if (!svg_geom_buf) {
		svg_geom_buf = malloc(SVG_MAX_POINTS * (2 * sizeof(float) + 1));
		if (!svg_geom_buf)
			return 0;
	}
	svgr_init(&svg_geom, svg_geom_buf, SVG_MAX_POINTS);
	e->px = (unsigned short *)malloc(need * sizeof(unsigned short));
	e->a = (unsigned char *)calloc(need, 1);
	if (!e->px || !e->a) {
		free(e->px);
		free(e->a);
		memset(e, 0, sizeof(*e));
		return 0;
	}
	e->node = node;
	e->w = w;
	e->h = h;
	e->stamp = svg_cache_clock;
	svg_cache_pixels += need;
	L.px = e->px;
	L.a = e->a;
	L.w = w;
	L.h = h;
	svg_root_matrix(node, w, h, m);
	{
		double vb[4];

		if (svg_viewbox4(node, vb)) {
			svg_vp_w = vb[2];
			svg_vp_h = vb[3];
		} else {
			svg_vp_w = w;
			svg_vp_h = h;
		}
	}
	svg_draw_children(&L, node, m, st, 255, 0);
	return e;
}

/* ---- SVG files as images (<img src="logo.svg">, CSS backgrounds) ----
 *
 * The markup is parsed into a detached subtree of the page document and
 * drawn with the inline-SVG renderer above into a fresh RGB565 + alpha
 * bitmap, which then behaves like any decoded image.  currentColor is
 * black (an image has no inherited text colour); <text> is not drawn. */
static int svg_text_sniff(const unsigned char *d, unsigned int len)
{
	unsigned int i = 0;

	if (len >= 3 && d[0] == 0xEF && d[1] == 0xBB && d[2] == 0xBF)
		i = 3;
	while (i < len) {
		while (i < len && (d[i] == ' ' || d[i] == '\t' ||
				   d[i] == '\r' || d[i] == '\n'))
			i++;
		if (i + 4 <= len && !memcmp(d + i, "<svg", 4))
			return 1;
		if (i + 4 <= len && !memcmp(d + i, "<!--", 4)) {
			i += 4;
			while (i + 3 <= len && memcmp(d + i, "-->", 3))
				i++;
			i += 3;
			continue;
		}
		if (i + 1 < len && d[i] == '<' && (d[i + 1] == '?' || d[i + 1] == '!')) {
			while (i < len && d[i] != '>')
				i++;
			i++;
			continue;
		}
		return 0;
	}
	return 0;
}

static int svg_len_attr(unsigned int node, const char *name)
{
	const char *v = br_find_attr(&doc, node, name);
	int n = 0, any = 0;

	if (!v)
		return 0;
	while (*v == ' ')
		v++;
	while (*v >= '0' && *v <= '9') {
		n = n * 10 + (*v++ - '0');
		any = 1;
	}
	if (*v == '.')
		while (*++v >= '0' && *v <= '9')
			;
	if (!any || *v == '%')
		return 0;
	return n;
}

static int svg_decode_image(const unsigned char *data, unsigned int len,
			    struct br_image *bi, int box_w, int box_h)
{
	unsigned int holder, svg = 0, c, need, i;
	struct br_style base = base_style(), st;
	struct svgr_layer L;
	double vb[4], m[6];
	int w, h, have_vb, nat_w, nat_h;

	holder = br_create_element(&doc, "div", 3);
	if (!holder) {
		s_copy(bi->err, "page is full", sizeof(bi->err));
		return -1;
	}
	holder--;
	br_set_inner_html(&doc, holder, (const char *)data, len);
	for (c = doc.nodes[holder].first; c; c = doc.nodes[c].next)
		if (doc.nodes[c].type == BR_NODE_ELEM &&
		    doc.nodes[c].tag == BR_TAG_SVG) {
			svg = c;
			break;
		}
	if (!svg) {
		s_copy(bi->err, "bad SVG", sizeof(bi->err));
		return -1;
	}
	have_vb = svg_viewbox4(svg, vb) && vb[2] > 0 && vb[3] > 0;
	w = svg_len_attr(svg, "width");
	h = svg_len_attr(svg, "height");
	if (!w && !h) {
		w = have_vb ? (int)(vb[2] + 0.5) : 150;
		h = have_vb ? (int)(vb[3] + 0.5) : 150;
	} else if (!w) {
		w = have_vb ? (int)(h * vb[2] / vb[3] + 0.5) : h;
	} else if (!h) {
		h = have_vb ? (int)(w * vb[3] / vb[2] + 0.5) : w;
	}
	/* Layout uses the intrinsic size (its aspect ratio scales a
	 * max-width-clamped <img>), even when the raster is the box size:
	 * heise's 696x391 placeholder decoded for a 500x3384 box reported
	 * 500x3384, and `max-width:100%` kept the 3384 px attribute height,
	 * a grey sheet over every teaser.  Small icons are drawn at up to
	 * 4x so CSS scaling stays crisp. */
	nat_w = w;
	nat_h = h;
	if (box_w > 0 && box_h > 0) {
		w = box_w;
		h = box_h;
	}
	while (w < 96 && h < 96 && w * h > 0 && w * 2 <= 384) {
		w *= 2;
		h *= 2;
	}
	if (w > BR_IMG_LAYOUT_W) {
		h = (int)((long)h * BR_IMG_LAYOUT_W / w);
		w = BR_IMG_LAYOUT_W;
	}
	if (h > 2048)
		h = 2048;
	/* An SVG with nothing to draw (a lazy-load placeholder,
	 * `data:image/svg+xml,<svg viewBox='0 0 949 534'></svg>`) keeps its
	 * intrinsic size for layout but is one transparent pixel: Spiegel
	 * has ~30 of them, and at full size they took the whole image budget
	 * before the real photos arrived. */
	for (c = doc.nodes[svg].first; c; c = doc.nodes[c].next)
		if (doc.nodes[c].type == BR_NODE_ELEM)
			break;
	if (!c)
		w = h = 1;
	if (w < 1)
		w = 1;
	if (h < 1)
		h = 1;
	need = (unsigned int)w * (unsigned int)h;
	if (image_pixels + need > BR_IMG_PIXEL_BUDGET) {
		s_copy(bi->err, "image budget exhausted", sizeof(bi->err));
		return -1;
	}
	if (!svg_geom_buf) {
		svg_geom_buf = malloc(SVG_MAX_POINTS * (2 * sizeof(float) + 1));
		if (!svg_geom_buf) {
			s_copy(bi->err, "out of memory", sizeof(bi->err));
			return -1;
		}
	}
	svgr_init(&svg_geom, svg_geom_buf, SVG_MAX_POINTS);
	L.px = (unsigned short *)malloc(need * sizeof(unsigned short));
	L.a = (unsigned char *)calloc(need, 1);
	if (!L.px || !L.a) {
		free(L.px);
		free(L.a);
		s_copy(bi->err, "out of memory", sizeof(bi->err));
		return -1;
	}
	for (i = 0; i < need; i++)
		L.px[i] = 0xFFFF;
	L.w = w;
	L.h = h;
	base.color = 0x0000;
	br_style_for(&doc, svg, &base, &st);
	svg_root_matrix(svg, w, h, m);
	if (!have_vb && nat_w > 0 && nat_h > 0) {
		/* No viewBox: user units are CSS pixels of the natural size,
		 * so the up-to-4x raster (and a box size) must scale them.
		 * A 40x20 icon used to fill only the top-left quarter of its
		 * 160x80 bitmap and was drawn at a quarter of its size. */
		m[0] = (double)w / nat_w;
		m[3] = (double)h / nat_h;
	}
	svg_vp_w = have_vb ? vb[2] : nat_w;
	svg_vp_h = have_vb ? vb[3] : nat_h;
	svg_draw_children(&L, svg, m, &st, 255, 0);
	bi->native_w = nat_w;
	bi->native_h = nat_h;
	bi->img.format = 0;
	bi->img.w = (unsigned int)w;
	bi->img.h = (unsigned int)h;
	bi->img.px = L.px;
	bi->img.alpha = L.a;
	bi->img.flags = 0;
	bi->state = 1;
	image_pixels += need;
	return 0;
}

/* Intrinsic size of an inline <svg> in a w-wide containing box. */
static void svg_size(unsigned int node, const struct br_style *st, int cw,
		     int *out_w, int *out_h)
{
	double vb[4];
	int has_vb = svg_viewbox4(node, vb);
	double aw = svg_attr_num(node, "width", -1, cw);
	double ah = svg_attr_num(node, "height", -1, 0);
	int w, h, css_h = 0;

	/* A CSS height: px, or a percentage of the containing block's
	 * definite height (BBC's News logo, `height: 100%` in a 26 px box
	 * with `width: auto`, filled the whole column 1000 px tall). */
	if (st->height_kind == 1)
		css_h = st->height;
	else if ((st->height_kind == 2 || st->height_kind == 3) &&
		 svg_cb_h > 0)
		css_h = style_height_px(st, svg_cb_h);
	if (st->width_kind)
		w = cw;
	else if (aw > 0)
		w = (int)(aw + 0.5);
	else if (css_h > 0 && has_vb)
		w = (int)(css_h * vb[2] / vb[3] + 0.5);
	else if (ah > 0 && has_vb)
		w = (int)(ah * vb[2] / vb[3] + 0.5);
	else if (has_vb)
		w = cw;
	else
		w = 300;
	if (st->max_width_kind == 1 && w > st->max_width)
		w = st->max_width;
	if (w > cw && cw > 0 && !(aw > 0))
		w = cw;
	if (w < 1)
		w = 1;
	if (w > 2000)
		w = 2000;
	if (css_h > 0)
		h = css_h;
	else if (ah > 0)
		h = (int)(ah + 0.5);
	else if (has_vb)
		h = (int)(w * vb[3] / vb[2] + 0.5);
	else
		h = 150;
	if (h < 1)
		h = 1;
	if (h > 1400)
		h = 1400;
	*out_w = w;
	*out_h = h;
}

static void svg_paint_box(struct ngui *ui, unsigned int node,
			  const struct br_style *st, int x, int y, int w, int h)
{
	struct svg_cache_ent *e;
	struct ngui_rect clip = { 0, 0, ui->w, ui->h }, r = { x, y, w, h };
	int cx0, cy0, cx1, cy1, px, py;
	double m[6];

	if (ui->nclip > 0)
		clip = ui->clip[ui->nclip - 1];
	cx0 = r.x > clip.x ? r.x : clip.x;
	cy0 = r.y > clip.y ? r.y : clip.y;
	cx1 = r.x + r.w < clip.x + clip.w ? r.x + r.w : clip.x + clip.w;
	cy1 = r.y + r.h < clip.y + clip.h ? r.y + r.h : clip.y + clip.h;
	if (cx0 >= cx1 || cy0 >= cy1)
		return;
	e = svg_layer(node, w, h, st);
	if (e) {
		for (py = cy0; py < cy1; py++) {
			unsigned int srow = (unsigned int)(py - y) *
					    (unsigned int)w;
			unsigned short *dst = ui->px + py * ui->w;

			for (px = cx0; px < cx1; px++) {
				unsigned int si = srow + (unsigned int)(px - x);
				unsigned int a = e->a[si];

				if (!a)
					continue;
				dst[px] = a >= 255 ? e->px[si] :
					  blend_rgb565(dst[px], e->px[si], a);
			}
		}
	}
	svg_root_matrix(node, w, h, m);
	ngui_push_clip(ui, r);
	svg_draw_text(ui, node, m, st, x, y, 0);
	ngui_pop_clip(ui);
}

/* Size and paint a block-level/absolutely positioned <img>.  Inline images
 * keep using add_image_run(); this covers the CSS `position:absolute;
 * width:100%` poster pattern used by news sites. */
static void image_block_size(unsigned int node, const struct br_style *st,
			     int cbw, int *out_w, int *out_h)
{
	struct br_node *nd = &doc.nodes[node];
	int idx = nd->img_index;
	int iw = 0, ih = 0, w, h, aw, ah;

	if (idx >= 0 && idx < image_count && images[idx].state == 1) {
		iw = (int)images[idx].img.w;
		ih = (int)images[idx].img.h;
		if (iw <= 0 || ih <= 0) {
			iw = (int)images[idx].native_w;
			ih = (int)images[idx].native_h;
		}
	}
	if (st->width_kind)
		w = style_width_px(st, cbw);
	else if (nd->width_attr)
		w = nd->width_pct ? cbw * nd->width_attr / 100 :
		    (int)nd->width_attr;
	else if (nd->height_attr && !nd->height_pct && iw && ih)
		w = iw * (int)nd->height_attr / ih;
	else if (iw)
		w = iw;
	else
		w = 64;
	/* max-width/min-width against the containing block: Tailwind's
	 * img{max-width:100%;height:auto} plus "min-w-full absolute" sizes a
	 * 300x300 thumbnail to its 75 px avatar box. */
	if (st->max_width_kind) {
		int mw = st->max_width_kind == 3 ?
			 cbw * st->max_width_calc_pct / 100 +
			 st->max_width_calc_px :
			 st->max_width_kind == 2 ?
			 cbw * (int)st->max_width / 100 : (int)st->max_width;

		if (mw > 0 && w > mw)
			w = mw;
	}
	if (st->min_width_kind) {
		int mn = st->min_width_kind == 3 ?
			 cbw * st->min_width_calc_pct / 100 +
			 st->min_width_calc_px :
			 st->min_width_kind == 2 ?
			 cbw * (int)st->min_width / 100 : (int)st->min_width;

		if (mn > w)
			w = mn;
	}
	if (w < 8)
		w = 8;
	if (cbw > 0 && w > cbw)
		w = cbw;
	/* Without a CSS height the attributes (or the bitmap) only give the
	 * aspect ratio: a width clamped by max-width scales the height too,
	 * instead of letterboxing the image into its attribute height. */
	aw = nd->width_attr && !nd->width_pct ? (int)nd->width_attr : iw;
	ah = nd->height_attr && !nd->height_pct ? (int)nd->height_attr : ih;
	if (st->height_kind)
		h = style_height_px(st, cbw);
	else if (aw > 0 && ah > 0)
		h = w * ah / aw;
	else if (nd->height_attr)
		h = nd->height_pct ? cbw * nd->height_attr / 100 :
		    (int)nd->height_attr;
	else
		h = 64;
	if (h < 8)
		h = 8;
	*out_w = w;
	*out_h = h;
}

static void draw_image_block(struct lay *l, unsigned int node, int x, int y,
			     int dw, int dh)
{
	int idx = doc.nodes[node].img_index;

	if (idx >= 0 && idx < image_count && images[idx].state == 1) {
		struct img_image *src = image_display_get(&images[idx], dw, dh);
		struct img_blit b;

		if (!src)
			src = &images[idx].img;
		b.dst = l->ui->px;
		b.dst_w = l->ui->w;
		b.dst_h = l->ui->h;
		b.clip_x = page_rect.x;
		b.clip_y = page_rect.y;
		b.clip_w = page_rect.w - page_gutter;
		b.clip_h = page_rect.h;
		img_clip_ui(l->ui, &b);
		b.x = x;
		b.y = y;
		b.scale = ((unsigned int)dw << 16) / src->w;
		b.bg = ui.theme.bg;
		b.bg2 = ui.theme.bg;
		b.dst_a = 0;
		/* OVER_DST is only needed for an alpha source; an opaque one can
		 * take img_draw's 1:1 copy path. */
		b.flags = src->alpha ? IMG_BLIT_OVER_DST : 0;
		img_draw(src, &b);
	} else if (l->draw) {
		ngui_fill_rect(l->ui, (struct ngui_rect){x, y, dw, dh},
			       0xD69A);
		ngui_frame(l->ui, (struct ngui_rect){x, y, dw, dh}, 0x8410);
		ngui_text(l->ui, x + 8, y + 8, "[image]", 0x4208);
	}
}

static int intrinsic_width(struct ngui *ui, unsigned int node,
			   const struct br_style *pst, int depth, int base);

/* ---- CSS transitions (opacity, transform translate) ----
 *
 * The cascade only knows the current computed value, so the paint pass
 * remembers each element's last target value (pstate[]).  When a later
 * paint sees a different target and the element has a transition for that
 * property, an animation from the value on screen to the new target starts
 * and the page is repainted every pass until it ends; then `transitionend`
 * is dispatched.  The start state is whatever the previous paint saw: a
 * script that changes a class right after display (Bootstrap adds `.in`)
 * forces a reflow first (offsetWidth), and js_force_layout() is a paint
 * pass, so that state is recorded like in a browser.  Only the render
 * pass records (render_pass); the measure pass does not. */
#define ANIM_MAX  32
#define ANIM_OP   0
#define ANIM_TX   1
#define ANIM_TY   2

struct anim {
	unsigned short node;
	unsigned char prop, ease;
	short from, to;
	unsigned int t0, dur;
	unsigned int seq;       /* render_seq of the last paint that saw it */
};

static struct anim anims[ANIM_MAX];
static int nanims;
static int render_pass;
static unsigned int render_seq;
static unsigned short anim_ended[ANIM_MAX];
static int nanim_ended;



static int anim_ease(int ease, int p)      /* p and result 0..1024 */
{
	int q = 1024 - p;

	switch (ease) {
	case BR_EASE_LINEAR:
		return p;
	case BR_EASE_IN:
		return (int)((long)p * p / 1024);
	case BR_EASE_OUT:
		return 1024 - (int)((long)q * q / 1024 * q / 1024);
	default:                /* ease, ease-in-out: smoothstep */
		return (int)((long)p * p / 1024 * (3072 - 2 * p) / 1024);
	}
}

static int anim_find(unsigned int node, int prop)
{
	int i;

	for (i = 0; i < nanims; i++)
		if (anims[i].node == node && anims[i].prop == prop)
			return i;
	return -1;
}

static int anim_now(const struct anim *a, unsigned int now)
{
	unsigned int dt = now - a->t0;
	int p;

	if (dt >= a->dur)
		return a->to;
	p = anim_ease(a->ease, (int)(dt * 1024 / a->dur));
	return a->from + (int)((long)(a->to - a->from) * p / 1024);
}

static int anim_has(unsigned int node)
{
	int i;

	for (i = 0; i < nanims; i++)
		if (anims[i].node == node)
			return 1;
	return 0;
}

/* The value to paint for a property whose computed target is `target`. */
static int anim_value(unsigned int node, int prop, int target,
		      const struct br_style *st)
{
	struct paint_state *ps;
	unsigned int now = u_ticks_ms();
	int i, prev, bit = 1 << prop;
	int tr = prop == ANIM_OP ? (st->tr_mask & BR_TR_OPACITY) :
				   (st->tr_mask & BR_TR_TRANSFORM);

	if (!render_pass || node >= BR_MAX_NODES)
		return target;
	ps = &pstate[node];
	prev = prop == ANIM_OP ? ps->op : prop == ANIM_TX ? ps->tx : ps->ty;
	i = anim_find(node, prop);
	if ((ps->seen & bit) && prev != target) {
		if (tr && st->tr_ms) {
			int from = i >= 0 ? anim_now(&anims[i], now) : prev;

			if (i < 0 && nanims < ANIM_MAX)
				i = nanims++;
			if (i >= 0) {
				anims[i].node = (unsigned short)node;
				anims[i].prop = (unsigned char)prop;
				anims[i].ease = st->tr_ease;
				anims[i].from = (short)from;
				anims[i].to = (short)target;
				anims[i].t0 = now;
				anims[i].dur = st->tr_ms;
				anims[i].seq = render_seq;
			}
		} else if (i >= 0) {
			anims[i] = anims[--nanims];
			i = -1;
		}
	}
	ps->seen |= (unsigned char)bit;
	if (prop == ANIM_OP)
		ps->op = (unsigned char)target;
	else if (prop == ANIM_TX)
		ps->tx = (short)target;
	else
		ps->ty = (short)target;
	if (i < 0)
		return target;
	anims[i].seq = render_seq;
	if (now - anims[i].t0 >= anims[i].dur) {
		if (nanim_ended < ANIM_MAX)
			anim_ended[nanim_ended++] = anims[i].node;
		anims[i] = anims[--nanims];
		return target;
	}
	return anim_now(&anims[i], now);
}

/* After the frame: running animations need another paint, and finished
 * ones get their `transitionend` (Bootstrap also has a timer fallback). */
static void anim_after_frame(void)
{
	static unsigned int checked_seq;
	int i, j, n = nanim_ended;

	/* An element removed or hidden mid-transition is no longer painted;
	 * its animation would otherwise keep every frame re-rendering. */
	if (render_seq != checked_seq) {
		for (i = 0; i < nanims; )
			if (anims[i].seq != render_seq)
				anims[i] = anims[--nanims];
			else
				i++;
		checked_seq = render_seq;
	}
	if (nanims) {
		/* Transitions only animate opacity and translate.  Repaint the
		 * union of their boxes (expanded by the translate range) through
		 * the cached-page partial path instead of re-rendering the whole
		 * page on every frame. */
		if (page_cache_valid && layout_valid) {
			struct ngui_rect acc;
			int have = 0, forced = 0, k;

			for (k = 0; k < nanims; k++) {
				struct anim *a = &anims[k];
				struct ngui_rect r;
				int rh = 0, extra = 0;
				int x0, y0, x1, y1;

				subtree_paint_union(a->node, &r, &rh);
				if (!rh) {
					forced = 1;
					break;
				}
				if (a->prop == ANIM_TX) {
					int f = a->from < 0 ? -a->from : a->from;
					int t = a->to < 0 ? -a->to : a->to;

					extra = f > t ? f : t;
				} else if (a->prop == ANIM_TY) {
					int f = a->from < 0 ? -a->from : a->from;
					int t = a->to < 0 ? -a->to : a->to;

					extra = f > t ? f : t;
				}
				x0 = r.x;
				y0 = r.y;
				x1 = r.x + r.w;
				y1 = r.y + r.h;
				if (a->prop == ANIM_TX) {
					x0 -= extra;
					x1 += extra;
				} else if (a->prop == ANIM_TY) {
					y0 -= extra;
					y1 += extra;
				}
				if (x0 < page_rect.x) x0 = page_rect.x;
				if (y0 < page_rect.y) y0 = page_rect.y;
				if (x1 > page_rect.x + page_rect.w)
					x1 = page_rect.x + page_rect.w;
				if (y1 > page_rect.y + page_rect.h)
					y1 = page_rect.y + page_rect.h;
				if (x1 <= x0 || y1 <= y0)
					continue;
				paint_rect_union(&acc, &have, x0, y0,
						 x1 - x0, y1 - y0);
			}
			if (forced || !have) {
				acc = page_rect;
				have = 1;
			}
			if (!paint_dirty_valid) {
				paint_dirty_rect = acc;
				paint_dirty_valid = 1;
			} else {
				struct ngui_rect merged = paint_dirty_rect;
				int mhave = 1;

				paint_rect_union(&merged, &mhave, acc.x, acc.y,
						 acc.w, acc.h);
				paint_dirty_rect = merged;
			}
		} else {
			page_cache_valid = 0;
		}
		ngui_invalidate(&ui);
	}
	nanim_ended = 0;
	if (!js_browser_active())
		return;
	for (i = 0; i < n; i++) {
		for (j = 0; j < i; j++)
			if (anim_ended[j] == anim_ended[i])
				break;
		if (j == i && anim_ended[i] < doc.nnode)
			js_browser_event(anim_ended[i], "transitionend", 1, 0);
	}
}

/* Group opacity for a translucent positioned box: the page area under it
 * is saved before the box paints and blended back afterwards. */
static unsigned short *alpha_snap;
static unsigned int alpha_snap_px;

/* Rounded clips for overflow:hidden boxes with border-radius: the box's
 * pixels are saved before its children paint and restored outside the
 * rounded shape afterwards (text, images and backgrounds all clip).  One
 * buffer per nesting level, kept across frames until a navigation. */
#define RCLIP_MAX 8
static unsigned short *rclip_buf[RCLIP_MAX];
static unsigned int rclip_cap[RCLIP_MAX];
static int rclip_depth;
#define GROUP_ALPHA_MAX 4
static unsigned short *ga_buf[GROUP_ALPHA_MAX];
static unsigned int ga_cap[GROUP_ALPHA_MAX];
static int ga_depth;

static void anim_reset(void)
{
	if (pstate)
		memset(pstate, 0, BR_MAX_NODES * sizeof(*pstate));
	nanims = 0;
	nanim_ended = 0;
	alpha_snap = 0;         /* lived in the page heap that is being reset */
	alpha_snap_px = 0;
	{
		int i;

		for (i = 0; i < RCLIP_MAX; i++) {
			rclip_buf[i] = 0;
			rclip_cap[i] = 0;
		}
		rclip_depth = 0;
		for (i = 0; i < GROUP_ALPHA_MAX; i++) {
			ga_buf[i] = 0;
			ga_cap[i] = 0;
		}
		ga_depth = 0;
	}
}

/* Group opacity for an in-flow box: snapshot its box, paint box and
 * descendants normally, then blend the changed pixels back at `a`.
 * Nested translucent boxes use separate slots. */
static int group_alpha_begin(struct ngui *ui, struct ngui_rect box,
			     struct ngui_rect *save, int *slot)
{
	int x0 = box.x, y0 = box.y, x1 = box.x + box.w, y1 = box.y + box.h;
	unsigned int n;
	int s, y;

	if (!ui || !ui->px || !ui->w || !ui->h || ga_depth >= GROUP_ALPHA_MAX)
		return 0;
	if (ui->nclip > 0) {
		struct ngui_rect c = ui->clip[ui->nclip - 1];

		if (x0 < c.x) x0 = c.x;
		if (y0 < c.y) y0 = c.y;
		if (x1 > c.x + c.w) x1 = c.x + c.w;
		if (y1 > c.y + c.h) y1 = c.y + c.h;
	}
	if (x0 < 0) x0 = 0;
	if (y0 < 0) y0 = 0;
	if (x1 > ui->w) x1 = ui->w;
	if (y1 > ui->h) y1 = ui->h;
	if (x1 <= x0 || y1 <= y0)
		return 0;
	n = (unsigned int)(x1 - x0) * (unsigned int)(y1 - y0);
	if (n > 2u * 1024u * 1024u)
		return 0;
	s = ga_depth;
	if (ga_cap[s] < n) {
		unsigned short *nb = (unsigned short *)malloc(n * 2u);

		if (!nb)
			return 0;
		if (ga_buf[s])
			free(ga_buf[s]);
		ga_buf[s] = nb;
		ga_cap[s] = n;
	}
	for (y = y0; y < y1; y++)
		memcpy(ga_buf[s] + (unsigned int)(y - y0) *
		       (unsigned int)(x1 - x0),
		       ui->px + (unsigned int)y * ui->w + x0,
		       (unsigned int)(x1 - x0) * 2u);
	*save = (struct ngui_rect){x0, y0, x1 - x0, y1 - y0};
	*slot = s;
	ga_depth++;
	return 1;
}

static void group_alpha_end(struct ngui *ui, int a, struct ngui_rect save,
			    int slot)
{
	const unsigned short *old = ga_buf[slot];
	int x, y;

	if (!ui || !ui->px || a >= 255)
		goto done;
	for (y = save.y; y < save.y + save.h; y++) {
		unsigned short *row = ui->px + (unsigned int)y * ui->w;

		for (x = save.x; x < save.x + save.w; x++) {
			unsigned short o = old[(unsigned int)(y - save.y) *
				(unsigned int)save.w +
				(unsigned int)(x - save.x)];
			unsigned short n = row[x];

			if (n != o)
				row[x] = blend565(o, n, a);
		}
	}
done:
	if (ga_depth > slot)
		ga_depth = slot;
}

static int alpha_begin(struct ngui_rect r)
{
	unsigned int n = (unsigned int)r.w * (unsigned int)r.h;
	int y;

	if (r.w <= 0 || r.h <= 0)
		return 0;
	if (n > alpha_snap_px) {
		free(alpha_snap);
		alpha_snap = (unsigned short *)malloc(n * 2u);
		alpha_snap_px = alpha_snap ? n : 0;
		if (!alpha_snap)
			return 0;
	}
	for (y = 0; y < r.h; y++)
		memcpy(alpha_snap + y * r.w, ui.px + (r.y + y) * ui.w + r.x,
		       (unsigned int)r.w * 2u);
	return 1;
}

static void alpha_end(struct ngui_rect r, struct ngui_rect box, int a)
{
	int x, y, x0, x1, y0, y1;

	x0 = box.x > r.x ? box.x : r.x;
	y0 = box.y > r.y ? box.y : r.y;
	x1 = box.x + box.w < r.x + r.w ? box.x + box.w : r.x + r.w;
	y1 = box.y + box.h < r.y + r.h ? box.y + box.h : r.y + r.h;
	for (y = y0; y < y1; y++) {
		unsigned short *d = ui.px + y * ui.w;
		const unsigned short *o = alpha_snap + (y - r.y) * r.w - r.x;

		for (x = x0; x < x1; x++) {
			unsigned int n = d[x], b = o[x];
			unsigned int rr, gg, bb;

			if (n == b)
				continue;
			rr = (((n >> 11) & 31) * a + ((b >> 11) & 31) *
			      (255 - a)) / 255;
			gg = (((n >> 5) & 63) * a + ((b >> 5) & 63) *
			      (255 - a)) / 255;
			bb = ((n & 31) * a + (b & 31) * (255 - a)) / 255;
			d[x] = (unsigned short)(rr << 11 | gg << 5 | bb);
		}
	}
}

/* Save the pixels under a rounded, overflow-clipped box before its
 * children paint.  Returns 1 with the saved rectangle and nesting slot. */
static int round_clip_begin(struct ngui *ui, struct ngui_rect box,
			    struct ngui_rect *save, int *slot)
{
	int x0 = box.x, y0 = box.y;
	int x1 = box.x + box.w, y1 = box.y + box.h;
	unsigned int n = 0;
	int s, y;

	if (!ui || !ui->px || !ui->w || !ui->h || rclip_depth >= RCLIP_MAX)
		return 0;
	if (ui->nclip > 0) {
		struct ngui_rect c = ui->clip[ui->nclip - 1];

		if (x0 < c.x) x0 = c.x;
		if (y0 < c.y) y0 = c.y;
		if (x1 > c.x + c.w) x1 = c.x + c.w;
		if (y1 > c.y + c.h) y1 = c.y + c.h;
	}
	if (x0 < 0) x0 = 0;
	if (y0 < 0) y0 = 0;
	if (x1 > ui->w) x1 = ui->w;
	if (y1 > ui->h) y1 = ui->h;
	if (x1 <= x0 || y1 <= y0)
		return 0;
	n = (unsigned int)(x1 - x0) * (unsigned int)(y1 - y0);
	if (n > 4u * 1024u * 1024u)
		return 0;
	s = rclip_depth;
	if (rclip_cap[s] < n) {
		unsigned short *nb = (unsigned short *)malloc(n * 2u);

		if (!nb)
			return 0;
		if (rclip_buf[s])
			free(rclip_buf[s]);
		rclip_buf[s] = nb;
		rclip_cap[s] = n;
	}
	for (y = y0; y < y1; y++)
		memcpy(rclip_buf[s] + (unsigned int)(y - y0) *
		       (unsigned int)(x1 - x0),
		       ui->px + (unsigned int)y * ui->w + x0,
		       (unsigned int)(x1 - x0) * 2u);
	*save = (struct ngui_rect){x0, y0, x1 - x0, y1 - y0};
	*slot = s;
	rclip_depth++;
	return 1;
}

static void round_clip_end(struct ngui *ui, struct ngui_rect box,
			   int tl, int tr, int br, int bl,
			   struct ngui_rect save, int slot)
{
	const unsigned short *old = rclip_buf[slot];
	int x, y;

	for (y = save.y; y < save.y + save.h; y++) {
		unsigned short *d = ui->px + (unsigned int)y * ui->w;

		for (x = save.x; x < save.x + save.w; x++) {
			int cov = ngui_round_coverage(box, tl, tr, br, bl,
						      x, y);
			unsigned short b;

			if (cov >= 32)
				continue;
			b = old[(unsigned int)(y - save.y) *
				(unsigned int)save.w + (unsigned int)(x - save.x)];
			if (cov <= 0) {
				d[x] = b;
			} else {
				unsigned int n = d[x], rr, gg, bb;

				if (n == b)
					continue;
				rr = (((n >> 11) & 31) * cov +
				      ((b >> 11) & 31) * (32 - cov)) / 32;
				gg = (((n >> 5) & 63) * cov +
				      ((b >> 5) & 63) * (32 - cov)) / 32;
				bb = ((n & 31) * cov +
				      (b & 31) * (32 - cov)) / 32;
				d[x] = (unsigned short)(rr << 11 | gg << 5 | bb);
			}
		}
	}
	if (rclip_depth > slot)
		rclip_depth = slot;
}

/* Draw a soft drop shadow behind a box (0..255 alpha, optional blur and
 * spread).  Composited over the existing page pixels; used by box-shadow
 * (menus, cards, popovers). */
static void draw_box_shadow(struct ngui *ui, struct ngui_rect box,
			    int rtl, int rtr, int rbr, int rbl,
			    unsigned short color, int dx, int dy, int blur,
			    int spread, int alpha)
{
	int sx, sy, sw, sh, x0, x1, y0, y1, x, y;
	double hw, hh, cx, cy, rad;
	double bhx, bhy, bhw, bhh, brad;
	unsigned int sr, sg, sb;

	if (!ui || !ui->px || !ui->w || !ui->h || alpha <= 0)
		return;
	sx = box.x - spread + dx;
	sy = box.y - spread + dy;
	sw = box.w + spread * 2;
	sh = box.h + spread * 2;
	if (sw <= 0 || sh <= 0)
		return;
	hw = sw / 2.0;
	hh = sh / 2.0;
	rad = (rtl + rtr + rbr + rbl) / 4.0 + spread;
	if (rad < 0)
		rad = 0;
	if (rad > hw) rad = hw;
	if (rad > hh) rad = hh;
	cx = sx + hw;
	cy = sy + hh;
	bhw = box.w / 2.0;
	bhh = box.h / 2.0;
	bhx = box.x + bhw;
	bhy = box.y + bhh;
	brad = (rtl + rtr + rbr + rbl) / 4.0;
	if (brad < 0) brad = 0;
	if (brad > bhw) brad = bhw;
	if (brad > bhh) brad = bhh;
	if (blur < 0)
		blur = 0;
	if (blur > 64)
		blur = 64;
	x0 = sx - blur - 1;
	y0 = sy - blur - 1;
	x1 = sx + sw + blur + 1;
	y1 = sy + sh + blur + 1;
	if (ui->nclip > 0) {
		struct ngui_rect c = ui->clip[ui->nclip - 1];

		if (x0 < c.x) x0 = c.x;
		if (y0 < c.y) y0 = c.y;
		if (x1 > c.x + c.w) x1 = c.x + c.w;
		if (y1 > c.y + c.h) y1 = c.y + c.h;
	}
	if (x0 < 0) x0 = 0;
	if (y0 < 0) y0 = 0;
	if (x1 > ui->w) x1 = ui->w;
	if (y1 > ui->h) y1 = ui->h;
	if (x1 <= x0 || y1 <= y0)
		return;
	if ((unsigned long)(x1 - x0) * (unsigned long)(y1 - y0) > 400000ul)
		return;         /* keep very large card shadows cheap */
	sr = (color >> 11) & 31;
	sg = (color >> 5) & 63;
	sb = color & 31;
	for (y = y0; y < y1; y++) {
		unsigned short *row = ui->px + (unsigned int)y * ui->w;

		for (x = x0; x < x1; x++) {
			double px = x + 0.5 - cx;
			double py = y + 0.5 - cy;
			double bpx = x + 0.5 - bhx;
			double bpy = y + 0.5 - bhy;
			double bqx = fabs(bpx) - bhw + brad;
			double bqy = fabs(bpy) - bhh + brad;
			double bax = bqx > 0 ? bqx : 0;
			double bay = bqy > 0 ? bqy : 0;
			double bd = sqrt(bax * bax + bay * bay) +
				    (bqx > bqy ? bqx : bqy) - brad;
			double qx, qy, ax, ay, d, cov;
			int a;
			unsigned int pv, dr, dg, db, r, g, b;

			if (bd < 0)
				continue;       /* outer shadow skips the box */
			qx = fabs(px) - hw + rad;
			qy = fabs(py) - hh + rad;
			ax = qx > 0 ? qx : 0;
			ay = qy > 0 ? qy : 0;
			d = sqrt(ax * ax + ay * ay) +
			    (qx > qy ? qx : qy) - rad;
			if (blur > 0) {
				cov = 0.5 - d / (2.0 * blur);
				if (cov <= 0)
					continue;
				if (cov > 1)
					cov = 1;
			} else {
				if (d > 0.5)
					continue;
				cov = 1;
			}
			a = (int)(alpha * cov + 0.5);
			if (a <= 0)
				continue;
			if (a > 255)
				a = 255;
			pv = row[x];
			dr = (pv >> 11) & 31;
			dg = (pv >> 5) & 63;
			db = pv & 31;
			r = (sr * (unsigned int)a +
			     dr * (unsigned int)(255 - a) + 127) / 255;
			g = (sg * (unsigned int)a +
			     dg * (unsigned int)(255 - a) + 127) / 255;
			b = (sb * (unsigned int)a +
			     db * (unsigned int)(255 - a) + 127) / 255;
			row[x] = (unsigned short)((r << 11) | (g << 5) | b);
		}
	}
}

/* A table centred by legacy markup: a <center> parent or align="center".
 * CSS text-align on the parent does not centre a block table, as in
 * browsers. */
static int table_centered(unsigned int node)
{
	const char *al = br_find_attr(&doc, node, "align");
	unsigned int p = doc.nodes[node].parent;

	if (al && (al[0] == 'c' || al[0] == 'C'))
		return 1;
	return p < doc.nnode && doc.nodes[p].type == BR_NODE_ELEM &&
	       doc.nodes[p].tag == BR_TAG_CENTER;
}

/* An absolutely positioned ::before/::after box (Pankow's switch knob:
 * `span:before { position:absolute; bottom:2px; left:2px;
 * height:calc(100% - 4px); aspect-ratio:1; border-radius:50% }`).  It is
 * painted inside its positioned parent's padding box. */
static void paint_abs_pseudo(unsigned int node, const struct br_style *st,
			     int pe, int bx, int by, int bw, int bh)
{
	char buf[8];
	struct br_style ps;
	int pw, ph, x, y, rtl, rtr, rbr, rbl;
	int bl = st->border_w[3], bt = st->border_w[0];
	int inner_w = bw - bl - st->border_w[1];
	int inner_h = bh - bt - st->border_w[2];

	if (inner_w <= 0 || inner_h <= 0)
		return;
	if (br_pseudo(&doc, node, pe, st, &ps, buf, sizeof(buf)) != 0 ||
	    ps.content != BR_CONTENT_EMPTY || ps.display == BR_DISPLAY_NONE ||
	    (ps.pos != 1 && ps.pos != 2))
		return;
	ph = ps.height_kind ? style_height_px(&ps, inner_h) : 0;
	pw = ps.width_kind ? style_width_px(&ps, inner_w) : 0;
	if (pw <= 0 && ph > 0 && ps.aspect_w && ps.aspect_h)
		pw = ph * (int)ps.aspect_w / (int)ps.aspect_h;
	if (ph <= 0 && pw > 0 && ps.aspect_w && ps.aspect_h)
		ph = pw * (int)ps.aspect_h / (int)ps.aspect_w;
	if (pw <= 0 || ph <= 0 || pw > 512 || ph > 512)
		return;
	x = bx + bl;
	y = by + bt;
	if (ps.left_set)
		x += style_offset_px(&ps, 0, inner_w);
	else if (ps.right_set)
		x += inner_w - style_offset_px(&ps, 2, inner_w) - pw;
	if (ps.top_set)
		y += style_offset_px(&ps, 1, inner_h);
	else if (ps.bottom_set)
		y += inner_h - style_offset_px(&ps, 3, inner_h) - ph;
	if (ps.transform_set) {
		int tx = ps.tx, ty = ps.ty;

		if (ps.tx_pct)
			tx = pw * st->tx / 100;
		if (ps.ty_pct)
			ty = ph * st->ty / 100;
		x += tx;
		y += ty;
	}
	rtl = css_radius(&ps, 0, pw, ph);
	rtr = css_radius(&ps, 1, pw, ph);
	rbr = css_radius(&ps, 2, pw, ph);
	rbl = css_radius(&ps, 3, pw, ph);
	{
		struct ngui_rect r = {x, y, pw, ph};
		int a = ps.has_bg ? ps.bg_alpha : 255;

		if (ps.has_bg) {
			if (rtl || rtr || rbr || rbl)
				fill_round_rect_alpha(&ui, r, rtl, rtr, rbr, rbl,
						       ps.bg, a);
			else
				fill_rect_alpha(&ui, r, ps.bg, a);
		}
		if (ps.border_w[0] || ps.border_w[1] ||
		    ps.border_w[2] || ps.border_w[3]) {
			if (rtl || rtr || rbr || rbl)
				ngui_frame_round(&ui, r, rtl, rtr, rbr, rbl,
						 ps.border_w[0],
						 ps.border_c[0]);
			else
				draw_border_box(&ui, r, &ps);
		}
	}
}

static int collapse_vmargin(int a, int b);

/* A child that suppresses margin collapsing: normal block boxes without
 * a top/bottom border or padding, not an independent formatting context,
 * and not a flex/grid item.  Mirrors CSS 2.1 8.3.1 for the common
 * block-wrapper chains (Pankow wraps content in plain divs). */
static int can_collapse_margin_top(int flex_item, unsigned node,
				   const struct br_style *st, int cbw)
{
	unsigned tag = doc.nodes[node].tag;

	if (flex_item || st->display != BR_DISPLAY_BLOCK)
		return 0;
	if (st->float_left || st->pos == 1 || st->pos == 2 ||
	    st->overflow_hidden || st->overflow_scroll)
		return 0;
	if (tag == BR_TAG_HTML || tag == BR_TAG_BODY ||
	    tag == BR_TAG_TABLE || tag == BR_TAG_THEAD ||
	    tag == BR_TAG_TBODY || tag == BR_TAG_TFOOT ||
	    tag == BR_TAG_TR || tag == BR_TAG_TD || tag == BR_TAG_TH ||
	    tag == BR_TAG_INPUT || tag == BR_TAG_TEXTAREA ||
	    tag == BR_TAG_SELECT || tag == BR_TAG_BUTTON)
		return 0;
	if (st->border_w[0] || mp_px(st, 4, cbw))
		return 0;
	return 1;
}

static int can_collapse_margin_bottom(int flex_item, unsigned node,
				      const struct br_style *st, int cbw)
{
	if (!can_collapse_margin_top(flex_item, node, st, cbw))
		return 0;
	if (st->border_w[2] || mp_px(st, 6, cbw))
		return 0;
	if (st->height_kind || st->min_height_kind || st->max_height_kind)
		return 0;
	return 1;
}

static int margin_child_is_block(const struct br_node *nd,
				 const struct br_style *cs)
{
	if (nd->type != BR_NODE_ELEM)
		return 0;
	if (cs->display == BR_DISPLAY_BLOCK)
		return 1;
	if (!cs->inline_flex &&
	    (cs->display == BR_DISPLAY_FLEX ||
	     cs->display == BR_DISPLAY_GRID))
		return 1;
	return 0;
}

static int margin_text_blank(const struct br_node *nd)
{
	const char *t = doc.text + nd->text_off;
	unsigned int i;

	for (i = 0; i < nd->text_len; i++)
		if (t[i] != ' ' && t[i] != '\t' && t[i] != '\n' &&
		    t[i] != '\r')
			return 0;
	return 1;
}

/* Effective outer top/bottom margin of a block box after collapsing its
 * margins with its first/last in-flow child chain.  top_node/bottom_node
 * identify the direct child whose outer margin was absorbed here, so the
 * layout can suppress it inside this box. */
struct block_margin {
	int mt, mb;
	unsigned top_node, bottom_node;
};

static int collapse_first_margin(struct lay *l, unsigned node,
				 const struct br_style *st, int cbw,
				 int depth, int *out_mt, unsigned *out_node)
{
	unsigned c;

	if (depth > 16)
		return 0;
	for (c = doc.nodes[node].first; c; c = doc.nodes[c].next) {
		struct br_node *nd = &doc.nodes[c];
		struct br_style cs;
		int mt;

		if (nd->type == BR_NODE_COMMENT)
			continue;
		if (nd->type == BR_NODE_TEXT) {
			if (margin_text_blank(nd))
				continue;
			return 0;
		}
		br_style_for(&doc, c, st, &cs);
		if (cs.display == BR_DISPLAY_NONE)
			continue;
		if (cs.float_left || cs.pos == 1 || cs.pos == 2 ||
		    cs.pos == 4)
			continue;
		if (!margin_child_is_block(nd, &cs))
			return 0;
		mt = mp_px(&cs, 0, cbw);
		if (can_collapse_margin_top(l->flex_item, c, &cs, cbw)) {
			int child_mt;
			unsigned cn;

			if (collapse_first_margin(l, c, &cs, cbw,
						  depth + 1, &child_mt,
						  &cn))
				mt = collapse_vmargin(mt, child_mt);
		}
		*out_mt = mt;
		*out_node = c;
		return 1;
	}
	return 0;
}

static int collapse_last_margin(struct lay *l, unsigned node,
				const struct br_style *st, int cbw,
				int depth, int *out_mb, unsigned *out_node)
{
	unsigned c, last = 0;
	struct br_node *last_nd = 0;
	struct br_style last_cs;
	int have_last = 0;

	if (depth > 16)
		return 0;
	memset(&last_cs, 0, sizeof(last_cs));
	for (c = doc.nodes[node].first; c; c = doc.nodes[c].next) {
		struct br_node *nd = &doc.nodes[c];
		struct br_style cs;

		if (nd->type == BR_NODE_COMMENT)
			continue;
		if (nd->type == BR_NODE_TEXT) {
			if (margin_text_blank(nd))
				continue;
			return 0;
		}
		br_style_for(&doc, c, st, &cs);
		if (cs.display == BR_DISPLAY_NONE)
			continue;
		if (cs.float_left || cs.pos == 1 || cs.pos == 2 ||
		    cs.pos == 4)
			continue;
		if (!margin_child_is_block(nd, &cs))
			return 0;
		last = c;
		last_nd = nd;
		last_cs = cs;
		have_last = 1;
	}
	if (!have_last)
		return 0;
	{
		int mb = mp_px(&last_cs, 2, cbw);

		if (can_collapse_margin_bottom(l->flex_item, last,
					       &last_cs, cbw)) {
			int child_mb;
			unsigned cn;

			if (collapse_last_margin(l, last, &last_cs, cbw,
						 depth + 1, &child_mb,
						 &cn))
				mb = collapse_vmargin(mb, child_mb);
		}
		*out_mb = mb;
		*out_node = last;
		(void)last_nd;
		return 1;
	}
}

static void block_outer_margins(struct lay *l, unsigned node,
				const struct br_style *st, int cbw,
				struct block_margin *out)
{
	int mt = mp_px(st, 0, cbw), mb = mp_px(st, 2, cbw);
	unsigned tn = 0, bn = 0;

	if (can_collapse_margin_top(l->flex_item, node, st, cbw)) {
		int cmt;
		unsigned cn;

		if (collapse_first_margin(l, node, st, cbw, 0, &cmt,
					  &cn)) {
			mt = collapse_vmargin(mt, cmt);
			tn = cn;
		}
	}
	if (can_collapse_margin_bottom(l->flex_item, node, st, cbw)) {
		int cmb;
		unsigned cn;

		if (collapse_last_margin(l, node, st, cbw, 0, &cmb,
					 &cn)) {
			mb = collapse_vmargin(mb, cmb);
			bn = cn;
		}
	}
	out->mt = mt;
	out->mb = mb;
	out->top_node = tn;
	out->bottom_node = bn;
}

static void layout_block(struct lay *l, unsigned int node,
			 const struct br_style *st, int depth,
			 unsigned short link)
{
	int old_left = l->left, old_right = l->right, old_align = l->align;
	int parent_cb_h = l->cb_h;
	/* A fixed box's containing block is the viewport, so its percentage
	 * height is the page height (the dialog backdrop is height:100%;
	 * resolving it against the parent's indefinite height gave 0). */
	int pct_cb_h = st->pos == 2 ? page_rect.h :
		       (parent_cb_h > 0 ? parent_cb_h :
			(st->pos == 1 ? page_rect.h : 0));
	int scroll_container = 0;
	int scroll_view_h = 0;
	int scroll_off = 0;
	int overflow_bottom;
	int ovf_pushed = 0;
	int saved_parent_top = l->parent_top;
	int saved_cb_left = l->cb_left, saved_cb_right = l->cb_right;
	int saved_cb_top = l->cb_top, saved_cb_bottom = l->cb_bottom;
	int top, l0, r0;
	int flow_y, flow_left, flow_right, positioned, relative, sticky, shifted;
	int cbw, ml, mr, bl, br, pl, pr, bt, bb, pt, pb;
	int deco_w, deco_h, content_w, content_h, box_h;
	int img_dh = 0;
	int definite_w = 0;
	int normal_top = 0;
	int rel_dx = 0, rel_dy = 0;
	int outer_mt = 0, outer_mb = 0;
	unsigned collapse_tn = 0, collapse_bn = 0;
	unsigned sup_mt = l->pass_suppress_mt;
	unsigned sup_mb = l->pass_suppress_mb;
	int clip_pushed = 0;
	struct ngui_rect clip_rect;
	int rc_slot = -1;
	struct ngui_rect rc_save, rc_box;
	int rc_tl = 0, rc_tr = 0, rc_br = 0, rc_bl = 0;
	int op_a = 255, op_slot = -1;
	struct ngui_rect op_save, op_box;

	/* A DOM level costs about two depth units (layout_block ->
	 * layout_children), so 48 covers a ~24-level page.  Real news pages
	 * nest a teaser 12+ levels deep; the old 24 skipped its text. */
	l->pass_suppress_mt = 0;
	l->pass_suppress_mb = 0;
	if (depth > 48 || st->display == BR_DISPLAY_NONE)
		return;
	/* Flush the parent's pending inline line before a block/positioned
	 * box: an absolutely positioned child restored l->y to the value it
	 * saw before the flush and dropped the height of the image/text line
	 * before it (an ImagePicker whose overlay collapsed its height to 0). */
	flush_line(l);
	flow_y = l->y;
	flow_left = l->left;
	flow_right = l->right;
	positioned = st->pos == 1 || st->pos == 2;
	relative = st->pos == 3;
	sticky = st->pos == 4;
	shifted = relative || sticky || st->transform_set;
	if (positioned) {
		int def_w = st->width_kind == 1 ? st->width : -1;
		int cbw_pos = st->pos == 2 ? page_rect.w - page_gutter :
			      flow_right - flow_left;
		int cbh_pos = st->pos == 2 ? page_rect.h :
			      (l->cb_bottom > l->cb_top ?
			       l->cb_bottom - l->cb_top : 0);
		int loff = st->left_set ?
			   style_offset_px(st, 0, cbw_pos) : 0;
		int roff = st->right_set ?
			   style_offset_px(st, 2, cbw_pos) : 0;
		int toff = st->top_set ?
			   style_offset_px(st, 1, cbh_pos) : 0;
		int boff = st->bottom_set ?
			   style_offset_px(st, 3, cbh_pos) : 0;

		if (st->pos == 2) {
			int avail_w = page_rect.w - page_gutter;

			if (st->right_set && def_w >= 0)
				l->left = page_rect.x + avail_w - roff -
					  def_w;
			else if (!st->left_set && !st->right_set)
				l->left = flow_left;    /* static position */
			else
				l->left = page_rect.x +
					  (st->left_set ? loff : 0);
			l->right = def_w >= 0 ? l->left + def_w :
				   st->width_kind == 2 ?
				   l->left + avail_w * (int)st->width / 100 :
				   page_rect.x + avail_w;
			/* Placed by `bottom` (a page footer): an auto
			 * height is the measured one. */
			if (st->bottom_set && st->height_kind)
				l->y = page_rect.y + page_rect.h -
				      boff -
				      style_height_px(st, page_rect.w);
			else if (st->bottom_set && !st->top_set &&
				 block_h[node])
				l->y = page_rect.y + page_rect.h -
				      boff - (int)block_h[node] -
				      mp_px(st, 0, avail_w) -
				      mp_px(st, 2, avail_w);
			else
				l->y = page_rect.y +
				      (st->top_set ? toff : 0);
		} else {
			int left = flow_left +
				   (st->left_set ? loff : 0);
			unsigned int parent = doc.nodes[node].parent;
			int cbh = cbh_pos > 0 ? cbh_pos :
				  (parent < BR_MAX_NODES ?
				   (int)block_h[parent] : 0);

			if (st->right_set && def_w >= 0)
				left = flow_right - roff - def_w;
			l->left = left;
			l->right = def_w >= 0 ? left + def_w :
						flow_right +
						(st->left_set ? loff : 0);
			l->y = flow_y + (st->top_set ? toff : 0);
			if (st->bottom_set && st->height_kind && cbh > 0)
				l->y = flow_y + cbh - boff -
				      style_height_px(st, old_right - old_left);
			else if (st->bottom_set && !st->top_set &&
				 cbh > 0 && block_h[node] > 0)
				l->y = flow_y + cbh - boff -
				      (int)block_h[node] -
				      mp_px(st, 0, old_right - old_left) -
				      mp_px(st, 2, old_right - old_left);
		}
		/* An auto width placed by one horizontal offset is
		 * shrink-to-fit (CSS 2.1 10.3.7): a Bootstrap tooltip or a
		 * dropdown is as wide as its content, not its containing
		 * block.  With neither offset the box keeps the containing
		 * width, since `inset: 0` overlays are not parsed and only
		 * stretch that way; an empty measure keeps it too. */
		if (st->width_kind == 0 &&
		    (st->left_set != st->right_set ||
		     (!st->left_set && !st->right_set))) {
			int cb_l = st->pos == 2 ? page_rect.x : flow_left;
			int cb_r = st->pos == 2 ? page_rect.x +
					page_rect.w - page_gutter : flow_right;
			int avail = cb_r - cb_l -
				    (st->left_set ? loff :
				     st->right_set ? roff : 0);
			int w = intrinsic_width(l->ui, node, st, 0,
						cb_r - cb_l);

			if (w > 0) {
				w += mp_px(st, 7, cb_r - cb_l) +
				     mp_px(st, 5, cb_r - cb_l) +
				     mp_px(st, 3, cb_r - cb_l) +
				     mp_px(st, 1, cb_r - cb_l) +
				     st->border_w[1] + st->border_w[3];
				if (st->max_width_kind == 1 &&
				    w > (int)st->max_width)
					w = (int)st->max_width;
				if (avail > 8 && w > avail)
					w = avail;
				if (st->right_set) {
					l->right = cb_r - roff;
					l->left = l->right - w;
				} else {
					l->right = l->left + w;
				}
			}
		}
		/* `left: 100%` parks a box (Docusaurus' "Skip to main
		 * content" link) past the containing block's right edge
		 * until it is focused.  An auto width then has no room: it
		 * used to collapse to 8 px and wrap one word per line into a
		 * tall column painted over the page.  Lay it out at the
		 * containing block's width so it stays one line and
		 * overflows (off-screen) like in a real browser. */
		if (def_w < 0 && l->right - l->left < 8) {
			int avail = st->pos == 2 ? page_rect.w - page_gutter :
				    flow_right - flow_left;

			l->right = l->left + (avail > 8 ? avail : 8);
		}
		old_left = l->left;
		old_right = l->right;
	} else if (relative) {
		int rbase_w = old_right - old_left;
		int rbase_h = l->cb_h > 0 ? l->cb_h : 0;

		rel_dx = st->left_set ?
			 style_offset_px(st, 0, rbase_w) :
			 (st->right_set ?
			  -style_offset_px(st, 2, rbase_w) : 0);
		rel_dy = st->top_set ?
			 style_offset_px(st, 1, rbase_h) :
			 (st->bottom_set ?
			  -style_offset_px(st, 3, rbase_h) : 0);
	}
	if ((doc.nodes[node].tag == BR_TAG_INPUT ||
	     doc.nodes[node].tag == BR_TAG_TEXTAREA ||
	     doc.nodes[node].tag == BR_TAG_SELECT ||
	     doc.nodes[node].tag == BR_TAG_BUTTON) &&
	    !button_has_elements(node)) {
		if (doc.nodes[node].tag == BR_TAG_INPUT &&
		    s_eq(br_type(&doc, node), "hidden"))
			return;
		/* A visually hidden 1x1 control (`clip:rect(0 0 0 0)` on a
		 * Pankow switch input) must not paint a stray dash. */
		if (st->pos && st->width_kind == 1 && st->height_kind == 1 &&
		    st->width <= 2 && st->height <= 2)
			return;
		/* Reached as a block-level box (a flex item): the control
		 * fills the box the caller assigned, and its line is flushed
		 * here; flex layout resets the run list for the next item, so
		 * a queued run would never be drawn. */
		{
			int y0 = l->y;

			form_fill_line = 1;
			add_form_run(l, node, st, link);
			form_fill_line = 0;
			flush_line(l);
			if (!l->draw && node < BR_MAX_NODES) {
				int h = l->y - y0;

				if (h < 0)
					h = 0;
				if (h > 65535)
					h = 65535;
				block_h[node] = (unsigned short)h;
			}
		}
		return;
	}
	cbw = old_right - old_left;
	if (cbw < 8) {
		if (l->flex_item &&
		    (cbw > 0 || flex_empty_box(node, st)))
			;
		else
			cbw = 8;
	}
	{
		struct block_margin bm;

		block_outer_margins(l, node, st, cbw, &bm);
		outer_mt = sup_mt ? 0 : bm.mt;
		outer_mb = sup_mb ? 0 : bm.mb;
		collapse_tn = bm.top_node;
		collapse_bn = bm.bottom_node;
	}
	l->y += outer_mt;
	top = l->y;
	ml = mp_px(st, 3, cbw);
	mr = mp_px(st, 1, cbw);
	bl = st->border_w[3];
	br = st->border_w[1];
	pl = mp_px(st, 7, cbw);
	pr = mp_px(st, 5, cbw);
	bt = st->border_w[0];
	bb = st->border_w[2];
	pt = mp_px(st, 4, cbw);
	pb = mp_px(st, 6, cbw);
	deco_w = bl + br + pl + pr;
	deco_h = bt + bb + pt + pb;

	if (st->width_kind) {
		int w;

		if (st->width_kind == 3)
			w = cbw * st->width_calc_pct / 100 +
			    st->width_calc_px;
		else
			w = css_size(st->width_kind, st->width, cbw);
		if (w < 0)
			w = 0;
		content_w = st->box_sizing ? w - deco_w : w;
		definite_w = 1;
	} else if ((doc.nodes[node].tag == BR_TAG_TABLE ||
		    doc.nodes[node].tag == BR_TAG_TD ||
		    doc.nodes[node].tag == BR_TAG_TH) &&
		   doc.nodes[node].width_attr) {
		/* Legacy table/cell width attributes: percentages resolve
		 * against the containing block, bare numbers are pixels. */
		int w = doc.nodes[node].width_pct ?
			cbw * doc.nodes[node].width_attr / 100 :
			doc.nodes[node].width_attr;

		if (w < 0)
			w = 0;
		content_w = st->box_sizing ? w - deco_w : w;
		definite_w = 1;
	} else {
		content_w = cbw - ml - mr - deco_w;
		/* An inline-flex box is shrink-to-fit, not a full-width
		 * block: Pankow's icon button stretched across the page. */
		if (st->display == BR_DISPLAY_FLEX && st->inline_flex &&
		    !l->flex_item) {
			int iw = intrinsic_width(l->ui, node, st, 0, cbw);

			if (iw > 0 && iw < content_w)
				content_w = iw;
		}
	}
	if (content_w < 0)
		content_w = 0;
	if (st->max_width_kind) {
		int mw = st->max_width_kind == 3 ?
			 cbw * st->max_width_calc_pct / 100 +
			 st->max_width_calc_px :
			 css_size(st->max_width_kind, st->max_width, cbw);
		int max_box = st->box_sizing ? mw : mw + deco_w;

		/* A clamped auto width is used as the width, so auto
		 * margins share the rest (Google's 688 px search box). */
		if (content_w + deco_w > max_box) {
			content_w = max_box - deco_w;
			definite_w = 1;
		}
	}
	if (st->min_width_kind) {
		int mw = st->min_width_kind == 3 ?
			 cbw * st->min_width_calc_pct / 100 +
			 st->min_width_calc_px :
			 css_size(st->min_width_kind, st->min_width, cbw);
		int min_box = st->box_sizing ? mw : mw + deco_w;

		if (content_w + deco_w < min_box) {
			content_w = min_box - deco_w;
			definite_w = 1;
		}
	}
	if (content_w < 8 && !(l->flex_item && cbw < 8))
		content_w = 8;
	if (content_w < 0)
		content_w = 0;
	if (definite_w) {
		int free_w = cbw - ml - mr - deco_w - content_w;

		if (free_w < 0)
			free_w = 0;
		if (st->ml_auto && st->mr_auto) {
			ml = free_w / 2;
			mr = free_w - ml;
		} else if (st->ml_auto) {
			ml = free_w;
		} else if (st->mr_auto) {
			mr = free_w;
		} else if (doc.nodes[node].tag == BR_TAG_TABLE &&
			   table_centered(node)) {
			/* <center><table width=85%> (Hacker News) and
			 * <table align=center> centre the table box. */
			ml = free_w / 2;
			mr = free_w - ml;
		}
	}
	if (doc.nodes[node].tag == BR_TAG_IMG) {
		int iw, ih;

		image_block_size(node, st, cbw, &iw, &ih);
		content_w = iw;
		img_dh = ih;
	} else if (doc.nodes[node].tag == BR_TAG_SVG && !st->width_kind &&
		   content_w > 8) {
		/* A block <svg> is replaced content: its box is its own size,
		 * not the line (BBC's logo reported the full column width). */
		int sw, sh;

		svg_cb_h = l->cb_h;
		svg_size(node, st, content_w, &sw, &sh);
		svg_cb_h = 0;
		if (sw > 0 && sw < content_w)
			content_w = sw;
	}
	l0 = old_left + ml;
	r0 = l0 + deco_w + content_w;
	if (r0 < l0 + 8 && !(l->flex_item && cbw < 8))
		r0 = l0 + 8;
	if (r0 < l0)
		r0 = l0;
	if (st->transform_set || (st->tr_mask & BR_TR_TRANSFORM) ||
	    (render_pass && anim_has(node))) {
		int tx = st->tx, ty = st->ty;

		/* translate percentages are relative to the used border box
		 * (including min-width), not the pre-clamp width.  Pankow's
		 * absolute dialog uses left:50% + translateX(-50%): using
		 * the tentatively shrink-to-fit width put it 90 px off-centre. */
		if (st->tx_pct)
			tx = (r0 - l0) * st->tx / 100;
		if (st->ty_pct)
			ty = node < BR_MAX_NODES ? block_h[node] * st->ty / 100
						 : 0;
		if (!st->transform_set)
			tx = ty = 0;
		tx = anim_value(node, ANIM_TX, tx, st);
		ty = anim_value(node, ANIM_TY, ty, st);
		rel_dx += tx;
		rel_dy += ty;
		if (tx || ty)
			shifted = 1;
	}
	normal_top = top;
	if (sticky) {
		if (st->top_set) {
			int stick = page_rect.y +
				    style_offset_px(st, 1, page_rect.h);

			if (normal_top < stick)
				rel_dy += stick - normal_top;
		} else if (st->bottom_set && block_h[node]) {
			int stick = page_rect.y + page_rect.h -
				    style_offset_px(st, 3, page_rect.h) -
				    block_h[node];

			if (normal_top > stick)
				rel_dy += stick - normal_top;
		}
		if (l->draw && doc.nodes[node].parent < BR_MAX_NODES &&
		    block_h[doc.nodes[node].parent]) {
			unsigned int p = doc.nodes[node].parent;
			int ptop = l->parent_top;
			int pbottom = ptop + block_h[p];
			int eh = block_h[node];
			int moved_top = normal_top + rel_dy;
			int moved_bottom = moved_top + eh;

			if (moved_bottom > pbottom)
				rel_dy -= moved_bottom - pbottom;
			moved_top = normal_top + rel_dy;
			if (moved_top < ptop)
				rel_dy += ptop - moved_top;
		}
	}
	if (shifted && l->draw) {
		top += rel_dy;
		l0 += rel_dx;
		r0 += rel_dx;
	}
	l->parent_top = top;
	if (st->pos != 0) {
		/* Positioned boxes establish the containing block for their
		 * absolutely positioned descendants. */
		l->cb_left = l0;
		l->cb_right = r0;
		l->cb_top = top;
		l->cb_bottom = top + (node < BR_MAX_NODES ?
				      (int)block_h[node] : 0);
	}

	if (l->draw && block_h[node] &&
	    (st->opacity < 255 || (render_pass && anim_has(node)))) {
		op_a = anim_value(node, ANIM_OP, st->opacity, st);
		if (op_a > 0 && op_a < 255) {
			op_box = (struct ngui_rect){l0, top, r0 - l0,
						    block_h[node]};
			if (!group_alpha_begin(l->ui, op_box, &op_save,
					       &op_slot))
				op_slot = -1;
		}
	}
	if (l->draw && block_h[node] &&
	    top < page_rect.y + page_rect.h &&
	    top + block_h[node] > page_rect.y &&
	    !(skip_root_bg && (doc.nodes[node].tag == BR_TAG_HTML ||
			       doc.nodes[node].tag == BR_TAG_BODY))) {
		struct ngui_rect box = {l0, top, r0 - l0, block_h[node]};
		int rtl = css_radius(st, 0, box.w, box.h);
		int rtr = css_radius(st, 1, box.w, box.h);
		int rbr = css_radius(st, 2, box.w, box.h);
		int rbl = css_radius(st, 3, box.w, box.h);

		if (st->shadow_set && st->shadow_a)
			draw_box_shadow(l->ui, box, rtl, rtr, rbr, rbl,
					st->shadow_c, st->shadow_x,
					st->shadow_y, st->shadow_blur,
					st->shadow_spread, st->shadow_a);
		if (st->transform_scale) {
			if (st->has_bg)
				fill_transformed_rect(l->ui, box, st->bg, st);
		} else if (rtl || rtr || rbr || rbl) {
			int multi = border_sides_differ(st);

			if (multi) {
				if (st->has_bg)
					fill_round_rect_alpha(l->ui, box, rtl,
							      rtr, rbr, rbl,
							      st->bg,
							      st->bg_alpha);
				if (st->border_w[0] || st->border_w[1] ||
				    st->border_w[2] || st->border_w[3])
					draw_round_border_sides(l->ui, box,
								rtl, rtr,
								rbr, rbl, st);
			} else if (st->has_bg) {
				int bw = st->border_w[0];

				if (bw > 0 && !st->border_t[0] &&
				    st->border_c[0] != st->bg &&
				    box.w > bw * 2 && box.h > bw * 2) {
					struct ngui_rect inner = {
						box.x + bw, box.y + bw,
						box.w - bw * 2, box.h - bw * 2
					};
					int itl = rtl > bw ? rtl - bw : 0;
					int itr = rtr > bw ? rtr - bw : 0;
					int ibr = rbr > bw ? rbr - bw : 0;
					int ibl = rbl > bw ? rbl - bw : 0;

					ngui_fill_round_rect(l->ui, box, rtl,
							     rtr, rbr, rbl,
							     st->border_c[0]);
					fill_round_rect_alpha(l->ui, inner,
							       itl, itr, ibr,
							       ibl, st->bg,
							       st->bg_alpha);
				} else {
					fill_round_rect_alpha(l->ui, box, rtl,
							      rtr, rbr, rbl,
							      st->bg,
							      st->bg_alpha);
				}
			} else if (st->border_w[0] && !st->border_t[0]) {
				ngui_frame_round(l->ui, box, rtl, rtr, rbr,
						 rbl, st->border_w[0],
						 st->border_c[0]);
			}
			/* Rounded boxes paint their background image too
			 * (app icons are rounded squares), kept inside the
			 * corner arcs. */
			if (st->bg_image)
				draw_bg_image_round(l, box, node, st, rtl, rtr,
						    rbr, rbl);
		} else {
			if (st->has_bg)
				fill_rect_alpha(l->ui, box, st->bg,
						st->bg_alpha);
			if (st->bg_image)
				draw_bg_image(l, box, node, st);
			if (st->border_w[0] || st->border_w[1] ||
			    st->border_w[2] || st->border_w[3])
				draw_border_box(l->ui, box, st);
		}
	}
	if (l->draw && block_h[node] && node < BR_MAX_NODES) {
		paint_abs_pseudo(node, st, 1, l0, top, r0 - l0,
				 block_h[node]);
		paint_abs_pseudo(node, st, 2, l0, top, r0 - l0,
				 block_h[node]);
	}
	if (l->draw && doc.nodes[node].tag == BR_TAG_IMG)
		draw_image_block(l, node, l0 + bl + pl, top + bt + pt,
				 content_w, img_dh);
	if (st->overflow_scroll) {
		int def_h = -1;

		if (st->height_kind == 1 || st->height_kind == 3 ||
		    (st->height_kind == 2 && pct_cb_h > 0))
			def_h = style_height_px(st, pct_cb_h) -
				(st->box_sizing ? deco_h : 0);
		else if (!st->height_kind && node < BR_MAX_NODES &&
			 flex_stretch_h[node] > deco_h)
			def_h = flex_stretch_h[node] - deco_h;
		if (def_h > 0) {
			scroll_container = 1;
			scroll_view_h = def_h;
			if (l->draw && node < BR_MAX_NODES &&
			    node_scroll_top) {
				scroll_off = node_scroll_top[node];
				if (node_scroll_view &&
				    node_scroll_view[node] != def_h) {
					int max;

					node_scroll_view[node] = def_h;
					max = node_scroll_h[node] - def_h;
					if (max < 0)
						max = 0;
					if (node_scroll_top[node] > max)
						node_scroll_top[node] = max;
				}
			}
		}
	}
	if (l->draw && st->overflow_hidden && block_h[node] > 0 &&
	    l->ui && l->ui->nclip < NGUI_CLIP_MAX) {
		clip_rect.x = l0 + bl;
		clip_rect.y = top + bt;
		clip_rect.w = (r0 - l0) - bl - br;
		clip_rect.h = (int)block_h[node] - bt - bb;
		if (clip_rect.w > 0 && clip_rect.h > 0) {
			ngui_push_clip(l->ui, clip_rect);
			clip_pushed = 1;
		}
	}
	if (l->draw && st->overflow_hidden && l->ui && block_h[node] > 0) {
		int rtl = css_radius(st, 0, r0 - l0, block_h[node]);
		int rtr = css_radius(st, 1, r0 - l0, block_h[node]);
		int rbr = css_radius(st, 2, r0 - l0, block_h[node]);
		int rbl = css_radius(st, 3, r0 - l0, block_h[node]);

		if (rtl || rtr || rbr || rbl) {
			rc_box = (struct ngui_rect){l0, top, r0 - l0,
						    block_h[node]};
			if (round_clip_begin(l->ui, rc_box, &rc_save,
					     &rc_slot)) {
				rc_tl = rtl;
				rc_tr = rtr;
				rc_br = rbr;
				rc_bl = rbl;
			}
		}
	}
	l->left = l0 + bl + pl;
	l->right = l->left + content_w;
	if (l->right < l->left + 8 && !(l->flex_item && cbw < 8))
		l->right = l->left + 8;
	l->align = st->align;
	l->line_left = l->left;
	l->line_right = l->right;
	l->y = top + bt + pt;
	if (scroll_container && l->draw)
		l->y -= scroll_off;
	/* A fresh content box starts an empty line: a stale line_x from the
	 * parent made flush_line() see a phantom line and add its height
	 * (2 px between adjacent blocks unless whitespace text reset it). */
	if (!l->nruns) {
		l->line_x = l->run_x = l->left;
		l->line_y = l->y;
	}

	if (doc.nodes[node].tag == BR_TAG_VIDEO) {
		int vw = l->right - l->left;
		int vh;

		if (doc.nodes[node].width_pct)
			vw = vw * doc.nodes[node].width_attr / 100;
		else if (doc.nodes[node].width_attr)
			vw = doc.nodes[node].width_attr;
		if (vw > l->right - l->left)
			vw = l->right - l->left;
		if (vw < 8)
			vw = 8;
		vh = vw * 9 / 16;
		if (vh > 240)
			vh = 240;
		if (vh < 80)
			vh = 80;
		if (l->draw) {
			ngui_fill_rect(l->ui, (struct ngui_rect){l->left, l->y,
							 vw, vh}, 0xD69A);
			ngui_frame(l->ui, (struct ngui_rect){l->left, l->y,
							     vw, vh}, 0x8410);
			ngui_text(l->ui, l->left + 8, l->y + 8, "[video]",
				  0x4208);
		}
		l->y += vh + 4;
	} else if (doc.nodes[node].tag == BR_TAG_AUDIO) {
		/* The inline player of browser_audio.c.  An element without
		 * controls/autoplay is audio-only (JS or a page script starts
		 * it) and takes no space, like a browser's hidden <audio>. */
		if (br_find_attr(&doc, node, "controls") ||
		    br_find_attr(&doc, node, "autoplay")) {
			int aw = l->right - l->left;
			int ah = MEDIA_BOX_H;

			if (aw > 420)
				aw = 420;
			if (aw < 80)
				aw = 80;
			if (l->draw) {
				int hot = ui.inside && !ui.buttons &&
					  ui.mouse_x >= l->left &&
					  ui.mouse_x < l->left + aw &&
					  ui.mouse_y >= l->y &&
					  ui.mouse_y < l->y + ah;

				media_paint_box(l->ui, l->left, l->y, aw, ah,
						node, hot);
				if (media_box_n < MEDIA_MAX_BOXES &&
				    l->y + ah > page_rect.y &&
				    l->y < page_rect.y + page_rect.h) {
					media_boxes[media_box_n].node = node;
					media_boxes[media_box_n].x = l->left;
					media_boxes[media_box_n].y = l->y;
					media_boxes[media_box_n].w = aw;
					media_boxes[media_box_n].h = ah;
					media_box_n++;
				}
			}
			l->y += ah + 4;
		}
	} else if (doc.nodes[node].tag == BR_TAG_SVG) {
		int dw, dh, cw = l->right - l->left;

		svg_cb_h = l->cb_h;
		svg_size(node, st, cw > 8 ? cw : 8, &dw, &dh);
		svg_cb_h = 0;
		if (l->draw && l->y < page_rect.y + page_rect.h &&
		    l->y + dh > page_rect.y)
			svg_paint_box(l->ui, node, st, l->left, l->y, dw, dh);
		l->y += dh;
	} else {
		if (doc.nodes[node].tag == BR_TAG_LI && st->list_item &&
		    !st->no_bullet) {
			char *m = li_marker[node];
			if (!m[0]) {
				unsigned int parent = doc.nodes[node].parent;
				int style = st->list_style;
				int idx = parent ? list_index(parent, node) : 1;

				if (style == BR_LIST_AUTO)
					style = (parent &&
						 doc.nodes[parent].tag ==
						 BR_TAG_OL) ?
						BR_LIST_DECIMAL : BR_LIST_DISC;
				list_marker_text(m, sizeof(li_marker[node]),
						 style, idx);
			}
			if (l->draw && m[0]) {
				int mw = (int)face_text_width(l->ui, st, m,
							      s_len(m));

				ngui_text_px_face_utf8_ex(l->ui, style_face(st),
						       l->left - mw - 6, l->y,
						       m, s_len(m), st->color,
						       st->font_px, st->bold == 1,
						       st->italic, st->mono,
						       style_synth_bold(st));
			}
		}
		/* This box's definite content height, for its children's
		 * percentage heights. */
		if (doc.nodes[node].tag == BR_TAG_HTML ||
		    doc.nodes[node].tag == BR_TAG_BODY)
			l->cb_h = layout_view_h;
		else if (st->height_kind == 1)
			l->cb_h = (int)st->height -
				  (st->box_sizing ? deco_h : 0);
		else if (st->height_kind == 2 && pct_cb_h > 0)
			l->cb_h = pct_cb_h * (int)st->height / 100 -
				  (st->box_sizing ? deco_h : 0);
		else if (st->height_kind == 3)
			l->cb_h = style_height_px(st, pct_cb_h) -
				  (st->box_sizing ? deco_h : 0);
		else if (!st->height_kind && st->aspect_w && st->aspect_h)
			l->cb_h = content_w * (int)st->aspect_h /
				  (int)st->aspect_w;
		else if (!st->height_kind && node < BR_MAX_NODES &&
			 flex_stretch_h[node] > deco_h)
			l->cb_h = flex_stretch_h[node] - deco_h;
		else
			l->cb_h = 0;
		/* A percentage height resolves against the parent's definite
		 * content height, but a max-height on the box still clamps the
		 * height its children see.  Without this, tagesschau's
		 * `height:100%; max-height:8rem` event box handed its
		 * `height:100%` flex button the whole page height, and
		 * align-items:center put the text in the middle of the hero. */
		if (st->max_height_kind == 1) {
			int mh = (int)st->max_height -
				 (st->box_sizing ? 0 : deco_h);

			if (mh >= 0 && l->cb_h > mh)
				l->cb_h = mh;
		}
		if (st->min_height_kind == 1) {
			int mh = (int)st->min_height -
				 (st->box_sizing ? 0 : deco_h);

			if (mh >= 0 && l->cb_h < mh)
				l->cb_h = mh;
		}
		if (l->cb_h < 0)
			l->cb_h = 0;
		if (st->overflow_hidden) {
			if (layout_ovf_sp < 16) {
				layout_ovf_stack[layout_ovf_sp++] =
					layout_overflow_y;
				ovf_pushed = 1;
			}
			layout_overflow_y = top + bt + pt;
		}
		l->collapse_top_node = collapse_tn;
		l->collapse_bottom_node = collapse_bn;
		if (doc.nodes[node].tag == BR_TAG_TR)
			layout_table_row(l, node, st, depth + 1, link);
		else if (doc.nodes[node].tag == BR_TAG_TABLE &&
			 table_has_rowspan(node))
			layout_table(l, node, st, depth + 1, link);
		else if (st->display == BR_DISPLAY_GRID)
			layout_grid(l, node, st, depth + 1, link);
		else if (st->display == BR_DISPLAY_FLEX && !st->flex_col &&
			 flex_wants_row(node, st))
			layout_flex_children(l, node, st, depth + 1, link);
		else if (st->display == BR_DISPLAY_FLEX && st->flex_col)
			layout_flex_column(l, node, st, depth + 1, link);
		else
			layout_children(l, node, st, depth + 1, link);
		l->cb_h = parent_cb_h;
	}
	flush_line(l);
	if (rc_slot >= 0)
		round_clip_end(l->ui, rc_box, rc_tl, rc_tr, rc_br, rc_bl,
			       rc_save, rc_slot);
	if (op_slot >= 0)
		group_alpha_end(l->ui, op_a, op_save, op_slot);
	overflow_bottom = l->y;
	if (st->overflow_hidden) {
		int scroll_bottom = overflow_bottom;

		/* Visible-overflow descendants inside a scroll container (a
		 * sidebar's inner column) extend its scrollable area. */
		if (layout_overflow_y > scroll_bottom)
			scroll_bottom = layout_overflow_y;
		if (ovf_pushed)
			layout_overflow_y =
				layout_ovf_stack[--layout_ovf_sp];
		if (st->overflow_scroll && !l->draw && node < BR_MAX_NODES &&
		    node_scroll_h) {
			int ch = scroll_bottom - (top + bt + pt);

			if (ch < 0)
				ch = 0;
			node_scroll_h[node] = ch;
			if (scroll_container && node_scroll_view)
				node_scroll_view[node] = scroll_view_h;
		}
	} else if (!l->draw && overflow_bottom > layout_overflow_y) {
		layout_overflow_y = overflow_bottom;
	}
	if (clip_pushed)
		ngui_pop_clip(l->ui);
	/* Inner scrollbar overlay while the pointer is over the pane. */
	if (scroll_container && l->draw && l->ui && block_h[node] > 0 &&
	    node < BR_MAX_NODES && node_scroll_h[node] > scroll_view_h &&
	    l->ui->mouse_x >= l0 && l->ui->mouse_x < r0 &&
	    l->ui->mouse_y >= top && l->ui->mouse_y < top +
	    (int)block_h[node]) {
		int track_y = top + bt + 2;
		int track_h = (int)block_h[node] - bt - bb - 4;
		int cont = node_scroll_h[node];
		int thumb_h, thumb_y, maxs = cont - scroll_view_h;

		if (track_h < 8)
			track_h = 8;
		thumb_h = track_h * scroll_view_h / cont;
		if (thumb_h < 24)
			thumb_h = 24;
		if (thumb_h > track_h)
			thumb_h = track_h;
		thumb_y = track_y;
		if (maxs > 0)
			thumb_y += (track_h - thumb_h) *
				   node_scroll_top[node] / maxs;
		ngui_fill_round_rect(l->ui,
			(struct ngui_rect){r0 - 9, thumb_y, 7, thumb_h},
			3, 3, 3, 3, l->ui->theme.border);
	}
	/* Floats stay inside the block whose children they are; the blocks
	 * that flowed beside them leave them active for their siblings. */
	if (l->float_active && (l->float_owner == node ||
				!node_is_ancestor(l->float_owner, node))) {
		if (l->y < l->float_bottom)
			l->y = l->float_bottom;
		l->float_active = 0;
	}
	if (doc.nodes[node].tag == BR_TAG_IMG) {
		content_h = img_dh;
	} else if (st->height_kind == 2 &&
		   doc.nodes[node].tag != BR_TAG_HTML &&
		   doc.nodes[node].tag != BR_TAG_BODY) {
		/* A percentage of the containing block's definite height, or
		 * auto when it has none (it used to resolve against the
		 * width).  Exact like a browser: visible overflow still
		 * paints and extends the page's scrollable area through
		 * layout_overflow_y, and overflow:hidden/auto boxes clip or
		 * scroll it. */
		int auto_h = l->y - (top + bt + pt);

		content_h = pct_cb_h > 0 ?
			    pct_cb_h * (int)st->height / 100 -
			    (st->box_sizing ? deco_h : 0) : auto_h;
		if (content_h < 0)
			content_h = 0;
	} else if (st->height_kind &&
	    !((doc.nodes[node].tag == BR_TAG_HTML ||
	       doc.nodes[node].tag == BR_TAG_BODY) &&
	      st->height_kind == 2)) {
		content_h = style_height_px(st, pct_cb_h);
		if (st->box_sizing)
			content_h -= deco_h;
	} else {
		/* Percentage heights on html/body resolve against the
		 * viewport, but their content still defines the document
		 * scroll height.  Treating them as auto avoids collapsing
		 * the measured page to the containing block width. */
		content_h = l->y - (top + bt + pt);
		/* aspect-ratio: the preferred height of an auto-height box
		 * (Tailwind aspect-video image frames); content can still
		 * make it taller, as with min-height: auto. */
		if (st->aspect_w && st->aspect_h && content_w > 0) {
			int ah = content_w * (int)st->aspect_h /
				 (int)st->aspect_w;

			if (content_h < ah)
				content_h = ah;
		}
	}
	if (content_h < 0)
		content_h = 0;
	if (!st->height_kind && node < BR_MAX_NODES &&
	    flex_stretch_h[node] > deco_h &&
	    ((st->overflow_scroll || st->overflow_hidden) ||
	     content_h + deco_h < flex_stretch_h[node]))
		content_h = flex_stretch_h[node] - deco_h;
	/* A fixed box pinned by both top and bottom with an auto height
	 * spans the viewport between them (Bootstrap's .modal-backdrop is
	 * an empty `position: fixed; top: 0; bottom: 0` box). */
	if (!st->height_kind && st->pos == 2 && st->top_set &&
	    st->bottom_set) {
		int fh = page_rect.h -
			 style_offset_px(st, 1, page_rect.h) -
			 style_offset_px(st, 3, page_rect.h) - deco_h;

		if (content_h < fh)
			content_h = fh;
	}
	if (st->max_height_kind) {
		int mh = st->max_height_kind == 3 ?
			 pct_cb_h * st->max_height_calc_pct / 100 +
			 st->max_height_calc_px :
			 css_size(st->max_height_kind, st->max_height,
				  pct_cb_h);
		int max_box = st->box_sizing ? mh : mh + deco_h;

		if (content_h + deco_h > max_box)
			content_h = max_box - deco_h;
	}
	if (st->min_height_kind &&
	    !((doc.nodes[node].tag == BR_TAG_HTML ||
	       doc.nodes[node].tag == BR_TAG_BODY) &&
	      st->min_height_kind == 2)) {
		int mh = st->min_height_kind == 3 ?
			 pct_cb_h * st->min_height_calc_pct / 100 +
			 st->min_height_calc_px :
			 css_size(st->min_height_kind, st->min_height,
				  pct_cb_h);
		int min_box = st->box_sizing ? mh : mh + deco_h;

		if (content_h + deco_h < min_box)
			content_h = min_box - deco_h;
	}
	if (content_h < 0)
		content_h = 0;
	box_h = deco_h + content_h;
	if (box_h < 0)
		box_h = 0;
	l->y = (shifted ? normal_top : top) + box_h;
	if (node < BR_MAX_NODES) {
		layout_boxes[node].x = l0;
		layout_boxes[node].y = top;
		layout_boxes[node].w = r0 - l0;
		layout_boxes[node].h = box_h;
		layout_boxes[node].valid = r0 > l0;
	}
	l->left = old_left;
	l->right = old_right;
	l->align = old_align;
	l->y += outer_mb;
	if (!l->draw) {
		if (box_h > 65535)
			box_h = 65535;
		block_h[node] = (unsigned short)box_h;
		block_top[node] = (unsigned short)(top < 0 ? 0 :
						   top > 65535 ? 65535 : top);
	}
	if (positioned) {
		l->y = flow_y;
		l->left = flow_left;
		l->right = flow_right;
	}
	l->parent_top = saved_parent_top;
	l->cb_left = saved_cb_left;
	l->cb_right = saved_cb_right;
	l->cb_top = saved_cb_top;
	l->cb_bottom = saved_cb_bottom;
}


static int text_node_blank(const struct br_node *nd)
{
	const char *t = doc.text + nd->text_off;
	unsigned int i;

	for (i = 0; i < nd->text_len; i++)
		if (t[i] != ' ' && t[i] != '\t' && t[i] != '\n' &&
		    t[i] != '\r')
			return 0;
	return 1;
}

/* Rough shrink-to-fit width for a float without an explicit width: sum the
 * text/image widths in the subtree, plus padding and margins.  This keeps
 * Bootstrap's floated nav items on one line instead of giving each the whole
 * row. */
static int text_space(char c)
{
	return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f';
}

/* intrinsic_width() measures the max-content width (everything on one
 * line).  With iw_min set it measures the min-content width instead: every
 * word, image or inline box is its own line, so the result is the widest
 * unbreakable piece (CSS auto table layout needs both). */
static int iw_min;
static int inline_block_flows(unsigned int node, const struct br_style *cs,
			      int depth);

#define IW_ADD(w) do { int iw_w_ = (w); \
	if (iw_min) { if (iw_w_ > max_w) max_w = iw_w_; } \
	else line_w += iw_w_; } while (0)

static int intrinsic_width(struct ngui *ui, unsigned int node,
			   const struct br_style *pst, int depth, int base)
{
	unsigned int c;
	int line_w = 0, max_w = 0;
	int flex_items = pst->display == BR_DISPLAY_FLEX;
	int flex_row = flex_items && !pst->flex_col;

#define IW_FLUSH(w) do { int iw_f_ = (w); \
	if (line_w > max_w) max_w = line_w; \
	line_w = 0; \
	if (iw_f_ > max_w) max_w = iw_f_; } while (0)

	if (depth > 32)
		return 0;
	if (doc.npe_rules) {
		struct br_style ps;

		/* Icon boxes (::before/::after with a size) are inline
		 * content of the element. */
		IW_ADD(pseudo_box_w(node, pst, 1, &ps, base) +
			  pseudo_box_w(node, pst, 2, &ps, base));
	}
	for (c = doc.nodes[node].first; c; c = doc.nodes[c].next) {
		struct br_node *nd = &doc.nodes[c];
		struct br_style cs;

		if (nd->type == BR_NODE_TEXT) {
			const char *t = doc.text + nd->text_off;
			unsigned int tn = nd->text_len;

			if (flex_row && tn > 0 && line_w > 0)
				line_w += pst->grid_gap;
			if (doc.nodes[node].tag == BR_TAG_PRE) {
				IW_ADD((int)face_text_width(ui, pst, t, tn));
			} else {
				unsigned int ti = 0;
				int first = 1;
				int lead = line_w > 0 && tn > 0 && text_space(t[0]);
				int sp = (int)face_text_width(ui, pst, " ", 1);

				while (ti < tn) {
					unsigned int ts;

					while (ti < tn && text_space(t[ti]))
						ti++;
					ts = ti;
					while (ti < tn && !text_space(t[ti]))
						ti++;
					if (ti == ts)
						break;
					if (!first || lead)
						IW_ADD(sp);
					lead = 0;
					IW_ADD((int)face_text_width(ui, pst,
						t + ts, ti - ts));
					first = 0;
				}
			}
			continue;
		}
		br_style_for(&doc, c, pst, &cs);
		/* Absolute/fixed children take no room in the parent's
		 * shrink-to-fit width: a shown Bootstrap tooltip widened the
		 * floated navbar list and slid the hovered item away. */
		if (cs.display == BR_DISPLAY_NONE || cs.pos == 1 ||
		    cs.pos == 2)
			continue;
		if (flex_row && line_w > 0)
			line_w += pst->grid_gap;
		/* Flex items are blockified, so width/height on an inline
		 * <span> child (a switch track) counts toward the container's
		 * intrinsic width just as it does during layout. */
		if (flex_items &&
		    (cs.display == BR_DISPLAY_INLINE ||
		     cs.display == BR_DISPLAY_INLINE_BLOCK))
			cs.display = BR_DISPLAY_BLOCK;
		if (nd->tag == BR_TAG_BR) {
			if (line_w > max_w)
				max_w = line_w;
			line_w = 0;
			continue;
		}
		if (nd->tag == BR_TAG_IMG) {
			/* Measure the image as layout will draw it: a CSS or
			 * attribute height keeps the intrinsic aspect ratio, and
			 * a CSS width overrides the native pixel width.  Bootstrap
			 * sizes the Cloudron logo with height:40px only. */
			int idx = nd->img_index;
			int iw = 0, ih = 0;

			if (idx >= 0 && idx < image_count &&
			    images[idx].state == 1) {
				iw = (int)images[idx].native_w;
				ih = (int)images[idx].native_h;
				if (iw <= 0 || ih <= 0) {
					iw = (int)images[idx].img.w;
					ih = (int)images[idx].img.h;
				}
			}
			if (cs.width_kind) {
				int ww = style_width_px(&cs, base);

				IW_ADD(ww > 0 ? ww : 64);
			} else if (nd->width_attr) {
				IW_ADD(nd->width_attr);
			} else if (nd->height_attr && iw && ih) {
				IW_ADD(iw * (int)nd->height_attr / ih);
			} else if (cs.height_kind && iw && ih) {
				/* A percentage height needs the parent's
				 * definite height (the logo's 2rem box), as in
				 * add_image_run(); otherwise it is auto. */
				int hh = cs.height_kind == 1 ?
					 style_height_px(&cs, base) :
					 cs.height_kind == 2 &&
					 pst->height_kind == 1 ?
					 (int)pst->height * (int)cs.height / 100 :
					 0;

				IW_ADD(hh > 0 ? iw * hh / ih : iw);
			} else if (iw) {
				if (flex_items && !flex_row)
					IW_FLUSH(iw);
				else
					IW_ADD(iw);
			} else {
				if (flex_items && !flex_row)
					IW_FLUSH(64);
				else
					IW_ADD(64);
			}
			continue;
		}
		if ((nd->tag == BR_TAG_INPUT || nd->tag == BR_TAG_SELECT ||
		     nd->tag == BR_TAG_TEXTAREA) &&
		    !s_eq(br_type(&doc, c), "hidden")) {
			/* Form controls are replaced: CSS width applies even
			 * when they are inline (add_form_run's sizes).
			 * Percentage/calc widths are cyclic for intrinsic
			 * sizing (the Pankow menu's calc(100% - 8px) filter
			 * input must not resolve against the whole viewport
			 * and blow the dropdown up to page width); treat
			 * them as auto there. */
			int fw;

			if (cs.width_kind == 1 ||
			    (cs.width_kind == 3 && cs.width_calc_pct == 0))
				fw = style_width_px(&cs, base);
			else if (nd->tag == BR_TAG_INPUT)
				fw = default_input_content_width(&cs, c);
			else
				fw = nd->tag == BR_TAG_TEXTAREA ? 180 : 120;
			if (s_eq(br_type(&doc, c), "checkbox") ||
			    s_eq(br_type(&doc, c), "radio"))
				fw = 16;
			if (fw < 0)
				fw = 0;
			{
				int tot = fw +
					mp_px(&cs, 3, base) +
					mp_px(&cs, 1, base) +
					mp_px(&cs, 7, base) +
					mp_px(&cs, 5, base) +
					cs.border_w[1] + cs.border_w[3];

				if (flex_items && !flex_row)
					IW_FLUSH(tot);
				else
					IW_ADD(tot);
			}
			continue;
		}
		if (nd->tag == BR_TAG_SVG) {
			/* A replaced element: its own size, like add_svg_run()
			 * (its path children have no width). */
			int sw, sh, sb = cs.width_kind ?
					 style_width_px(&cs, base) : base;

			svg_size(c, &cs, sb > 8 ? sb : 8, &sw, &sh);
			sw += mp_px(&cs, 3, base) + mp_px(&cs, 1, base);
			if (flex_items && !flex_row) {
				IW_FLUSH(sw);
			} else if (flex_row ||
				   cs.display == BR_DISPLAY_INLINE ||
				   cs.display == BR_DISPLAY_INLINE_BLOCK) {
				IW_ADD(sw);
			} else {
				if (line_w > max_w)
					max_w = line_w;
				line_w = 0;
				if (sw > max_w)
					max_w = sw;
			}
			continue;
		}
		{
			int deco_x = mp_px(&cs, 7, base) +
				     mp_px(&cs, 5, base) +
				     cs.border_w[1] + cs.border_w[3];
			int cw = deco_x +
				 mp_px(&cs, 3, base) +
				 mp_px(&cs, 1, base);

			/* width/height do not apply to non-replaced inline
			 * boxes.  The tagesschau home label is an inline span
			 * with width:1px for the mobile icon-only header; using
			 * that width made the whole subnav collapse to a
			 * one-character column. */
			if (cs.width_kind && cs.display != BR_DISPLAY_INLINE) {
				int ww = cs.width_kind == 1 ? cs.width :
					 style_width_px(&cs, base);

				/* border-box width already includes padding and
				 * border (the Pankow popover's 220px settings
				 * panel used to measure 250px). */
				if (cs.box_sizing)
					ww -= deco_x;
				cw += ww;
			} else {
				cw += intrinsic_width(ui, c, &cs, depth + 1,
						      base);
			}
			/* A flex item's min-width/max-width bound its
			 * max-content contribution too (Pankow's buttons
			 * have min-width:100px; without the clamp the
			 * group measured narrower than its buttons). */
			if (cs.display != BR_DISPLAY_INLINE)
				cw = flex_clamp_w(&cs, cw, base);

			/* A row of inline-blocks is laid out by
			 * layout_inline_blocks(): 8 px of slack per box and
			 * a 4 px gap.  Count them too, or a shrink-to-fit
			 * parent (BBC's centred inline-block subnav list)
			 * is too narrow and its last item wraps. */
			if (!iw_min && !flex_row && !cs.float_left &&
			    cs.display == BR_DISPLAY_INLINE_BLOCK &&
			    !inline_block_flows(c, &cs, 0))
				cw += 8 + (line_w > 0 ? 4 : 0);

			if (flex_items && flex_row) {
				IW_ADD(cw);
			} else if (flex_items || cs.float_left ||
				   cs.display == BR_DISPLAY_INLINE ||
				   cs.display == BR_DISPLAY_INLINE_BLOCK) {
				/* A flex column's children are blockified
				 * flex items: each starts its own line.  So
				 * does a non-inline child in normal flow. */
				if (!flex_items) {
					IW_ADD(cw);
				} else {
					if (line_w > max_w)
						max_w = line_w;
					line_w = 0;
					if (cw > max_w)
						max_w = cw;
				}
			} else {
				if (line_w > max_w)
					max_w = line_w;
				line_w = 0;
				if (cw > max_w)
					max_w = cw;
			}
		}
		if (line_w > 4096 || max_w > 4096)
			break;
	}
#undef IW_FLUSH
	return line_w > max_w ? line_w : max_w;
}

/* A block that starts its own formatting context: it is placed below an
 * active float instead of flowing beside it. */
static int float_bfc(unsigned int n, const struct br_style *cs)
{
	unsigned char t = doc.nodes[n].tag;

	/* Boxes are painted in document order, so a block with its own
	 * background or border would cover the float (a browser paints
	 * floats above in-flow backgrounds): such a block starts below. */
	if (cs->has_bg || cs->bg_image || cs->border_w[0] || cs->border_w[1] ||
	    cs->border_w[2] || cs->border_w[3])
		return 1;
	return cs->display == BR_DISPLAY_FLEX || cs->display == BR_DISPLAY_GRID ||
	       cs->overflow_hidden || t == BR_TAG_TABLE || t == BR_TAG_IMG ||
	       t == BR_TAG_VIDEO || t == BR_TAG_IFRAME || t == BR_TAG_HR ||
	       t == BR_TAG_PRE || t == BR_TAG_FORM;
}

/* 1 when `anc` is a proper ancestor of `n`. */
static int node_is_ancestor(unsigned int anc, unsigned int n)
{
	int guard = 0;

	if (!anc || anc >= doc.nnode || n >= doc.nnode)
		return 0;
	while (n && guard++ < 256) {
		n = doc.nodes[n].parent;
		if (n == anc)
			return 1;
	}
	return 0;
}

/* Lay consecutive floated block children side by side.  Bootstrap's grid is
 * the main user: .row > .col-md-* with float:left and a percentage width.
 * Each column is laid out with its own left/right edge and the row advances
 * to the tallest column.  Returns the first child not consumed. */
static unsigned int layout_float_group(struct lay *l, unsigned int first,
				       const struct br_style *pst, int depth,
				       unsigned short link)
{
	unsigned int n = first;
	int row_left = l->left, row_right = l->right;
	int row_top, row_bottom, xl, xr, any = 0;
	int fl_left = row_left, fl_right = row_right, fl_bottom;

	flush_line(l);
	row_top = l->y;
	row_bottom = l->y;
	fl_bottom = row_top;
	xl = row_left;
	xr = row_right;
	while (n) {
		struct br_node *nd = &doc.nodes[n];
		struct br_style cs;
		unsigned short lk = link;
		int colw, right;

		if (nd->type == BR_NODE_TEXT) {
			if (text_node_blank(nd)) {
				n = nd->next;
				continue;
			}
			break;
		}
		br_style_for(&doc, n, pst, &cs);
		if (cs.display == BR_DISPLAY_NONE) {
			n = nd->next;
			continue;
		}
		/* A float blockifies its box: Bootstrap floats inline
		 * anchors too (the navbar brand and its text links), and
		 * their padding must be honoured. */
		/* An absolute/fixed sibling is out of flow and does not end
		 * the row: Bootstrap inserts its tooltip right after the
		 * hovered navbar <li>, and the row used to break there. */
		if (!cs.float_left && (cs.pos == 1 || cs.pos == 2)) {
			int sy = l->y, sl = l->left, sr = l->right;

			layout_out_of_flow(l, n, &cs, depth, lk);
			l->y = sy;
			l->left = sl;
			l->right = sr;
			n = nd->next;
			continue;
		}
		if (!cs.float_left)
			break;
		if (nd->tag == BR_TAG_A && nd->href_off)
			lk = (unsigned short)n;
		right = cs.float_left == 2;
		if (cs.width_kind == 1 || cs.width_kind == 2 ||
		    cs.width_kind == 3) {
			/* The column is the margin box: `width` is the
			 * content (or, with border-box, the border) box,
			 * and layout_block() takes margins, padding and
			 * borders back out of the column.  A 200px float
			 * with margin-right:20px used to get 180px of
			 * content. */
			int base = row_right - row_left;

			colw = cs.width_kind == 1 ? (int)cs.width :
			       style_width_px(&cs, base);
			colw += mp_px(&cs, 3, base) + mp_px(&cs, 1, base);
			if (!cs.box_sizing)
				colw += mp_px(&cs, 7, base) +
					mp_px(&cs, 5, base) +
					cs.border_w[1] + cs.border_w[3];
		} else {
			int base = row_right - row_left;

			/* Shrink-to-fit outer width: borders too (Google's
			 * 1px-bordered "Anmelden" pill wrapped otherwise). */
			colw = intrinsic_width(l->ui, n, &cs, 0, base) +
			       mp_px(&cs, 7, base) +
			       mp_px(&cs, 5, base) +
			       mp_px(&cs, 3, base) +
			       mp_px(&cs, 1, base) +
			       cs.border_w[1] + cs.border_w[3];
			if (colw < 8)
				colw = 8;
		}
		if (colw < 8)
			colw = 8;
		if (colw > row_right - row_left)
			colw = row_right - row_left;
		/* The float column width is already resolved. */
		cs.width_kind = 0;
		cs.max_width_kind = 0;
		if (right) {
			if (any && xr - colw < xl) {
				row_top = row_bottom;
				row_bottom = row_top;
				xl = row_left;
				xr = row_right;
			}
			if (xr - colw < xl)
				colw = xr - xl;
			if (colw < 8)
				colw = 8;
			l->left = xr - colw;
			if (l->left < row_left)
				l->left = row_left;
			l->right = xr;
			xr = l->left;
			if (xr < fl_right)
				fl_right = xr;
		} else {
			if (any && xl + colw > xr) {
				row_top = row_bottom;
				row_bottom = row_top;
				xl = row_left;
				xr = row_right;
			}
			l->left = xl;
			l->right = xl + colw;
			xl += colw;
			if (xl > fl_left)
				fl_left = xl;
		}
		if (l->right < l->left + 8)
			l->right = l->left + 8;
		l->y = row_top;
		l->line_left = l->line_x = l->left;
		l->run_x = l->left;
		l->line_y = l->y;
		l->line_h = 0;
		l->nruns = 0;
		l->space_pending = 0;
		l->align = cs.align;
		layout_block(l, n, &cs, depth + 1, lk);
		if (l->y > row_bottom)
			row_bottom = l->y;
		if (l->y > fl_bottom)
			fl_bottom = l->y;
		any = 1;
		n = nd->next;
	}
	l->left = row_left;
	l->right = row_right;
	if (n && any) {
		struct br_node *nd = &doc.nodes[n];
		int inline_next = 0;

		if (nd->type == BR_NODE_TEXT) {
			inline_next = 1;
		} else if (nd->type == BR_NODE_ELEM) {
			struct br_style cs;

			br_style_for(&doc, n, pst, &cs);
			inline_next = cs.display != BR_DISPLAY_BLOCK &&
				      cs.display != BR_DISPLAY_NONE &&
				      !br_tag_is_block(nd->tag);
			/* A normal block after the float flows beside it too
			 * (its line boxes are shortened, like a Wikipedia
			 * paragraph next to the infobox), unless it starts a
			 * formatting context of its own or no usable width is
			 * left next to the floats. */
			if (!inline_next && cs.display == BR_DISPLAY_BLOCK &&
			    !float_bfc(n, &cs) && !cs.clear &&
			    fl_right - fl_left >= 120)
				inline_next = 1;
		}
		if (inline_next) {
			if (l->float_active) {
				if (l->float_left > fl_left)
					fl_left = l->float_left;
				if (l->float_right < fl_right)
					fl_right = l->float_right;
				if (l->float_bottom > fl_bottom)
					fl_bottom = l->float_bottom;
			}
			l->float_active = 1;
			l->float_left = fl_left;
			l->float_right = fl_right;
			l->float_bottom = fl_bottom;
			l->float_owner = doc.nodes[first].parent;
			l->y = row_top;
		} else {
			l->float_active = 0;
			l->y = row_bottom;
		}
	} else {
		l->float_active = 0;
		l->y = row_bottom;
	}
	l->line_x = l->left;
	l->run_x = l->left;
	l->line_left = l->left;
	l->line_right = l->right;
	l->line_y = l->y;
	l->line_h = 0;
	l->nruns = 0;
	l->space_pending = 0;
	return n;
}

/* An empty in-flow box with no box of its own (Pankow's external
 * SaveIndicator wrapper, which only hosts an absolutely positioned icon)
 * has zero width in a flex row. */
static int flex_empty_box(unsigned int n, const struct br_style *cs)
{
	unsigned int c;
	int i;

	if (cs->width_kind || cs->min_width_kind || cs->height_kind ||
	    cs->min_height_kind || cs->has_bg || cs->bg_image)
		return 0;
	for (i = 0; i < 4; i++)
		if (cs->border_w[i])
			return 0;
	for (i = 0; i < 8; i++)
		if (mp_px(cs, i, 0) > 0)
			return 0;
	for (c = doc.nodes[n].first; c; c = doc.nodes[c].next) {
		const struct br_node *nd = &doc.nodes[c];

		if (nd->type == BR_NODE_TEXT) {
			if (!text_node_blank(nd))
				return 0;
		} else if (nd->type == BR_NODE_ELEM) {
			struct br_style ch;

			br_style_for(&doc, c, cs, &ch);
			if (ch.display == BR_DISPLAY_NONE ||
			    ch.pos == 1 || ch.pos == 2)
				continue;
			return 0;
		}
	}
	return 1;
}

static int flex_item_width(struct lay *l, unsigned int n,
			   const struct br_style *cs, int avail)
{
	struct br_node *nd = &doc.nodes[n];

	(void)l;
	int w, deco;

	deco = mp_px(cs, 7, avail) + mp_px(cs, 5, avail) +
	       cs->border_w[1] + cs->border_w[3];
	if (cs->width_kind == 2 || cs->width_kind == 3)
		w = style_width_px(cs, avail);
	else if (cs->width_kind == 1)
		w = (int)cs->width;
	else if (nd->tag == BR_TAG_IMG) {
		int idx = nd->img_index;

		if (idx >= 0 && idx < image_count &&
		    images[idx].state == 1)
			w = (int)images[idx].img.w;
		else if (nd->width_attr)
			w = (int)nd->width_attr;
		else
			w = 64;
	} else if (nd->tag == BR_TAG_INPUT || nd->tag == BR_TAG_SELECT ||
		   nd->tag == BR_TAG_TEXTAREA) {
		/* A control has no content to measure: its default size
		 * (a search field in a filter bar). */
		if (nd->tag == BR_TAG_INPUT)
			w = default_input_content_width(cs, n);
		else
			w = nd->tag == BR_TAG_TEXTAREA ? 180 : 150;
	} else if (nd->tag == BR_TAG_SVG) {
		/* Inline SVG icon as a flex item: Chrome sizes it to the
		 * available width keeping the viewBox ratio (the eye icon
		 * inside Pankow's 30 px password reveal button). */
		int sb = cs->width_kind ? style_width_px(cs, avail) : avail;
		int sw, sh;

		svg_cb_h = 0;
		svg_size(n, cs, sb > 8 ? sb : 8, &sw, &sh);
		w = sw > 0 ? sw : 16;
	} else {
		w = intrinsic_width(l->ui, n, cs, 0, avail);
	}
	/* An empty inline-block with no box of its own takes no room in the
	 * row.  The minimum below would give it 8 px, make the parent
	 * inline-flex wider than its flex item slot and force the row into
	 * block flow. */
	if (w <= 0 && flex_empty_box(n, cs))
		return 0;
	/* An explicit border-box width already includes padding and border
	 * (Pankow's Font Awesome icons are `width:1.25em; padding-left:7px`
	 * under `* { box-sizing:border-box }`; adding padding again made the
	 * single-select label clip its text). */
	if (!cs->width_kind || !cs->box_sizing)
		w += deco;
	w += mp_px(cs, 3, avail) + mp_px(cs, 1, avail);
	if (w < 8 && !(cs->width_kind == 1 && cs->width < 8))
		w = 8;
	if (w < 1)
		w = 1;
	if (w > avail)
		w = avail;
	return w;
}

static int inline_block_flows(unsigned int node, const struct br_style *cs,
			      int depth);

/* An inline child of a text-only inline-block: the same test minus the
 * display check (an inline <span> may have padding/background in CSS, but
 * the inline path paints those for spans anyway). */
static int inline_block_flows_inline(unsigned int node,
				     const struct br_style *cs, int depth)
{
	unsigned int c;

	if (depth > 3 || cs->pos)
		return 0;
	for (c = doc.nodes[node].first; c; c = doc.nodes[c].next) {
		const struct br_node *nd = &doc.nodes[c];
		struct br_style ch;

		if (nd->type != BR_NODE_ELEM)
			continue;
		if (nd->tag == BR_TAG_IMG || nd->tag == BR_TAG_SVG ||
		    br_tag_is_block(nd->tag))
			return 0;
		br_style_for(&doc, c, cs, &ch);
		if (ch.display == BR_DISPLAY_NONE)
			continue;
		if (ch.display != BR_DISPLAY_INLINE ||
		    !inline_block_flows_inline(c, &ch, depth + 1))
			return 0;
	}
	return 1;
}

/* An inline-block that is only text in a line (a <time> in a byline, a
 * label) with no box of its own -- no size, background, border or padding
 * -- lays out exactly like an inline element, so it stays in the text line
 * instead of ending it.  Boxes with any of those keep the row path. */
static int inline_block_flows(unsigned int node, const struct br_style *cs,
			      int depth)
{
	unsigned int c;
	int i;

	if (cs->width_kind || cs->height_kind || cs->min_width_kind ||
	    cs->min_height_kind || cs->has_bg || cs->bg_image ||
	    cs->pos || depth > 3)
		return 0;
	for (i = 0; i < 4; i++)
		if (cs->border_w[i])
			return 0;
	for (i = 4; i < 8; i++)
		if (mp_px(cs, i, 0) > 0)
			return 0;
	for (c = doc.nodes[node].first; c; c = doc.nodes[c].next) {
		const struct br_node *nd = &doc.nodes[c];
		struct br_style ch;

		if (nd->type != BR_NODE_ELEM)
			continue;
		if (nd->tag == BR_TAG_SVG) {
			/* An icon box (Docusaurus' admonition heading:
			 * `<span inline-block><svg/></span>Note`): the SVG
			 * is an inline replaced run, so the box can stay in
			 * the text line. */
			br_style_for(&doc, c, cs, &ch);
			if (ch.display == BR_DISPLAY_NONE ||
			    ch.display == BR_DISPLAY_INLINE ||
			    ch.display == BR_DISPLAY_INLINE_BLOCK)
				continue;
			return 0;
		}
		if (nd->tag == BR_TAG_IMG || br_tag_is_block(nd->tag))
			return 0;
		br_style_for(&doc, c, cs, &ch);
		if (ch.display == BR_DISPLAY_NONE)
			continue;
		if (ch.display != BR_DISPLAY_INLINE ||
		    !inline_block_flows_inline(c, &ch, depth + 1))
			return 0;
	}
	return 1;
}

/* A run of display:inline-block boxes (file tags, small buttons, a
 * breadcrumb) belongs on one line, not one full-width block each.  An
 * inline wrapper without a box of its own (<span><i class=sep></i><a>…)
 * is transparent: its children continue the same row (BreadCrumb's
 * separators put every item on a line of its own before).  Place intrinsic
 * widths left to right and wrap when the row is full. */
struct inline_row {
	int left, right;
	int x, y, h;
	int any;
};

static void inline_row_place(struct lay *l, unsigned int n,
			     const struct br_style *pst, int depth,
			     unsigned short lk, struct inline_row *row)
{
	struct br_style cs;
	int colw, h;

	br_style_for(&doc, n, pst, &cs);
	colw = flex_clamp_w(&cs,
			    flex_item_width(l, n, &cs, row->right - row->left),
			    row->right - row->left);
	/* A few pixels of slack keep a single long token (boot.S) from
	 * wrapping at the exact content width.  A flex container (a
	 * button) sizes itself; the slack only made it 8 px wider. */
	if (cs.display != BR_DISPLAY_FLEX)
		colw += 8;
	if (colw > row->right - row->left)
		colw = row->right - row->left;
	cs.width_kind = 0;
	cs.max_width_kind = 0;
	if (row->any && row->x + colw > row->right) {
		row->y += row->h + 2;
		row->x = row->left;
		row->h = 0;
		row->any = 0;
	}
	if (row->any && row->x > row->left)
		row->x += 4;
	l->left = row->x;
	l->right = row->x + colw;
	if (l->right < l->left + 8)
		l->right = l->left + 8;
	l->y = row->y;
	l->line_left = l->line_x = l->left;
	l->run_x = l->left;
	l->line_y = l->y;
	l->line_h = 0;
	l->nruns = 0;
	l->space_pending = 0;
	l->align = cs.align;
	layout_block(l, n, &cs, depth + 1, lk);
	h = l->y - row->y;
	if (h > row->h)
		row->h = h;
	l->y = row->y;   /* keep placing the next item on this row */
	row->x += colw;
	row->any = 1;
}

/* A plain inline holder (no background, border, padding, margin or size)
 * takes no room of its own: its children are row items like its siblings.
 * The breadcrumb's separators and links live inside such spans. */
static int inline_wrapper_flows(unsigned int n, const struct br_style *cs)
{
	int i;

	(void)n;
	if (cs->pos || cs->float_left || cs->has_bg || cs->bg_image ||
	    cs->width_kind || cs->height_kind || cs->min_width_kind)
		return 0;
	for (i = 0; i < 4; i++)
		if (cs->border_w[i])
			return 0;
	for (i = 1; i < 8; i += 2)
		if (mp_px(cs, i, 0) > 0)
			return 0;
	return 1;
}

/* Returns the first sibling that is not part of the row.  A wrapper's
 * children are consumed whole (an unsupported child is skipped rather than
 * returned to a caller that cannot place it). */
static unsigned int inline_row_walk(struct lay *l, unsigned int n,
				    const struct br_style *pst, int depth,
				    unsigned short link,
				    struct inline_row *row)
{
	while (n) {
		struct br_node *nd = &doc.nodes[n];
		struct br_style cs;
		unsigned short lk = link;

		if (nd->type == BR_NODE_TEXT) {
			if (text_node_blank(nd)) {
				n = nd->next;
				continue;
			}
			return n;
		}
		br_style_for(&doc, n, pst, &cs);
		if (cs.display == BR_DISPLAY_NONE) {
			n = nd->next;
			continue;
		}
		if (nd->tag == BR_TAG_A && nd->href_off)
			lk = (unsigned short)n;
		if (cs.display == BR_DISPLAY_INLINE_BLOCK ||
		    (cs.display == BR_DISPLAY_FLEX && cs.inline_flex)) {
			inline_row_place(l, n, pst, depth, lk, row);
			n = nd->next;
			continue;
		}
		if (cs.display == BR_DISPLAY_INLINE && depth < 48 &&
		    inline_wrapper_flows(n, &cs)) {
			/* An unsupported child ends the wrapper's part of
			 * the row; its next sibling still continues it. */
			(void)inline_row_walk(l, nd->first, &cs, depth + 1,
					      lk, row);
			n = nd->next;
			continue;
		}
		return n;
	}
	return 0;
}

static unsigned int layout_inline_blocks(struct lay *l, unsigned int first,
					 const struct br_style *pst, int depth,
					 unsigned short link)
{
	struct inline_row row;
	unsigned char row_align = l->align;
	unsigned int n;
	int center_ok = !(l->nruns > 0 || l->line_x > l->line_left);

	/* A row followed by text is only part of the line (a button icon
	 * before its label); centring it on its own put the label past the
	 * button's edge. */
	if (center_ok && first) {
		unsigned int q = doc.nodes[first].next;

		if (q && doc.nodes[q].type == BR_NODE_TEXT &&
		    !text_node_blank(&doc.nodes[q]))
			center_ok = 0;
	}
	flush_line(l);
	row.left = l->left;
	row.right = l->right;
	row.x = row.left;
	row.y = l->y;
	row.h = 0;
	row.any = 0;
	/* text-align of the container: a row that fits on one line is offset
	 * as a whole (BBC's centred subnav list).  Wrapped rows stay
	 * left-aligned. */
	if (center_ok &&
	    (row_align == BR_ALIGN_CENTER || row_align == BR_ALIGN_RIGHT)) {
		unsigned int m = first;
		int tw = 0, cnt = 0;

		while (m) {
			struct br_node *md = &doc.nodes[m];
			struct br_style ms;
			int cw;

			if (md->type == BR_NODE_TEXT) {
				if (!text_node_blank(md))
					break;
				if (cnt)
					tw += 4;
				m = md->next;
				continue;
			}
			br_style_for(&doc, m, pst, &ms);
			if (ms.display == BR_DISPLAY_NONE) {
				m = md->next;
				continue;
			}
			if (ms.display != BR_DISPLAY_INLINE_BLOCK &&
			    !(ms.display == BR_DISPLAY_FLEX && ms.inline_flex))
				break;
			cw = flex_clamp_w(&ms,
					  flex_item_width(l, m, &ms,
							  row.right - row.left),
					  row.right - row.left) + 8;
			if (cw > row.right - row.left)
				cw = row.right - row.left;
			tw += cw + (cnt ? 4 : 0);
			cnt++;
			m = md->next;
		}
		if (cnt && tw < row.right - row.left)
			row.x += row_align == BR_ALIGN_CENTER ?
				 (row.right - row.left - tw) / 2 :
				 row.right - row.left - tw;
	}
	n = inline_row_walk(l, first, pst, depth, link, &row);
	l->left = row.left;
	l->right = row.right;
	l->align = row_align;
	if (row.any) {
		l->y = row.y;
		l->line_y = row.y;
		l->line_left = row.left;
		l->line_right = row.right;
		l->line_x = row.x;
		/* The next run's gap is measured from the line start, so it
		 * keeps the row's width (the spinner inside a centred button
		 * was painted under its label). */
		l->run_x = row.left;
		l->line_h = row.h;
		l->nruns = 0;
		l->space_pending = 0;
	}
	return n;
}

struct flex_item {
	unsigned int node;      /* 0 = anonymous text item */
	unsigned short link;
	int w;
	unsigned short text_off;
	unsigned short text_len;
	unsigned char text;
};

/* Width of a flex container's direct text run (an anonymous flex item). */
static int flex_text_w(struct lay *l, unsigned int off, unsigned int len,
		       const struct br_style *st)
{
	const char *s = doc.text + off;
	unsigned int i = 0;
	int w = 0, first = 1;
	int sp = (int)face_text_width(l->ui, st, " ", 1);

	while (i < len) {
		unsigned int ws;

		while (i < len && (s[i] == ' ' || s[i] == '\t' ||
				   s[i] == '\n' || s[i] == '\r' ||
				   s[i] == '\f'))
			i++;
		ws = i;
		while (i < len && s[i] != ' ' && s[i] != '\t' &&
		       s[i] != '\n' && s[i] != '\r' && s[i] != '\f')
			i++;
		if (i == ws)
			break;
		if (!first)
			w += sp;
		w += (int)face_text_width(l->ui, st, s + ws, i - ws);
		first = 0;
	}
	return w;
}

/* An item's min-width/max-width as outer (margin-box) widths in the flex
 * row, or -1 when unset.  Percentages and calc() resolve against the
 * container width. */
static int flex_limit_w(const struct br_style *cs, int which_max, int avail)
{
	unsigned char kind = which_max ? cs->max_width_kind :
			     cs->min_width_kind;
	int w;

	if (kind == 3)
		w = which_max ?
		    avail * cs->max_width_calc_pct / 100 +
		    cs->max_width_calc_px :
		    avail * cs->min_width_calc_pct / 100 +
		    cs->min_width_calc_px;
	else
		w = css_size(kind, which_max ? cs->max_width : cs->min_width,
			     avail);
	if (w < 0)
		return -1;
	if (!cs->box_sizing)
		w += mp_px(cs, 7, avail) + mp_px(cs, 5, avail) +
		     cs->border_w[1] + cs->border_w[3];
	return w + mp_px(cs, 3, avail) + mp_px(cs, 1, avail);
}

/* CSS flex automatic minimum size (min-width:auto) for an item with visible
 * overflow: it cannot shrink below its min-content width. */
static int flex_auto_min_w(struct lay *l, unsigned int node,
			   const struct br_style *cs, int avail)
{
	int w, deco;

	if (cs->min_width_kind || cs->overflow_hidden || cs->overflow_scroll ||
	    cs->display == BR_DISPLAY_INLINE)
		return -1;
	iw_min = 1;
	w = intrinsic_width(l->ui, node, cs, 0, avail);
	iw_min = 0;
	deco = mp_px(cs, 7, avail) + mp_px(cs, 5, avail) +
	       cs->border_w[1] + cs->border_w[3];
	if (!cs->width_kind || !cs->box_sizing)
		w += deco;
	w += mp_px(cs, 3, avail) + mp_px(cs, 1, avail);
	return w;
}

static int flex_clamp_w(const struct br_style *cs, int w, int avail)
{
	int mx = flex_limit_w(cs, 1, avail), mn = flex_limit_w(cs, 0, avail);

	if (mx >= 0 && w > mx)
		w = mx;
	if (mn >= 0 && w < mn)
		w = mn;
	return w;
}

/* Does a flex row stretch this item to the line height?  Only items with
 * no height of their own and align-self/align-items stretch; replaced
 * content (images, icons) keeps its aspect ratio. */
static int flex_item_stretches(unsigned int node, const struct br_style *cs,
			       const struct br_style *pst)
{
	int ai = cs->align_self ? cs->align_self - 1 : pst->align_items;
	unsigned char tag = doc.nodes[node].tag;

	return ai == 0 && !cs->height_kind && !cs->max_height_kind &&
	       tag != BR_TAG_IMG && tag != BR_TAG_SVG && tag != BR_TAG_INPUT &&
	       tag != BR_TAG_SELECT && tag != BR_TAG_TEXTAREA &&
	       tag != BR_TAG_BUTTON;
}

static void flex_set_stretch(unsigned int node, const struct br_style *cs,
			     int line_h, int cbw)
{
	int h = line_h - mp_px(cs, 0, cbw) - mp_px(cs, 2, cbw);

	if (node >= BR_MAX_NODES || h <= 0)
		return;
	if (h > 65535)
		h = 65535;
	flex_stretch_h[node] = (unsigned short)h;
	if (block_h[node] < h)
		block_h[node] = (unsigned short)h;
}

static void layout_flex_children(struct lay *l, unsigned int parent,
				 const struct br_style *pst, int depth,
				 unsigned short link)
{
	struct flex_item it[32];
	unsigned int c;
	int nitem = 0, grow_count = 0, fixed = 0, grow_w, gap = pst->grid_gap;
	int grow_need = 0;      /* growing items at their content width */
	int row_left = l->left, row_right = l->right;
	int avail = row_right - row_left;
	int idx, row_top;
	unsigned char row_align = l->align;
	int box_left = l->left, box_right = l->right, row_top0 = l->y;
	int bw = 0, aw = 0, first_h = -1;
	int cont_h = l->cb_h;   /* the container's definite content height */
	struct br_style bps, aps;

	if (avail < 8 || depth > 48) {
		layout_children(l, parent, pst, depth, link);
		return;
	}

	/* ::before/::after icon boxes are the row's first and last items
	 * (Docusaurus' sidebar chevron): reserve their columns. */
	if (doc.npe_rules) {
		bw = pseudo_box_w(parent, pst, 1, &bps, avail);
		aw = pseudo_box_w(parent, pst, 2, &aps, avail);
		if (bw + aw > avail - 8) {
			bw = 0;
			aw = 0;
		}
		row_left += bw;
		row_right -= aw;
		avail = row_right - row_left;
	}

	for (c = doc.nodes[parent].first;
	     c && nitem < (int)(sizeof(it) / sizeof(it[0]));
	     c = doc.nodes[c].next) {
		struct br_node *nd = &doc.nodes[c];
		struct br_style cs;

		if (nd->type == BR_NODE_TEXT) {
			/* Direct text becomes an anonymous flex item (a
			 * button's label next to its icon), so the row
			 * centres the icon and label as one group. */
			int tw;

			if (text_node_blank(nd))
				continue;
			tw = flex_text_w(l, nd->text_off, nd->text_len, pst);
			it[nitem].node = 0;
			it[nitem].link = link;
			it[nitem].text = 1;
			it[nitem].text_off = nd->text_off;
			it[nitem].text_len = nd->text_len;
			it[nitem].w = tw;
			fixed += tw;
			nitem++;
			continue;
		}
		br_style_for(&doc, c, pst, &cs);
		if (cs.display == BR_DISPLAY_NONE)
			continue;
		if ((cs.pos == 1 || cs.pos == 2) &&
		    layout_out_of_flow(l, c, &cs, depth,
				       (nd->tag == BR_TAG_A && nd->href_off) ?
				       (unsigned short)c : link))
			continue;       /* absolutely positioned: not an item */
		it[nitem].node = c;
		it[nitem].link = (nd->tag == BR_TAG_A && nd->href_off) ?
				 (unsigned short)c : link;
		it[nitem].text = 0;
		it[nitem].w = 0;
		if (cs.flex_grow && !cs.width_kind) {
			grow_count++;
			grow_need += flex_item_width(l, c, &cs, avail);
		} else
			fixed += flex_clamp_w(&cs,
					      flex_item_width(l, c, &cs, avail),
					      avail);
		nitem++;
	}
	/* A narrow container (an icon row sized to its content, Google's
	 * mic + lens buttons) is still a row when its items fit; only a
	 * narrow one that would overflow or squeeze growing items falls
	 * back to block flow. */
	if (avail < 160 && fixed + grow_need > avail && !pst->inline_flex) {
		layout_children(l, parent, pst, depth, link);
		return;
	}
	grow_w = grow_count ? (avail - fixed) / grow_count : 0;
	/* A growing item capped by max-width (Docusaurus' doc column,
	 * `max-width: 75%`; its main container, `calc(100% - 300px)`)
	 * keeps its cap and leaves the rest of the free space to the other
	 * growing items. */
	if (grow_count) {
		int pass, capped[32] = { 0 };

		for (pass = 0; pass < nitem; pass++) {
			int changed = 0;

			for (idx = 0; idx < nitem; idx++) {
				struct br_style cs;
				int lim;

				if (capped[idx] || it[idx].text)
					continue;
				br_style_for(&doc, it[idx].node, pst, &cs);
				if (!cs.flex_grow || cs.width_kind)
					continue;
				lim = flex_clamp_w(&cs, grow_w, avail);
				if (lim == grow_w)
					continue;
				capped[idx] = lim + 1;
				fixed += lim;
				grow_count--;
				changed = 1;
			}
			if (!changed || !grow_count)
				break;
			grow_w = (avail - fixed) / grow_count;
		}
		for (idx = 0; idx < nitem; idx++)
			if (!it[idx].text)
				it[idx].w = capped[idx] ? capped[idx] - 1 : 0;
	}
	if (grow_w < 96 && avail >= 160)
		grow_w = 96;
	for (idx = 0; idx < nitem; idx++) {
		struct br_style cs;

		if (it[idx].w)
			continue;       /* capped growing item */
		br_style_for(&doc, it[idx].node, pst, &cs);
		if (cs.flex_grow && !cs.width_kind)
			it[idx].w = grow_w;
		else
			it[idx].w = flex_clamp_w(&cs,
						 flex_item_width(l,
								 it[idx].node,
								 &cs, avail),
						 avail);
		if (it[idx].w > avail)
			it[idx].w = avail;
		if (it[idx].w < 1 &&
		    !flex_empty_box(it[idx].node, &cs))
			it[idx].w = 1;
	}
	/* flex-shrink: with nowrap, items whose sum exceeds the line give
	 * space back in proportion to their size (Cubby's 280px sidebar next
	 * to a width:100% content column).  min-width/max-width are the floor,
	 * so the sidebar keeps its 280px and the content takes the rest. */
	if (pst->flex_wrap != 1) {
		int total = 0, excess, guard;

		for (idx = 0; idx < nitem; idx++)
			total += it[idx].w + (idx ? gap : 0);
		excess = total - avail;
		for (guard = 0; guard < 8 && excess > 0; guard++) {
			long weight = 0;
			int changed = 0;

			for (idx = 0; idx < nitem; idx++) {
				struct br_style cs;
				int mn;

				if (it[idx].text)
					continue;
				br_style_for(&doc, it[idx].node, pst, &cs);
				mn = flex_limit_w(&cs, 0, avail);
				if (mn < 0)
					mn = 0;
				{
					int am = flex_auto_min_w(l,
						it[idx].node, &cs, avail);

					if (am > mn)
						mn = am;
				}
				if (it[idx].w > mn)
					weight += it[idx].w;
			}
			if (!weight)
				break;
			for (idx = 0; idx < nitem; idx++) {
				struct br_style cs;
				int mn, d;

				br_style_for(&doc, it[idx].node, pst, &cs);
				mn = flex_limit_w(&cs, 0, avail);
				if (mn < 0)
					mn = 0;
				{
					int am = flex_auto_min_w(l,
						it[idx].node, &cs, avail);

					if (am > mn)
						mn = am;
				}
				if (it[idx].text || it[idx].w <= mn)
					continue;
				d = (int)((long)excess * it[idx].w / weight);
				if (d < 1)
					d = 1;
				if (it[idx].w - d < mn)
					d = it[idx].w - mn;
				it[idx].w -= d;
				excess -= d;
				changed = 1;
			}
			if (!changed)
				break;
		}
	}

	row_top = l->y;
	idx = 0;
	while (idx < nitem) {
		int start = idx, count = 0, row_w = 0;
		int free_w, x, extra = 0, row_h = 0, k, jc;

		while (idx < nitem) {
			int add = it[idx].w + (count ? gap : 0);

			/* CSS default is nowrap; only flex-wrap: wrap (1)
			 * starts a new row. */
			if (count && pst->flex_wrap == 1 &&
			    row_w + add > avail)
				break;
			row_w += add;
			count++;
			idx++;
		}
		if (!count) {
			count = 1;
			row_w = it[start].w;
			idx = start + 1;
		}
		free_w = avail - row_w;
		if (free_w < 0)
			free_w = 0;
		x = row_left;
		jc = pst->justify;
		if (pst->flex_rev) {
			/* row-reverse: the line's items run right to left,
			 * and start/end swap sides (Spiegel's hero figure
			 * comes first in the markup and sits on the right). */
			for (k = 0; k < count / 2; k++) {
				struct flex_item t = it[start + k];

				it[start + k] = it[start + count - 1 - k];
				it[start + count - 1 - k] = t;
			}
			if (jc == 0)
				jc = 2;
			else if (jc == 2)
				jc = 0;
		}
		if (jc == 1) {
			x += free_w / 2;
		} else if (jc == 2) {
			x += free_w;
		} else if (jc == 3) {
			extra = count > 1 ? free_w / (count - 1) : 0;
		} else if (jc == 4) {
			extra = count ? free_w / count : 0;
			x += extra / 2;
		} else if (jc == 5) {
			extra = count ? free_w / (count + 1) : 0;
			x += extra;
		}
		for (k = 0; k < count; k++) {
			int node = (int)it[start + k].node;
			int h;

			if (!node) {
				h = face_line_height(l->ui, pst);
			} else {
				struct br_style cs;

				br_style_for(&doc, (unsigned int)node, pst, &cs);
				h = block_h[node] +
				    mp_px(&cs, 0, avail) +
				    mp_px(&cs, 2, avail);
			}
			if (h > row_h)
				row_h = h;
		}
		/* A single line fills a definite container height (an app
		 * shell's `height: 100%` sidebar + content row). */
		if (pst->flex_wrap != 1 && cont_h > row_h)
			row_h = cont_h;
		else if (pst->height_kind == 1 && (int)pst->height > row_h)
			row_h = pst->height;
		for (k = 0; k < count; k++) {
			struct br_style cs;
			int node = (int)it[start + k].node;
			int yoff = 0;

			if (it[start + k].text) {
				/* Anonymous text item: lay its runs out in the
				 * box the row assigned (centred vertically by
				 * align-items). */
				int lh = face_line_height(l->ui, pst);
				int ai = pst->align_items;

				if (l->draw && ai && row_h > lh) {
					if (ai == 1)
						yoff = (row_h - lh) / 2;
					else if (ai == 2)
						yoff = row_h - lh;
				}
				l->left = x;
				l->right = x + it[start + k].w;
				if (l->right < l->left + 8)
					l->right = l->left + 8;
				l->y = row_top + yoff;
				l->line_left = l->line_x = l->run_x = l->left;
				l->line_right = l->right;
				l->line_y = l->y;
				l->line_h = 0;
				l->nruns = 0;
				l->space_pending = 0;
				l->align = pst->align;
				emit_text(l, doc.text +
					  it[start + k].text_off,
					  it[start + k].text_len, pst,
					  it[start + k].link, 0);
				flush_line(l);
				{
					int h = l->y - (row_top + yoff);

					if (h > row_h)
						row_h = h;
				}
				x += it[start + k].w;
				if (k + 1 < count)
					x += gap + extra;
				continue;
			}
			br_style_for(&doc, node, pst, &cs);
			cs.width_kind = 0;
			cs.max_width_kind = 0;
			/* Flex items are blockified: an inline <span> in a
			 * flex row is a block box (Tidal's header event text,
			 * otherwise its inline line kept the flow's old y). */
			if (cs.display == BR_DISPLAY_INLINE ||
			    cs.display == BR_DISPLAY_INLINE_BLOCK)
				cs.display = BR_DISPLAY_BLOCK;
			/* align-items: stretch.  With a definite line height
			 * the item is laid out at it, so its own children see
			 * a definite height; otherwise the measure pass
			 * stretches it once the line is known (below). */
			if (!l->draw && row_h > 0 && flex_item_stretches(node,
							&cs, pst))
				flex_set_stretch(node, &cs, row_h, avail);
			{
				int ai = cs.align_self ? cs.align_self - 1 :
					 pst->align_items;
				int outer_h = block_h[node] +
					      mp_px(&cs, 0, avail) +
					      mp_px(&cs, 2, avail);

				if (l->draw && ai && row_h > outer_h) {
					if (ai == 1)
						yoff = (row_h - outer_h) / 2;
					else if (ai == 2)
						yoff = row_h - outer_h;
				}
			}
			l->left = x;
			l->right = x + it[start + k].w;
			if (l->right <= l->left &&
			    !(it[start + k].w == 0 &&
			      flex_empty_box(node, &cs)))
				l->right = l->left + 8;
			l->y = row_top + yoff;
			/* line_left too: a stale one from the previous item
			 * made flush_line() see a non-empty line and push
			 * every later item down by an empty line's height. */
			l->line_left = l->line_x = l->run_x = l->left;
			l->line_right = l->right;
			l->line_y = l->y;
			l->line_h = 0;
			l->nruns = 0;
			l->space_pending = 0;
			l->align = cs.align;
			{
				int was_flex = l->flex_item;

				l->flex_item = 1;
				layout_block(l, node, &cs, depth + 1,
					     it[start + k].link);
				l->flex_item = (unsigned char)was_flex;
			}
			if (!l->draw) {
				int h = l->y - row_top;

				if (h > row_h)
					row_h = h;
			}
			x += it[start + k].w;
			if (k + 1 < count)
				x += gap + extra;
		}
		if (!l->draw) {
			for (k = 0; k < count; k++) {
				struct br_style cs;
				int node = (int)it[start + k].node;

				if (it[start + k].text)
					continue;
				br_style_for(&doc, node, pst, &cs);
				if (!flex_item_stretches(node, &cs, pst))
					continue;
				/* To the line's bottom edge from where the
				 * item really starts (its top margin, or a
				 * line box above it). */
				if (layout_boxes[node].valid)
					flex_set_stretch(node, &cs,
						 row_top + row_h -
						 layout_boxes[node].y +
						 mp_px(&cs, 0, avail), avail);
				else
					flex_set_stretch(node, &cs, row_h, avail);
			}
		}
		if (first_h < 0)
			first_h = row_h;
		row_top += row_h;
	}
	if (bw || aw) {
		int pass;

		for (pass = 0; pass < 2; pass++) {
			const struct br_style *ps = pass ? &aps : &bps;
			int a = pass ? row_right : box_left;
			int b = pass ? box_right : row_left;
			int h = ps->height_kind ?
				style_height_px(ps, box_right - box_left) : 0;

			if (!(pass ? aw : bw))
				continue;
			l->left = l->line_left = l->line_x = l->run_x = a;
			l->right = l->line_right = b;
			l->y = row_top0;
			if (pst->align_items == 1 && first_h > h)
				l->y += (first_h - h) / 2;
			l->line_y = l->y;
			l->line_h = 0;
			l->nruns = 0;
			l->space_pending = 0;
			emit_pseudo_box(l, pst, ps, link);
			flush_line(l);
			/* The box sits inside the first row; it only makes
			 * the row taller when it is taller itself. */
			if (row_top0 + h > row_top)
				row_top = row_top0 + h;
		}
	}
	l->left = box_left;
	l->right = box_right;
	l->align = row_align;
	l->y = row_top;
	l->line_left = l->line_x = l->run_x = l->left;
	l->line_right = l->right;
	l->line_y = l->y;
	l->line_h = 0;
	l->nruns = 0;
	l->space_pending = 0;
}

/* flex-direction: column.  Items stack in order with the gap and never
 * collapse margins.  In the draw pass justify-content shares out the free
 * height of the container's measured box (a definite or min-height, or a
 * row stretch), and align-items places each item: stretch (the default)
 * fills the line, start/center/end shrink an item to its content width
 * (a login form's "Log in" button, a centred logo and name). */
static void layout_flex_column(struct lay *l, unsigned int parent,
			       const struct br_style *pst, int depth,
			       unsigned short link)
{
	unsigned int c;
	int box_left = l->left, box_right = l->right;
	int avail = box_right - box_left;
	int gap = pst->g_rgap, y0 = l->y;
	int n = 0, k = 0, total = 0, lead = 0, extra = 0;
	unsigned char row_align = l->align;

	for (c = doc.nodes[parent].first; c; c = doc.nodes[c].next) {
		struct br_node *nd = &doc.nodes[c];

		if (nd->type == BR_NODE_TEXT && !text_node_blank(nd))
			break;
	}
	if (c || avail < 8 || depth > 48) {
		/* Loose text: block flow, with centred lines standing in
		 * for align-items: center. */
		struct br_style cst = *pst;

		if (pst->align_items == 1) {
			cst.align = BR_ALIGN_CENTER;
			l->align = BR_ALIGN_CENTER;
		}
		layout_children(l, parent, &cst, depth, link);
		return;
	}
	emit_pseudo(l, parent, pst, 1, link);
	flush_line(l);
	y0 = l->y;
	if (l->draw && parent < BR_MAX_NODES && block_h[parent]) {
		int inner = (int)block_h[parent] - pst->border_w[0] -
			    pst->border_w[2] - mp_px(pst, 4, avail) -
			    mp_px(pst, 6, avail) - (y0 - l->parent_top -
			    pst->border_w[0] - mp_px(pst, 4, avail));
		int free_h;

		for (c = doc.nodes[parent].first; c; c = doc.nodes[c].next) {
			struct br_style cs;

			if (doc.nodes[c].type != BR_NODE_ELEM)
				continue;
			br_style_for(&doc, c, pst, &cs);
			if (cs.display == BR_DISPLAY_NONE || cs.pos == 1 ||
			    cs.pos == 2)
				continue;
			total += block_h[c] + mp_px(&cs, 0, avail) +
				 mp_px(&cs, 2, avail);
			n++;
		}
		if (n > 1)
			total += gap * (n - 1);
		free_h = inner - total;
		if (n && free_h > 0) {
			if (pst->justify == 1) {
				lead = free_h / 2;
			} else if (pst->justify == 2) {
				lead = free_h;
			} else if (pst->justify == 3) {
				extra = n > 1 ? free_h / (n - 1) : 0;
			} else if (pst->justify == 4) {
				extra = free_h / n;
				lead = extra / 2;
			} else if (pst->justify == 5) {
				extra = free_h / (n + 1);
				lead = extra;
			}
		}
	}
	l->y = y0 + lead;
	for (c = doc.nodes[parent].first; c; c = doc.nodes[c].next) {
		struct br_node *nd = &doc.nodes[c];
		unsigned short lk = (nd->tag == BR_TAG_A && nd->href_off) ?
				    (unsigned short)c : link;
		struct br_style cs;
		int ai, left = box_left, right = box_right;

		if (nd->type != BR_NODE_ELEM)
			continue;
		br_style_for(&doc, c, pst, &cs);
		if (cs.display == BR_DISPLAY_NONE)
			continue;
		if ((cs.pos == 1 || cs.pos == 2) &&
		    layout_out_of_flow(l, c, &cs, depth, lk))
			continue;
		if (k++)
			l->y += gap + extra;
		ai = cs.align_self ? cs.align_self - 1 : pst->align_items;
		if (ai) {
			int w = flex_clamp_w(&cs, flex_item_width(l, c, &cs,
								  avail),
					     avail);

			if (ai == 1)
				left += (avail - w) / 2;
			else if (ai == 2)
				left += avail - w;
			right = left + w;
			cs.width_kind = 0;
			cs.max_width_kind = 0;
		}
		l->left = l->line_left = l->line_x = l->run_x = left;
		l->right = l->line_right = right;
		l->line_y = l->y;
		l->line_h = 0;
		l->nruns = 0;
		l->space_pending = 0;
		l->align = cs.align;
		{
			int was_flex = l->flex_item;

			l->flex_item = 1;
			layout_block(l, c, &cs, depth + 1, lk);
			l->flex_item = (unsigned char)was_flex;
		}
	}
	l->left = l->line_left = l->line_x = l->run_x = box_left;
	l->right = l->line_right = box_right;
	l->align = row_align;
	l->line_y = l->y;
	l->line_h = 0;
	l->nruns = 0;
	l->space_pending = 0;
	emit_pseudo(l, parent, pst, 2, link);
	/* Column items in a container with a definite height: grow into the
	 * free space, or shrink (flex-shrink) when the natural heights
	 * overflow it.  This is what sizes an app shell's scrollable body
	 * between a fixed header and footer. */
	if (!l->draw && l->cb_h > 0) {
		int total = 0, free_h, i2;
		struct {
			unsigned int node;
			struct br_style cs;
			int nat;        /* outer height: border box + margins */
			int minh;
		} col[64];
		int ncol = 0;

		for (c = doc.nodes[parent].first; c && ncol < 64;
		     c = doc.nodes[c].next) {
			struct br_style cs;

			if (doc.nodes[c].type != BR_NODE_ELEM)
				continue;
			br_style_for(&doc, c, pst, &cs);
			if (cs.display == BR_DISPLAY_NONE || cs.pos == 1 ||
			    cs.pos == 2)
				continue;
			col[ncol].node = c;
			col[ncol].cs = cs;
			col[ncol].nat = block_h[c] + mp_px(&cs, 0, avail) +
					mp_px(&cs, 2, avail);
			col[ncol].minh = cs.min_height_kind == 1 ?
					 (int)cs.min_height : 0;
			if (col[ncol].minh < 0)
				col[ncol].minh = 0;
			total += col[ncol].nat;
			ncol++;
		}
		if (ncol > 1)
			total += gap * (ncol - 1);
		free_h = l->cb_h - total;
		if (free_h > 0) {
			int gsum = 0;

			for (i2 = 0; i2 < ncol; i2++)
				if (!col[i2].cs.height_kind &&
				    col[i2].cs.flex_grow)
					gsum += col[i2].cs.flex_grow;
			if (gsum) {
				for (i2 = 0; i2 < ncol; i2++) {
					int share;

					if (col[i2].cs.height_kind ||
					    !col[i2].cs.flex_grow)
						continue;
					share = free_h * col[i2].cs.flex_grow /
						gsum;
					flex_set_stretch(col[i2].node,
						&col[i2].cs,
						block_h[col[i2].node] + share +
						mp_px(&col[i2].cs, 0, avail) +
						mp_px(&col[i2].cs, 2, avail),
						avail);
					block_h[col[i2].node] =
						flex_stretch_h[col[i2].node];
				}
			}
		} else if (free_h < 0) {
			int excess = -free_h, weight = 0;

			/* Flex items have min-height:auto, so a plain block
			 * cannot shrink below its content (only explicit
			 * min-height or a clipped/scrolling item can). */
			for (i2 = 0; i2 < ncol; i2++) {
				struct br_style *cs2 = &col[i2].cs;

				if (col[i2].cs.flex_shrink &&
				    (cs2->min_height_kind ||
				     cs2->overflow_hidden ||
				     cs2->overflow_scroll) &&
				    col[i2].nat >
				    col[i2].minh + (int)mp_px(cs2, 0, avail) +
				    (int)mp_px(cs2, 2, avail))
					weight += col[i2].nat;
			}
			if (weight) {
				for (i2 = 0; i2 < ncol && excess > 0; i2++) {
					struct br_style *cs = &col[i2].cs;
					int mtb = mp_px(cs, 0, avail) +
						  mp_px(cs, 2, avail);
					int floor = col[i2].minh + mtb;
					int nat = col[i2].nat, d, target;

					if (!cs->flex_shrink ||
					    !(cs->min_height_kind ||
					      cs->overflow_hidden ||
					      cs->overflow_scroll) ||
					    nat <= floor)
						continue;
					d = (int)((long)excess * nat / weight);
					if (d < 1)
						d = 1;
					target = nat - d;
					if (target < floor)
						target = floor;
					flex_set_stretch(col[i2].node, cs,
						target, avail);
					block_h[col[i2].node] =
						flex_stretch_h[col[i2].node];
					excess -= nat - target;
				}
			}
		}
	}
}

/* ---- CSS grid ----
 *
 * The general grid: grid-template-columns/rows track lists (px, %, em/rem,
 * vw, fr, auto, min/max-content, minmax(), fit-content(), repeat(N, ...) and
 * repeat(auto-fill|auto-fit, ...)), grid-template-areas, and item placement
 * by line numbers (negative from the end), spans, area names or the
 * row-major auto-placement cursor.  Columns are sized from the tracks
 * (auto ones from their items' max-content width, then stretched or shrunk
 * to the container); rows are laid out in order, each as tall as its
 * tallest item, and a spanning item grows its last row.  In the measure
 * pass every stretchable item records its area height (flex_stretch_h), so
 * the draw pass fills backgrounds to the row like a browser. */
#define GRID_MAXC  24
#define GRID_MAXR  96
#define GRID_ITEMS 256

struct gtrack {
	unsigned char kind;     /* 0 fixed, 1 fr, 2 auto */
	int base;               /* px (fixed, or the minimum of minmax) */
	int fr;                 /* fr * 100 */
	int maxpx;              /* minmax(a, <px>) ceiling, 0 none */
};

/* Named grid lines from [name ...] in a track list. */
#define GRID_LNAMES 48
struct glines {
	int n;
	char name[GRID_LNAMES][32];
	int line[GRID_LNAMES];
};

struct gitem {
	unsigned int node;
	int r0, r1, c0, c1;     /* lines, 0-based, end exclusive; -1 auto */
	int h;
	struct br_style cs;
};

static const char *g_skip_ws(const char *s)
{
	while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r')
		s++;
	return s;
}

/* One length/size token.  Returns its kind (0 px, 1 fr, 2 auto) and sets
 * *v (px, or fr * 100); -1 when the token is not a size. */
static int g_size(const char **pp, int avail, int fpx, int *v)
{
	const char *s = g_skip_ws(*pp);
	int whole = 0, frac = 0, scale = 1, any = 0, neg = 0, r;

	*v = 0;
	if (!strncmp(s, "auto", 4) || !strncmp(s, "min-content", 11) ||
	    !strncmp(s, "max-content", 11)) {
		while (*s && *s != ' ' && *s != ',' && *s != ')')
			s++;
		*pp = s;
		return 2;
	}
	if (*s == '-') {
		neg = 1;
		s++;
	}
	while (*s >= '0' && *s <= '9') {
		whole = whole * 10 + (*s++ - '0');
		any = 1;
	}
	if (*s == '.') {
		s++;
		while (*s >= '0' && *s <= '9') {
			if (scale < 1000) {
				frac = frac * 10 + (*s - '0');
				scale *= 10;
			}
			s++;
			any = 1;
		}
	}
	if (!any)
		return -1;
	if (!strncmp(s, "fr", 2)) {
		*v = whole * 100 + frac * 100 / scale;
		*pp = s + 2;
		return 1;
	}
	if (*s == '%') {
		r = (whole * 100 + frac * 100 / scale) * avail / 10000;
		s++;
	} else if (!strncmp(s, "rem", 3)) {
		r = whole * 16 + frac * 16 / scale;
		s += 3;
	} else if (!strncmp(s, "em", 2)) {
		r = whole * fpx + frac * fpx / scale;
		s += 2;
	} else if (!strncmp(s, "vw", 2)) {
		r = (whole * 100 + frac * 100 / scale) * page_rect.w / 10000;
		s += 2;
	} else if (!strncmp(s, "ch", 2)) {
		r = (whole * fpx + frac * fpx / scale) / 2;
		s += 2;
	} else {
		r = whole;
		if (!strncmp(s, "px", 2))
			s += 2;
	}
	*v = neg ? -r : r;
	*pp = s;
	return 0;
}

/* The closing ')' of a function whose '(' was just consumed. */
static const char *g_close(const char *s)
{
	int depth = 1;

	while (*s && depth) {
		if (*s == '(')
			depth++;
		else if (*s == ')')
			depth--;
		if (depth)
			s++;
	}
	return s;
}

/* Parse a track list into t[]; repeat(auto-fill/auto-fit) expands to as
 * many tracks as fit (auto-fit: no more than there are items). */
static int g_tracks(const char *s, int avail, int gap, int fpx, int nitems,
		    struct gtrack *t, int max, struct glines *ln)
{
	int n = 0, guard = 0;

	while (*s && n < max && guard++ < 256) {
		s = g_skip_ws(s);
		if (!*s)
			break;
		if (*s == '[') {            /* line names, before track n */
			s++;
			for (;;) {
				char nm[32];
				int k = 0;

				s = g_skip_ws(s);
				if (!*s || *s == ']')
					break;
				while (*s && *s != ']' && *s != ' ' &&
				       *s != '\t' && *s != '\n') {
					if (k < 31)
						nm[k++] = *s;
					s++;
				}
				nm[k] = '\0';
				if (ln && ln->n < GRID_LNAMES && k) {
					memcpy(ln->name[ln->n], nm, (size_t)k + 1);
					ln->line[ln->n++] = n;
				}
			}
			if (*s)
				s++;
			continue;
		}
		if (!strncmp(s, "repeat(", 7)) {
			const char *a = g_skip_ws(s + 7), *end = g_close(s + 7);
			struct gtrack rt[GRID_MAXC];
			char body[256];
			int cnt = 0, auto_fit = 0, auto_fill = 0, nr, k, len;

			if (!strncmp(a, "auto-fit", 8)) {
				auto_fit = 1;
				a += 8;
			} else if (!strncmp(a, "auto-fill", 9)) {
				auto_fill = 1;
				a += 9;
			} else {
				while (*a >= '0' && *a <= '9')
					cnt = cnt * 10 + (*a++ - '0');
			}
			a = g_skip_ws(a);
			if (*a == ',')
				a++;
			len = (int)(end - a);
			if (len < 0)
				len = 0;
			if (len >= (int)sizeof(body))
				len = sizeof(body) - 1;
			memcpy(body, a, (size_t)len);
			body[len] = '\0';
			nr = g_tracks(body, avail, gap, fpx, nitems, rt,
				      GRID_MAXC, 0);
			if (nr <= 0) {
				s = *end ? end + 1 : end;
				continue;
			}
			if (auto_fit || auto_fill) {
				int sum = 0;

				for (k = 0; k < nr; k++)
					sum += (rt[k].base > 0 ? rt[k].base :
						(rt[k].maxpx ? rt[k].maxpx : 80)) +
					       gap;
				cnt = sum > 0 ? (avail + gap) / sum : 1;
				if (cnt < 1)
					cnt = 1;
				if (auto_fit && nitems > 0 &&
				    cnt * nr > nitems)
					cnt = (nitems + nr - 1) / nr;
			}
			if (cnt > GRID_MAXC)
				cnt = GRID_MAXC;
			for (; cnt > 0 && n < max; cnt--)
				for (k = 0; k < nr && n < max; k++)
					t[n++] = rt[k];
			s = *end ? end + 1 : end;
			continue;
		}
		if (!strncmp(s, "minmax(", 7)) {
			const char *a = s + 7, *end = g_close(s + 7);
			int v1, v2, k1, k2;

			k1 = g_size(&a, avail, fpx, &v1);
			a = g_skip_ws(a);
			if (*a == ',')
				a++;
			k2 = g_size(&a, avail, fpx, &v2);
			t[n].kind = k2 == 1 ? 1 : (k2 == 0 ? 0 : 2);
			t[n].base = k1 == 0 ? v1 : 0;
			t[n].fr = k2 == 1 ? v2 : 0;
			t[n].maxpx = k2 == 0 ? v2 : 0;
			if (k2 == 0 && k1 == 0) {
				/* minmax(px, px): grows from base to max */
				t[n].kind = 2;
			}
			n++;
			s = *end ? end + 1 : end;
			continue;
		}
		if (!strncmp(s, "fit-content(", 12)) {
			const char *a = s + 12, *end = g_close(s + 12);
			int v;

			t[n].kind = 2;
			t[n].base = 0;
			t[n].fr = 0;
			t[n].maxpx = g_size(&a, avail, fpx, &v) == 0 ? v : 0;
			n++;
			s = *end ? end + 1 : end;
			continue;
		}
		{
			int v, k = g_size(&s, avail, fpx, &v);

			if (k < 0) {
				/* unknown token (calc(), a name): skip it */
				while (*s && *s != ' ')
					s++;
				continue;
			}
			t[n].kind = (unsigned char)k;
			t[n].base = k == 0 ? v : 0;
			t[n].fr = k == 1 ? v : 0;
			t[n].maxpx = 0;
			n++;
		}
	}
	return n;
}

/* grid-template-areas: names[r][c] (one byte id per distinct name, 0 for
 * '.'); name text in pool.  Returns rows, sets *ncols. */
static int g_areas(const char *s, unsigned char names[][GRID_MAXC],
		   int *ncols, char pool[][32], int *npool)
{
	int rows = 0;

	*ncols = 0;
	*npool = 0;
	while (*s && rows < GRID_MAXR) {
		int c = 0;

		while (*s && *s != '"' && *s != '\'')
			s++;
		if (!*s)
			break;
		s++;
		while (*s && *s != '"' && *s != '\'') {
			char nm[32];
			int k = 0, id = 0, p;

			s = g_skip_ws(s);
			if (!*s || *s == '"' || *s == '\'')
				break;
			while (*s && *s != ' ' && *s != '\t' && *s != '"' &&
			       *s != '\'') {
				if (k < 31)
					nm[k++] = *s;
				s++;
			}
			nm[k] = '\0';
			if (c >= GRID_MAXC)
				continue;
			if (nm[0] != '.') {
				for (p = 0; p < *npool; p++)
					if (!strcmp(pool[p], nm))
						break;
				if (p == *npool && *npool < 63) {
					memcpy(pool[p], nm, (size_t)k + 1);
					(*npool)++;
				}
				id = p < 63 ? p + 1 : 0;
			}
			names[rows][c++] = (unsigned char)id;
		}
		if (*s)
			s++;
		if (c > *ncols)
			*ncols = c;
		for (; c < GRID_MAXC; c++)
			names[rows][c] = 0;
		rows++;
	}
	return rows;
}

/* Bounding box of area `id` (1-based); 0 when absent. */
static int g_area_box(unsigned char names[][GRID_MAXC], int rows, int cols,
		      int id, int *r0, int *r1, int *c0, int *c1)
{
	int r, c, found = 0;

	for (r = 0; r < rows; r++)
		for (c = 0; c < cols; c++)
			if (names[r][c] == id) {
				if (!found) {
					*r0 = r;
					*r1 = r + 1;
					*c0 = c;
					*c1 = c + 1;
					found = 1;
				} else {
					if (r < *r0) *r0 = r;
					if (r + 1 > *r1) *r1 = r + 1;
					if (c < *c0) *c0 = c;
					if (c + 1 > *c1) *c1 = c + 1;
				}
			}
	return found;
}

/* One placement half: "<line>", "span N", "<area name>" or "auto".
 * Line numbers become 0-based; a negative line counts from the end
 * (nlines = explicit tracks + 1).  *span gets a span, else 0. */
static int g_named_line(const struct glines *ln, const char *tok,
			const char *suffix)
{
	char full[48];
	int i;

	if (!ln)
		return -1;
	snprintf(full, sizeof(full), "%s%s", tok, suffix);
	for (i = 0; i < ln->n; i++)
		if (!strcmp(ln->name[i], full))
			return ln->line[i];
	return -1;
}

static const struct glines *g_cur_lines;    /* this axis' named lines */
static struct glines clines, rlines;

static int g_line(const char *s, int len, int nlines, int *span,
		  char pool[][32], int npool, unsigned char names[][GRID_MAXC],
		  int arows, int acols, int is_col, int is_end)
{
	char tok[40];
	int k = 0, v = 0, neg = 0;

	*span = 0;
	while (len > 0 && (*s == ' ' || *s == '\t')) {
		s++;
		len--;
	}
	while (len > 0 && (s[len - 1] == ' ' || s[len - 1] == '\t'))
		len--;
	if (len <= 0 || (len == 4 && !strncmp(s, "auto", 4)))
		return -1;
	if (len > 5 && !strncmp(s, "span ", 5)) {
		s += 5;
		len -= 5;
		while (len > 0 && *s == ' ') {
			s++;
			len--;
		}
		while (len > 0 && *s >= '0' && *s <= '9') {
			v = v * 10 + (*s++ - '0');
			len--;
		}
		*span = v > 0 ? v : 1;
		return -1;
	}
	if (*s == '-' && len > 1 && s[1] >= '0' && s[1] <= '9') {
		neg = 1;
		s++;
		len--;
	}
	if (*s >= '0' && *s <= '9') {
		while (len > 0 && *s >= '0' && *s <= '9') {
			v = v * 10 + (*s++ - '0');
			len--;
		}
		if (v == 0)
			return -1;
		if (neg)
			return nlines - v >= 0 ? nlines - v : 0;
		return v - 1;
	}
	/* an area name: its start (or end) line on this axis */
	while (len > 0 && k < 39) {
		tok[k++] = *s++;
		len--;
	}
	tok[k] = '\0';
	{
		int p, r0, r1, c0, c1;

		for (p = 0; p < npool; p++)
			if (!strcmp(pool[p], tok) &&
			    g_area_box(names, arows, acols, p + 1, &r0, &r1,
				       &c0, &c1))
				return is_col ? (is_end ? c1 : c0) :
						(is_end ? r1 : r0);
	}
	/* a named line, or the implicit area of <name>-start/<name>-end */
	{
		int v2 = g_named_line(g_cur_lines, tok, "");

		if (v2 < 0)
			v2 = g_named_line(g_cur_lines, tok,
					  is_end ? "-end" : "-start");
		return v2;
	}
}

/* "a / b" placement on one axis: sets a0/a1 (or -1) and the span. */
static void g_axis(const char *s, int nlines, int *a0, int *a1, int *span,
		   char pool[][32], int npool, unsigned char names[][GRID_MAXC],
		   int arows, int acols, int is_col)
{
	const char *slash = strchr(s, '/');
	int sp0 = 0, sp1 = 0, len0 = slash ? (int)(slash - s) : (int)strlen(s);

	g_cur_lines = is_col ? &clines : &rlines;

	*a0 = g_line(s, len0, nlines, &sp0, pool, npool, names, arows, acols,
		     is_col, 0);
	*a1 = slash ? g_line(slash + 1, (int)strlen(slash + 1), nlines, &sp1,
			     pool, npool, names, arows, acols, is_col, 1) : -1;
	if (!slash && *a0 >= 0) {
		/* a bare area name covers the area on this axis */
		int p, r0, r1, c0, c1;
		char tok[40];
		int k = 0;
		const char *q = g_skip_ws(s);

		while (*q && *q != ' ' && k < 39)
			tok[k++] = *q++;
		tok[k] = '\0';
		for (p = 0; p < npool; p++)
			if (!strcmp(pool[p], tok) &&
			    g_area_box(names, arows, acols, p + 1, &r0, &r1,
				       &c0, &c1)) {
				*a1 = is_col ? c1 : r1;
				break;
			}
		if (p == npool) {
			int e = g_named_line(g_cur_lines, tok, "-end");

			if (e > *a0)
				*a1 = e;
		}
	}
	*span = sp0 ? sp0 : sp1;
	if (*a0 >= 0 && *a1 >= 0 && *a1 < *a0) {
		int t = *a0;

		*a0 = *a1;
		*a1 = t;
	}
	if (*a0 >= 0 && *a1 >= 0 && *a1 == *a0)
		*a1 = *a0 + 1;
	if (*a0 < 0 && *a1 >= 0) {
		*a0 = *a1 - (*span ? *span : 1);
		if (*a0 < 0)
			*a0 = 0;
	}
	if (*a0 >= 0 && *a1 < 0)
		*a1 = *a0 + (*span ? *span : 1);
}

static int g_free(unsigned char occ[][GRID_MAXC], int r0, int r1, int c0,
		  int c1)
{
	int r, c;

	for (r = r0; r < r1; r++)
		for (c = c0; c < c1; c++)
			if (occ[r][c])
				return 0;
	return 1;
}

static void g_mark(unsigned char occ[][GRID_MAXC], int r0, int r1, int c0,
		   int c1)
{
	int r, c;

	for (r = r0; r < r1; r++)
		for (c = c0; c < c1; c++)
			occ[r][c] = 1;
}

static void lay_reset_line(struct lay *l)
{
	l->line_left = l->line_x = l->left;
	l->run_x = l->left;
	l->line_y = l->y;
	l->line_h = 0;
	l->nruns = 0;
	l->space_pending = 0;
}

/* A grid's working state.  One block per nesting level: a grid item that
 * is itself a grid (BBC's 24-column card inside a 24-column section, with
 * a one-column text grid inside that) used to share one static set, so the
 * inner grid overwrote its parent's items and the parent then laid out the
 * inner grid's first item in its own row.  The blocks come from the page
 * heap on first use (`grid_states`, dropped with it). */
#define GRID_NEST 8
struct grid_state {
	struct gitem items[GRID_ITEMS];
	unsigned char names[GRID_MAXR][GRID_MAXC];
	unsigned char occ[GRID_MAXR][GRID_MAXC];
	char pool[63][32];
};

static void layout_grid_body(struct lay *l, unsigned int parent,
			     const struct br_style *pst, int depth,
			     unsigned short link, struct grid_state *gs);

static void layout_grid(struct lay *l, unsigned int parent,
			const struct br_style *pst, int depth,
			unsigned short link)
{
	struct grid_state *gs;

	if (grid_level >= GRID_NEST) {
		layout_children(l, parent, pst, depth, link);
		return;
	}
	gs = grid_states[grid_level];
	if (!gs) {
		gs = (struct grid_state *)malloc(sizeof(*gs));
		if (!gs) {
			layout_children(l, parent, pst, depth, link);
			return;
		}
		grid_states[grid_level] = gs;
	}
	grid_level++;
	layout_grid_body(l, parent, pst, depth, link, gs);
	grid_level--;
}

static void layout_grid_body(struct lay *l, unsigned int parent,
			     const struct br_style *pst, int depth,
			     unsigned short link, struct grid_state *gs)
{
	struct gitem *items = gs->items;
	unsigned char (*names)[GRID_MAXC] = gs->names;
	unsigned char (*occ)[GRID_MAXC] = gs->occ;
	char (*pool)[32] = gs->pool;
	struct gtrack cols[GRID_MAXC], rows[GRID_MAXR];
	int colw[GRID_MAXC], colx[GRID_MAXC + 1];
	int rowh[GRID_MAXR], rowy[GRID_MAXR + 1];
	int box_left = l->left, box_right = l->right;
	int avail = box_right - box_left;
	int cgap = pst->grid_gap, rgap = pst->g_rgap;
	int fpx = pst->font_px ? pst->font_px : 16;
	int nitems = 0, ncols, nrows_t, arows = 0, acols = 0, npool = 0;
	int nrows = 0, i, r, c, y0 = l->y;
	int cur_r = 0, cur_c = 0;
	unsigned int n;
	int saved_base;

	if (depth > 48 || avail < 16) {
		layout_children(l, parent, pst, depth, link);
		return;
	}
	/* Text directly in the grid would be an anonymous item: use flow. */
	for (n = doc.nodes[parent].first; n; n = doc.nodes[n].next)
		if (doc.nodes[n].type == BR_NODE_TEXT &&
		    !text_node_blank(&doc.nodes[n])) {
			layout_children(l, parent, pst, depth, link);
			return;
		}
	/* Collect the in-flow items. */
	for (n = doc.nodes[parent].first; n && nitems < GRID_ITEMS;
	     n = doc.nodes[n].next) {
		struct gitem *it = &items[nitems];
		unsigned short lk = link;

		if (doc.nodes[n].type != BR_NODE_ELEM)
			continue;
		br_style_for(&doc, n, pst, &it->cs);
		if (it->cs.display == BR_DISPLAY_NONE)
			continue;
		if (doc.nodes[n].tag == BR_TAG_A && doc.nodes[n].href_off)
			lk = (unsigned short)n;
		l->y = y0;
		lay_reset_line(l);
		if (layout_out_of_flow(l, n, &it->cs, depth, lk))
			continue;
		it->node = n;
		nitems++;
	}
	l->y = y0;
	lay_reset_line(l);
	if (!nitems)
		return;

	if (pst->g_areas)
		arows = g_areas(br_rawv(&doc, pst->g_areas), names, &acols,
				pool, &npool);
	clines.n = rlines.n = 0;
	ncols = pst->g_cols ? g_tracks(br_rawv(&doc, pst->g_cols), avail, cgap,
				       fpx, nitems, cols, GRID_MAXC, &clines) :
			      0;
	for (; ncols < acols; ncols++) {
		cols[ncols].kind = 1;   /* area columns without tracks */
		cols[ncols].base = 0;
		cols[ncols].fr = 100;
		cols[ncols].maxpx = 0;
	}
	nrows_t = pst->g_rows ? g_tracks(br_rawv(&doc, pst->g_rows), avail,
					 rgap, fpx, 0, rows, GRID_MAXR,
					 &rlines) : 0;
	/* grid-auto-flow: column without a column template (Tailwind's
	 * `grid-flow-col auto-cols-fr`: heise's teaser rows): every item gets
	 * an implicit column of its own in one row.  The implicit columns are
	 * equal shares (auto-cols-fr; grid-auto-columns is not parsed). */
	if (pst->g_flow_col && !ncols && nrows_t <= 1) {
		for (ncols = 0; ncols < nitems && ncols < GRID_MAXC; ncols++) {
			cols[ncols].kind = 1;
			cols[ncols].base = 0;
			cols[ncols].fr = 100;
			cols[ncols].maxpx = 0;
		}
	}
	if (ncols < 1) {
		ncols = 1;
		cols[0].kind = 1;
		cols[0].base = 0;
		cols[0].fr = 100;
		cols[0].maxpx = 0;
	}

	/* Placement. */
	memset(occ, 0, sizeof(gs->occ));
	for (i = 0; i < nitems; i++) {
		struct gitem *it = &items[i];
		const char *ga = br_rawv(&doc, it->cs.g_area);
		int span_c = 0, span_r = 0;

		it->r0 = it->r1 = it->c0 = it->c1 = -1;
		if (ga[0]) {
			/* grid-area: <name> | r0 / c0 / r1 / c1 */
			if (!strchr(ga, '/')) {
				g_axis(ga, ncols + 1, &it->c0, &it->c1, &span_c,
				       pool, npool, names, arows, acols, 1);
				g_axis(ga, (arows > nrows_t ? arows : nrows_t) + 1,
				       &it->r0, &it->r1, &span_r, pool, npool,
				       names, arows, acols, 0);
			} else {
				char part[4][40];
				int np = 0, k = 0;
				const char *q = ga;

				memset(part, 0, sizeof(part));
				for (; *q && np < 4; q++) {
					if (*q == '/') {
						np++;
						k = 0;
						continue;
					}
					if (k < 39)
						part[np][k++] = *q;
				}
				{
					char rs[84], cs2[84];

					snprintf(rs, sizeof(rs), "%s/%s",
						 part[0], part[2]);
					snprintf(cs2, sizeof(cs2), "%s/%s",
						 part[1], part[3][0] ?
						 part[3] : " auto");
					g_axis(rs, nrows_t + 1, &it->r0, &it->r1,
					       &span_r, pool, npool, names,
					       arows, acols, 0);
					g_axis(cs2, ncols + 1, &it->c0, &it->c1,
					       &span_c, pool, npool, names,
					       arows, acols, 1);
				}
			}
		}
		if (it->c0 < 0 && it->cs.g_col)
			g_axis(br_rawv(&doc, it->cs.g_col), ncols + 1, &it->c0,
			       &it->c1, &span_c, pool, npool, names, arows,
			       acols, 1);
		if (it->r0 < 0 && it->cs.g_row)
			g_axis(br_rawv(&doc, it->cs.g_row),
			       (arows > nrows_t ? arows : nrows_t) + 1,
			       &it->r0, &it->r1, &span_r, pool, npool, names,
			       arows, acols, 0);
		/* Implicit columns for lines past the template. */
		if (it->c1 > ncols) {
			while (ncols < it->c1 && ncols < GRID_MAXC) {
				cols[ncols].kind = 2;
				cols[ncols].base = 0;
				cols[ncols].fr = 0;
				cols[ncols].maxpx = 0;
				ncols++;
			}
			if (it->c1 > ncols) {
				it->c1 = ncols;
				if (it->c0 >= it->c1)
					it->c0 = it->c1 - 1;
			}
		}
		if (it->c0 < 0) {
			it->c1 = span_c > 0 ? span_c : 1;  /* width for now */
			if (it->c1 > ncols)
				it->c1 = ncols;
			it->c0 = -1 - it->c1;               /* auto marker */
		}
		if (it->r0 < 0) {
			it->r1 = span_r > 0 ? span_r : 1;
			it->r0 = -1 - it->r1;
		}
		if (it->r0 >= GRID_MAXR) {
			it->r0 = GRID_MAXR - 1;
			it->r1 = GRID_MAXR;
		}
		if (it->r1 > GRID_MAXR)
			it->r1 = GRID_MAXR;
		if (it->c0 >= 0 && it->r0 >= 0)
			g_mark(occ, it->r0, it->r1, it->c0, it->c1);
	}
	/* Auto-placement: fixed-row items first take the first free column,
	 * then fixed-column and fully automatic items walk the cursor. */
	for (i = 0; i < nitems; i++) {
		struct gitem *it = &items[i];

		if (it->r0 >= 0 && it->c0 < 0) {
			int w = -1 - it->c0;

			for (c = 0; c + w <= ncols; c++)
				if (g_free(occ, it->r0, it->r1, c, c + w))
					break;
			if (c + w > ncols)
				c = 0;
			it->c0 = c;
			it->c1 = c + w;
			g_mark(occ, it->r0, it->r1, it->c0, it->c1);
		}
	}
	for (i = 0; i < nitems; i++) {
		struct gitem *it = &items[i];
		int h, w;

		if (it->r0 >= 0)
			continue;
		h = -1 - it->r0;
		if (it->c0 >= 0) {
			w = it->c1 - it->c0;
			for (r = 0; r + h <= GRID_MAXR; r++)
				if (g_free(occ, r, r + h, it->c0, it->c1))
					break;
			if (r + h > GRID_MAXR)
				r = GRID_MAXR - h;
		} else {
			w = -1 - it->c0;
			for (;;) {
				if (cur_c + w > ncols) {
					cur_c = 0;
					cur_r++;
				}
				if (cur_r + h > GRID_MAXR) {
					cur_r = GRID_MAXR - h;
					break;
				}
				if (g_free(occ, cur_r, cur_r + h, cur_c,
					   cur_c + w))
					break;
				cur_c++;
			}
			r = cur_r;
			it->c0 = cur_c;
			it->c1 = cur_c + w;
			cur_c += w;
		}
		it->r0 = r;
		it->r1 = r + h;
		g_mark(occ, it->r0, it->r1, it->c0, it->c1);
	}
	for (i = 0; i < nitems; i++)
		if (items[i].r1 > nrows)
			nrows = items[i].r1;
	if (nrows > GRID_MAXR)
		nrows = GRID_MAXR;

	/* Column widths. */
	{
		int total_gap = cgap * (ncols - 1), used = 0, frsum = 0,
		    free_px, nauto = 0;
		int want[GRID_MAXC], minw[GRID_MAXC];

		for (c = 0; c < ncols; c++) {
			want[c] = cols[c].kind == 0 ? cols[c].base : 0;
			minw[c] = cols[c].base;
		}
		saved_base = iw_min;
		for (i = 0; i < nitems; i++) {
			struct gitem *it = &items[i];
			int deco, w, wm;

			if (it->c1 - it->c0 != 1 || cols[it->c0].kind != 2)
				continue;
			deco = mp_px(&it->cs, 7, avail) + mp_px(&it->cs, 5, avail) +
			       mp_px(&it->cs, 3, avail) + mp_px(&it->cs, 1, avail) +
			       it->cs.border_w[1] + it->cs.border_w[3];
			if (it->cs.width_kind == 1)
				w = it->cs.width + deco;
			else
				w = intrinsic_width(l->ui, it->node, &it->cs, 0,
						    avail) + deco;
			iw_min = 1;
			wm = intrinsic_width(l->ui, it->node, &it->cs, 0,
					     avail) + deco;
			iw_min = 0;
			if (wm > w)
				wm = w;
			if (w > want[it->c0])
				want[it->c0] = w;
			if (wm > minw[it->c0])
				minw[it->c0] = wm;
		}
		iw_min = saved_base;
		for (c = 0; c < ncols; c++) {
			if (cols[c].kind == 2) {
				if (cols[c].maxpx && want[c] > cols[c].maxpx)
					want[c] = cols[c].maxpx;
				if (want[c] < cols[c].base)
					want[c] = cols[c].base;
				nauto++;
			}
			if (cols[c].kind == 1) {
				frsum += cols[c].fr;
				want[c] = cols[c].base;
			}
			used += want[c];
		}
		free_px = avail - total_gap - used;
		if (frsum > 0 && free_px > 0) {
			/* fr tracks share the free space; a share below the
			 * track's minimum keeps the minimum. */
			int fr_space = free_px;

			for (c = 0; c < ncols; c++)
				if (cols[c].kind == 1)
					fr_space += want[c];
			for (c = 0; c < ncols; c++)
				if (cols[c].kind == 1) {
					int w = fr_space * cols[c].fr / frsum;

					if (w < cols[c].base)
						w = cols[c].base;
					want[c] = w;
				}
		} else if (free_px > 0 && nauto > 0) {
			/* justify-content: normal stretches auto tracks */
			for (c = 0; c < ncols; c++)
				if (cols[c].kind == 2) {
					int add = free_px / nauto;

					if (cols[c].maxpx &&
					    want[c] + add > cols[c].maxpx)
						add = cols[c].maxpx - want[c];
					if (add > 0)
						want[c] += add;
				}
		} else if (free_px < 0) {
			/* too wide: shrink the auto tracks toward their
			 * min-content widths */
			int over = -free_px, slack = 0;

			for (c = 0; c < ncols; c++)
				if (cols[c].kind == 2 && want[c] > minw[c])
					slack += want[c] - minw[c];
			for (c = 0; c < ncols && slack > 0; c++)
				if (cols[c].kind == 2 && want[c] > minw[c]) {
					int cut = (want[c] - minw[c]) *
						  (over < slack ? over : slack) /
						  slack;

					want[c] -= cut;
				}
		}
		colx[0] = box_left;
		for (c = 0; c < ncols; c++) {
			colw[c] = want[c] > 0 ? want[c] : 0;
			colx[c + 1] = colx[c] + colw[c] + cgap;
		}
	}

	/* Rows, in order. */
	{
		int y = y0;

		for (r = 0; r < nrows; r++) {
			int fixed = r < nrows_t && rows[r].kind == 0 ?
				    rows[r].base : 0;

			rowh[r] = fixed > 0 ? fixed : 0;
		}
		for (r = 0; r < nrows; r++) {
			rowy[r] = y;
			/* Draw pass: the row height from the measured items,
			 * so center/end alignment knows it up front. */
			if (l->draw)
				for (i = 0; i < nitems; i++) {
					struct gitem *it = &items[i];
					int hh;

					if (it->r0 != r || it->r1 - it->r0 != 1 ||
					    it->node >= BR_MAX_NODES)
						continue;
					hh = block_h[it->node] +
					     mp_px(&it->cs, 0, avail) +
					     mp_px(&it->cs, 2, avail);
					if (hh > rowh[r])
						rowh[r] = hh;
				}
			for (i = 0; i < nitems; i++) {
				struct gitem *it = &items[i];
				struct br_style cs;
				unsigned short lk = link;
				int x0, x1, off = 0;

				if (it->r0 != r)
					continue;
				cs = it->cs;
				x0 = colx[it->c0];
				x1 = colx[it->c1] - cgap;
				if (x1 < x0 + 8)
					x1 = x0 + 8;
				if (doc.nodes[it->node].tag == BR_TAG_A &&
				    doc.nodes[it->node].href_off)
					lk = (unsigned short)it->node;
				/* align-self/align-items center or end, from
				 * the measured height */
				if (l->draw && it->node < BR_MAX_NODES &&
				    it->r1 - it->r0 == 1 &&
				    flex_stretch_h[it->node] == 0) {
					int a = cs.align_self ? cs.align_self - 1 :
						pst->align_items;
					int ih = block_h[it->node] +
						 mp_px(&cs, 0, avail) +
						 mp_px(&cs, 2, avail);

					if (a == 1)
						off = (rowh[r] - ih) / 2;
					else if (a == 2)
						off = rowh[r] - ih;
					if (off < 0)
						off = 0;
				}
				/* The measure pass sizes the row from the
				 * item's content: a stretch height left by the
				 * previous pass would otherwise measure as the
				 * content and keep the row at that height for
				 * good (BBC's card text column: the headline
				 * row stayed as tall as the whole card). */
				if (!l->draw && it->node < BR_MAX_NODES)
					flex_stretch_h[it->node] = 0;
				l->left = x0;
				l->right = x1;
				l->y = y + off;
				lay_reset_line(l);
				l->align = cs.align;
				{
					int was_flex = l->flex_item;

					l->flex_item = 1;
					layout_block(l, it->node, &cs,
						     depth + 1, lk);
					l->flex_item =
						(unsigned char)was_flex;
				}
				it->h = l->y - y - off;
				if (it->r1 - it->r0 == 1 && it->h > rowh[r])
					rowh[r] = it->h;
			}
			/* A spanning item ending here grows this row. */
			for (i = 0; i < nitems; i++) {
				struct gitem *it = &items[i];
				int k, have = 0;

				if (it->r1 - 1 != r || it->r1 - it->r0 < 2)
					continue;
				for (k = it->r0; k < r; k++)
					have += rowh[k] + rgap;
				if (it->h - have > rowh[r])
					rowh[r] = it->h - have;
			}
			y += rowh[r] + (r + 1 < nrows ? rgap : 0);
		}
		rowy[nrows] = y;
		/* Measure pass: stretch items to their area (align stretch,
		 * no own height). */
		if (!l->draw)
			for (i = 0; i < nitems; i++) {
				struct gitem *it = &items[i];
				int a = it->cs.align_self ? it->cs.align_self - 1 :
					pst->align_items;
				int area = rowy[it->r1] - rowy[it->r0] -
					   (it->r1 < nrows ? rgap : 0);

				if (it->node >= BR_MAX_NODES)
					continue;
				if (a == 0 && !it->cs.height_kind)
					flex_set_stretch(it->node, &it->cs, area,
							 avail);
				else
					flex_stretch_h[it->node] = 0;
			}
		l->left = box_left;
		l->right = box_right;
		l->y = y;
		lay_reset_line(l);
	}
}

/* Iterate a table's rows through its optional thead/tbody/tfoot sections:
 * Pankow's tables put every <tr> inside <thead>/<tbody>, and measuring only
 * direct <tr> children gave each section (and each row) its own widths. */
struct table_row_iter {
	unsigned int outer, sec;
	int in_sec;
};

static void table_row_iter_init(struct table_row_iter *it, unsigned int table)
{
	it->outer = doc.nodes[table].first;
	it->sec = 0;
	it->in_sec = 0;
}

static unsigned int table_row_iter_next(struct table_row_iter *it)
{
	for (;;) {
		unsigned int n;

		if (it->in_sec) {
			n = it->sec;
			if (n) {
				it->sec = doc.nodes[n].next;
				if (doc.nodes[n].type == BR_NODE_ELEM &&
				    doc.nodes[n].tag == BR_TAG_TR)
					return n;
				continue;
			}
			it->in_sec = 0;
		}
		n = it->outer;
		if (!n)
			return 0;
		it->outer = doc.nodes[n].next;
		if (doc.nodes[n].type != BR_NODE_ELEM)
			continue;
		if (doc.nodes[n].tag == BR_TAG_TR)
			return n;
		if (doc.nodes[n].tag == BR_TAG_THEAD ||
		    doc.nodes[n].tag == BR_TAG_TBODY ||
		    doc.nodes[n].tag == BR_TAG_TFOOT) {
			it->in_sec = 1;
			it->sec = doc.nodes[n].first;
		}
	}
}

static unsigned int table_of_row(unsigned int row)
{
	unsigned int p = doc.nodes[row].parent;

	while (p && p < doc.nnode && doc.nodes[p].tag != BR_TAG_TABLE)
		p = doc.nodes[p].parent;
	return p;
}

/* Column widths are the widest cell in each column across every row, so all
 * rows line up.  The table model is still deliberately basic: no colspan,
 * border-collapse or percentage columns. */
static void table_columns_compute(struct lay *l, unsigned int table,
				  const struct br_style *pst, int avail,
				  int *raw, int maxcols, int *out_cols,
				  int *out_total)
{
	unsigned int r, c;
	int cols = 0, total = 0, fixed_sum = 0, free_raw = 0, free_cols = 0;
	int fixed[12], rmin[12];

	for (c = 0; c < (unsigned int)maxcols; c++) {
		raw[c] = 0;
		fixed[c] = 0;
		rmin[c] = 0;
	}
	/* Intrinsic widths of single-column cells. */
	{
		struct table_row_iter ti;

		table_row_iter_init(&ti, table);
		while ((r = table_row_iter_next(&ti)) != 0) {
		struct br_node *rn = &doc.nodes[r];
		int col = 0;

		for (c = rn->first; c; c = doc.nodes[c].next) {
			struct br_node *cn = &doc.nodes[c];
			struct br_style cs;
			int w, span;

			if (cn->type != BR_NODE_ELEM ||
			    (cn->tag != BR_TAG_TD && cn->tag != BR_TAG_TH))
				continue;
			span = cn->colspan ? cn->colspan : 1;
			br_style_for(&doc, c, pst, &cs);
			if (cs.display == BR_DISPLAY_NONE)
				continue;
			if (col + span > maxcols)
				span = maxcols - col;
			if (span < 1)
				break;
			w = intrinsic_width(l->ui, c, &cs, 0, avail) +
			    mp_px(&cs, 7, avail) +
			    mp_px(&cs, 5, avail) +
			    mp_px(&cs, 3, avail) +
			    mp_px(&cs, 1, avail) +
			    cs.border_w[0] + cs.border_w[1] +
			    cs.border_w[2] + cs.border_w[3];
			if (w < 24)
				w = 24;
			if (span == 1) {
				int wm;

				if (w > raw[col])
					raw[col] = w;
				/* min-content: the widest word/image */
				iw_min = 1;
				wm = intrinsic_width(l->ui, c, &cs, 0, avail);
				iw_min = 0;
				wm += w - intrinsic_width(l->ui, c, &cs, 0,
							  avail);
				if (wm > w)
					wm = w;
				if (wm > rmin[col])
					rmin[col] = wm;
			}
			if (col + span > cols)
				cols = col + span;
			col += span;
		}
		}
	}
	/* A colspan cell only has to be as wide as the sum of its columns. */
	{
		struct table_row_iter ti;

		table_row_iter_init(&ti, table);
		while ((r = table_row_iter_next(&ti)) != 0) {
		struct br_node *rn = &doc.nodes[r];
		int col = 0;

		for (c = rn->first; c; c = doc.nodes[c].next) {
			struct br_node *cn = &doc.nodes[c];
			struct br_style cs;
			int span, w, sum, i;

			if (cn->type != BR_NODE_ELEM ||
			    (cn->tag != BR_TAG_TD && cn->tag != BR_TAG_TH))
				continue;
			span = cn->colspan ? cn->colspan : 1;
			if (col + span > maxcols)
				span = maxcols - col;
			if (span < 1)
				break;
			if (span > 1) {
				br_style_for(&doc, c, pst, &cs);
				if (cs.display != BR_DISPLAY_NONE) {
					w = intrinsic_width(l->ui, c, &cs,
							    0, avail) +
					    mp_px(&cs, 7, avail) +
					    mp_px(&cs, 5, avail) +
					    mp_px(&cs, 3, avail) +
					    mp_px(&cs, 1, avail) +
					    cs.border_w[0] + cs.border_w[1] +
					    cs.border_w[2] + cs.border_w[3];
					sum = 0;
					for (i = 0; i < span; i++)
						sum += raw[col + i];
					if (w > sum)
						raw[col + span - 1] += w - sum;
				}
			}
			col += span;
		}
		}
	}
	/* Explicit and percentage widths override intrinsic widths. */
	{
		struct table_row_iter ti;

		table_row_iter_init(&ti, table);
		while ((r = table_row_iter_next(&ti)) != 0) {
		struct br_node *rn = &doc.nodes[r];
		int col = 0;

		for (c = rn->first; c; c = doc.nodes[c].next) {
			struct br_node *cn = &doc.nodes[c];
			struct br_style cs;
			int span;

			if (cn->type != BR_NODE_ELEM ||
			    (cn->tag != BR_TAG_TD && cn->tag != BR_TAG_TH))
				continue;
			span = cn->colspan ? cn->colspan : 1;
			if (col + span > maxcols)
				span = maxcols - col;
			if (span < 1)
				break;
			if (span == 1) {
				br_style_for(&doc, c, pst, &cs);
				if (cs.display != BR_DISPLAY_NONE) {
					if (cs.width_kind == 1) {
						raw[col] = cs.width;
						fixed[col] = 1;
					} else if (cs.width_kind == 2 ||
						   cs.width_kind == 3) {
						raw[col] = style_width_px(&cs,
									 avail);
						fixed[col] = 1;
					}
				}
			}
			col += span;
		}
		}
	}
	for (c = 0; c < (unsigned int)cols; c++) {
		if (raw[c] < 8)
			raw[c] = 8;
		total += raw[c];
		if (fixed[c])
			fixed_sum += raw[c];
		else {
			free_raw += raw[c];
			free_cols++;
		}
	}
	if (fixed_sum > 0 && fixed_sum < avail) {
		int free_avail = avail - fixed_sum;
		int i;

		if (free_raw > 0) {
			for (i = 0; i < cols; i++)
				if (!fixed[i])
					raw[i] = free_avail * raw[i] /
						 free_raw;
		} else if (free_cols > 0) {
			for (i = 0; i < cols; i++)
				if (!fixed[i])
					raw[i] = free_avail / free_cols;
		}
		total = 0;
		for (i = 0; i < cols; i++)
			total += raw[i];
	} else if (total > avail && !fixed_sum) {
		/* CSS auto table layout: the one-line widths do not fit, so
		 * every column gets its min-content width plus a share of the
		 * rest in proportion to (max - min).  A Hacker News comment
		 * cell (a paragraph measured as one line) used to keep its
		 * whole one-line width and push the table off the page. */
		int i, smin = 0, sdiff = 0;

		for (i = 0; i < cols; i++) {
			if (rmin[i] < 8)
				rmin[i] = 8;
			if (rmin[i] > raw[i])
				rmin[i] = raw[i];
			smin += rmin[i];
			sdiff += raw[i] - rmin[i];
		}
		for (i = 0; i < cols; i++)
			raw[i] = rmin[i] + (smin < avail && sdiff > 0 ?
				 (int)((long long)(avail - smin) *
				       (raw[i] - rmin[i]) / sdiff) : 0);
		total = 0;
		for (i = 0; i < cols; i++)
			total += raw[i];
	} else if (total < avail && total > 0) {
		int i;

		for (i = 0; i < cols; i++)
			raw[i] = raw[i] * avail / total;
		total = 0;
		for (i = 0; i < cols; i++)
			total += raw[i];
	}
	*out_cols = cols;
	*out_total = total;
}

/* Every row of a fallback table asks for the same column widths, and each
 * computation measures the text of every cell of every row: a Hacker News
 * comment page (one row per comment) spent ~1.7 s per layout pass in this
 * O(rows^2) walk.  The result is cached per table, width and layout pass
 * (inline_box_pass_id changes with every measure/render pass, so a DOM or
 * style change is never served stale widths). */
#define TCOL_CACHE 8      /* nested tables: one slot per nesting level */
static struct {
	unsigned int table, pass;
	int avail, maxcols, cols, total;
	int raw[12];
	int valid;
} tcol_cache[TCOL_CACHE];
static unsigned int tcol_next;

static void table_columns(struct lay *l, unsigned int table,
			  const struct br_style *pst, int avail,
			  int *raw, int maxcols, int *out_cols,
			  int *out_total)
{
	int i, k;

	for (k = 0; k < TCOL_CACHE && maxcols <= 12; k++) {
		if (!tcol_cache[k].valid || tcol_cache[k].table != table ||
		    tcol_cache[k].pass != inline_box_pass_id ||
		    tcol_cache[k].avail != avail ||
		    tcol_cache[k].maxcols != maxcols)
			continue;
		for (i = 0; i < maxcols; i++)
			raw[i] = tcol_cache[k].raw[i];
		*out_cols = tcol_cache[k].cols;
		*out_total = tcol_cache[k].total;
		return;
	}
	table_columns_compute(l, table, pst, avail, raw, maxcols, out_cols,
			      out_total);
	if (maxcols > 12)
		return;
	k = (int)(tcol_next++ % TCOL_CACHE);
	tcol_cache[k].table = table;
	tcol_cache[k].pass = inline_box_pass_id;
	tcol_cache[k].avail = avail;
	tcol_cache[k].maxcols = maxcols;
	tcol_cache[k].cols = *out_cols;
	tcol_cache[k].total = *out_total;
	for (i = 0; i < maxcols; i++)
		tcol_cache[k].raw[i] = raw[i];
	tcol_cache[k].valid = 1;
}

static void layout_table_row(struct lay *l, unsigned int row,
			     const struct br_style *pst, int depth,
			     unsigned short link)
{
	unsigned int n, cell[12];
	int raw[12], colstart[12], colspan[12];
	int prefix[13];
	int ncell = 0, total = 0, cols = 0, col = 0;
	int row_left = l->left, row_right = l->right;
	int avail = row_right - row_left;
	int y = l->y, bottom = l->y;

	for (n = doc.nodes[row].first; n; n = doc.nodes[n].next) {
		struct br_node *nd = &doc.nodes[n];
		struct br_style cs;
		int span;

		if (nd->type == BR_NODE_TEXT) {
			if (text_node_blank(nd))
				continue;
			layout_children(l, row, pst, depth, link);
			return;
		}
		if (nd->tag != BR_TAG_TD && nd->tag != BR_TAG_TH) {
			layout_children(l, row, pst, depth, link);
			return;
		}
		br_style_for(&doc, n, pst, &cs);
		if (cs.display == BR_DISPLAY_NONE)
			continue;
		if (ncell >= 12) {
			layout_children(l, row, pst, depth, link);
			return;
		}
		span = nd->colspan ? nd->colspan : 1;
		if (span > 12 - col)
			span = 12 - col;
		if (span < 1)
			continue;
		cell[ncell] = n;
		colstart[ncell] = col;
		colspan[ncell] = span;
		col += span;
		ncell++;
	}
	if (ncell < 1 || avail < 32) {
		layout_children(l, row, pst, depth, link);
		return;
	}
	table_columns(l, table_of_row(row), pst, avail, raw, 12, &cols,
		      &total);
	if (cols < 2 || total <= 0) {
		int c;

		total = 0;
		for (c = 0; c < ncell; c++) {
			struct br_style cs;

			br_style_for(&doc, cell[c], pst, &cs);
			raw[c] = intrinsic_width(l->ui, cell[c], &cs, 0,
						 avail) +
				 mp_px(&cs, 7, avail) +
				 mp_px(&cs, 5, avail) +
				 mp_px(&cs, 3, avail) +
				 mp_px(&cs, 1, avail);
			if (raw[c] < 24)
				raw[c] = 24;
			total += raw[c];
		}
		/* A one-column table still has to fill its own width; the
		 * intrinsic fallback above otherwise leaves the cell at its
		 * text width (HN's outer table and nested story table).  The
		 * same holds the other way: cells whose one-line text is
		 * wider than the table are scaled down to it, or a HN
		 * comment page's one-column box became 5000 px wide and
		 * every comment ran off the page. */
		if (total > 0 && total != avail) {
			int c;

			for (c = 0; c < ncell; c++)
				raw[c] = raw[c] * avail / total;
			total = avail;
		}
	}
	prefix[0] = row_left;
	for (n = 0; n < (unsigned int)cols && n < 12; n++)
		prefix[n + 1] = prefix[n] + raw[n];
	for (n = 0; n < (unsigned int)ncell; n++) {
		struct br_style cs;
		int start = colstart[n];
		int end = start + colspan[n];
		int w;

		if (end > cols)
			end = cols;
		if (start >= cols)
			continue;
		w = prefix[end] - prefix[start];
		br_style_for(&doc, cell[n], pst, &cs);
		/* The column width already reflects the cell's width property. */
		cs.width_kind = 0;
		cs.max_width_kind = 0;
		if (w < 24)
			w = 24;
		if (w < 8)
			w = 8;
		l->left = prefix[start];
		l->right = l->left + w;
		l->y = y;
		if (l->draw && block_h[row] > 0 &&
		    cell[n] < BR_MAX_NODES) {
			/* Table cells stretch to the row height, and their
			 * content is vertically centred (the default
			 * vertical-align: middle).  A shorter cell box used to
			 * stop 1 px above the row (Pankow's inline code row
			 * made a stepped border). */
			int row_h = block_h[row];
			int nat = cell_nat_h[cell[n]];
			int off = 0;

			if (row_h > 65535)
				row_h = 65535;
			if (nat > 0 && row_h > nat)
				off = (row_h - nat) / 2;
			cs.height_kind = 1;
			cs.height = (unsigned short)row_h;
			cs.box_sizing = 1;
			if (off > 0) {
				int cw = l->right - l->left;
				int pt0 = mp_px(&cs, 4, cw);

				cs.pt = (signed short)(pt0 + off);
				cs.mp_unit[4] = 0;
			}
		}
		l->line_left = l->line_x = l->left;
		l->run_x = l->left;
		l->line_y = l->y;
		l->line_h = 0;
		l->nruns = 0;
		l->space_pending = 0;
		l->align = cs.align;
		layout_block(l, cell[n], &cs, depth + 1, link);
		if (l->y > bottom)
			bottom = l->y;
	}
	if (!l->draw) {
		/* Remember each cell's natural height for vertical centring,
		 * then give its border box the row height for the paint pass. */
		int row_h = bottom - y;

		if (row_h > 65535)
			row_h = 65535;
		for (n = 0; n < (unsigned int)ncell; n++) {
			unsigned int cnode = cell[n];
			int start = colstart[n];

			if (start >= cols || cnode >= BR_MAX_NODES ||
			    cell_nat_h[cnode])
				continue;
			cell_nat_h[cnode] = block_h[cnode];
			block_h[cnode] = (unsigned short)row_h;
		}
	}
	l->left = row_left;
	l->right = row_right;
	l->y = bottom;
	l->line_left = l->line_x = l->left;
	l->run_x = l->left;
	l->line_y = l->y;
	l->line_h = 0;
	l->nruns = 0;
	l->space_pending = 0;
}

#define TBL_MAX_ROWS  32
#define TBL_MAX_COLS  12
#define TBL_MAX_CELLS 128

struct tbl_cell {
	unsigned int node;
	unsigned char row, col, rowspan, colspan;
	int height;
};
static struct tbl_cell tbl_cells[TBL_MAX_CELLS];
static unsigned short tbl_at[TBL_MAX_ROWS][TBL_MAX_COLS];
static int table_active;

static int table_has_rowspan(unsigned int table)
{
	struct table_row_iter ti;
	unsigned int r, c;

	table_row_iter_init(&ti, table);
	while ((r = table_row_iter_next(&ti)) != 0) {
		for (c = doc.nodes[r].first; c; c = doc.nodes[c].next) {
			struct br_node *cn = &doc.nodes[c];

			if (cn->type == BR_NODE_ELEM &&
			    (cn->tag == BR_TAG_TD || cn->tag == BR_TAG_TH) &&
			    cn->rowspan > 1)
				return 1;
		}
	}
	return 0;
}

static void table_cell_style(unsigned int row, unsigned int cell,
			     const struct br_style *st, struct br_style *out)
{
	struct br_style trs;

	br_style_for(&doc, row, st, &trs);
	br_style_for(&doc, cell, &trs, out);
}

/* Tables that use rowspan need row heights before anything is painted.  This
 * path builds a small occupancy grid, measures the natural cell heights, then
 * lays every cell out at its row/column position.  Tables without rowspan
 * keep the lighter per-row path in layout_table_row(). */
static void layout_table(struct lay *l, unsigned int table,
			 const struct br_style *st, int depth,
			 unsigned short link)
{
	unsigned int rows[TBL_MAX_ROWS];
	int rowh[TBL_MAX_ROWS], rowy[TBL_MAX_ROWS];
	int raw[TBL_MAX_COLS], prefix[TBL_MAX_COLS + 1], fixed[TBL_MAX_COLS];
	int rmin[TBL_MAX_COLS];
	int nrows = 0, ncells = 0, cols = 0, total = 0, fixed_sum = 0;
	int free_raw = 0, free_cols = 0;
	int table_left = l->left, table_right = l->right;
	int top = l->y, avail = table_right - table_left;
	unsigned int r, c;
	int i, rr, cc;

	if (depth > 48 || table_active) {
		layout_children(l, table, st, depth, link);
		return;
	}
	table_active = 1;

	{
		struct table_row_iter ti;

		table_row_iter_init(&ti, table);
		while ((r = table_row_iter_next(&ti)) != 0 &&
		       nrows < TBL_MAX_ROWS)
			rows[nrows++] = r;
	}
	if (!nrows) {
		table_active = 0;
		layout_children(l, table, st, depth, link);
		return;
	}

	for (rr = 0; rr < nrows; rr++)
		for (cc = 0; cc < TBL_MAX_COLS; cc++)
			tbl_at[rr][cc] = 0;

	for (rr = 0; rr < nrows; rr++) {
		int col = 0;

		for (c = doc.nodes[rows[rr]].first; c;
		     c = doc.nodes[c].next) {
			struct br_node *cn = &doc.nodes[c];
			struct br_style cs;
			int rs, csn;

			if (cn->type != BR_NODE_ELEM ||
			    (cn->tag != BR_TAG_TD &&
			     cn->tag != BR_TAG_TH))
				continue;
			table_cell_style(rows[rr], c, st, &cs);
			if (cs.display == BR_DISPLAY_NONE)
				continue;
			while (col < TBL_MAX_COLS && tbl_at[rr][col])
				col++;
			if (col >= TBL_MAX_COLS)
				break;
			rs = cn->rowspan ? cn->rowspan : 1;
			csn = cn->colspan ? cn->colspan : 1;
			if (rr + rs > nrows)
				rs = nrows - rr;
			if (col + csn > TBL_MAX_COLS)
				csn = TBL_MAX_COLS - col;
			if (rs < 1 || csn < 1)
				continue;
			if (ncells >= TBL_MAX_CELLS)
				break;
			tbl_cells[ncells].node = c;
			tbl_cells[ncells].row = (unsigned char)rr;
			tbl_cells[ncells].col = (unsigned char)col;
			tbl_cells[ncells].rowspan = (unsigned char)rs;
			tbl_cells[ncells].colspan = (unsigned char)csn;
			tbl_cells[ncells].height = 0;
			for (i = rr; i < rr + rs; i++)
				for (int j = col; j < col + csn; j++)
					tbl_at[i][j] =
						(unsigned short)(ncells + 1);
			ncells++;
			col += csn;
			if (col > cols)
				cols = col;
		}
	}
	if (!ncells || cols < 1) {
		table_active = 0;
		layout_children(l, table, st, depth, link);
		return;
	}

	for (i = 0; i < cols; i++) {
		raw[i] = 0;
		fixed[i] = 0;
		rmin[i] = 0;
	}
	/* Intrinsic widths of single-column cells. */
	for (i = 0; i < ncells; i++) {
		struct br_style cs;
		int w;

		table_cell_style(rows[tbl_cells[i].row], tbl_cells[i].node,
				 st, &cs);
		w = intrinsic_width(l->ui, tbl_cells[i].node, &cs, 0, avail) +
		    mp_px(&cs, 7, avail) +
		    mp_px(&cs, 5, avail) +
		    mp_px(&cs, 3, avail) +
		    mp_px(&cs, 1, avail) +
		    cs.border_w[0] + cs.border_w[1] +
		    cs.border_w[2] + cs.border_w[3];
		if (w < 24)
			w = 24;
		if (tbl_cells[i].colspan == 1) {
			int col = tbl_cells[i].col, wm;

			if (w > raw[col])
				raw[col] = w;
			/* min-content: the widest word/image, plus the same
			 * padding/borders as w */
			iw_min = 1;
			wm = intrinsic_width(l->ui, tbl_cells[i].node, &cs, 0,
					     avail);
			iw_min = 0;
			wm += w - intrinsic_width(l->ui, tbl_cells[i].node,
						  &cs, 0, avail);
			if (wm > w)
				wm = w;
			if (wm > rmin[col])
				rmin[col] = wm;
		}
	}
	/* A spanning cell only needs the sum of its columns to be large
	 * enough; put the deficit in the last column. */
	for (i = 0; i < ncells; i++) {
		struct br_style cs;
		int w, sum, col, span;

		if (tbl_cells[i].colspan < 2)
			continue;
		table_cell_style(rows[tbl_cells[i].row], tbl_cells[i].node,
				 st, &cs);
		w = intrinsic_width(l->ui, tbl_cells[i].node, &cs, 0, avail) +
		    mp_px(&cs, 7, avail) +
		    mp_px(&cs, 5, avail) +
		    mp_px(&cs, 3, avail) +
		    mp_px(&cs, 1, avail) +
		    cs.border_w[0] + cs.border_w[1] +
		    cs.border_w[2] + cs.border_w[3];
		col = tbl_cells[i].col;
		span = tbl_cells[i].colspan;
		sum = 0;
		for (int j = 0; j < span; j++)
			sum += raw[col + j];
		if (w > sum)
			raw[col + span - 1] += w - sum;
	}
	/* Explicit/percentage widths, as in table_columns(). */
	for (i = 0; i < ncells; i++) {
		struct br_style cs;
		int col;

		if (tbl_cells[i].colspan != 1)
			continue;
		table_cell_style(rows[tbl_cells[i].row], tbl_cells[i].node,
				 st, &cs);
		col = tbl_cells[i].col;
		if (cs.width_kind == 1) {
			raw[col] = cs.width;
			fixed[col] = 1;
		} else if (cs.width_kind == 2 || cs.width_kind == 3) {
			raw[col] = style_width_px(&cs, avail);
			fixed[col] = 1;
		}
	}
	for (i = 0; i < cols; i++) {
		if (raw[i] < 8)
			raw[i] = 8;
		total += raw[i];
		if (fixed[i])
			fixed_sum += raw[i];
		else {
			free_raw += raw[i];
			free_cols++;
		}
	}
	if (fixed_sum > 0 && fixed_sum < avail) {
		int free_avail = avail - fixed_sum;

		if (free_raw > 0) {
			for (i = 0; i < cols; i++)
				if (!fixed[i])
					raw[i] = free_avail * raw[i] /
						 free_raw;
		} else if (free_cols > 0) {
			for (i = 0; i < cols; i++)
				if (!fixed[i])
					raw[i] = free_avail / free_cols;
		}
	} else if (total > avail && !fixed_sum) {
		/* CSS auto table layout, as in table_columns_compute(): the
		 * min-content widths plus the rest in proportion to
		 * (max - min), so a long paragraph wraps instead of pushing
		 * the table off the page. */
		int smin = 0, sdiff = 0;

		for (i = 0; i < cols; i++) {
			if (rmin[i] < 8)
				rmin[i] = 8;
			if (rmin[i] > raw[i])
				rmin[i] = raw[i];
			smin += rmin[i];
			sdiff += raw[i] - rmin[i];
		}
		for (i = 0; i < cols; i++)
			raw[i] = rmin[i] + (smin < avail && sdiff > 0 ?
				 (int)((long long)(avail - smin) *
				       (raw[i] - rmin[i]) / sdiff) : 0);
	} else if (total < avail && total > 0) {
		for (i = 0; i < cols; i++)
			raw[i] = raw[i] * avail / total;
	}
	prefix[0] = table_left;
	for (i = 0; i < cols; i++)
		prefix[i + 1] = prefix[i] + raw[i];

	/* Measure natural cell heights with the column widths. */
	for (i = 0; i < ncells; i++) {
		struct br_style cs;
		int col = tbl_cells[i].col;
		int span = tbl_cells[i].colspan;
		int w = prefix[col + span] - prefix[col];
		int sl = l->left, sr = l->right, sy = l->y;
		int slx = l->line_x, srx = l->run_x, sly = l->line_y;
		int slh = l->line_h, snr = l->nruns, ssp = l->space_pending;
		int sal = l->align, sdraw = l->draw;
		struct ngui *sui = l->ui;

		if (w < 8)
			w = 8;
		table_cell_style(rows[tbl_cells[i].row], tbl_cells[i].node,
				 st, &cs);
		cs.width_kind = 0;
		cs.max_width_kind = 0;
		l->draw = 0;
		l->ui = 0;
		l->left = prefix[col];
		l->right = l->left + w;
		l->y = 0;
		l->line_left = l->line_x = l->left;
		l->run_x = l->left;
		l->line_y = 0;
		l->line_h = 0;
		l->nruns = 0;
		l->space_pending = 0;
		l->align = cs.align;
		layout_block(l, tbl_cells[i].node, &cs, depth + 1, link);
		tbl_cells[i].height = block_h[tbl_cells[i].node];
		l->left = sl;
		l->right = sr;
		l->y = sy;
		l->line_x = slx;
		l->run_x = srx;
		l->line_y = sly;
		l->line_h = slh;
		l->nruns = snr;
		l->space_pending = ssp;
		l->align = sal;
		l->draw = sdraw;
		l->ui = sui;
	}

	for (i = 0; i < nrows; i++)
		rowh[i] = 0;
	for (i = 0; i < ncells; i++) {
		int row = tbl_cells[i].row;

		if (tbl_cells[i].rowspan == 1) {
			if (tbl_cells[i].height > rowh[row])
				rowh[row] = tbl_cells[i].height;
		}
	}
	for (i = 0; i < ncells; i++) {
		int row = tbl_cells[i].row;
		int span = tbl_cells[i].rowspan;
		int sum = 0;

		if (span < 2)
			continue;
		for (int j = 0; j < span; j++)
			sum += rowh[row + j];
		if (sum < tbl_cells[i].height)
			rowh[row + span - 1] +=
				tbl_cells[i].height - sum;
	}
	for (i = 0; i < nrows; i++)
		if (rowh[i] < 8)
			rowh[i] = 8;
	rowy[0] = top;
	for (i = 1; i < nrows; i++)
		rowy[i] = rowy[i - 1] + rowh[i - 1];

	if (!l->draw) {
		l->y = rowy[nrows - 1] + rowh[nrows - 1];
		table_active = 0;
		return;
	}

	for (i = 0; i < ncells; i++) {
		struct br_style cs;
		int col = tbl_cells[i].col;
		int span = tbl_cells[i].colspan;
		int row = tbl_cells[i].row;
		int rspan = tbl_cells[i].rowspan;
		int w = prefix[col + span] - prefix[col];
		int h = 0;
		int sl = l->left, sr = l->right, sy = l->y;
		int slx = l->line_x, srx = l->run_x, sly = l->line_y;
		int slh = l->line_h, snr = l->nruns, ssp = l->space_pending;
		int sal = l->align;
		int deco;

		for (int j = 0; j < rspan; j++)
			h += rowh[row + j];
		table_cell_style(rows[row], tbl_cells[i].node, st, &cs);
		cs.width_kind = 0;
		cs.max_width_kind = 0;
		cs.box_sizing = 0;
		deco = mp_px(&cs, 4, avail) +
		       mp_px(&cs, 6, avail) +
		       cs.border_w[0] + cs.border_w[2];
		cs.height_kind = 1;
		cs.height = h > deco ? h - deco : 0;
		/* The block painter reads block_h[] from the measure pass; make
		 * the table cell fill its row/rowspan, not just its content. */
		if (h > 0 && h < 65536)
			block_h[tbl_cells[i].node] = (unsigned short)h;
		l->left = prefix[col];
		l->right = l->left + w;
		l->y = rowy[row];
		l->line_left = l->line_x = l->left;
		l->run_x = l->left;
		l->line_y = l->y;
		l->line_h = 0;
		l->nruns = 0;
		l->space_pending = 0;
		l->align = cs.align;
		layout_block(l, tbl_cells[i].node, &cs, depth + 1, link);
		l->left = sl;
		l->right = sr;
		l->y = sy;
		l->line_x = slx;
		l->run_x = srx;
		l->line_y = sly;
		l->line_h = slh;
		l->nruns = snr;
		l->space_pending = ssp;
		l->align = sal;
	}
	l->y = rowy[nrows - 1] + rowh[nrows - 1];
	table_active = 0;
}

/* Positioned elements (fixed headers, overlays) are drawn after the normal
 * flow so they sit above it, like CSS painting order.  Their flow origin is
 * saved for absolute boxes; fixed boxes only need the viewport rect. */
struct br_deferred {
	unsigned int node;
	int flow_y, flow_left, flow_right;
	int cb_left, cb_right, cb_top, cb_bottom;
	int parent_top;         /* the parent box top, for sticky clamping */
	unsigned short link;
	signed short z_index;
	unsigned char z_set;
	unsigned int order;
};
/* Positioned boxes painted after the flow.  News front pages have one or two
 * per teaser (an absolute poster wrapper and its absolute <img>); with the
 * old 16 entries the rest fell back into the flow, so a hero image landed
 * below its padding-top aspect box instead of on top of it. */
#define BR_MAX_DEFERRED 256
static struct br_deferred deferred[BR_MAX_DEFERRED];
static int ndeferred;

/* Outer width of an element's empty ::before (pe 1) / ::after (pe 2) icon
 * box, 0 when it has none; *ps receives the pseudo-element's style. */
static int pseudo_box_w(unsigned int node, const struct br_style *st, int pe,
			struct br_style *ps, int base)
{
	char buf[8];
	int w, h;

	if (!doc.npe_rules ||
	    br_pseudo(&doc, node, pe, st, ps, buf, sizeof(buf)) ||
	    ps->content != BR_CONTENT_EMPTY || ps->display == BR_DISPLAY_NONE)
		return 0;
	w = ps->width_kind ? style_width_px(ps, base) : 0;
	h = ps->height_kind ? style_height_px(ps, base) : 0;
	if (ps->min_width_kind == 1 && w < (int)ps->min_width)
		w = (int)ps->min_width;
	if (w <= 0)
		w = h;
	if (w <= 0 || w > 512)
		return 0;
	return w + (ps->ml_auto ? 0 : mp_px(ps, 3, base)) + mp_px(ps, 1, base);
}

/* An empty ::before/::after with a size and a background: one run the
 * size of the box.  Only data: background images are drawn (decoded at
 * the background-size); `margin-left: auto` inside a flex parent pushes
 * the box to the line's right edge like the flex row would. */
static void emit_pseudo_box(struct lay *l, const struct br_style *parent,
			    const struct br_style *ps, unsigned short link)
{
	struct lay_run *r;
	int lw = l->line_right - l->line_left, w, h, ml, mr, tw, th;
	const char *url = ps->bg_image ? br_bg_image_url(ps->bg_image - 1) : "";

	if (lw < 8)
		lw = 8;
	w = ps->width_kind ? style_width_px(ps, lw) : 0;
	h = ps->height_kind ? style_height_px(ps, lw) : 0;
	if (ps->min_width_kind == 1 && w < (int)ps->min_width)
		w = (int)ps->min_width;
	if (w <= 0)
		w = h;
	if (h <= 0)
		h = w;
	if (w <= 0 || w > 512 || h > 512)
		return;
	ml = ps->ml_auto ? 0 : mp_px(ps, 3, lw);
	mr = mp_px(ps, 1, lw);
	if (ml < 0)
		ml = 0;
	if (mr < 0)
		mr = 0;
	if (l->line_x + ml + w > l->line_right &&
	    (l->nruns > 0 || l->line_x > l->line_left))
		flush_line(l);
	if (l->nruns >= (int)(sizeof(l->runs) / sizeof(l->runs[0])))
		flush_line(l);
	if (l->nruns == 0 && l->line_x <= l->line_left) {
		l->line_y = l->y;
		l->line_h = 0;
		start_line(l, ps);
	}
	if (ps->ml_auto && parent->display == BR_DISPLAY_FLEX &&
	    l->line_right - w - mr > l->line_x)
		l->line_x = l->line_right - w - mr;
	else
		l->line_x += ml;
	r = &l->runs[l->nruns++];
	memset(r, 0, sizeof(*r));
	r->box = l->box_owner;
	r->gap = (short)(l->line_x - l->run_x);
	r->img = RUN_PBOX;
	r->href = link;
	r->iw = (unsigned short)w;
	r->ih = (unsigned short)h;
	r->w = (unsigned short)w;
	r->font_px = ps->font_px;
	r->pb_has_bg = ps->has_bg;
	r->pb_bg = ps->bg;
	r->pb_img = -1;
	if (ps->transform_set) {
		r->transform_scale = 1;
		r->scale_x = ps->scale_x;
		r->scale_y = ps->scale_y;
		r->rotate_x100 = ps->rotate_x100;
	}
	/* Background size and position, as draw_bg_image() resolves them. */
	tw = w;
	th = h;
	if (ps->bg_size_kind == 1 || ps->bg_size_kind == 2) {
		int bw = ps->bg_size_w, bh = ps->bg_size_h;

		if (ps->bg_size_kind == 2) {
			bw = bw ? w * bw / 100 : 0;
			bh = bh ? h * bh / 100 : 0;
		}
		tw = bw ? bw : (bh ? bh : w);
		th = bh ? bh : tw;
	}
	if (tw > 0 && th > 0 && tw <= 512 && th <= 512 && url[0])
		r->pb_img = (short)data_url_image(url, tw, th);
	r->pb_w = (short)tw;
	r->pb_h = (short)th;
	r->pb_x = (short)(ps->bg_pos_x_kind == 1 ?
			  (w - tw) * ps->bg_pos_x / 100 : ps->bg_pos_x);
	r->pb_y = (short)(ps->bg_pos_y_kind == 1 ?
			  (h - th) * ps->bg_pos_y / 100 : ps->bg_pos_y);
	l->line_x += w + mr;
	l->run_x = l->line_x;
	if (l->line_h < h)
		l->line_h = h;
}

/* ::before/::after generated text (br_pseudo()) as literal runs in the
 * element's line.  A block-level pseudo-element gets its own line; its box
 * (margins, padding, background) is not drawn. */
static void emit_pseudo(struct lay *l, unsigned int node,
			const struct br_style *st, int pe, unsigned short link)
{
	char buf[160];
	struct br_style ps;
	unsigned int n = br_pseudo(&doc, node, pe, st, &ps, buf, sizeof(buf));
	unsigned int i = 0;
	int block, space_w;

	if (ps.pos == 1 || ps.pos == 2)
		return;         /* painted by paint_abs_pseudo() */
	if (!n && ps.content == BR_CONTENT_EMPTY &&
	    ps.display != BR_DISPLAY_NONE) {
		emit_pseudo_box(l, st, &ps, link);
		return;
	}
	if (!n)
		return;
	block = ps.display == BR_DISPLAY_BLOCK || ps.display == BR_DISPLAY_FLEX;
	if (block)
		flush_line(l);
	if (ps.uppercase)
		for (i = 0; i < n; i++)
			if (buf[i] >= 'a' && buf[i] <= 'z')
				buf[i] = (char)(buf[i] - 'a' + 'A');
	space_w = (int)face_text_width(l->ui, &ps, " ", 1);
	if (space_w <= 0)
		space_w = 8;
	i = 0;
	while (i < n) {
		char word[28];
		unsigned int k = 0;
		int w;

		if (buf[i] == ' ') {
			l->space_pending = 1;
			i++;
			continue;
		}
		while (i < n && buf[i] != ' ' && k + 1 < sizeof(word))
			word[k++] = buf[i++];
		word[k] = '\0';
		if (l->space_pending &&
		    (l->nruns > 0 || l->line_x > l->line_left) &&
		    l->line_x + space_w <= l->line_right)
			l->line_x += space_w;
		l->space_pending = 0;
		w = (int)face_text_width(l->ui, &ps, word, k);
		if (l->line_x + w > l->line_right &&
		    (l->nruns > 0 || l->line_x > l->line_left))
			flush_line(l);
		add_run(l, 0, 0, &ps, link, word);
	}
	if (block)
		flush_line(l);
}

/* An out-of-flow child (absolute/fixed, or a relative/sticky box with a
 * z-index): measured in place, painted from the deferred stacked pass
 * against its containing block.  Shared by block and flex layout, so an
 * absolute icon inside a flex row (a password field's reveal button) is
 * not laid out as one of the row's items.  Returns 1 when it handled n. */
static int layout_out_of_flow(struct lay *l, unsigned int n,
			      const struct br_style *cs, int depth,
			      unsigned short lk)
{
	if (!(cs->pos == 1 || cs->pos == 2 ||
	      ((cs->pos == 3 || cs->pos == 4) && cs->z_set)))
		return 0;
	/* An inline-level relative box keeps its place in the line: taken
	 * out as a stacked block it started a row of its own (BBC sets
	 * `z-index: 3000` on every nav descendant, and each inline-block
	 * <li> became a full-width line).  It loses only its z-order. */
	if ((cs->pos == 3 || cs->pos == 4) &&
	    (cs->display == BR_DISPLAY_INLINE_BLOCK ||
	     (cs->display == BR_DISPLAY_INLINE &&
	      !br_tag_is_block(doc.nodes[n].tag))))
		return 0;
	if ((cs->pos == 3 || cs->pos == 4) && l->draw &&
	    ndeferred < BR_MAX_DEFERRED) {
		/* Relative or sticky z-index (a sticky site
		 * header): measure and advance the flow without
		 * painting, then paint it in the deferred
		 * (stacked) pass, above the content after it. */
		int fy = l->y, fl = l->left, fr = l->right;
		int save_draw = l->draw;

		l->draw = 0;
		layout_block(l, n, cs, depth + 1, lk);
		l->draw = save_draw;
		deferred[ndeferred].node = n;
		deferred[ndeferred].parent_top = l->parent_top;
		deferred[ndeferred].flow_y = fy;
		deferred[ndeferred].flow_left = fl;
		deferred[ndeferred].flow_right = fr;
		deferred[ndeferred].cb_left = l->cb_left;
		deferred[ndeferred].cb_right = l->cb_right;
		deferred[ndeferred].cb_top = l->cb_top;
		deferred[ndeferred].cb_bottom = l->cb_bottom;
		deferred[ndeferred].link = lk;
		deferred[ndeferred].z_index = cs->z_index;
		deferred[ndeferred].z_set = cs->z_set;
		deferred[ndeferred].order = (unsigned int)ndeferred;
		ndeferred++;
	} else if (l->draw && ndeferred < BR_MAX_DEFERRED) {
		deferred[ndeferred].node = n;
		deferred[ndeferred].parent_top = l->parent_top;
		deferred[ndeferred].flow_y =
			cs->pos == 1 ? l->cb_top : l->y;
		deferred[ndeferred].flow_left =
			cs->pos == 1 ? l->cb_left : l->left;
		deferred[ndeferred].flow_right =
			cs->pos == 1 ? l->cb_right : l->right;
		deferred[ndeferred].cb_left = l->cb_left;
		deferred[ndeferred].cb_right = l->cb_right;
		deferred[ndeferred].cb_top = l->cb_top;
		deferred[ndeferred].cb_bottom = l->cb_bottom;
		deferred[ndeferred].link = lk;
		deferred[ndeferred].z_index = cs->z_index;
		deferred[ndeferred].z_set = cs->z_set;
		deferred[ndeferred].order = (unsigned int)ndeferred;
		ndeferred++;
	} else if (l->draw && cs->pos == 1) {
		/* Deferred list full: paint in place, but still
		 * against the containing block, not the flow. */
		int fy = l->y, fl = l->left, fr = l->right;

		l->y = l->cb_top;
		l->left = l->cb_left;
		l->right = l->cb_right;
		layout_block(l, n, cs, depth + 1, lk);
		l->y = fy;
		l->left = fl;
		l->right = fr;
	} else {
		layout_block(l, n, cs, depth + 1, lk);
	}
	if (cs->pos == 1 && block_h[n] &&
	    doc.nodes[n].class_off) {
		const char *cl = doc.attrs +
			doc.nodes[n].class_off;

		if ((contains_ci(cl, "poster-wrapper") ||
		     contains_ci(cl, "ts-picture")) &&
		    !has_skeleton_sibling(n))
			l->y += block_h[n];
	}
	return 1;
}

/* An element laid out in the text line (an inline span, or an inline-block
 * that flows like one): its runs are tagged with it, so flush_line() can
 * record its box for getBoundingClientRect() and click targeting. */
/* Block-default tags whose author display:inline is still laid out as a
 * block (the table code and the root work from the tags). */
static int display_inline_ignored(unsigned char tag)
{
	return tag == BR_TAG_HTML || tag == BR_TAG_BODY ||
	       tag == BR_TAG_TABLE || tag == BR_TAG_THEAD ||
	       tag == BR_TAG_TBODY || tag == BR_TAG_TFOOT ||
	       tag == BR_TAG_TR || tag == BR_TAG_HR || tag == BR_TAG_PRE;
}

static void layout_inline_box(struct lay *l, unsigned int node,
			      const struct br_style *cs, int depth,
			      unsigned short link)
{
	unsigned short saved = l->box_owner;
	int ml = 0, mr = 0;

	if (node < BR_MAX_NODES) {
		inline_box_parent[node] = saved;
		l->box_owner = (unsigned short)(node + 1);
	}
	/* Horizontal margins on a plain inline box shift the line (the
	 * Pankow logo wordmark: `margin-left:-50px` overlaps the image's
	 * baseline).  The run gap is signed so the next run can move left. */
	if (cs->display == BR_DISPLAY_INLINE) {
		int lw = l->right - l->left;
		int padl, padr;

		if (lw < 8)
			lw = 8;
		ml = mp_px(cs, 3, lw);
		mr = mp_px(cs, 1, lw);
		padl = cs->border_w[3] + mp_px(cs, 7, lw);
		padr = cs->border_w[1] + mp_px(cs, 5, lw);
		if (ml + padl > 0 && l->line_x + ml + padl > l->line_right &&
		    (l->nruns > 0 || l->line_x > l->line_left))
			flush_line(l);
		l->line_x += ml + padl;
		ml = padl;
		mr = padr + mr;
	}
	layout_children(l, node, cs, depth + 1, link);
	if (ml || mr)
		l->line_x += mr;
	l->box_owner = saved;
}

/* Collapse two adjoining vertical margins (CSS 2.1 8.3.1): the
 * larger positive wins, or the sum when one is negative. */
static int collapse_vmargin(int a, int b)
{
	if (a >= 0 && b >= 0)
		return a > b ? a : b;
	if (a <= 0 && b <= 0)
		return a < b ? a : b;
	return a + b;
}

static void layout_children(struct lay *l, unsigned int parent,
			    const struct br_style *pst, int depth,
			    unsigned short link)
{
	unsigned int n;
	int prev_block = 0;
	int prev_mb = 0;
	unsigned ctop = l->collapse_top_node;
	unsigned cbot = l->collapse_bottom_node;

	l->collapse_top_node = l->collapse_bottom_node = 0;
	if (depth > 48)
		return;
	emit_pseudo(l, parent, pst, 1, link);
	n = doc.nodes[parent].first;
	while (n) {
		struct br_node *nd = &doc.nodes[n];
		struct br_style cs;
		unsigned short lk = link;

		if (nd->type == BR_NODE_TEXT) {
			emit_text(l, doc.text + nd->text_off, nd->text_len, pst,
				  link, (nd->flags & BR_NODE_PREFORMAT) != 0);
			prev_block = 0;
			n = nd->next;
			continue;
		}
		br_style_for(&doc, n, pst, &cs);
		if (cs.display == BR_DISPLAY_NONE) {
			n = nd->next;
			continue;
		}
		if (cs.clear && l->float_active) {
			flush_line(l);
			if (l->y < l->float_bottom)
				l->y = l->float_bottom;
			l->float_active = 0;
			l->line_x = l->left;
			l->run_x = l->left;
			l->line_left = l->left;
			l->line_right = l->right;
			l->line_y = l->y;
			l->line_h = 0;
			l->nruns = 0;
			l->space_pending = 0;
		}
		if (nd->tag == BR_TAG_A && nd->href_off)
			lk = (unsigned short)n;
		if (layout_out_of_flow(l, n, &cs, depth, lk)) {
			prev_block = 0;
			n = nd->next;
			continue;
		}
		/* A table/flex/grid/overflow box does not flow around an
		 * active float: it starts below it. */
		if (l->float_active && !cs.float_left &&
		    (cs.display == BR_DISPLAY_BLOCK ||
		     cs.display == BR_DISPLAY_FLEX ||
		     cs.display == BR_DISPLAY_GRID) &&
		    float_bfc(n, &cs)) {
			flush_line(l);
			if (l->y < l->float_bottom)
				l->y = l->float_bottom;
			l->float_active = 0;
			l->line_x = l->run_x = l->line_left = l->left;
			l->line_right = l->right;
			l->line_y = l->y;
			l->line_h = 0;
			l->nruns = 0;
			l->space_pending = 0;
		}
		if (nd->tag == BR_TAG_BR) {
			/* A <br> on an empty line is itself one empty line
			 * (<br><br> leaves a blank line; HN's comment header
			 * has margin-bottom: -10px and relies on the <br>
			 * after it to keep clear of the text). */
			if (l->nruns == 0)
				lay_advance_h100(l,
					style_line_h100(l, pst));
			flush_line(l);
			prev_block = 0;
			n = nd->next;
			continue;
		}
		if ((nd->tag == BR_TAG_INPUT || nd->tag == BR_TAG_TEXTAREA ||
		     nd->tag == BR_TAG_SELECT || nd->tag == BR_TAG_BUTTON) &&
		    !button_has_elements(n)) {
			if (!(nd->tag == BR_TAG_INPUT &&
			      s_eq(br_type(&doc, n), "hidden"))) {
				form_fill_line = pst->display ==
						 BR_DISPLAY_FLEX &&
						 pst->flex_col;
				add_form_run(l, n, &cs, lk);
				form_fill_line = 0;
			}
			prev_block = 0;
			n = nd->next;
			continue;
		}
		if (nd->tag == BR_TAG_IMG) {
			add_image_run(l, n, &cs, lk);
			prev_block = 0;
			n = nd->next;
			continue;
		}
		if (nd->tag == BR_TAG_SVG &&
		    (cs.display == BR_DISPLAY_INLINE ||
		     cs.display == BR_DISPLAY_INLINE_BLOCK) &&
		    !cs.float_left) {
			add_svg_run(l, n, &cs, lk);
			prev_block = 0;
			n = nd->next;
			continue;
		}
		if (nd->tag == BR_TAG_VIDEO) {
			l->flex_item = 0;
			layout_block(l, n, &cs, depth + 1, lk);
			prev_block = 0;
			n = nd->next;
			continue;
		}
		if (cs.float_left) {
			n = layout_float_group(l, n, pst, depth, lk);
			prev_block = 0;
			continue;
		}
		if (cs.display == BR_DISPLAY_INLINE_BLOCK &&
		    inline_block_flows(n, &cs, 0)) {
			layout_inline_box(l, n, &cs, depth, lk);
			prev_block = 0;
			n = nd->next;
			continue;
		}
		if (cs.display == BR_DISPLAY_INLINE_BLOCK) {
			/* Small inline icons (<i class=fa-...>) stay in the
			 * current text line; the row path flushed the line and
			 * pushed a tag's remove X onto its own row. */
			if (nd->tag == BR_TAG_I) {
				add_inline_box_run(l, n, &cs, lk);
				prev_block = 0;
				n = nd->next;
				continue;
			}
			n = layout_inline_blocks(l, n, pst, depth, link);
			prev_block = 0;
			continue;
		}
		/* A flex container is block-level like any block box even when
		 * the element is an inline tag such as <a> (a link card with
		 * display:flex is common on news sites).  Without the block box
		 * its children were laid out in the parent flow with a 0x0 box
		 * of their own. */
		/* inline-flex around inline content only ("| mehr" link
		 * tails, icon+label pills) stays in the text line. */
		if (cs.display == BR_DISPLAY_FLEX && cs.inline_flex &&
		    (flex_wants_row(n, &cs) || cs.width_kind ||
		     cs.height_kind || cs.has_bg || cs.bg_image ||
		     cs.border_w[0] || cs.border_w[1] ||
		     cs.border_w[2] || cs.border_w[3])) {
			/* An inline-flex box with items or a box of its own
			 * (buttons, multiselects, button groups) sits in the
			 * text line as a replaced-style run, with its inner
			 * flex row laid out inside that box. */
			add_inline_box_run(l, n, &cs, lk);
			prev_block = 0;
			n = nd->next;
			continue;
		} else if (cs.display == BR_DISPLAY_FLEX && cs.inline_flex &&
		    !cs.width_kind) {
			layout_children(l, n, &cs, depth + 1, lk);
			prev_block = 0;
		} else if (cs.display == BR_DISPLAY_BLOCK ||
		    cs.display == BR_DISPLAY_FLEX ||
		    cs.display == BR_DISPLAY_GRID ||
		    (br_tag_is_block(nd->tag) &&
		     (cs.display != BR_DISPLAY_INLINE ||
		      display_inline_ignored(nd->tag)))) {
			int cbw = l->right - l->left;
			struct block_margin bm;
			int mt, mb;
			int skmt = (n == ctop);
			int skmb = (n == cbot);

			l->flex_item = 0;   /* normal-flow block, not an item */
			block_outer_margins(l, n, &cs, cbw, &bm);
			mt = skmt ? 0 : bm.mt;
			mb = skmb ? 0 : bm.mb;

			/* Adjoining vertical margins collapse: the previous
			 * block left l->y at its bottom + margin-bottom, and
			 * layout_block will add margin-top again. */
			if (prev_block) {
				int gap = collapse_vmargin(prev_mb, mt);

				l->y = l->y - prev_mb + gap - mt;
			}
			l->pass_suppress_mt = (unsigned)skmt;
			l->pass_suppress_mb = (unsigned)skmb;
			layout_block(l, n, &cs, depth + 1, lk);
			prev_block = 1;
			prev_mb = mb;
		}
		else if (cs.display == BR_DISPLAY_INLINE &&
			 nd->tag != BR_TAG_TD && nd->tag != BR_TAG_TH) {
			layout_inline_box(l, n, &cs, depth, lk);
			prev_block = 0;
		}
		else {
			layout_children(l, n, &cs, depth + 1, lk);
			if (nd->tag == BR_TAG_TD || nd->tag == BR_TAG_TH)
				l->space_pending = 1;
			prev_block = 0;
		}
		n = nd->next;
	}
	emit_pseudo(l, parent, pst, 2, link);
}

/* One layout state, kept out of the 8 KB user stack: it holds 96 line
 * runs and a recursive page can otherwise overflow the stack. */
static struct lay layout_state;

static int measure_page(int left, int right)
{
	struct lay *l = &layout_state;
	struct br_style base = base_style();
	unsigned int i;

	layout_overflow_y = 0;
	layout_ovf_sp = 0;
	for (i = 0; i < BR_MAX_NODES; i++) {
		block_h[i] = 0;
		flex_stretch_h[i] = 0;
		block_top[i] = 0;
		cell_nat_h[i] = 0;
		layout_boxes[i].valid = 0;
		if (node_scroll_h)
			node_scroll_h[i] = 0;
		if (node_scroll_view)
			node_scroll_view[i] = 0;
	}
	memset(li_marker, 0, BR_MAX_NODES * sizeof(*li_marker));
	inline_box_pass_id++;
	l->box_owner = 0;
	l->flex_item = 0;
	l->flex_item = 0;
	l->draw = 0;
	l->ui = &ui;
	l->left = left;
	l->right = right;
	l->y = 0;
	l->line_x = left;
	l->run_x = left;
	l->line_left = left;
	l->line_right = right;
	l->line_y = 0;
	l->line_h = 0;
	l->line_frac = 0;
	l->align = BR_ALIGN_LEFT;
	l->cb_h = layout_view_h;
	l->float_active = 0;
	l->parent_top = 0;
	l->cb_left = left;
	l->cb_right = right;
	l->cb_top = 0;
	l->cb_bottom = layout_view_h;
	l->depth = 0;
	l->nruns = 0;
	l->space_pending = 0;
	base = root_style();
	layout_children(l, doc.root, &base, 0, 0);
	if (node_scroll_top) {
		for (i = 0; i < BR_MAX_NODES; i++) {
			int max = node_scroll_h[i] - node_scroll_view[i];

			if (max < 0)
				max = 0;
			if (node_scroll_top[i] > max)
				node_scroll_top[i] = max;
			if (node_scroll_top[i] < 0)
				node_scroll_top[i] = 0;
		}
	}
	if (layout_overflow_y > l->y)
		l->y = layout_overflow_y;
	/* A viewport-sized, clipping body (html, body { height:100%;
	 * overflow:hidden }, the Pankow/Cloudron app shell) has no page
	 * scroll of its own: the panes inside scroll instead. */
	{
		unsigned int body = 0;

		for (i = 1; i < doc.nnode && i < BR_MAX_NODES; i++)
			if (doc.nodes[i].type == BR_NODE_ELEM &&
			    doc.nodes[i].tag == BR_TAG_BODY) {
				body = i;
				break;
			}
		if (body) {
			struct br_style bs;

			style_for_node(body, &bs);
			if (bs.overflow_hidden &&
			    (bs.height_kind == 1 || bs.height_kind == 2)) {
				if (l->y > layout_view_h)
					l->y = layout_view_h;
				return l->y;
			}
		}
	}
	return l->y + 8;
}

static int deferred_cmp(const struct br_deferred *a,
			const struct br_deferred *b)
{
	int az = a->z_set ? a->z_index : 0;
	int bz = b->z_set ? b->z_index : 0;

	if (az != bz)
		return az < bz ? -1 : 1;
	if (a->order != b->order)
		return a->order < b->order ? -1 : 1;
	return 0;
}

static void sort_deferred_range(int from, int to)
{
	int i;

	for (i = from + 1; i < to; i++) {
		struct br_deferred key = deferred[i];
		int j = i;

		while (j > from &&
		       deferred_cmp(&deferred[j - 1], &key) > 0) {
			deferred[j] = deferred[j - 1];
			j--;
		}
		deferred[j] = key;
	}
}

static void hit_add_occluder(unsigned int node, int at)
{
	const struct br_layout_box *b;
	struct hit h;
	int x0, y0, x1, y1;

	if (node >= BR_MAX_NODES || nhits >= HIT_MAX || at > nhits)
		return;
	b = &layout_boxes[node];
	if (!b->valid)
		return;
	x0 = b->x > page_rect.x ? b->x : page_rect.x;
	y0 = b->y > page_rect.y ? b->y : page_rect.y;
	x1 = b->x + b->w;
	y1 = b->y + b->h;
	if (x1 > page_rect.x + page_rect.w - page_gutter)
		x1 = page_rect.x + page_rect.w - page_gutter;
	if (y1 > page_rect.y + page_rect.h)
		y1 = page_rect.y + page_rect.h;
	if (x1 <= x0 || y1 <= y0)
		return;
	h.x = x0;
	h.y = y0;
	h.w = x1 - x0;
	h.h = y1 - y0;
	h.node = (unsigned short)node;
	h.occl = 1;
	memmove(&hits[at + 1], &hits[at],
		(unsigned int)(nhits - at) * sizeof(hits[0]));
	hits[at] = h;
	nhits++;
}

/* The page background the caller filled before render_page(), so a
 * second pass can clear the page again. */
static unsigned short render_bg;

/* Paint one deferred box.  Returns -1 when nothing was painted, else 1
 * when the box forms a stacking context (a z-index, opacity or a
 * transform) and 0 when it does not. */
static int paint_deferred_one(struct lay *l, const struct br_deferred *d)
{
	struct br_style base = root_style();
	struct br_style st;
	int hide, op, blend, hit0;

	br_style_for(&doc, d->node, &base, &st);
	if (st.display == BR_DISPLAY_NONE)
		return -1;
	/* A transparent or visibility:hidden positioned box
	 * still gets its boxes (scripts measure it) but no
	 * paint and no hit rectangles.  A translucent one
	 * (a 50% modal backdrop, a fading tooltip) is
	 * blended over what is under it; the opacity may be
	 * mid-transition. */
	hit0 = nhits;
	op = anim_value(d->node, ANIM_OP, st.opacity,
			&st);
	hide = op == 0 || st.vis_hidden;
	blend = !hide && op < 255 && alpha_begin(page_rect);
	l->draw = !hide;
	l->left = d->flow_left;
	l->right = d->flow_right;
	l->y = d->flow_y;
	l->cb_left = d->cb_left;
	l->cb_right = d->cb_right;
	l->cb_top = d->cb_top;
	l->cb_bottom = d->cb_bottom;
	l->parent_top = d->parent_top;
	l->line_left = l->line_x = l->left;
	l->run_x = l->left;
	l->line_y = l->y;
	l->line_h = 0;
	l->nruns = 0;
	l->space_pending = 0;
	l->align = st.align;
	if (st.pos == 2 && block_h[d->node]) {
		struct ngui_rect clip;
		int ch = block_h[d->node] + 24;
		int pr = page_rect.x + page_rect.w - page_gutter;
		int x0 = page_rect.x, x1 = pr;
		int y0 = page_rect.y;

		/* A box placed by `bottom` (a page footer) is
		 * clipped and filled where layout_block puts
		 * it, against the bottom edge. */
		if (st.bottom_set && !st.top_set) {
			ch = block_h[d->node] +
			     mp_px(&st, 0, pr - page_rect.x) +
			     mp_px(&st, 2, pr - page_rect.x);
			y0 = page_rect.y + page_rect.h -
			     style_offset_px(&st, 3, page_rect.h) - ch;
		} else if (d->node < BR_MAX_NODES &&
			   layout_boxes[d->node].valid) {
			/* Use the measured border box: a fixed popover with
			 * auto width is shrink-to-fit (not the whole page)
			 * and starts at its `top`/`left` offset, not at the
			 * top of the page (the old pre-fill covered the
			 * sidebar and clipped children below it). */
			x0 = layout_boxes[d->node].x;
			y0 = layout_boxes[d->node].y;
			x1 = x0 + layout_boxes[d->node].w;
			ch = layout_boxes[d->node].h;
		}

		/* The background pre-fill spans the box's own
		 * columns, not the whole page: Docusaurus parks
		 * a white "Skip to main content" link at
		 * `left: 100%` with a z-index above the navbar,
		 * and a full-width fill painted over the bar. */
		if (st.left_set && !(d->node < BR_MAX_NODES &&
				     layout_boxes[d->node].valid))
			x0 = page_rect.x +
			     style_offset_px(&st, 0, pr - page_rect.x);
		else if (!st.right_set &&
			 !(d->node < BR_MAX_NODES &&
			   layout_boxes[d->node].valid))
			x0 = d->flow_left;
		if (st.width_kind == 1 &&
		    !(d->node < BR_MAX_NODES && layout_boxes[d->node].valid)) {
			if (st.right_set && !st.left_set)
				x0 = pr -
				     style_offset_px(&st, 2,
						     pr - page_rect.x) -
				     st.width;
			x1 = x0 + st.width;
		} else if (st.right_set &&
			   !(d->node < BR_MAX_NODES &&
			     layout_boxes[d->node].valid)) {
			x1 = pr -
			     style_offset_px(&st, 2, pr - page_rect.x);
		}
		/* The pre-fill moves with translate() like the
		 * box: an off-canvas drawer parked at
		 * translateX(100%) (go.dev) filled the whole
		 * page white. */
		if (st.transform_set || anim_has(d->node)) {
			int tx = st.tx_pct ? (x1 - x0) * st.tx / 100 :
				 st.tx;
			int ty = st.ty_pct ? (int)block_h[d->node] *
				 st.ty / 100 : st.ty;

			if (!st.transform_set)
				tx = ty = 0;
			tx = anim_value(d->node, ANIM_TX, tx, &st);
			ty = anim_value(d->node, ANIM_TY, ty, &st);
			x0 += tx;
			x1 += tx;
			y0 += ty;
		}
		if (st.shadow_set && st.shadow_a) {
			int ext = st.shadow_blur + 2 +
				  (st.shadow_spread > 0 ? st.shadow_spread : 0) +
				  (st.shadow_x < 0 ? -st.shadow_x :
				   st.shadow_x) +
				  (st.shadow_y < 0 ? -st.shadow_y :
				   st.shadow_y);

			x0 -= ext;
			x1 += ext;
			y0 -= ext;
			ch += ext * 2;
		}
		if (x0 >= pr || x1 <= page_rect.x)
			return -1;       /* entirely off-screen */
		if (x0 < page_rect.x)
			x0 = page_rect.x;
		if (x1 > pr)
			x1 = pr;
		if (y0 < page_rect.y) {
			ch -= page_rect.y - y0;
			y0 = page_rect.y;
		}
		clip.x = x0;
		clip.y = y0;
		clip.w = x1 - x0;
		if (ch > page_rect.h)
			ch = page_rect.h;
		if (ch <= 0)
			return -1;
		clip.h = ch;
		ngui_push_clip(&ui, clip);
		layout_block(l, d->node, &st, 0,
			     d->link);
		ngui_pop_clip(&ui);
	} else {
		layout_block(l, d->node, &st, 0,
			     d->link);
	}
	if (!hide && !st.pe_none &&
	    (st.pos == 1 || st.pos == 2) &&
	    (st.has_bg || st.bg_image || st.z_set))
		hit_add_occluder(d->node, hit0);
	if (blend) {
		const struct br_layout_box *b =
			&layout_boxes[d->node];
		struct ngui_rect box = page_rect;

		/* The box itself; descendants may overflow
		 * it, so a full-page box is the safe case. */
		if (d->node < BR_MAX_NODES &&
		    b->valid) {
			box.x = b->x;
			box.y = b->y;
			box.w = b->w;
			box.h = b->h;
		}
		alpha_end(page_rect, box, op);
	}
	return st.z_set || op < 255 || st.transform_set;
}

/* Paint deferred[from..ndeferred).  Painting a box lays out its subtree,
 * which appends that subtree's own positioned boxes to the list.  Those
 * belong to the box's stacking context: they are sorted and painted right
 * after it, not at the end of the whole list (tagesschau.de's teaser
 * images are absolute children of a `z-index: 1` picture box, and painted
 * last they covered the `z-index: 121` fixed header).  When the box is not
 * a stacking context, children with their own z-index stay in the list
 * (re-sorted at the top level); the others are painted with it. */
static void paint_deferred_list(struct lay *l, int from, int skip_neg,
				int top)
{
	int i;

	for (i = from; i < ndeferred; i++) {
		struct br_deferred d = deferred[i];
		int start = ndeferred, ctx, e, j;

		if (skip_neg && d.z_set && d.z_index < 0)
			continue;
		ctx = paint_deferred_one(l, &d);
		if (ndeferred <= start)
			continue;
		e = start;
		if (ctx == 0) {
			/* Escaping children (a z-index) first. */
			for (j = start; j < ndeferred; j++)
				if (deferred[j].z_set) {
					struct br_deferred t = deferred[j];

					memmove(&deferred[e + 1], &deferred[e],
						(unsigned int)(j - e) *
						sizeof(deferred[0]));
					deferred[e++] = t;
				}
		}
		if (ctx >= 0 && e < ndeferred) {
			int end = ndeferred;

			sort_deferred_range(e, end);
			paint_deferred_list(l, e, 0, 0);
		}
		ndeferred = e;
		if (top && ndeferred > start)
			sort_deferred_range(i + 1, ndeferred);
	}
}

static void paint_deferred(struct lay *l, int skip_neg)
{
	paint_deferred_list(l, 0, skip_neg, 1);
}

static void render_flow(struct lay *l, int left, int right, int y0)
{
	struct br_style base;

	inline_box_pass_id++;
	media_box_n = 0;
	l->box_owner = 0;
	l->draw = 1;
	l->ui = &ui;
	l->left = left;
	l->right = right;
	l->y = y0;
	l->line_x = left;
	l->run_x = left;
	l->line_left = left;
	l->line_right = right;
	l->line_y = y0;
	l->line_h = 0;
	l->line_frac = 0;
	l->align = BR_ALIGN_LEFT;
	l->cb_h = layout_view_h;
	l->float_active = 0;
	l->parent_top = 0;
	l->cb_left = left;
	l->cb_right = right;
	l->cb_top = y0;
	l->cb_bottom = y0 + layout_view_h;
	l->depth = 0;
	l->nruns = 0;
	l->space_pending = 0;
	nhits = 0;
	ndeferred = 0;
	render_pass = 1;
	render_seq++;
	base = root_style();
	layout_children(l, doc.root, &base, 0, 0);
	sort_deferred_range(0, ndeferred);
}

/* Boxes with a negative z-index paint below the flow.  They are only known
 * once the flow has been laid out, so a page that has any is rendered a
 * second time: those boxes first (at the positions the first pass found),
 * then the flow over them, then the other positioned boxes. */
#define NEG_DEFERRED_MAX 32
static struct br_deferred neg_deferred[NEG_DEFERRED_MAX];

static void render_page(int left, int right, int y0)
{
	struct lay *l = &layout_state;
	int i, nneg = 0;

	render_flow(l, left, right, y0);
	for (i = 0; i < ndeferred && nneg < NEG_DEFERRED_MAX; i++)
		if (deferred[i].z_set && deferred[i].z_index < 0)
			neg_deferred[nneg++] = deferred[i];
	if (nneg) {
		ngui_fill_rect(l->ui, page_rect, render_bg);
		memcpy(deferred, neg_deferred,
		       (unsigned int)nneg * sizeof(deferred[0]));
		ndeferred = nneg;
		paint_deferred(l, 0);
		skip_root_bg = 1;
		render_flow(l, left, right, y0);
		skip_root_bg = 0;
	}

	paint_deferred(l, nneg > 0);
	render_pass = 0;
}

/* ---- UI ---- */

/* The link/control under a point, topmost first.  An occluder above it
 * returns 0 and its node in *occl (when given), so the caller can target
 * the covering box instead of content painted underneath. */
static int find_hit_ex(int x, int y, int *occl)
{
	int i;

	if (occl)
		*occl = -1;
	for (i = nhits - 1; i >= 0; i--) {
		struct hit *h = &hits[i];
		if (x >= h->x && y >= h->y && x < h->x + h->w &&
		    y < h->y + h->h) {
			if (h->occl) {
				if (occl)
					*occl = (int)h->node;
				return 0;
			}
			return (int)h->node;
		}
	}
	return 0;
}

static int find_hit(int x, int y)
{
	return find_hit_ex(x, y, 0);
}

/* ---- URL-bar autocomplete ----
 *
 * While the address bar has the focus a dropdown lists up to SUG_MAX
 * history entries.  An empty bar (a fresh focus, Ctrl+L) shows the most
 * visited/recent sites; typing ranks prefix matches of the URL (with or
 * without the scheme and "www.") above substring matches of the URL, then
 * of the title, and adds visit count and recency.  Typing at the end of the
 * text also completes inline to the next '/' of the best prefix match
 * ("clo" -> "cloudron.io/"), with the added part selected so the next
 * keystroke replaces it; Enter on that text opens the history URL it came
 * from (scheme included).  Up/Down preview a row in the bar, Delete on a
 * highlighted row forgets it, Esc closes the list (a second Esc leaves the
 * bar), and a click on a row opens it. */
#define SUG_MAX   6
#define SUG_ROW_H 36

static int sug_idx[SUG_MAX];
static int sug_n, sug_sel = -1, sug_open;
static char sug_typed[NGUI_INPUT_MAX];    /* what the user typed */
static char sug_restore[NGUI_INPUT_MAX];  /* bar text before a preview */
static char ac_text[NGUI_INPUT_MAX];      /* bar text of the inline completion */
static char ac_url[HIST_URL_MAX];         /* the history URL it stands for */
static struct ngui_rect url_rect, sug_rect;
static int url_had_focus;

static char lc(char c)
{
	return c >= 'A' && c <= 'Z' ? (char)(c - 'A' + 'a') : c;
}

static int prefix_ci(const char *s, const char *p)    /* p is lower case */
{
	for (; *p; s++, p++)
		if (lc(*s) != *p)
			return 0;
	return 1;
}

static unsigned int url_scheme_len(const char *url)
{
	if (starts_with(url, "https://"))
		return 8;
	if (starts_with(url, "http://"))
		return 7;
	return 0;
}

/* Offset in `url` where the lower-case text `t` matches as a prefix: the
 * whole URL, the URL without its scheme, or without scheme and "www.". */
static int hist_prefix_at(const char *url, const char *t)
{
	unsigned int s = url_scheme_len(url);

	if (prefix_ci(url, t))
		return 0;
	if (s && prefix_ci(url + s, t))
		return (int)s;
	if (starts_with(url + s, "www.") && prefix_ci(url + s + 4, t))
		return (int)s + 4;
	return -1;
}

static int hist_score(const struct hist_ent *e, const char *t,
		      unsigned int next)
{
	unsigned int age = next - e->stamp;
	int sc, at;

	if (!t[0]) {
		sc = 0;
	} else if ((at = hist_prefix_at(e->url, t)) >= 0) {
		/* Shorter rests first: "cloudron.io/" before its subpages. */
		int rest = (int)s_len(e->url + at);

		sc = 4000 - (rest > 400 ? 400 : rest);
	} else if (contains_ci(e->url, t)) {
		sc = 1000;
	} else if (contains_ci(e->title, t)) {
		sc = 600;
	} else {
		return -1;
	}
	sc += (int)(e->visits > 50 ? 50 : e->visits) * 20;
	sc += age >= 500 ? 0 : (int)(500 - age);
	return sc;
}

static void sug_lower(char *t, unsigned int cap)
{
	unsigned int k;

	for (k = 0; sug_typed[k] && k + 1 < cap; k++)
		t[k] = lc(sug_typed[k]);
	t[k] = '\0';
}

static void sug_refresh(void)
{
	char t[NGUI_INPUT_MAX];
	int sc[SUG_MAX], i, j;
	unsigned int next = hist_next_stamp();

	sug_lower(t, sizeof(t));
	sug_n = 0;
	for (i = 0; i < hist_n; i++) {
		int s = hist_score(&hist_tab[i], t, next);

		if (s < 0)
			continue;
		j = sug_n;
		if (j == SUG_MAX) {
			if (sc[SUG_MAX - 1] >= s)
				continue;
			j = SUG_MAX - 1;
		}
		while (j > 0 && sc[j - 1] < s) {
			sc[j] = sc[j - 1];
			sug_idx[j] = sug_idx[j - 1];
			j--;
		}
		sc[j] = s;
		sug_idx[j] = i;
		if (sug_n < SUG_MAX)
			sug_n++;
	}
	if (sug_sel >= sug_n)
		sug_sel = -1;
}

/* Complete the typed text inline to the next '/' of the best prefix match. */
static void sug_inline(void)
{
	char t[NGUI_INPUT_MAX];
	const char *url, *rest;
	unsigned int L, start, end, hs, tn, n = 0;
	unsigned int next = hist_next_stamp();
	int i, best = -1, best_sc = -1, at = 0;

	sug_lower(t, sizeof(t));
	L = s_len(t);
	if (!L)
		return;
	for (i = 0; i < hist_n; i++) {
		int a = hist_prefix_at(hist_tab[i].url, t), s;

		if (a < 0)
			continue;
		s = hist_score(&hist_tab[i], t, next);
		if (s > best_sc) {
			best_sc = s;
			best = i;
			at = a;
		}
	}
	if (best < 0)
		return;
	url = hist_tab[best].url;
	rest = url + at;
	/* Typing the scheme ("htt") completes past "https://", not to it. */
	hs = at == 0 ? url_scheme_len(url) : 0;
	start = L > hs ? L : hs;
	end = start;
	while (rest[end] && rest[end] != '/')
		end++;
	if (rest[end] == '/')
		end++;
	tn = s_len(sug_typed);
	if (end <= L || tn + (end - L) + 1 >= NGUI_INPUT_MAX)
		return;
	s_append(ac_text, &n, sug_typed, sizeof(ac_text));
	for (; L < end && n + 1 < sizeof(ac_text); L++)
		ac_text[n++] = rest[L];
	ac_text[n] = '\0';
	s_copy(ac_url, url, (unsigned int)at + end + 1);
	ngui_input_set(&url_in, ac_text);
	url_in.anchor = tn;     /* select the completed part */
}

static void sug_close(void)
{
	sug_open = 0;
	sug_sel = -1;
	ac_text[0] = '\0';
}

static int sug_visible(void)
{
	return sug_open && sug_n > 0 && ngui_focus(&ui) == ID_URL;
}

/* Returns whether the bar has the focus; a fresh focus (a click, Ctrl+L, the
 * start page) lists the top sites until something is typed. */
static int sug_focus_check(void)
{
	int focused = ngui_focus(&ui) == ID_URL;

	if (focused && !url_had_focus) {
		sug_typed[0] = '\0';
		sug_close();
		sug_open = 1;
		sug_refresh();
	}
	url_had_focus = focused;
	return focused;
}

static void url_submit(unsigned int *action)
{
	if (ac_text[0] && s_eq(url_in.text, ac_text))
		s_copy(click_url, ac_url, sizeof(click_url));
	*action |= ACT_NAV;
	sug_close();
}

/* The bar text changed through typing or editing. */
static void sug_changed(void)
{
	unsigned int pl = s_len(sug_typed);
	int grew = url_in.len > pl && url_in.cursor == url_in.len &&
		   !memcmp(url_in.text, sug_typed, pl);

	s_copy(sug_typed, url_in.text, sizeof(sug_typed));
	ac_text[0] = '\0';
	sug_sel = -1;
	sug_open = 1;
	sug_refresh();
	if (grew)
		sug_inline();
}

/* Ctrl+L: focus the address bar with its whole text selected, so typing
 * replaces the URL at once (the field's Ctrl+A selection). */
static void url_focus_select_all(void)
{
	ngui_set_focus(&ui, ID_URL);
	url_in.anchor = 0;
	url_in.cursor = url_in.len;
	url_in.dragging = 0;
	ngui_invalidate(&ui);
}

/* Keys for the list, taken off the queue before the text field sees them.
 * Only a leading run is handled; the rest goes to the field. */
static void sug_keys(void)
{
	int k;

	while ((k = ngui_key_peek(&ui)) != 0) {
		if (k == 0x0C) {        /* Ctrl+L again: reselect the URL */
			ngui_key(&ui);
			url_focus_select_all();
		} else if ((k == NGUI_KEY_DOWN || k == NGUI_KEY_UP) && sug_n) {
			ngui_key(&ui);
			if (!sug_open) {
				sug_open = 1;
				continue;
			}
			if (sug_sel < 0)
				s_copy(sug_restore, url_in.text,
				       sizeof(sug_restore));
			if (k == NGUI_KEY_DOWN)
				sug_sel = sug_sel + 1 < sug_n ? sug_sel + 1 : -1;
			else
				sug_sel = sug_sel < 0 ? sug_n - 1 : sug_sel - 1;
			ngui_input_set(&url_in, sug_sel >= 0 ?
				       hist_tab[sug_idx[sug_sel]].url :
				       sug_restore);
		} else if (k == NGUI_KEY_ESC && sug_visible()) {
			ngui_key(&ui);
			if (sug_sel >= 0)
				ngui_input_set(&url_in, sug_restore);
			else if (ac_text[0] && s_eq(url_in.text, ac_text))
				ngui_input_set(&url_in, sug_typed);
			sug_close();
		} else if (k == NGUI_KEY_DELETE && sug_visible() &&
			   sug_sel >= 0) {
			ngui_key(&ui);
			hist_forget(sug_idx[sug_sel]);
			ngui_input_set(&url_in, sug_restore);
			sug_sel = -1;
			sug_refresh();
		} else {
			break;
		}
	}
}

/* A press on a row of last frame's list opens it; any press on the list is
 * swallowed so the page underneath does not see it. */
static void sug_click(unsigned int *action)
{
	int row;

	if (!(ui.pressed & 1) || !sug_rect.w ||
	    !ngui_rect_contains(&sug_rect, ui.press_x, ui.press_y))
		return;
	row = (ui.press_y - sug_rect.y - 1) / SUG_ROW_H;
	if (row >= 0 && row < sug_n) {
		s_copy(click_url, hist_tab[sug_idx[row]].url,
		       sizeof(click_url));
		*action |= ACT_NAV;
		sug_close();
	}
	ui.pressed = 0;
}

static void draw_suggest(struct ngui_rect page)
{
	struct ngui_rect r;
	int i, rows = sug_n, hover = -1;

	r.x = url_rect.x;
	r.y = url_rect.y + url_rect.h + 1;
	r.w = url_rect.w < 320 ? 320 : url_rect.w;
	if (r.x + r.w > ui.w - 2)
		r.w = ui.w - 2 - r.x;
	while (rows > 0 && r.y + rows * SUG_ROW_H + 2 > page.y + page.h)
		rows--;
	if (rows <= 0 || r.w < 60) {
		sug_rect.w = 0;
		return;
	}
	r.h = rows * SUG_ROW_H + 2;
	sug_rect = r;
	if (ui.inside && ngui_rect_contains(&r, ui.mouse_x, ui.mouse_y)) {
		hover = (ui.mouse_y - r.y - 1) / SUG_ROW_H;
		ngui_set_cursor(&ui, CURSOR_POINTER);
		ngui_hot_rect(&ui, r);
	}
	ngui_fill_rect(&ui, r, ui.theme.border);
	for (i = 0; i < rows; i++) {
		const struct hist_ent *e = &hist_tab[sug_idx[i]];
		struct ngui_rect rr = {r.x + 1, r.y + 1 + i * SUG_ROW_H,
				       r.w - 2, SUG_ROW_H};
		struct ngui_rect tr = {rr.x + 8, rr.y, rr.w - 16, rr.h};
		unsigned short bg = i == sug_sel ? ui.theme.selection :
				    i == hover ? ui.theme.panel_alt :
				    ui.theme.panel;

		if (i == hover)
			ngui_hot_rect(&ui, rr);
		ngui_fill_rect(&ui, rr, bg);
		ngui_text_ellipsis(&ui, tr, tr.x, rr.y + 2,
				   e->title[0] ? e->title : e->url,
				   ui.theme.text);
		ngui_text_ellipsis(&ui, tr, tr.x, rr.y + 18, e->url,
				   i == sug_sel ? ui.theme.text :
				   ui.theme.text_dim);
	}
}

static void ctx_close(void);
static void ctx_open_from_right(struct ngui_rect page);
static void ctx_press(struct ngui_rect page);
static void draw_context(void);

static void draw_toolbar(struct ngui_rect r, unsigned int *action)
{
	int x = r.x + 4, y = r.y + 4, h = 22;
	int compact = r.w < 560;
	int go_w = r.w < 420 ? 32 : 42;
	int in_x, in_w, res;

	ngui_fill_rect(&ui, r, ui.theme.panel);
	ngui_fill_rect(&ui, (struct ngui_rect){r.x, r.y + r.h - 1, r.w, 1},
		       ui.theme.border);

	if (ngui_icon_button(&ui, ID_BACK, (struct ngui_rect){x, y, 28, h},
			     NGUI_ICON_CHEVRON_LEFT))
		*action |= ACT_BACK;
	x += 32;
	if (!compact) {
		if (ngui_icon_button(&ui, ID_FORWARD,
				     (struct ngui_rect){x, y, 28, h},
				     NGUI_ICON_CHEVRON_RIGHT))
			*action |= ACT_FORWARD;
		x += 32;
	}
	if (ngui_icon_button(&ui, ID_RELOAD, (struct ngui_rect){x, y, 28, h},
			     NGUI_ICON_REFRESH))
		*action |= ACT_RELOAD;
	x += 32;
	if (!compact) {
		if (ngui_icon_button(&ui, ID_HOME,
				     (struct ngui_rect){x, y, 28, h},
				     NGUI_ICON_HOME))
			*action |= ACT_HOME;
		x += 32;
	}

	dl_button_rect = (struct ngui_rect){x, y, 28, h};
	if (ngui_icon_button(&ui, ID_DOWNLOADS, dl_button_rect,
			     NGUI_ICON_DOWNLOAD)) {
		dl_panel_open = !dl_panel_open;
		if (dl_panel_open) {
			dl_unseen = 0;
			ctx_close();
			sug_close();
			ngui_set_focus(&ui, 0);
		}
		ngui_invalidate(&ui);
	}
	if (dl_active >= 0) {
		int p = dl_percent();

		if (p < 0)
			p = 0;
		ngui_progress_bar(&ui, (struct ngui_rect){
			dl_button_rect.x + 3,
			dl_button_rect.y + dl_button_rect.h - 4,
			dl_button_rect.w - 6, 2}, p, 100);
	}
	if (dl_unseen && !dl_panel_open)
		ngui_fill_rect(&ui, (struct ngui_rect){
			dl_button_rect.x + dl_button_rect.w - 6,
			dl_button_rect.y + 2, 4, 4}, ui.theme.accent);
	x += 32;

	in_x = x + 2;
	in_w = r.x + r.w - 6 - go_w - 4 - in_x;
	if (in_w < 60)
		in_w = 60;
	url_rect = (struct ngui_rect){in_x, y, in_w, h};
	if (sug_focus_check())
		sug_keys();
	res = ngui_text_input(&ui, ID_URL, url_rect, &url_in);
	sug_focus_check();      /* a click into the bar focuses it here */
	if (res & NGUI_INPUT_CHANGED)
		sug_changed();
	if (res & NGUI_INPUT_SUBMIT)
		url_submit(action);
	if (res & NGUI_INPUT_CANCEL)
		ngui_set_focus(&ui, 0);
	if (ngui_button(&ui, ID_GO,
			(struct ngui_rect){r.x + r.w - 4 - go_w, y, go_w, h},
			"Go"))
		url_submit(action);
	if (!sug_focus_check())
		sug_close();
}

static int hover_target(void);

static int page_hover_node(void)
{
	if (!ui.inside || ctx_open || dl_panel_open)
		return 0;
	if (ui.mouse_x < page_rect.x ||
	    ui.mouse_x >= page_rect.x + page_rect.w - page_gutter ||
	    ui.mouse_y < page_rect.y ||
	    ui.mouse_y >= page_rect.y + page_rect.h)
		return 0;
	/* find_hit() only records links and form controls.  The cursor and
	 * the status line also need the ordinary box under the pointer, so a
	 * CSS `cursor: pointer` on a <summary> (the tagesschau hamburger) or
	 * any other clickable element changes the pointer. */
	{
		int h = hover_target();

		return h < 0 ? 0 : h;
	}
}

static void blit_page_rect(int x, int y, int w, int h,
			   unsigned short *src, int sw)
{
	int row;

	if (!src || w <= 0 || h <= 0)
		return;
	for (row = 0; row < h; row++) {
		unsigned short *s = src + (y + row) * sw + x;
		unsigned short *d = ui.px + (y + row) * ui.w + x;
		int i = 0;

		for (; i + 1 < w; i += 2)
			*(unsigned int *)(d + i) = *(unsigned int *)(s + i);
		if (i < w)
			d[i] = s[i];
	}
}

static void blit_page(struct ngui_rect page, unsigned short *src, int sw)
{
	blit_page_rect(page.x, page.y, page.w, page.h, src, sw);
}

/* Pointer position over an inner scroll container: the innermost one (the
 * smallest box, later in the document on ties) that can scroll and holds the
 * pointer.  -1 when none. */
static int inner_scroll_target(struct ngui *ui, int allow_largest)
{
	int i, best = -1, best_area = 0, best_largest = -1;
	int largest_area = 0;

	if (!node_scroll_top || !node_scroll_view)
		return -1;
	for (i = 1; (unsigned int)i < doc.nnode && i < BR_MAX_NODES; i++) {
		struct br_layout_box *b;
		int area;
		int inside;

		if (!node_scroll_view[i] ||
		    node_scroll_h[i] <= node_scroll_view[i])
			continue;
		if (!layout_boxes[i].valid)
			continue;
		b = &layout_boxes[i];
		area = b->w * b->h;
		inside = ui->inside &&
			 ui->mouse_x >= b->x && ui->mouse_x < b->x + b->w &&
			 ui->mouse_y >= b->y && ui->mouse_y < b->y + b->h;
		if (inside && (best < 0 || area <= best_area)) {
			best = i;
			best_area = area;
		}
		if (allow_largest && b->y + b->h > page_rect.y &&
		    b->y < page_rect.y + page_rect.h && area > largest_area) {
			best_largest = i;
			largest_area = area;
		}
	}
	return best >= 0 ? best : best_largest;
}

/* Wheel/touchpad scroll over an inner scroll container; any remainder
 * (scrolling past the end) stays in ui->scroll_y for the page. */
static void inner_scroll_wheel(struct ngui *ui)
{
	int i = inner_scroll_target(ui, 0);
	int dy = ui->scroll_y;
	int max, old, ny;

	if (i < 0 || !dy)
		return;
	max = node_scroll_h[i] - node_scroll_view[i];
	old = node_scroll_top[i];
	ny = old + dy;
	if (ny < 0)
		ny = 0;
	if (ny > max)
		ny = max;
	if (ny == old)
		return;
	node_scroll_top[i] = ny;
	ui->scroll_y -= ny - old;
	browser_scroll_changed();
	ngui_invalidate(ui);
}

/* PageUp/PageDown scroll the container under the pointer (else the largest
 * visible scroll container) before falling back to the page. */
static int inner_scroll_keys(struct ngui *ui)
{
	int k = ngui_key_peek(ui);
	int i, delta;

	if (k != NGUI_KEY_PAGE_UP && k != NGUI_KEY_PAGE_DOWN)
		return 0;
	i = inner_scroll_target(ui, 1);
	if (i < 0)
		return 0;
	delta = node_scroll_view[i] - 22;
	if (delta < 22)
		delta = 22;
	if (k == NGUI_KEY_PAGE_UP)
		delta = -delta;
	{
		int max = node_scroll_h[i] - node_scroll_view[i];
		int ny = node_scroll_top[i] + delta;

		if (ny < 0)
			ny = 0;
		if (ny > max)
			ny = max;
		if (ny == node_scroll_top[i])
			return 0;
		node_scroll_top[i] = ny;
	}
	browser_scroll_changed();
	ngui_key(ui);
	ngui_invalidate(ui);
	return 1;
}

static void draw_page(struct ngui_rect page)
{
	int left, right, ch;
	int old_panel, old_dim;
	unsigned short *saved_px;
	unsigned short page_bg = page_light ? 0xFFFF : ui.theme.bg;
	int saved_w, saved_h, use_buf;
	unsigned int t0 = u_ticks_ms();

	page_rect = page;
	page_frame_dirty = 1;
	page_frame_rect = page;
	{
		unsigned int root = doc.nnode > 1 ?
			br_find_tag(&doc, BR_TAG_HTML) : 0;
		unsigned int body = doc.nnode > 1 ?
			br_find_tag(&doc, BR_TAG_BODY) : 0;
		struct br_style bs;
		int bg_found = 0;

		int collapse_overflow = 0;

		if (root) {
			style_for_node(root - 1, &bs);
			if (bs.has_bg) {
				page_bg = bs.bg;
				bg_found = 1;
			}
			if (bs.overflow_hidden)
				collapse_overflow = 1;
		}
		if (body) {
			style_for_node(body - 1, &bs);
			if (bs.has_bg) {
				page_bg = bs.bg;
				bg_found = 1;
			}
			if (bs.overflow_hidden)
				collapse_overflow = 1;
		}
		/* An html/body overflow:hidden app shell (Pankow) has no
		 * viewport scrollbar; use the full canvas width like Chrome. */
		/* The browser paints no page scrollbar; Chrome's overlay
		 * scrollbars do not consume layout width either. */
		page_gutter = 0;
		(void)collapse_overflow;
		/* No canvas colour, but the author made the text dark
		 * (Infima's light theme: `--ifm-background-color:
		 * transparent` on html, #1c1e21 text): the page expects the
		 * white canvas of a normal browser, and dark text on the
		 * dark default canvas is unreadable.  Mid-grey counts too:
		 * Hacker News sets #828282 body text on a white page;
		 * text meant for a dark background is light (> ~200). */
		if (!bg_found && !page_light && (body || root) &&
		    bs.color != ui.theme.text) {
			unsigned int c = bs.color;
			unsigned int lum = ((c >> 11) & 31) * 8 * 299 +
					   ((c >> 5) & 63) * 4 * 587 +
					   (c & 31) * 8 * 114;

			if (lum < 150 * 1000)
				page_bg = 0xFFFF;
		}
	}
	if (page_backbuf && pagebuf_w == ui.w && pagebuf_h == ui.h &&
	    page_cache_valid && layout_valid && !paint_dirty_valid &&
	    !ui.pressed && !(ui.buttons & 1) && !ui.released &&
	    !(ui.scroll_y &&
	      ngui_rect_contains(&page, ui.mouse_x, ui.mouse_y)) &&
	    page_scroll.offset == page_cache_scroll &&
	    page_cache_nnode == doc.nnode &&
	    page_cache_x == page.x && page_cache_y == page.y &&
	    page_cache_w == page.w && page_cache_h == page.h) {
		/* A cached page is still in ui.px unless an in-page popup
		 * (URL suggestions, downloads, context menu) was drawn over
		 * it on the previous frame or is drawn this frame.  A pure
		 * toolbar/status redraw then needs no page copy or present. */
		if (page_overlay_prev || sug_visible() || dl_panel_open ||
		    ctx_open) {
			blit_page(page, page_backbuf, pagebuf_w);
		} else {
			page_frame_dirty = 0;
		}
		if (img_stat_n)
			img_stat_paint += u_ticks_ms() - t0;
		return;
	}
	saved_px = ui.px;
	saved_w = ui.w;
	saved_h = ui.h;
	use_buf = page_backbuf && pagebuf_w == ui.w && pagebuf_h == ui.h;
	/* No gutter of our own: the body's UA margin provides it.  A page
	 * that can scroll keeps the right gutter clear for the scrollbar
	 * (page_rect.w - page_gutter); an app-shell page with overflow:hidden
	 * has no scrollbar and uses the full width. */
	left = page.x;
	right = page.x + page.w - page_gutter;
	if (paint_dirty_valid && use_buf && layout_valid &&
	    !ui.scroll_y && !ui.scroll_x &&
	    left == layout_left && right == layout_right &&
	    layout_nnode == doc.nnode &&
	    page_cache_nnode == doc.nnode &&
	    page_scroll.offset == page_cache_scroll &&
	    page_cache_x == page.x && page_cache_y == page.y &&
	    page_cache_w == page.w && page_cache_h == page.h) {
		struct ngui_rect dr = paint_dirty_rect;
		int x0 = dr.x > page.x ? dr.x : page.x;
		int y0 = dr.y > page.y ? dr.y : page.y;
		int x1 = dr.x + dr.w;
		int y1 = dr.y + dr.h;

		if (x1 > page.x + page.w)
			x1 = page.x + page.w;
		if (y1 > page.y + page.h)
			y1 = page.y + page.h;
		dr = (struct ngui_rect){x0, y0, x1 - x0, y1 - y0};
		paint_dirty_valid = 0;
		if (dr.w <= 0 || dr.h <= 0) {
			page_frame_dirty = 0;
			if (img_stat_n)
				img_stat_paint += u_ticks_ms() - t0;
			return;
		}
		ui.px = page_backbuf;
		ui.w = pagebuf_w;
		ui.h = pagebuf_h;
		ngui_fill_rect(&ui, dr, page_bg);
		render_bg = page_bg;
		ngui_push_clip(&ui, dr);
		render_page(left, right, page.y - page_scroll.offset);
		ngui_pop_clip(&ui);
		ui.px = saved_px;
		ui.w = saved_w;
		ui.h = saved_h;
		blit_page_rect(dr.x, dr.y, dr.w, dr.h, page_backbuf,
			       pagebuf_w);
		page_cache_valid = 1;
		page_cache_scroll = page_scroll.offset;
		page_cache_nnode = doc.nnode;
		page_cache_x = page.x;
		page_cache_y = page.y;
		page_cache_w = page.w;
		page_cache_h = page.h;
		page_frame_dirty = 1;
		page_frame_rect = dr;
		if (img_stat_n)
			img_stat_paint += u_ticks_ms() - t0;
		return;
	}
	paint_dirty_valid = 0;
	ngui_fill_rect(&ui, page, page_bg);
	render_bg = page_bg;
	if (!doc.nnode || (page_loading && doc.nnode <= 1)) {
		const char *s = page_loading ? "Loading..." : "No page";
		int w = (int)ngui_text_width_ui(&ui, s);
		ngui_text(&ui, page.x + (page.w - w) / 2,
			  page.y + page.h / 2 - 8, s, ui.theme.text_dim);
		page_scroll.content_h = 0;
		page_scroll.view_h = page.h;
		page_cache_valid = 0;
		return;
	}
	if (page.w < 40 || page.h < 40) {
		page_cache_valid = 0;
		return;
	}

	if (use_buf) {
		ui.px = page_backbuf;
		ui.w = pagebuf_w;
		ui.h = pagebuf_h;
		ngui_fill_rect(&ui, page, page_bg);
	}

	if (!layout_valid || left != layout_left || right != layout_right ||
	    layout_nnode != doc.nnode) {
		unsigned int tm = u_ticks_ms();

		layout_view_h = page.h;
		layout_content_h = measure_page(left, right);
		if (img_stat_n)
			img_stat_reflow += u_ticks_ms() - tm;
		layout_valid = 1;
		layout_left = left;
		layout_right = right;
		layout_nnode = doc.nnode;
		/* Scripts that measured before any layout (offsetWidth on
		 * mount) get a resize event once real boxes exist, and again
		 * whenever the page width changes. */
		if (js_browser_active() && right - left != resize_sent_w)
			resize_pending = 1;
	}
	ch = layout_content_h;
	page_scroll.content_h = ch;
	page_scroll.view_h = page.h;
	if (!fragment_scrolled) {
		const char *h = page_url;

		fragment_scrolled = 1;
		while (*h && *h != '#')
			h++;
		if (*h == '#') {
			int y = fragment_y(h + 1);

			if (y >= 0)
				ngui_scroll_to(&page_scroll, y);
		}
	}
	t0 = u_ticks_ms();
	{
		int old_page_scroll = page_scroll.offset;

		ngui_scroll_begin(&ui, page, &page_scroll);
		inner_scroll_wheel(&ui);
		ngui_scroll_wheel(&ui, page, &page_scroll);
		render_page(left, right, page.y - page_scroll.offset);
		old_panel = ui.theme.panel_alt;
		old_dim = ui.theme.text_dim;
		ui.theme.panel_alt = 0xC618;
		ui.theme.text_dim = 0x8410;
		ngui_scroll_end(&ui, page, &page_scroll);
		ui.theme.panel_alt = old_panel;
		ui.theme.text_dim = old_dim;
		if (page_scroll.offset != old_page_scroll)
			browser_scroll_changed();
	}

	if (use_buf) {
		ui.px = saved_px;
		ui.w = saved_w;
		ui.h = saved_h;
		blit_page(page, page_backbuf, pagebuf_w);
		page_cache_valid = 1;
		page_cache_scroll = page_scroll.offset;
		page_cache_nnode = doc.nnode;
		page_cache_x = page.x;
		page_cache_y = page.y;
		page_cache_w = page.w;
		page_cache_h = page.h;
	} else {
		page_cache_valid = 0;
	}
	if (img_stat_n)
		img_stat_paint += u_ticks_ms() - t0;
}

/* Lay the page out now, into the page back buffer, so scripts read real
 * boxes for nodes they just inserted.  Absolute/fixed boxes only get their
 * boxes in the painting pass, so this is a full render; the next frame
 * repaints the screen as usual.  Skipped while the page has never been
 * drawn (no viewport yet) or without the back buffer.
 *
 * The guard is a count per main-loop pass, not a time budget: a hover or
 * click handler (Bootstrap's tooltip does ~6 write/read rounds) must get
 * correct geometry even on the ION, where one re-layout of cloudron.io
 * takes longer than any reasonable per-window budget; only a script that
 * keeps writing and reading in one pass falls back to the last layout. */
#define FORCE_LAYOUT_PER_PASS 8
static int force_layout_count;

static void js_force_layout_pass_reset(void)
{
	force_layout_count = 0;
}

static void js_force_layout(void)
{
	static int busy;
	unsigned short *saved_px = ui.px;
	int saved_w = ui.w, saved_h = ui.h;
	struct ngui_rect page = page_rect;

	if (busy || !page_backbuf || pagebuf_w != ui.w ||
	    pagebuf_h != ui.h || page.w < 40 || page.h < 40 ||
	    layout_right <= layout_left ||
	    force_layout_count >= FORCE_LAYOUT_PER_PASS)
		return;
	force_layout_count++;
	busy = 1;
	ui.px = page_backbuf;
	layout_view_h = page.h;
	layout_content_h = measure_page(layout_left, layout_right);
	layout_valid = 1;
	layout_nnode = doc.nnode;
	ngui_push_clip(&ui, page);
	render_page(layout_left, layout_right, page.y - page_scroll.offset);
	ngui_pop_clip(&ui);
	ui.px = saved_px;
	ui.w = saved_w;
	ui.h = saved_h;
	page_cache_valid = 0;
	ngui_invalidate(&ui);
	busy = 0;
}

static void draw_status(struct ngui_rect r)
{
	static char msg[BR_URL_MAX + 32];   /* leaf: off the 128 KB stack */
	unsigned int n = 0;
	int hover = page_hover_node();
	unsigned short color;
	const char *kind;

	ngui_fill_rect(&ui, r, ui.theme.panel);
	ngui_fill_rect(&ui, (struct ngui_rect){r.x, r.y, r.w, 1},
		       ui.theme.border);
	/* Only a real link target is shown: a form control, or an element
	 * that is merely clickable through a script listener (google.com's
	 * jsaction wrapper around its search field), is not a link. */
	if (hover && !br_href(&doc, (unsigned int)hover))
		hover = 0;
	if (hover) {
		const char *href = br_href(&doc, (unsigned int)hover);
		char url[BR_URL_MAX];
		if (resolve_link(page_url, href, url, sizeof(url)) == 0) {
			s_append(msg, &n, "Link: ", sizeof(msg));
			s_append(msg, &n, url, sizeof(msg));
		} else {
			s_copy(msg, "Link", sizeof(msg));
		}
		color = ui.theme.accent;
	} else if (status_text[0]) {
		s_copy(msg, status_text, sizeof(msg));
		color = status_error ? ui.theme.error : ui.theme.text;
	} else if (page_title[0]) {
		s_copy(msg, page_title, sizeof(msg));
		color = ui.theme.text;
	} else {
		s_copy(msg, "Ready", sizeof(msg));
		color = ui.theme.text_dim;
	}
	kind = s_eq(page_url, "about:home") ? "HOME" :
	       page_is_local ? "FILE" :
	       (starts_with(page_url, "https://") ? "HTTPS" : "HTTP");
	ngui_text_ellipsis(&ui, r, r.x + 6, r.y + 1, msg, color);
	{
		int kw = (int)ngui_text_width_ui(&ui, kind);
		ngui_text(&ui, r.x + r.w - 6 - kw, r.y + 1, kind,
			  ui.theme.text_dim);
	}
}

/* ---- downloads panel -------------------------------------------------- */

static int dl_order[DL_MAX], dl_order_n;

static void dl_order_build(void)
{
	int i, j;

	dl_order_n = 0;
	for (i = 0; i < DL_MAX; i++)
		if (dl_tab[i].used)
			dl_order[dl_order_n++] = i;
	for (i = 1; i < dl_order_n; i++) {
		int key = dl_order[i];
		unsigned int stamp = dl_tab[key].stamp;

		for (j = i - 1; j >= 0 &&
		     dl_tab[dl_order[j]].stamp < stamp; j--)
			dl_order[j + 1] = dl_order[j];
		dl_order[j + 1] = key;
	}
}

static void dl_size_text(unsigned int size, char *out, unsigned int cap)
{
	if (size >= 1024u * 1024u)
		snprintf(out, cap, "%u.%u MB", size / (1024u * 1024u),
			 (size % (1024u * 1024u)) * 10 / (1024u * 1024u));
	else if (size >= 1024u)
		snprintf(out, cap, "%u KB", size / 1024u);
	else
		snprintf(out, cap, "%u bytes", size);
}

static void dl_ent_label(const struct dl_ent *e, char *out, unsigned int cap)
{
	char base[16], ext[8];

	if (e->name[0]) {
		s_copy(out, e->name, cap);
		return;
	}
	dl_url_name(e->url, "", base, sizeof(base), ext, sizeof(ext));
	if (ext[0])
		snprintf(out, cap, "%s.%s", base, ext);
	else
		s_copy(out, base, cap);
}

static void dl_ent_status(const struct dl_ent *e, char *out,
			  unsigned int cap)
{
	char size[24];

	switch (e->state) {
	case DL_QUEUED:
		s_copy(out, "Queued", cap);
		break;
	case DL_RUNNING: {
		int p = dl_percent();

		if (p >= 0) {
			snprintf(out, cap, "Downloading %d%%", p);
		} else {
			dl_size_text(e->got, size, sizeof(size));
			snprintf(out, cap, "Downloading %s", size);
		}
		break;
	}
	case DL_SAVING:
		s_copy(out, "Saving...", cap);
		break;
	case DL_DONE:
		dl_size_text(e->size, size, sizeof(size));
		snprintf(out, cap, "Saved - %s", size);
		break;
	default:
		if (e->err[0])
			snprintf(out, cap, "Failed: %s", e->err);
		else
			s_copy(out, "Failed", cap);
		break;
	}
}

static void dl_panel_layout(struct ngui_rect page)
{
	int w = DL_PANEL_W, rows, avail, h, x, y;

	dl_order_build();
	rows = dl_order_n;
	if (rows > DL_PANEL_ROWS)
		rows = DL_PANEL_ROWS;
	avail = (page.h - 46) / DL_ROW_H;
	if (avail < 0)
		avail = 0;
	if (rows > avail)
		rows = avail;
	dl_panel_rows = rows;
	if (w > page.w - 16)
		w = page.w - 16;
	if (w < 120)
		w = 120;
	h = 36 + (rows ? rows * DL_ROW_H : 28) + 6;
	if (h > page.h - 8)
		h = page.h - 8;
	x = dl_button_rect.x + dl_button_rect.w - w;
	if (x + w > page.x + page.w - 4)
		x = page.x + page.w - 4 - w;
	if (x < page.x + 4)
		x = page.x + 4;
	y = page.y + 2;
	dl_panel_rect = (struct ngui_rect){x, y, w, h};
	dl_clear_rect = (struct ngui_rect){x + w - 54, y + 6, 46, 20};
}

static void dl_panel_press(struct ngui_rect page)
{
	if (!dl_panel_open || !ui.pressed)
		return;
	dl_panel_layout(page);
	if (ngui_rect_contains(&dl_panel_rect, ui.press_x, ui.press_y)) {
		if (ngui_rect_contains(&dl_clear_rect, ui.press_x, ui.press_y))
			dl_clear_history();
		ui.pressed = ui.released = 0;
		return;
	}
	if (!ngui_rect_contains(&dl_button_rect, ui.press_x, ui.press_y)) {
		dl_panel_open = 0;
		ngui_invalidate(&ui);
		if (ngui_rect_contains(&page, ui.press_x, ui.press_y))
			ui.pressed = ui.released = 0;
	}
}

static void draw_downloads(struct ngui_rect page)
{
	int i;

	if (!dl_panel_open)
		return;
	dl_panel_layout(page);
	if (ui.inside && ngui_rect_contains(&dl_panel_rect, ui.mouse_x,
					    ui.mouse_y)) {
		ngui_set_cursor(&ui, CURSOR_DEFAULT);
		ngui_hot_rect(&ui, dl_panel_rect);
	}
	if (dl_history_count() > 0 && ui.inside &&
	    ngui_rect_contains(&dl_clear_rect, ui.mouse_x, ui.mouse_y))
		ngui_set_cursor(&ui, CURSOR_POINTER);
	ngui_fill_rect(&ui, dl_panel_rect, ui.theme.border);
	ngui_fill_rect(&ui, (struct ngui_rect){dl_panel_rect.x + 1,
			dl_panel_rect.y + 1, dl_panel_rect.w - 2,
			dl_panel_rect.h - 2}, ui.theme.panel);
	ngui_text_styled(&ui, dl_panel_rect.x + 10, dl_panel_rect.y + 8,
			 "Downloads", 9, ui.theme.text, 1, 1);
	if (dl_history_count() > 0) {
		int cw = (int)ngui_text_width_ui(&ui, "Clear");
		int hot = ui.inside && ngui_rect_contains(&dl_clear_rect,
							  ui.mouse_x,
							  ui.mouse_y);

		if (hot)
			ngui_hot_rect(&ui, dl_clear_rect);
		ngui_text(&ui, dl_clear_rect.x + (dl_clear_rect.w - cw) / 2,
			  dl_clear_rect.y + 1, "Clear",
			  hot ? ui.theme.accent : ui.theme.text_dim);
	}
	if (dl_order_n > dl_panel_rows && dl_panel_rows > 0 &&
	    dl_panel_rect.w > 260) {
		char more[24];
		int mw;

		snprintf(more, sizeof(more), "%d more", dl_order_n - dl_panel_rows);
		mw = (int)ngui_text_width_ui(&ui, more);
		ngui_text(&ui, dl_clear_rect.x - mw - 8, dl_clear_rect.y + 1,
			  more, ui.theme.text_dim);
	}
	if (!dl_order_n) {
		ngui_text(&ui, dl_panel_rect.x + 12,
			  dl_panel_rect.y + 40, "No downloads yet",
			  ui.theme.text_dim);
		return;
	}
	for (i = 0; i < dl_panel_rows; i++) {
		struct dl_ent *e = &dl_tab[dl_order[i]];
		struct ngui_rect rr = {dl_panel_rect.x + 1,
			dl_panel_rect.y + 30 + i * DL_ROW_H,
			dl_panel_rect.w - 2, DL_ROW_H};
		char name[DL_NAME_MAX], status[96];
		int hot = ui.inside &&
			ngui_rect_contains(&rr, ui.mouse_x, ui.mouse_y);
		enum ngui_icon icon = NGUI_ICON_DOWNLOAD;
		unsigned short icon_color = ui.theme.text_dim;

		dl_ent_label(e, name, sizeof(name));
		dl_ent_status(e, status, sizeof(status));
		if (e->state == DL_DONE) {
			icon = NGUI_ICON_FILE;
			icon_color = ui.theme.text_dim;
		} else if (e->state == DL_FAILED) {
			icon = NGUI_ICON_CLOSE;
			icon_color = ui.theme.error;
		} else {
			icon_color = ui.theme.accent;
		}
		ngui_fill_rect(&ui, rr, hot ? ui.theme.panel_alt : ui.theme.panel);
		if (hot)
			ngui_hot_rect(&ui, rr);
		ngui_icon(&ui, (struct ngui_rect){rr.x + 7, rr.y + 8, 20, 20},
			  icon, icon_color);
		ngui_text_ellipsis(&ui, rr, rr.x + 34, rr.y + 3, name,
				   ui.theme.text);
		ngui_text_ellipsis(&ui, rr, rr.x + 34, rr.y + 19, status,
				   e->state == DL_FAILED ? ui.theme.error :
				   ui.theme.text_dim);
		if (e->state == DL_RUNNING || e->state == DL_SAVING) {
			int p = dl_percent();
			int bw = rr.w - 42;

			if (p < 0)
				p = 0;
			ngui_progress_bar(&ui, (struct ngui_rect){
				rr.x + 34, rr.y + rr.h - 9, bw, 6}, p, 100);
		}
	}
}

static void page_hover_events(void);

/* Mouse cursor over the page: the hovered node's CSS `cursor` (inherited);
 * for `auto`, a hand over links, the I-beam over text fields, and the
 * progress arrow anywhere on the page while it is still loading.  The
 * toolbar's URL field sets its own I-beam through ngui. */
static int page_cursor_shape(void)
{
	int hover = page_hover_node();
	struct br_style st;

	if (!hover) {
		if (page_loading && ui.inside &&
		    ngui_rect_contains(&page_rect, ui.mouse_x, ui.mouse_y))
			return CURSOR_PROGRESS;
		return -1;
	}
	style_for_node((unsigned int)hover, &st);
	if (st.cursor != BR_CURSOR_AUTO)
		return (int)st.cursor - 1;
	if (br_href(&doc, (unsigned int)hover))
		return CURSOR_POINTER;
	if (form_is_control((unsigned int)hover)) {
		int k = form_kind_of((unsigned int)hover);

		if (form_disabled((unsigned int)hover))
			return CURSOR_DEFAULT;
		if (k == FORM_TEXT || k == FORM_PASSWORD ||
		    k == FORM_TEXTAREA)
			return CURSOR_TEXT;
		return -1;
	}
	if (page_loading)
		return CURSOR_PROGRESS;
	return -1;
}

static void page_cursor(void)
{
	int shape = page_cursor_shape();

	if (shape >= 0)
		ngui_set_cursor(&ui, shape);
}

/* Pointer motion that did not repaint the page (the page is recorded as one
 * inert hover region): keep the DOM hover events and the cursor shape live
 * without redrawing a whole page per mouse report. */
static void page_idle_hover(void)
{
	static int last_x = -1, last_y = -1;
	static unsigned int last_ms;
	unsigned int now;
	int shape;

	if (!layout_valid || !ui.inside || ui.buttons || ctx_open ||
	    dl_panel_open)
		return;
	if (ui.mouse_x == last_x && ui.mouse_y == last_y)
		return;
	now = u_ticks_ms();
	if (last_x != -1 && (unsigned int)(now - last_ms) < 30)
		return;
	last_ms = now;
	last_x = ui.mouse_x;
	last_y = ui.mouse_y;
	page_hover_events();
	if (ui.mouse_x < page_rect.x ||
	    ui.mouse_x >= page_rect.x + page_rect.w - page_gutter ||
	    ui.mouse_y < page_rect.y ||
	    ui.mouse_y >= page_rect.y + page_rect.h)
		return;
	shape = page_cursor_shape();
	if (shape >= 0 && shape != ui.cursor_sent &&
	    u_win_set_cursor(shape) == 0)
		ui.cursor_sent = shape;
}

static void draw(unsigned int *action)
{
	struct ngui_rect r = {0, 0, ui.w, ui.h};
	struct ngui_rect toolbar, status, page;







	toolbar = ngui_cut_top(&r, BR_TOOLBAR_H);
	status = ngui_cut_bottom(&r, BR_STATUS_H);
	page = r;
	if (sug_visible())
		sug_click(action);
	ctx_open_from_right(page);
	ctx_press(page);
	dl_panel_press(page);
	draw_toolbar(toolbar, action);
	draw_page(page);
	draw_status(status);
	page_cursor();
	/* The page is one inert hover region: motion over it cannot change
	 * anything but the cursor and the DOM hover events, which
	 * page_idle_hover() keeps live without a repaint.  The suggestion
	 * list, download panel and context menu draw after this and record
	 * their own regions on top. */
	ngui_hot_rect(&ui, page);
	if (sug_visible())
		draw_suggest(page);
	else
		sug_rect.w = 0;
	draw_downloads(page);
	draw_context();
	page_overlay_prev = sug_visible() || dl_panel_open || ctx_open;
	/* Every browser frame redraws the toolbar and status strips; the
	 * page is either cached and untouched, fully repainted, or partially
	 * repainted.  Explicit rects skip the full-canvas diff. */
	if (page_frame_dirty && page_frame_rect.x == page.x &&
	    page_frame_rect.y == page.y && page_frame_rect.w == page.w &&
	    page_frame_rect.h == page.h) {
		ngui_damage_rect(&ui, (struct ngui_rect){0, 0, ui.w,
							 ui.h});
	} else {
		ngui_damage_rect(&ui, toolbar);
		ngui_damage_rect(&ui, status);
		if (page_frame_dirty)
			ngui_damage_rect(&ui, page_frame_rect);
	}
}

static void redraw_now(void)
{
	unsigned int action = 0;

	ngui_begin(&ui);
	draw(&action);
	ngui_end(&ui);
}

static void handle_keys(unsigned int *action)
{
	int k, scrolled = 0;

	if (form_focus >= doc.nnode)
		form_focus = 0;
	if (form_focus && !ngui_focus(&ui)) {
		while ((k = ngui_key(&ui)) != 0)
			form_key(k);
		return;
	}
	/* Batch queued page keys: a slow full-page render must not make a
	 * held Page Down advance only once every few frames. */
	while (scrolled < 3 &&
	       (inner_scroll_keys(&ui) || ngui_scroll_keys(&ui, &page_scroll)))
		scrolled++;
	if (scrolled)
		ngui_invalidate(&ui);
	if (ngui_focus(&ui))
		return;
	while ((k = ngui_key(&ui)) != 0) {
		switch (k) {
		case NGUI_KEY_ESC:
			if (ctx_open) {
				ctx_close();
			} else if (dl_panel_open) {
				dl_panel_open = 0;
				ngui_invalidate(&ui);
			} else {
				*action |= ACT_CLOSE;
			}
			break;
		case NGUI_KEY_TAB:
			ngui_set_focus(&ui, ID_URL);
			break;
		case 0x0C:              /* Ctrl+L */
			url_focus_select_all();
			break;
		case 0x12:              /* Ctrl+R */
			*action |= ACT_RELOAD;
			break;
		case NGUI_KEY_BACKSPACE:
			*action |= ACT_BACK;
			break;
		case NGUI_KEY_UP:
			ngui_scroll_to(&page_scroll,
				       page_scroll.offset - 24);
			ngui_invalidate(&ui);
			break;
		case NGUI_KEY_DOWN:
			ngui_scroll_to(&page_scroll,
				       page_scroll.offset + 24);
			ngui_invalidate(&ui);
			break;
		case NGUI_KEY_HOME:
			ngui_scroll_to(&page_scroll, 0);
			ngui_invalidate(&ui);
			break;
		case NGUI_KEY_END:
			ngui_scroll_to(&page_scroll,
				       page_scroll.content_h -
				       page_scroll.view_h);
			ngui_invalidate(&ui);
			break;
		default:
			break;
		}
	}
}

static unsigned int form_ancestor(unsigned int node)
{
	unsigned int p = node;

	while (p && p < doc.nnode) {
		if (doc.nodes[p].tag == BR_TAG_FORM &&
		    doc.nodes[p].type == BR_NODE_ELEM)
			return p;
		p = doc.nodes[p].parent;
	}
	return 0;
}

static int form_descendant(unsigned int node, unsigned int form)
{
	unsigned int p = node;

	while (p && p < doc.nnode) {
		if (p == form)
			return 1;
		p = doc.nodes[p].parent;
	}
	return 0;
}

static void form_reset_form(unsigned int form)
{
	unsigned int i;

	for (i = 0; i < FORM_MAX; i++)
		if (form_states[i].used &&
		    form_descendant(form_states[i].node, form))
			form_states[i].used = 0;
	form_focus = 0;
	form_range_drag = 0;
}

static void form_url_append(char *dst, unsigned int *n, unsigned int cap,
			    const char *s)
{
	static const char hex[] = "0123456789ABCDEF";

	while (s && *s && *n + 1 < cap) {
		unsigned char c = (unsigned char)*s++;

		if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
		    (c >= '0' && c <= '9') || c == '-' || c == '_' ||
		    c == '.' || c == '~') {
			dst[(*n)++] = (char)c;
		} else if (c == ' ') {
			dst[(*n)++] = '+';
		} else if (*n + 3 < cap) {
			dst[(*n)++] = '%';
			dst[(*n)++] = hex[c >> 4];
			dst[(*n)++] = hex[c & 15];
		}
	}
	dst[*n] = '\0';
}

static void form_add_param(char *dst, unsigned int *n, unsigned int cap,
			   const char *name, const char *value, int *first)
{
	if (!name || !name[0])
		return;
	if (!*first && *n + 1 < cap)
		dst[(*n)++] = '&';
	*first = 0;
	form_url_append(dst, n, cap, name);
	if (*n + 1 < cap)
		dst[(*n)++] = '=';
	form_url_append(dst, n, cap, value ? value : "");
	dst[*n] = '\0';
}

static int form_submit_form(unsigned int node, int fire_event)
{
	unsigned int form = form_ancestor(node);
	char action[BR_URL_MAX], query[2048];
	unsigned int qn = 0, i;
	int first = 1, is_post = 0;
	const char *a, *method;

	if (!form)
		return 0;
	if (fire_event && !js_browser_event(form, "submit", 1, 1))
		return 0;
	method = br_find_attr(&doc, form, "method");
	if (method && (s_eq(method, "post") || s_eq(method, "POST")))
		is_post = 1;
	a = br_find_attr(&doc, form, "action");
	if (a && a[0]) {
		if (resolve_link(page_url, a, action, sizeof(action)) != 0)
			return 0;
	} else {
		s_copy(action, page_url, sizeof(action));
	}
	query[0] = '\0';
	for (i = 0; i < doc.nnode; i++) {
		struct br_node *nd = &doc.nodes[i];
		struct form_state *fs;
		const char *name;
		const char *value = "";

		if (nd->type != BR_NODE_ELEM || i == form ||
		    !form_descendant(i, form))
			continue;
		if (nd->tag != BR_TAG_INPUT && nd->tag != BR_TAG_TEXTAREA &&
		    nd->tag != BR_TAG_SELECT)
			continue;
		if (form_disabled(i))
			continue;
		name = br_find_attr(&doc, i, "name");
		if (!name || !name[0])
			continue;
		fs = form_get(i, 1);
		if (!fs)
			continue;
		if (nd->tag == BR_TAG_SELECT) {
			char opt[64];

			if (!form_option_text(i, fs->selected, opt,
					      sizeof(opt)))
				s_copy(opt, "", sizeof(opt));
			value = opt;
			{
				unsigned int c, oi = 0;

				for (c = nd->first; c;
				     c = doc.nodes[c].next) {
					if (doc.nodes[c].type != BR_NODE_ELEM ||
					    doc.nodes[c].tag != BR_TAG_OPTION)
						continue;
					if (oi == fs->selected) {
						const char *v =
							br_value(&doc, c);
						if (v && v[0])
							value = v;
						break;
					}
					oi++;
				}
			}
		} else if (nd->tag == BR_TAG_INPUT) {
			int kind = form_kind_of(i);

			if (kind == FORM_CHECKBOX || kind == FORM_RADIO) {
				if (!fs->checked)
					continue;
				value = br_value(&doc, i);
				if (!value || !value[0])
					value = "on";
			} else if (kind == FORM_SUBMIT || kind == FORM_RESET ||
				   kind == FORM_BUTTON) {
				if (i != node)
					continue;
				value = fs->value;
			} else {
				value = fs->value;
			}
		} else {
			value = fs->value;
		}
		form_add_param(query, &qn, sizeof(query), name, value, &first);
	}
	if (is_post) {
		if (action[0] == '/') {
			set_status("POST forms need an HTTP action URL", 1, 4000);
			ngui_invalidate(&ui);
			return 0;
		}
		if (qn >= sizeof(pending_post))
			qn = sizeof(pending_post) - 1;
		if (qn)
			memcpy(pending_post, query, qn);
		pending_post[qn] = '\0';
		pending_post_len = qn;
		pending_post_is = 1;
	} else {
		pending_post_len = 0;
		pending_post_is = 0;
		if (qn) {
			unsigned int an = s_len(action);

			if (an + qn + 2 < sizeof(action)) {
				action[an++] = strchr(action, '?') ? '&' : '?';
				action[an] = '\0';
				s_copy(action + an, query,
				       sizeof(action) - an);
			}
		}
	}
	s_copy(pending_url, action, sizeof(pending_url));
	pending_action |= ACT_NAV;
	cancel_fetch = 1;
	ngui_invalidate(&ui);
	return 1;
}

static void form_reset_event(unsigned int form)
{
	if (form && !js_browser_event(form, "reset", 1, 1))
		return;
	if (form)
		form_reset_form(form);
	else
		form_reset_state();
	form_dirty = 0;
	layout_valid = 0;
	ngui_invalidate(&ui);
}

static void form_blur(void)
{
	unsigned int node = form_focus;

	form_focus = 0;
	if (node && form_dirty) {
		form_dirty = 0;
		js_browser_event(node, "change", 1, 0);
	}
}

/* Map a pointer x coordinate onto a range control's track, snap to its
 * step and fire input when the live value changes. */
static void form_range_apply_pointer(unsigned int node, int px, int fire_input)
{
	struct form_state *fs = form_get(node, 1);
	struct br_layout_box *b;
	int mn, mx, step, cur, val, thumb_r, left, right;

	if (!fs || node >= BR_MAX_NODES || !layout_boxes[node].valid)
		return;
	b = &layout_boxes[node];
	if (b->w <= 0)
		return;
	cur = form_range_value(node, fs, &mn, &mx, &step);
	thumb_r = b->h >= 16 ? 8 : b->h / 2;
	if (thumb_r < 2)
		thumb_r = 2;
	left = b->x + thumb_r;
	right = b->x + b->w - thumb_r;
	if (right <= left) {
		left = b->x;
		right = b->x + b->w;
	}
	if (px < left)
		px = left;
	if (px > right)
		px = right;
	if (mx > mn && right > left)
		val = mn + (int)(((long long)(px - left) * (mx - mn) +
				  (right - left) / 2) / (right - left));
	else
		val = mn;
	form_range_snap(node, &val);
	if (val == cur)
		return;
	form_range_store(fs, val);
	form_dirty = 1;
	ngui_invalidate(&ui);
	if (fire_input)
		js_browser_event(node, "input", 1, 0);
}

static void form_click(unsigned int node)
{
	struct form_state *fs;
	int kind, changed = 0;

	if (!form_is_control(node) || form_disabled(node))
		return;
	if (form_focus != node)
		form_blur();
	fs = form_get(node, 1);
	if (!fs)
		return;
	kind = form_kind_of(node);
	/* Focus moves on the press, before `click` is dispatched: a page
	 * that cancels the click (a framework's root listener) suppresses
	 * the activation behaviour below, never the focus (as in other
	 * browsers, where focus follows mousedown). */
	form_focus = node;
	form_dirty = 0;
	if (kind == FORM_TEXT || kind == FORM_PASSWORD ||
	    kind == FORM_TEXTAREA)
		fs->caret = fs->len;
	layout_valid = 0;
	ngui_invalidate(&ui);
	if (!js_browser_event(node, "click", 1, 1))
		return;
	fs = form_get(node, 0);     /* the handler may have changed the DOM */
	if (!fs)
		return;
	if (kind == FORM_CHECKBOX) {
		fs->checked = !fs->checked;
		form_sync_checked_attr(node, fs->checked);
		changed = 1;
	} else if (kind == FORM_RADIO) {
		const char *name = br_find_attr(&doc, node, "name");
		unsigned int i;

		fs->checked = 1;
		form_sync_checked_attr(node, 1);
		changed = 1;
		if (name) {
			for (i = 0; i < FORM_MAX; i++) {
				struct form_state *o = &form_states[i];

				if (!o->used || o->node == node)
					continue;
				if (form_kind_of(o->node) == FORM_RADIO) {
					const char *on = br_find_attr(&doc,
								      o->node,
								      "name");
					if (on && s_eq(on, name)) {
						o->checked = 0;
						form_sync_checked_attr(o->node, 0);
					}
				}
			}
		}
	} else if (kind == FORM_SELECT) {
		unsigned int n = form_option_count(node);

		if (n) {
			fs->selected = (unsigned char)
				((fs->selected + 1) % n);
			changed = 1;
		}
	} else if (kind == FORM_SUBMIT) {
		form_submit_form(node, 1);
		return;
	} else if (kind == FORM_RESET) {
		form_reset_event(form_ancestor(node));
		return;
	}
	if (changed) {
		js_browser_event(node, "input", 1, 0);
		js_browser_event(node, "change", 1, 0);
	}
	layout_valid = 0;
	ngui_invalidate(&ui);
}

static void form_focus_next(void)
{
	unsigned int start = form_focus ? form_focus + 1 : 0;
	unsigned int i;

	form_blur();
	for (i = start; i < doc.nnode; i++) {
		if (form_is_control(i) && !form_disabled(i) &&
		    !s_eq(br_type(&doc, i), "hidden")) {
			form_focus = i;
			layout_valid = 0;
			ngui_invalidate(&ui);
			return;
		}
	}
	form_focus = 0;
	layout_valid = 0;
	ngui_invalidate(&ui);
}

static void form_key(int k)
{
	struct form_state *fs;
	int kind;

	if (!form_focus || form_focus >= doc.nnode) {
		form_focus = 0;
		return;
	}
	fs = form_get(form_focus, 1);
	if (!fs || form_disabled(form_focus))
		return;
	kind = form_kind_of(form_focus);
	if (kind == FORM_RANGE) {
		int mn, mx, step, val, nv;

		val = form_range_value(form_focus, fs, &mn, &mx, &step);
		nv = val;
		if (k == NGUI_KEY_TAB) {
			form_focus_next();
			return;
		}
		if (k == NGUI_KEY_ESC) {
			form_blur();
			layout_valid = 0;
			ngui_invalidate(&ui);
			return;
		}
		if (step <= 0) {
			step = (mx - mn) / 100;
			if (step <= 0)
				step = 1;
		}
		if (k == NGUI_KEY_LEFT || k == NGUI_KEY_DOWN)
			nv = val - step;
		else if (k == NGUI_KEY_RIGHT || k == NGUI_KEY_UP)
			nv = val + step;
		else if (k == NGUI_KEY_PAGE_DOWN)
			nv = val - step * 10;
		else if (k == NGUI_KEY_PAGE_UP)
			nv = val + step * 10;
		else if (k == NGUI_KEY_HOME)
			nv = mn;
		else if (k == NGUI_KEY_END)
			nv = mx;
		else
			return;
		form_range_snap(form_focus, &nv);
		if (nv != val) {
			form_range_store(fs, nv);
			js_browser_event(form_focus, "input", 1, 0);
			js_browser_event(form_focus, "change", 1, 0);
			ngui_invalidate(&ui);
		}
		return;
	}
	if (kind == FORM_SELECT) {
		unsigned int n = form_option_count(form_focus);
		int changed = 0;

		if (k == NGUI_KEY_UP && n) {
			fs->selected = (unsigned char)
				((fs->selected + n - 1) % n);
			changed = 1;
		} else if (k == NGUI_KEY_DOWN && n) {
			fs->selected = (unsigned char)
				((fs->selected + 1) % n);
			changed = 1;
		} else if (k == NGUI_KEY_ESC || k == '\r' || k == '\n') {
			form_blur();
			layout_valid = 0;
			ngui_invalidate(&ui);
			return;
		} else {
			return;
		}
		if (changed) {
			js_browser_event(form_focus, "input", 1, 0);
			js_browser_event(form_focus, "change", 1, 0);
		}
	} else if (kind == FORM_CHECKBOX || kind == FORM_RADIO) {
		if (k == ' ') {
			form_click(form_focus);
			return;
		}
		if (k == NGUI_KEY_ESC || k == '\r' || k == '\n') {
			form_blur();
			layout_valid = 0;
			ngui_invalidate(&ui);
		}
		return;
	} else if (kind == FORM_BUTTON || kind == FORM_SUBMIT ||
		   kind == FORM_RESET) {
		if (k == NGUI_KEY_ESC) {
			form_blur();
			layout_valid = 0;
			ngui_invalidate(&ui);
		} else if (k == '\r' || k == '\n' || k == ' ') {
			form_click(form_focus);
		}
		return;
	} else if (k == NGUI_KEY_TAB) {
		form_focus_next();
		return;
	} else if (k == NGUI_KEY_ESC) {
		form_blur();
		layout_valid = 0;
		ngui_invalidate(&ui);
		return;
	} else if (k == '\r' || k == '\n') {
		unsigned int node = form_focus;

		form_blur();
		if (form_ancestor(node))
			form_submit_form(node, 1);
		layout_valid = 0;
		ngui_invalidate(&ui);
		return;
	} else if (k == NGUI_KEY_BACKSPACE) {
		if (fs->caret) {
			unsigned int i = --fs->caret;

			for (; i < fs->len; i++)
				fs->value[i] = fs->value[i + 1];
			if (fs->len)
				fs->len--;
			form_dirty = 1;
			js_browser_event(form_focus, "input", 1, 0);
		}
	} else if (k == NGUI_KEY_DELETE) {
		if (fs->caret < fs->len) {
			unsigned int i;

			for (i = fs->caret; i < fs->len; i++)
				fs->value[i] = fs->value[i + 1];
			fs->len--;
			form_dirty = 1;
			js_browser_event(form_focus, "input", 1, 0);
		}
	} else if (k == NGUI_KEY_LEFT) {
		if (fs->caret)
			fs->caret--;
	} else if (k == NGUI_KEY_RIGHT) {
		if (fs->caret < fs->len)
			fs->caret++;
	} else if (k == NGUI_KEY_HOME) {
		fs->caret = 0;
	} else if (k == NGUI_KEY_END) {
		fs->caret = fs->len;
	} else if (k >= 32 && k < 127) {
		if (fs->len < FORM_VALUE_MAX) {
			unsigned int i;

			for (i = fs->len; i > fs->caret; i--)
				fs->value[i] = fs->value[i - 1];
			fs->value[fs->caret++] = (char)k;
			fs->len++;
			form_dirty = 1;
			js_browser_event(form_focus, "input", 1, 0);
		}
	} else {
		return;
	}
	fs->value[fs->len] = '\0';
	layout_valid = 0;
	ngui_invalidate(&ui);
}

/* A link to "#..." (or to this page plus a fragment) on a scripted page is
 * a same-document navigation: update the URL and fire hashchange.  Returns
 * 1 when handled. */
static int link_fragment_nav(unsigned int node)
{
	const char *href = br_href(&doc, node);
	char url[BR_URL_MAX];
	unsigned int n = 0;

	if (!href || !href[0] || !js_browser_active())
		return 0;
	if (href[0] == '#') {
		while (page_url[n] && page_url[n] != '#' && n + 1 < sizeof(url)) {
			url[n] = page_url[n];
			n++;
		}
		url[n] = '\0';
		s_append(url, &n, href, sizeof(url));
	} else if (resolve_link(page_url, href, url, sizeof(url)) != 0) {
		return 0;
	}
	if (!same_doc_fragment(url))
		return href[0] == '#';
	page_set_fragment(url, 1);
	js_browser_hashchange();
	return 1;
}

/* A positioned box laid out while transparent or visibility:hidden (or
 * inside one): it has a box for scripts but must not catch the pointer. */
static int node_invisible(unsigned int n)
{
	unsigned int guard = 0;

	while (n < doc.nnode && guard++ < 64) {
		struct br_style st;

		style_for_node(n, &st);
		if (st.opacity_hidden || st.vis_hidden)
			return 1;
		if (n == 0)
			break;
		n = doc.nodes[n].parent;
	}
	return 0;
}

/* The innermost laid-out box under a screen point: the smallest valid box
 * that contains it (the last one wins a tie, i.e. the later/deeper node).
 * Used to deliver clicks to elements that are neither links nor controls
 * (a Vue <div role="button">, a card with a click listener). */
static int node_contains(unsigned int a, unsigned int n);

static unsigned int find_box_hit(int x, int y)
{
	unsigned int i, best = 0, best_area = 0xFFFFFFFFu;
	int root;

	/* A covering positioned box (a modal) takes the point: only it and
	 * its descendants are candidates, not the page painted under it. */
	if (find_hit_ex(x, y, &root) || root < 0)
		root = -1;
	for (i = 1; i < doc.nnode && i < BR_MAX_NODES; i++) {
		const struct br_layout_box *b = &layout_boxes[i];
		unsigned int area;

		if (!b->valid || b->w <= 0 || b->h <= 0 ||
		    x < b->x || y < b->y || x >= b->x + b->w ||
		    y >= b->y + b->h)
			continue;
		if (root >= 0 && !node_contains((unsigned int)root, i))
			continue;
		area = (unsigned int)b->w * (unsigned int)b->h;
		if (area <= best_area && !node_invisible(i)) {
			best = i;
			best_area = area;
		}
	}
	/* A <summary>'s own box may be invalid (the icon is a positioned
	 * child), but the whole disclosure control should still be the hit
	 * target and show the hand cursor.  Union its laid-out descendants
	 * and give the control a little padding around them. */
	for (i = 1; i < doc.nnode && i < BR_MAX_NODES; i++) {
		int x0 = 0x7fffffff, y0 = 0x7fffffff;
		int x1 = -1, y1 = -1;
		unsigned int j;

		if (doc.nodes[i].tag != BR_TAG_SUMMARY)
			continue;
		for (j = i + 1; j < doc.nnode && j < BR_MAX_NODES; j++) {
			const struct br_layout_box *b = &layout_boxes[j];
			unsigned int p = doc.nodes[j].parent;

			if (!b->valid || b->w <= 0 || b->h <= 0)
				continue;
			while (p && p != i)
				p = doc.nodes[p].parent;
			if (p != i)
				continue;
			if (b->x < x0) x0 = b->x;
			if (b->y < y0) y0 = b->y;
			if (b->x + b->w > x1) x1 = b->x + b->w;
			if (b->y + b->h > y1) y1 = b->y + b->h;
		}
		if (x1 < x0 || y1 < y0)
			continue;
		x0 -= 14;
		y0 -= 14;
		x1 += 14;
		y1 += 14;
		if (x >= x0 && x < x1 && y >= y0 && y < y1)
			return i;
	}
	if (best) {
		unsigned int n = best;

		while (n && n < doc.nnode && doc.nodes[n].tag != BR_TAG_SUMMARY)
			n = doc.nodes[n].parent;
		if (n && n < doc.nnode)
			return n;
	}
	return best;
}

/* ---- page context menu ------------------------------------------------ */

static void ctx_add(unsigned int action, const char *label, const char *url)
{
	int i;

	if (ctx_n >= CTX_MAX || !url || !url[0])
		return;
	for (i = 0; i < ctx_n; i++)
		if (ctx_action[i] == action && s_eq(ctx_url[i], url))
			return;
	s_copy(ctx_label[ctx_n], label, sizeof(ctx_label[0]));
	s_copy(ctx_url[ctx_n], url, sizeof(ctx_url[0]));
	ctx_action[ctx_n] = action;
	ctx_n++;
}

static unsigned int ctx_ancestor_tag(unsigned int node, unsigned char tag)
{
	unsigned int guard = 0;

	while (node && node < doc.nnode && guard++ < BR_MAX_NODES) {
		if (doc.nodes[node].type == BR_NODE_ELEM &&
		    doc.nodes[node].tag == tag)
			return node;
		node = doc.nodes[node].parent;
	}
	return 0;
}

static void ctx_open_at(struct ngui_rect page, int x, int y)
{
	unsigned int hit = (unsigned int)find_hit(x, y);
	unsigned int box = find_box_hit(x, y);
	unsigned int img = 0;
	char resolved[BR_URL_MAX];
	const char *href;

	ctx_open = 0;
	ctx_n = 0;
	if (box && doc.nodes[box].tag == BR_TAG_IMG)
		img = box;
	else if (hit && doc.nodes[hit].tag == BR_TAG_IMG)
		img = hit;
	else if (hit)
		img = ctx_ancestor_tag(hit, BR_TAG_IMG);
	if (!img && box)
		img = ctx_ancestor_tag(box, BR_TAG_IMG);
	if (img && br_src(&doc, img) &&
	    resolve_link(page_url, br_src(&doc, img), resolved,
			 sizeof(resolved)) == 0)
		ctx_add(CTX_SAVE_IMAGE, "Save image", resolved);
	/* A CSS background image is an image too; check the element under
	 * the pointer and then its ancestors (a card's image behind text). */
	if (!img) {
		unsigned int n = box ? box : hit, guard = 0;

		while (n && n < doc.nnode && guard++ < BR_MAX_NODES) {
			struct br_style st;

			style_for_node(n, &st);
			if (st.bg_image > 0) {
				const char *bg = br_bg_image_url(st.bg_image - 1);

				if (bg && resolve_link(page_url, bg, resolved,
						       sizeof(resolved)) == 0)
					ctx_add(CTX_SAVE_IMAGE, "Save image",
						resolved);
				break;
			}
			n = doc.nodes[n].parent;
		}
	}
	href = hit ? br_href(&doc, hit) : 0;
	if (!href && box)
		href = br_href(&doc, box);
	if (href && resolve_link(page_url, href, resolved,
				 sizeof(resolved)) == 0)
		ctx_add(CTX_SAVE_LINK, "Save link", resolved);
	if (page_url[0] && !starts_with(page_url, "about:"))
		ctx_add(CTX_SAVE_PAGE, "Save page", page_url);
	if (!ctx_n)
		return;
	ctx_w = 190;
	ctx_h = ctx_n * CTX_ROW_H + 2;
	ctx_x = x;
	ctx_y = y;
	if (ctx_x + ctx_w > page.x + page.w - 4)
		ctx_x = page.x + page.w - 4 - ctx_w;
	if (ctx_y + ctx_h > page.y + page.h - 4)
		ctx_y = page.y + page.h - 4 - ctx_h;
	if (ctx_x < page.x + 4)
		ctx_x = page.x + 4;
	if (ctx_y < page.y + 4)
		ctx_y = page.y + 4;
	ctx_open = 1;
	ngui_invalidate(&ui);
}

static void ctx_close(void)
{
	if (!ctx_open)
		return;
	ctx_open = 0;
	ngui_invalidate(&ui);
}

static void ctx_open_from_right(struct ngui_rect page)
{
	if (!ui.right_pressed)
		return;
	if (ngui_rect_contains(&page, ui.right_press_x, ui.right_press_y)) {
		dl_panel_open = 0;
		ngui_set_focus(&ui, 0);
		sug_close();
		ctx_open_at(page, ui.right_press_x, ui.right_press_y);
	} else {
		ctx_close();
	}
}

static void ctx_press(struct ngui_rect page)
{
	struct ngui_rect r;
	int row;

	if (!ctx_open || !ui.pressed)
		return;
	r = (struct ngui_rect){ctx_x, ctx_y, ctx_w, ctx_h};
	if (ngui_rect_contains(&r, ui.press_x, ui.press_y)) {
		row = -1;
		if (ui.press_y > ctx_y &&
		    ui.press_y < ctx_y + 1 + ctx_n * CTX_ROW_H)
			row = (ui.press_y - ctx_y - 1) / CTX_ROW_H;
		if (row >= 0 && row < ctx_n)
			dl_queue(ctx_url[row]);
		ctx_close();
		ui.pressed = ui.released = 0;
		return;
	}
	if (ngui_rect_contains(&page, ui.press_x, ui.press_y)) {
		ctx_close();
		ui.pressed = ui.released = 0;
		return;
	}
	ctx_close();
}

static void draw_context(void)
{
	struct ngui_rect r;
	int i, hover = -1;

	if (!ctx_open)
		return;
	r = (struct ngui_rect){ctx_x, ctx_y, ctx_w, ctx_h};
	if (ui.inside && ngui_rect_contains(&r, ui.mouse_x, ui.mouse_y)) {
		if (ui.mouse_y > ctx_y &&
		    ui.mouse_y < ctx_y + 1 + ctx_n * CTX_ROW_H)
			hover = (ui.mouse_y - ctx_y - 1) / CTX_ROW_H;
		ngui_set_cursor(&ui, CURSOR_DEFAULT);
		ngui_hot_rect(&ui, r);
	}
	ngui_fill_rect(&ui, r, ui.theme.border);
	for (i = 0; i < ctx_n; i++) {
		struct ngui_rect rr = {ctx_x + 1,
			ctx_y + 1 + i * CTX_ROW_H, ctx_w - 2, CTX_ROW_H};

		if (i == hover)
			ngui_hot_rect(&ui, rr);
		ngui_fill_rect(&ui, rr, i == hover ? ui.theme.selection :
			       ui.theme.panel);
		ngui_text(&ui, rr.x + 10,
			  rr.y + (rr.h - ngui_text_line_height(&ui,
				 ui.font_px, 0)) / 2,
			  ctx_label[i], ui.theme.text);
	}
}

/* The element under the pointer for hover events: the innermost laid-out
 * box, or the link/control hit inside it (an inline <a> has no box of its
 * own but a hit rectangle).  -1 when none. */
static int hover_node = -1;

static int node_contains(unsigned int a, unsigned int n)
{
	unsigned int guard = 0;

	while (n < doc.nnode && guard++ < BR_MAX_NODES) {
		if (n == a)
			return 1;
		if (n == 0)
			return 0;
		n = doc.nodes[n].parent;
	}
	return 0;
}

static int hover_target(void)
{
	int h, x = ui.mouse_x, y = ui.mouse_y;
	unsigned int b;

	if (!ui.inside || ui.buttons || sug_visible() || ctx_open ||
	    dl_panel_open ||
	    x < page_rect.x || x >= page_rect.x + page_rect.w - page_gutter ||
	    y < page_rect.y || y >= page_rect.y + page_rect.h)
		return -1;
	h = find_hit(x, y);
	b = find_box_hit(x, y);
	if (h && (!b || node_contains(b, (unsigned int)h)))
		return h;
	if (b)
		return (int)b;
	return h ? h : -1;
}

/* mouseover/mouseout (bubbling, with relatedTarget) at the old and new
 * element, and mouseleave/mouseenter on every ancestor that was left or
 * entered (outermost first for enter), like a browser's boundary events.
 * jQuery 1.11 builds its mouseenter (Bootstrap tooltips) from mouseover
 * and relatedTarget. */
static void page_hover_events(void)
{
	int now, old, cx, cy, path[64], np = 0, i;
	unsigned int n;

	if (!js_browser_active()) {
		hover_node = -1;
		return;
	}
	now = hover_target();
	if (now >= (int)doc.nnode)
		now = -1;
	if (now == hover_node)
		return;
	old = hover_node;
	if (old >= (int)doc.nnode)
		old = -1;
	hover_node = now;
	cx = ui.mouse_x - page_rect.x;
	cy = ui.mouse_y - page_rect.y;
	if (old >= 0) {
		js_browser_mouse_event((unsigned int)old, "mouseout", 1, now,
				       cx, cy);
		for (n = (unsigned int)old, i = 0;
		     n < doc.nnode && i < 64 &&
		     !(now >= 0 && node_contains(n, (unsigned int)now)); i++) {
			js_browser_mouse_event(n, "mouseleave", 0, now, cx, cy);
			if (n == 0)
				break;
			n = doc.nodes[n].parent;
		}
	}
	if (now < 0 || now >= (int)doc.nnode)
		return;
	js_browser_mouse_event((unsigned int)now, "mouseover", 1, old, cx, cy);
	for (n = (unsigned int)now;
	     n < doc.nnode && np < 64 &&
	     !(old >= 0 && node_contains(n, (unsigned int)old));) {
		path[np++] = (int)n;
		if (n == 0)
			break;
		n = doc.nodes[n].parent;
	}
	for (i = np - 1; i >= 0; i--)
		js_browser_mouse_event((unsigned int)path[i], "mouseenter", 0,
				       old, cx, cy);
}

static const char *audio_src(unsigned int node)
{
	const char *s = br_src(&doc, node);
	unsigned int i;

	if (s && s[0])
		return s;
	for (i = 1; i < doc.nnode; i++)
		if (doc.nodes[i].type == BR_NODE_ELEM &&
		    doc.nodes[i].tag == BR_TAG_SOURCE &&
		    doc.nodes[i].parent == node) {
			s = br_src(&doc, i);
			if (s && s[0])
				return s;
		}
	return 0;
}

/* Case-insensitive suffix match on the URL path (query/fragment ignored). */
static int media_suffix(const char *url, const char *ext)
{
	const char *end = url;
	unsigned int elen = s_len(ext), i;

	while (*end && *end != '?' && *end != '#')
		end++;
	if ((unsigned int)(end - url) < elen)
		return 0;
	for (i = 0; i < elen; i++) {
		char a = end[-(int)elen + (int)i], b = ext[i];

		if (a >= 'A' && a <= 'Z')
			a = (char)(a + 32);
		if (b >= 'A' && b <= 'Z')
			b = (char)(b + 32);
		if (a != b)
			return 0;
	}
	return 1;
}

static int media_is_audio_url(const char *url)
{
	return url && (media_suffix(url, ".mp3") || media_suffix(url, ".wav"));
}

static void media_basename(const char *url, char *out, unsigned int cap)
{
	const char *end = url, *start;
	unsigned int n = 0;

	while (*end && *end != '?' && *end != '#')
		end++;
	start = end;
	while (start > url && start[-1] != '/')
		start--;
	while (start < end && n + 1 < cap)
		out[n++] = *start++;
	out[n] = '\0';
	if (!out[0])
		s_copy(out, "Audio", cap);
}

/* Smaller label for the page <title>/<h2> (no decode of %XX, just a cap). */
static void media_label_from_url(const char *url, char *out, unsigned int cap)
{
	char name[96];

	media_basename(url, name, sizeof(name));
	if (s_len(name) > 60)
		name[60] = '\0';
	s_copy(out, name, cap);
}

static void media_esc(char *dst, unsigned int *n, unsigned int cap,
		      const char *s)
{
	for (; s && *s; s++) {
		const char *rep = 0;

		if (*s == '&')
			rep = "&amp;";
		else if (*s == '<')
			rep = "&lt;";
		else if (*s == '>')
			rep = "&gt;";
		else if (*s == '"')
			rep = "&quot;";
		else if (*s == '\'')
			rep = "&#39;";
		if (!rep) {
			if (*n + 1 < cap)
				dst[(*n)++] = *s;
		} else {
			while (*rep && *n + 1 < cap)
				dst[(*n)++] = *rep++;
		}
	}
	dst[*n] = '\0';
}

/* A self-contained player page for a direct audio URL.  Returns a malloc'ed
 * HTML string; the <audio> element carries the absolute URL as its src. */
static char *media_page_html(const char *url, char *label, unsigned int cap)
{
	unsigned int need = 1024 + 2 * s_len(url) + 2 * s_len(label);
	char *html = (char *)malloc(need);
	unsigned int n = 0;

	if (!html)
		return 0;
	media_label_from_url(url, label, cap);
	s_append(html, &n,
		 "<html><head><title>", need);
	media_esc(html, &n, need, label);
	s_append(html, &n,
		 "</title><style>body{margin:28px;font-family:sans-serif;"
		 "color:#222222;background:#ffffff}h2{margin:0 0 18px 0;"
		 "font-size:21px;font-weight:bold}p{color:#666666}"
		 "</style></head><body><h2>", need);
	media_esc(html, &n, need, label);
	s_append(html, &n,
		 "</h2><audio controls autoplay src=\"", need);
	media_esc(html, &n, need, url);
	s_append(html, &n,
		 "\"></audio><p>NebOS media player: MP3 and WAV playback. "
		 "Use the player or the address bar to open another file."
		 "</p></body></html>", need);
	return html;
}

static void media_stop_all(void)
{
	ba_stop();
	media_url[0] = '\0';
	media_busy = 0;
	media_prev_loaded = 0;
	media_prev_paused = 1;
	media_prev_ended = 0;
	media_draw_playing = -1;
	media_draw_ended = -1;
	media_box_n = 0;
	media_set_node = 0;
	media_set_vol = -1;
	media_set_muted = -1;
	media_err_text[0] = '\0';
	media_err_node = 0;
	media_err_until = 0;
}

/* The player's pixels live in the rendered page, which draw_page() blits
 * from its own back buffer: a state change (loaded, play, pause, seek) must
 * drop that cache so the box is re-rendered, not just the window. */
static void media_page_dirty(void)
{
	page_cache_valid = 0;
	ngui_invalidate(&ui);
}

static void media_error(unsigned int node, const char *msg)
{
	if (!msg)
		msg = "Audio playback failed";
	s_copy(media_err_text, msg, sizeof(media_err_text));
	media_err_node = node;
	media_err_until = u_ticks_ms() + 6000;
	set_status(msg, 1, 6000);
	page_cache_valid = 0;
	if (node && js_browser_active())
		js_browser_event(node, "error", 0, 0);
	ba_clear_error();
}

static int media_read_file(const char *path, unsigned char **out,
			   unsigned int *len, char *err, unsigned int errcap)
{
	struct sys_stat st;
	unsigned char *buf;
	int r;

	if (u_stat(path, &st) != 0 || st.is_dir) {
		s_copy(err, "Audio file not found", errcap);
		return -1;
	}
	if (!st.size) {
		s_copy(err, "Audio file is empty", errcap);
		return -1;
	}
	if (st.size > MEDIA_FILE_MAX) {
		s_copy(err, "Audio file is too large (12 MB)", errcap);
		return -1;
	}
	buf = (unsigned char *)malloc(st.size);
	if (!buf) {
		s_copy(err, "Out of memory for the audio file", errcap);
		return -1;
	}
	r = u_read_file(path, buf, st.size);
	if (r < 0 || (unsigned int)r != st.size) {
		free(buf);
		s_copy(err, "Audio file read failed", errcap);
		return -1;
	}
	*out = buf;
	*len = st.size;
	return 0;
}

/* Fetch a URL through the download helper (no gzip, progress file) and read
 * the body back.  The UI keeps running while it waits, and a navigation
 * cancels it. */
static int media_fetch_remote(const char *url, unsigned char **out,
			      unsigned int *len, char *err,
			      unsigned int errcap)
{
	struct fetch_worker *w = fetch_worker_alloc_fg(url);
	unsigned char *buf;
	unsigned int got = 0, last_prog = 0;
	int rv;

	if (!w) {
		s_copy(err, "Network busy", errcap);
		return -1;
	}
	fetch_last_error = 0;
	if (fetch_worker_submit_req(w, url, MEDIA_FILE_MAX, 0, 0, 0, 0, 0, 0,
				    0, 0, 1, err, errcap) != 0) {
		fetch_worker_release(w);
		return -1;
	}
	for (;;) {
		rv = fetch_worker_poll(w, err, errcap);
		if (rv != 0)
			break;
		worker_wait_ui();
		if (cancel_fetch || pending_action) {
			fetch_worker_stop(w);
			fetch_worker_release(w);
			return FETCH_ABORT;
		}
		if ((unsigned int)(u_ticks_ms() - last_prog) >= 500) {
			static char prog[48];
			char *p = prog;
			int pn;

			last_prog = u_ticks_ms();
			pn = u_syscall3(SYS_READ_FILE, (int)w->prog, (int)prog,
					(int)(sizeof(prog) - 1));
			if (pn > 0) {
				unsigned int seq, total;
				char msg[64];
				unsigned int mn = 0;

				prog[pn] = '\0';
				seq = meta_uint(&p);
				got = meta_uint(&p);
				total = meta_uint(&p);
				(void)seq;
				if (total) {
					s_append(msg, &mn, "Loading audio ",
						 sizeof(msg));
					s_append_dec(msg, &mn,
						     got * 100 / total,
						     sizeof(msg));
					s_append(msg, &mn, "%", sizeof(msg));
					set_status_quiet(msg);
				}
			}
		}
		u_sleep_ms(10);
	}
	if (rv < 0) {
		fetch_last_error = w->m.error;
		fetch_worker_release(w);
		return -1;
	}
	if (w->m.status < 200 || w->m.status >= 300) {
		s_copy(err, "Audio file not found", errcap);
		fetch_worker_release(w);
		return -1;
	}
	if (w->m.trunc) {
		s_copy(err, "Audio file is too large (12 MB)", errcap);
		fetch_worker_release(w);
		return -1;
	}
	*len = w->m.len;
	buf = (unsigned char *)malloc(*len ? *len : 1);
	if (!buf) {
		s_copy(err, "Out of memory for the audio file", errcap);
		fetch_worker_release(w);
		return -1;
	}
	rv = *len ? u_syscall3(SYS_READ_FILE, (int)w->body, (int)buf,
			       (int)*len) : 0;
	if (rv < 0 || (unsigned int)rv != *len) {
		free(buf);
		s_copy(err, "Audio download is incomplete", errcap);
		fetch_worker_release(w);
		return -1;
	}
	fetch_worker_release(w);        /* unlinks the /share body file */
	*out = buf;
	return 0;
}

/* Load the element's source if it is not the loaded track.  Returns 0 when
 * the track is ready to play. */
static int media_ensure(unsigned int node)
{
	char url[BR_URL_MAX];
	char err[80];
	const char *src = audio_src(node);
	unsigned char *buf = 0;
	unsigned int len = 0;
	int rv;

	if (!src || !src[0]) {
		media_error(node, "No audio source");
		return -1;
	}
	if (resolve_link(page_url, src, url, sizeof(url)) != 0) {
		media_error(node, "Unsupported audio URL");
		return -1;
	}
	if (ba_loaded(node) && s_eq(media_url, url))
		return 0;
	if (media_busy)
		return -1;
	if (!ba_pcm_present()) {
		media_error(node, "No audio device");
		return -1;
	}
	media_busy = 1;
	set_status("Loading audio...", 0, 0);
	media_page_dirty();
	err[0] = '\0';
	if (url[0] == '/') {
		rv = media_read_file(url, &buf, &len, err, sizeof(err));
	} else if (is_http(url)) {
		rv = media_fetch_remote(url, &buf, &len, err, sizeof(err));
		if (rv == FETCH_ABORT) {
			media_busy = 0;
			return -1;
		}
	} else {
		s_copy(err, "Unsupported audio URL", sizeof(err));
		rv = -1;
	}
	media_busy = 0;
	if (rv != 0) {
		media_error(node, err);
		return -1;
	}
	ba_stop();
	if (ba_load(node, buf, len,
		    br_find_attr(&doc, node, "loop") != 0) != 0) {
		media_error(node, ba_error());
		return -1;
	}
	s_copy(media_url, url, sizeof(media_url));
	media_prev_loaded = 0;
	media_prev_paused = 1;
	media_prev_ended = 0;
	if (media_set_node == node)
		ba_set_volume(node, media_set_vol, media_set_muted);
	media_err_text[0] = '\0';
	media_err_node = 0;
	media_err_until = 0;
	set_status("", 0, 0);
	media_page_dirty();
	return 0;
}

static void media_play_node(unsigned int node)
{
	if (media_ensure(node) != 0)
		return;
	if (ba_play(node) != 0) {
		media_error(node, ba_error());
		return;
	}
	media_last_paint = u_ticks_ms();
	media_page_dirty();
}

static void media_pause_node(unsigned int node)
{
	if (ba_node() == node) {
		ba_pause();
		media_page_dirty();
	}
}

static void media_load_node(unsigned int node)
{
	if (ba_node() == node || media_url[0]) {
		ba_stop();
		media_url[0] = '\0';
		media_prev_loaded = 0;
		media_prev_paused = 1;
		media_prev_ended = 0;
	}
	media_page_dirty();
}

static void media_volume_node(unsigned int node, int vol, int muted)
{
	if (ba_node() == node)
		ba_set_volume(node, vol, muted);
	media_set_node = node;
	if (vol >= 0)
		media_set_vol = vol;
	if (muted >= 0)
		media_set_muted = muted;
}

static int js_host_media_state(unsigned int node, struct js_media_state *out)
{
	struct ba_info in;

	if (!out)
		return 0;
	memset(out, 0, sizeof(*out));
	out->paused = 1;
	out->volume = 100;
	if (ba_state(node, &in)) {
		out->paused = in.paused;
		out->ended = in.ended;
		out->ready = in.loaded;
		out->volume = in.volume;
		out->muted = in.muted;
		out->pos_ms = in.pos_ms;
		out->dur_ms = in.dur_ms;
	}
	return 1;
}

static int js_host_media_play(unsigned int node)
{
	media_play_node(node);
	return ba_node() == node && ba_playing() ? 0 : -1;
}

static void js_host_media_pause(unsigned int node)
{
	media_pause_node(node);
}

static void js_host_media_load(unsigned int node)
{
	media_load_node(node);
}

static int js_host_media_seek(unsigned int node, unsigned int ms)
{
	int r;

	if (!ba_loaded(node))
		return -1;
	r = ba_seek(node, ms);
	if (r == 0)
		media_page_dirty();
	return r;
}

static void js_host_media_volume(unsigned int node, int vol, int muted)
{
	media_volume_node(node, vol, muted);
}

static void js_host_media_src_changed(unsigned int node)
{
	if (ba_node() == node) {
		ba_stop();
		media_url[0] = '\0';
		media_prev_loaded = 0;
		media_prev_paused = 1;
		media_prev_ended = 0;
	}
	media_page_dirty();
}

static void media_time(char *buf, unsigned int *n, unsigned int cap,
		       unsigned int ms)
{
	unsigned int sec = ms / 1000;

	s_append_dec(buf, n, sec / 60, cap);
	s_append(buf, n, ":", cap);
	if (sec % 60 < 10)
		s_append(buf, n, "0", cap);
	s_append_dec(buf, n, sec % 60, cap);
}

static void media_paint_box(struct ngui *ui, int x, int y, int w, int h,
			    unsigned int node, int hot)
{
	struct ba_info in;
	unsigned short bg = hot ? ui->theme.panel_alt : ui->theme.panel;
	unsigned short fg = ui->theme.text;
	int has = ba_state(node, &in);
	int playing = has && in.state == BA_PLAYING;
	int bx = x + 5, by = y + (h - 24) / 2;
	char line[80];
	unsigned int n = 0;
	int text_x, bar_x, bar_w, bar_y;

	ngui_fill_round_rect(ui, (struct ngui_rect){x, y, w, h},
			     6, 6, 6, 6, bg);
	ngui_frame_round(ui, (struct ngui_rect){x, y, w, h}, 6, 6, 6, 6,
			 1, ui->theme.border);
	ngui_fill_round_rect(ui, (struct ngui_rect){bx, by, 24, 24},
			     5, 5, 5, 5,
			     playing ? ui->theme.selection : ui->theme.button);
	if (playing) {
		ngui_fill_rect(ui, (struct ngui_rect){bx + 7, by + 6, 3, 12},
			       fg);
		ngui_fill_rect(ui, (struct ngui_rect){bx + 14, by + 6, 3, 12},
			       fg);
	} else {
		ngui_line(ui, bx + 8, by + 6, bx + 17, by + 12, fg);
		ngui_line(ui, bx + 17, by + 12, bx + 8, by + 18, fg);
		ngui_line(ui, bx + 8, by + 18, bx + 8, by + 6, fg);
	}
	text_x = x + 34;
	if (has && in.type) {
		s_append(line, &n, in.type, sizeof(line));
	} else {
		const char *src = br_src(&doc, node);

		if (src && src[0]) {
			char name[44];

			media_basename(src, name, sizeof(name));
			s_append(line, &n, name, sizeof(line));
		} else {
			s_append(line, &n, "Audio", sizeof(line));
		}
	}
	if (!has && media_err_node == node && media_err_text[0]) {
		s_append(line, &n, " - ", sizeof(line));
		s_append(line, &n, media_err_text, sizeof(line));
	} else if (has && in.error) {
		s_append(line, &n, " - ", sizeof(line));
		s_append(line, &n, in.error, sizeof(line));
	} else if (has && in.dur_ms) {
		s_append(line, &n, "  ", sizeof(line));
		media_time(line, &n, sizeof(line), in.pos_ms);
		s_append(line, &n, " / ", sizeof(line));
		media_time(line, &n, sizeof(line), in.dur_ms);
	}
	ngui_text_px(ui, text_x, y + 3, line, n, fg, 13, 0, 0, 0);
	bar_x = text_x;
	bar_w = x + w - 9 - bar_x;
	bar_y = y + h - 9;
	if (bar_w < 8)
		bar_w = 8;
	ngui_fill_round_rect(ui, (struct ngui_rect){bar_x, bar_y, bar_w, 4},
			     2, 2, 2, 2, ui->theme.border);
	if (has && in.dur_ms && bar_w > 2) {
		unsigned int fill = (unsigned int)
			((unsigned long long)bar_w * in.pos_ms / in.dur_ms);

		if (fill > (unsigned int)bar_w)
			fill = (unsigned int)bar_w;
		ngui_fill_round_rect(ui,
				     (struct ngui_rect){bar_x, bar_y,
							(int)fill, 4},
				     2, 2, 2, 2, ui->theme.accent);
	}
	ngui_cursor_rect(ui, (struct ngui_rect){x, y, w, h}, CURSOR_POINTER);
	ngui_hot_rect(ui, (struct ngui_rect){x, y, w, h});
}

static void media_click(unsigned int node, int x, int y)
{
	int i;

	if (media_busy)
		return;
	(void)y;
	for (i = 0; i < media_box_n; i++) {
		struct media_box *b = &media_boxes[i];

		if (b->node != node || x < b->x || x >= b->x + b->w)
			continue;
		if (x - b->x < MEDIA_BTN_W) {
			if (!ba_loaded(node))
				media_play_node(node);
			else if (ba_toggle(node))
				media_last_paint = u_ticks_ms();
			media_page_dirty();
			return;
		}
		{
			struct ba_info in;

			if (ba_state(node, &in) && in.dur_ms &&
			    b->w > 34 + 8) {
				unsigned int rel = (unsigned int)
					(x - (b->x + 34));
				unsigned int span = (unsigned int)
					(b->w - 34 - 8);
				unsigned int ms = (unsigned int)
					((unsigned long long)rel * in.dur_ms /
					 span);

				if (ba_seek(node, ms) == 0) {
					media_last_paint = u_ticks_ms();
					media_page_dirty();
				}
			}
		}
		return;
	}
	if (!ba_loaded(node))
		media_play_node(node);
	else if (ba_toggle(node))
		media_last_paint = u_ticks_ms();
	media_page_dirty();
}

static int media_repaint_due(void)
{
	unsigned int now;

	if (!media_box_n || !ba_playing())
		return 0;
	now = u_ticks_ms();
	if ((unsigned int)(now - media_last_paint) < 250)
		return 0;
	media_last_paint = now;
	return 1;
}

static void media_paint_progress(void)
{
	unsigned short *saved_px = ui.px;
	int saved_w = ui.w, saved_h = ui.h;
	int use_buf = page_backbuf && pagebuf_w == ui.w && pagebuf_h == ui.h &&
		      page_cache_valid;
	int pass, i;

	/* Paint the player boxes into the page back buffer too, so the cached
	 * page that draw_page() blits on a hover or scroll keeps the new
	 * progress instead of reverting it until the next render. */
	for (pass = 0; pass < 2; pass++) {
		if (pass && !use_buf)
			break;
		if (pass) {
			ui.px = page_backbuf;
			ui.w = pagebuf_w;
			ui.h = pagebuf_h;
		}
		for (i = 0; i < media_box_n; i++) {
			struct media_box *b = &media_boxes[i];
			int hot = !pass && ui.inside && !ui.buttons &&
				  ui.mouse_x >= b->x &&
				  ui.mouse_x < b->x + b->w &&
				  ui.mouse_y >= b->y &&
				  ui.mouse_y < b->y + b->h;

			media_paint_box(&ui, b->x, b->y, b->w, b->h, b->node,
					hot);
		}
	}
	ui.px = saved_px;
	ui.w = saved_w;
	ui.h = saved_h;
	if (media_box_n) {
		struct ngui_rect u = {media_boxes[0].x, media_boxes[0].y,
				      media_boxes[0].w, media_boxes[0].h};

		for (i = 1; i < media_box_n; i++) {
			struct media_box *b = &media_boxes[i];
			int x0 = b->x < u.x ? b->x : u.x;
			int y0 = b->y < u.y ? b->y : u.y;
			int x1 = b->x + b->w > u.x + u.w ? b->x + b->w :
				 u.x + u.w;
			int y1 = b->y + b->h > u.y + u.h ? b->y + b->h :
				 u.y + u.h;

			u = (struct ngui_rect){x0, y0, x1 - x0, y1 - y0};
		}
		ngui_damage_rect(&ui, u);
	}
}

static void media_events(void)
{
	unsigned int node = ba_node();
	struct ba_info in;
	unsigned int now;

	if (!node || !js_browser_active())
		return;
	ba_state(node, &in);
	if (in.loaded != media_prev_loaded) {
		media_prev_loaded = in.loaded;
		media_prev_paused = in.paused;
		media_prev_ended = in.ended;
		js_browser_event(node, "loadedmetadata", 0, 0);
		js_browser_event(node, "durationchange", 0, 0);
		js_browser_event(node, "canplay", 0, 0);
		return;
	}
	if (in.paused != media_prev_paused) {
		media_prev_paused = in.paused;
		/* The end state also reports paused; a browser fires only
		 * "ended" then, not a following "pause". */
		if (!in.paused)
			js_browser_event(node, "play", 0, 0);
		else if (!in.ended)
			js_browser_event(node, "pause", 0, 0);
	}
	if (in.ended != media_prev_ended) {
		media_prev_ended = in.ended;
		if (in.ended)
			js_browser_event(node, "ended", 0, 0);
	}
	now = u_ticks_ms();
	if (!in.paused && !in.ended &&
	    (unsigned int)(now - media_last_tu) >= 250) {
		media_last_tu = now;
		js_browser_event(node, "timeupdate", 0, 0);
	}
}

static void media_tick(void)
{
	const char *e;
	struct ba_info in;
	int playing, ended = 0;

	ba_pump();
	e = ba_error();
	if (e && ba_node())
		media_error(ba_node(), e);
	/* The player box shows the play/pause glyph and the end position:
	 * repaint the page when the transport state changes (the 250 ms
	 * quick path only runs while something plays). */
	playing = ba_playing();
	if (ba_node() && ba_state(ba_node(), &in))
		ended = in.ended;
	/* preload_step() and the page-load tail replace the status right
	 * after an autoplay failure: keep the message up for a few seconds. */
	if (media_err_text[0] && !status_text[0] &&
	    (int)(u_ticks_ms() - media_err_until) < 0)
		set_status(media_err_text, 1, media_err_until - u_ticks_ms());
	if (playing != media_draw_playing || ended != media_draw_ended) {
		media_draw_playing = playing;
		media_draw_ended = ended;
		media_page_dirty();
	}
	media_events();
}

/* Autoplay after a page is parsed: the first <audio autoplay> starts. */
static void media_autoplay(void)
{
	unsigned int i;

	for (i = 1; i < doc.nnode && i < BR_MAX_NODES; i++) {
		if (doc.nodes[i].type != BR_NODE_ELEM ||
		    doc.nodes[i].tag != BR_TAG_AUDIO)
			continue;
		if (br_find_attr(&doc, i, "autoplay")) {
			media_play_node(i);
			return;
		}
	}
}

/* Toggle the <details> a <summary> belongs to, like the native
 * disclosure control.  The parser already hides a closed details' content;
 * only the click-to-open action was missing. */
/* tagesschau adds a `js` class and drives the open state through
 * `burger-navi-holder--open`; the native `open` attribute alone only works
 * in its `:not(.js)` fallback.  Keep both in step so the disclosure opens
 * whether or not the page's click script gets to run. */
static int summary_details_state(unsigned int node)
{
	unsigned int n = node, p;
	const char *cls;

	while (n && n < doc.nnode && doc.nodes[n].tag != BR_TAG_SUMMARY)
		n = doc.nodes[n].parent;
	if (!n || n >= doc.nnode || doc.nodes[n].tag != BR_TAG_SUMMARY)
		return -1;
	p = doc.nodes[n].parent;
	if (!p || p >= doc.nnode || doc.nodes[p].tag != BR_TAG_DETAILS)
		return -1;
	cls = br_find_attr(&doc, p, "class");
	if (br_find_attr(&doc, p, "open") ||
	    (cls && contains_ci(cls, "burger-navi-holder--open")))
		return 1;
	return 0;
}

static void details_open_class(unsigned int p, int open)
{
	const char *cls = br_find_attr(&doc, p, "class");
	char buf[256];
	unsigned int n = 0;

	if (!cls || !contains_ci(cls, "burger-navi-holder"))
		return;
	while (*cls) {
		const char *s;
		unsigned int len;

		while (*cls == ' ' || *cls == '\t' || *cls == '\n' ||
		       *cls == '\r')
			cls++;
		if (!*cls)
			break;
		s = cls;
		while (*cls && *cls != ' ' && *cls != '\t' && *cls != '\n' &&
		       *cls != '\r')
			cls++;
		len = (unsigned int)(cls - s);
		if (len == strlen("burger-navi-holder--open") &&
		    !strncmp(s, "burger-navi-holder--open", len))
			continue;
		if (n && n + 1 < sizeof(buf))
			buf[n++] = ' ';
		if (n + len >= sizeof(buf))
			break;
		memcpy(buf + n, s, len);
		n += len;
	}
	if (open) {
		static const char tok[] = "burger-navi-holder--open";

		if (n && n + 1 < sizeof(buf))
			buf[n++] = ' ';
		if (n + sizeof(tok) - 1 < sizeof(buf)) {
			memcpy(buf + n, tok, sizeof(tok) - 1);
			n += sizeof(tok) - 1;
		}
	}
	buf[n] = '\0';
	br_set_attr(&doc, p, "class", buf, n);
}

static int toggle_summary_details(unsigned int node)
{
	unsigned int n = node, p;

	while (n && n < doc.nnode && doc.nodes[n].tag != BR_TAG_SUMMARY)
		n = doc.nodes[n].parent;
	if (!n || n >= doc.nnode || doc.nodes[n].tag != BR_TAG_SUMMARY)
		return 0;
	p = doc.nodes[n].parent;
	if (!p || p >= doc.nnode || doc.nodes[p].tag != BR_TAG_DETAILS)
		return 0;
	if (summary_details_state(node) == 1) {
		br_remove_attr(&doc, p, "open");
		details_open_class(p, 0);
	} else {
		br_set_attr(&doc, p, "open", "", 0);
		details_open_class(p, 1);
	}
	/* A disclosure has no new images to prefetch; the general script
	 * change hook also queues a preload rescan, which made the first
	 * scroll after opening tagesschau's long menu much heavier. */
	layout_valid = 0;
	ngui_invalidate(&ui);
	return 1;
}

static void handle_page_click(unsigned int *action)
{
	int node;
	char url[BR_URL_MAX];

	if (form_range_drag) {
		unsigned int rn = form_range_drag;

		if (!form_is_control(rn) ||
		    form_kind_of(rn) != FORM_RANGE) {
			form_range_drag = 0;
			form_dirty = 0;
		} else if (ui.released || !(ui.buttons & 1)) {
			form_range_drag = 0;
			form_range_apply_pointer(rn, ui.mouse_x, 1);
			if (form_dirty) {
				form_dirty = 0;
				js_browser_event(rn, "change", 1, 0);
			}
		} else {
			form_range_apply_pointer(rn, ui.mouse_x, 1);
		}
	}
	if (!ui.pressed)
		return;
	if (ui.press_x < page_rect.x ||
	    ui.press_x >= page_rect.x + page_rect.w - page_gutter ||
	    ui.press_y < page_rect.y ||
	    ui.press_y >= page_rect.y + page_rect.h)
		return;
	/* The disclosure control wins over any transparent link/overlay that
	 * shares the point.  Let the page's handler run first: when it opens
	 * or closes the menu itself (tagesschau adds its `--open` class) the
	 * native toggle must not undo it; when it does not change the state,
	 * apply the native toggle. */
	{
		unsigned int sb = find_box_hit(ui.press_x, ui.press_y);
		int state = summary_details_state(sb);

		if (state >= 0) {
			if (js_browser_active())
				(void)js_browser_event(sb, "click", 1, 1);
			if (summary_details_state(sb) == state)
				toggle_summary_details(sb);
			return;
		}
	}
	node = find_hit(ui.press_x, ui.press_y);
	if (!node) {
		unsigned int box;

		box = find_box_hit(ui.press_x, ui.press_y);
		if (box && doc.nodes[box].type == BR_NODE_ELEM &&
		    doc.nodes[box].tag == BR_TAG_AUDIO) {
			media_click(box, ui.press_x, ui.press_y);
			return;
		}
		if (!js_browser_active())
			return;
		if (box) {
			form_blur();
			js_browser_event(box, "click", 1, 1);
		}
		return;
	}
	if (form_is_control((unsigned int)node)) {
		if (form_kind_of((unsigned int)node) == FORM_RANGE) {
			unsigned int rn = (unsigned int)node;

			if (form_focus != rn)
				form_blur();
			form_focus = rn;
			form_dirty = 0;
			layout_valid = 0;
			ngui_invalidate(&ui);
			if (!js_browser_event(rn, "click", 1, 1))
				return;
			if (!form_is_control(rn) ||
			    form_kind_of(rn) != FORM_RANGE)
				return;
			form_range_apply_pointer(rn, ui.press_x, 1);
			if (ui.released || !(ui.buttons & 1)) {
				if (form_dirty) {
					form_dirty = 0;
					js_browser_event(rn, "change", 1, 0);
				}
			} else {
				form_range_drag = rn;
			}
			return;
		}
		form_click((unsigned int)node);
		return;
	}
	form_blur();
	if (!js_browser_event((unsigned int)node, "click", 1, 1))
		return;
	if (link_fragment_nav((unsigned int)node))
		return;
	if (resolve_link(page_url, br_href(&doc, (unsigned int)node), url,
			 sizeof(url)) != 0)
		return;
	s_copy(click_url, url, sizeof(click_url));
	*action |= ACT_NAV;
}

void _start(const char *arg)
{
	struct win_info wi;

	if (u_win_create(BR_W, BR_H, "Browser", &wi) != 0 &&
	    u_win_create(960, 640, "Browser", &wi) != 0 &&
	    u_win_create(780, 540, "Browser", &wi) != 0) {
		u_puts("browser: no graphics window\n");
		u_exit(1);
	}
	ufont_set_arena_bytes(BR_FONT_ARENA);
	ngui_init(&ui, (unsigned short *)wi.fb, (int)wi.width, (int)wi.height);
	url_in.placeholder = "http://...";
	br_set_theme(ui.theme.text, ui.theme.bg, ui.theme.panel,
		     ui.theme.accent);
	br_set_viewport(wi.width);
	if (u_getcwd(cwd, sizeof(cwd)) != 0 || !cwd[0])
		s_copy(cwd, "/", sizeof(cwd));
	heap_clear();
	origin_cache_load();
	css_cache_init();
	script_cache_init();
	font_cache_init();
	persist_restore();
	hist_load();
	dl_load();
	page_scroll.offset = 0;
	page_scroll.content_h = 0;

	if (arg && arg[0]) {
		navigate(arg, 1);
	} else {
		load_home(1);
		/* Start ready to type: keep the home page, but leave the address
		 * bar empty instead of showing "about:home". */
		ngui_input_set(&url_in, "");
		ngui_set_focus(&ui, ID_URL);
	}

	for (;;) {
		unsigned int action = 0;
		unsigned int now;

		click_url[0] = '\0';
		if (pending_action) {
			action |= pending_action & ACT_WAIT_NAV;
			if (pending_url[0])
				s_copy(click_url, pending_url, sizeof(click_url));
			pending_action = 0;
			pending_url[0] = '\0';
			cancel_fetch = 0;
		} else if (preload_active) {
			if (preload_wait)
				preload_wait = 0;
			else
				preload_step();
		} else if ((preload_pending &&
			    (page_scroll.offset != preload_scroll ||
			     scroll_generation != preload_scroll_gen)) ||
			   (preload_rescan && layout_valid)) {
			preload_scroll = page_scroll.offset;
			preload_scroll_gen = scroll_generation;
			preload_rescan = 0;
			preload_pending = 0;
			preload_node = 0;
			preload_active = 1;
		}
		js_force_layout_pass_reset();
		js_browser_tick();
		media_tick();
		if (pending_hist_delta) {
			int d = pending_hist_delta;

			pending_hist_delta = 0;
			history_traverse_delta(d);
		}
		if (resize_pending && !pending_action) {
			resize_pending = 0;
			resize_sent_w = layout_right - layout_left;
			js_browser_window_event("resize");
		}
		persist_tick();
		dl_poll();
		if (pending_action)
			continue;
		now = u_ticks_ms();
		if (status_until && (int)(now - status_until) >= 0) {
			status_text[0] = '\0';
			status_until = 0;
			status_error = 0;
			ngui_invalidate(&ui);
		}
		if (!ngui_begin(&ui)) {
			page_idle_hover();
			/* The playing track's progress: repaint only the player
			 * box and present the changed pixels, instead of
			 * re-rendering the whole page at 4 Hz. */
			if (media_repaint_due()) {
				media_paint_progress();
				ngui_end_ex(&ui, 1);
				continue;
			}
			/* A queued navigation (e.g. Enter in the URL bar during
			 * a slow fetch) must be handled even when this frame
			 * needs no redraw. */
			if (!action) {
				fetch_workers_stop_if_unfocused();
				u_sleep_ms(10);
				continue;
			}
		} else {
			js_force_layout_pass_reset();
			draw(&action);
			handle_keys(&action);
			handle_page_click(&action);
			page_hover_events();
			anim_after_frame();
			ngui_end(&ui);
		}
		if (action & ACT_NAV) {
			if (click_url[0]) {
				navigate(click_url, 1);
				click_url[0] = '\0';
			} else {
				navigate(url_in.text, 1);
			}
		}
		if (action & ACT_BACK)
			history_traverse_to(hist_pos - 1);
		if (action & ACT_FORWARD)
			history_traverse_to(hist_pos + 1);
		if (action & ACT_RELOAD) {
			if (s_eq(page_url, "about:home"))
				load_home(0);
			else
				navigate(page_url, 0);
		}
		if (action & ACT_HOME)
			load_home(1);
		if (action & ACT_CLOSE)
			quit = 1;
		if (quit)
			break;
		if (pending_action)
			continue;
		fetch_workers_stop_if_unfocused();
		u_sleep_ms(10);
	}
	fetch_workers_stop_all();
	fetch_worker_stop(&dl_worker);
	media_stop_all();
	u_win_close();
	u_exit(0);
}
