/* gallery: an interactive showcase of every widget and primitive in ngui.
 *
 * One scrolling page holds a section per part of the toolkit, with the
 * section list in a reusable ngui_sidebar: typography, the drawing
 * primitives, the theme palette, every procedural icon, buttons, tabs,
 * dropdown selects, progress bars, sliders, text fields, dialog windows
 * (modal and non-modal), the scroll pane
 * and the ngui_cut_* layout helpers.  The
 * controls are live, so all the input paths the toolkit offers are exercised.
 * ESC closes the window after a focused field has cancelled its edit. */

#include "ucmd_lib.h"
#include "ngui.h"

#define START_W         960
#define START_H         640

#define HEADER_H        64
#define SIDEBAR_MAX_W   220
#define SIDEBAR_MIN_W   170
#define STATUS_H        24
#define NAV_HEADERS     2

#define SEC_HEAD_H      34
#define SEC_GAP         24
#define PAGE_BOTTOM     24
#define PAGE_PAD        12
#define CARD_PAD        16

#define TYPO_H          220
#define SHAPES_H        154
#define THEME_H         140
#define ICONS_H         100
#define BUTTONS_H       140
#define TABS_H          166
#define DROPDOWN_H      196
#define PROGRESS_H      160
#define SLIDER_H        176
#define INPUTS_H        440
#define DIALOGS_H       214
#define SCROLL_H        220
#define LAYOUT_H        190
#define CURSORS_H       230

#define LIST_ROWS       12
#define LIST_ROW_H      24

enum section {
	SEC_TEXT,
	SEC_SHAPES,
	SEC_THEME,
	SEC_ICONS,
	SEC_BUTTONS,
	SEC_TABS,
	SEC_DROPDOWN,
	SEC_PROGRESS,
	SEC_SLIDER,
	SEC_INPUTS,
	SEC_DIALOGS,
	SEC_SCROLL,
	SEC_LAYOUT,
	SEC_CURSORS,
	SEC_COUNT
};

enum {
	ID_HEADER_HOME = 1,
	ID_HEADER_PAGE_UP,
	ID_HEADER_RESET,

	ID_BTN_CLICK,
	ID_BTN_RESET,
	ID_ICON_PLUS,
	ID_ICON_REFRESH,
	ID_ICON_PREV,
	ID_ICON_NEXT,

	ID_IN_NAME,
	ID_IN_EMAIL,
	ID_IN_EVENTS,
	ID_IN_DISABLED,
	ID_IN_TEXTAREA,
	ID_BTN_RESET_FIELDS,
	ID_BTN_FILE_DIALOG,
	ID_BTN_TAB_FRESH,
	ID_DROPDOWN_FS,
	ID_PROGRESS_SLIDER,
	ID_SLIDER_VOLUME,
	ID_SLIDER_ZOOM,
	ID_BTN_DLG_MESSAGE,
	ID_BTN_DLG_FORM,
	ID_BTN_DLG_TOOL,

	/* Widgets inside the dialog windows (each window has its own ids). */
	ID_DLG_FORM_NAME,
	ID_DLG_FORM_SIZE,
	ID_DLG_TOOL_SLIDER,
	ID_DLG_TOOL_RESET,
	ID_DLG_TOOL_RANDOM,
	ID_DLG_BUTTONS = 0x80,

	ID_ICON_BASE = 0x200
};

static const int sec_card_h[SEC_COUNT] = {
	TYPO_H, SHAPES_H, THEME_H, ICONS_H,
	BUTTONS_H, TABS_H, DROPDOWN_H, PROGRESS_H, SLIDER_H, INPUTS_H, DIALOGS_H,
	SCROLL_H, LAYOUT_H, CURSORS_H
};

static const char *const sec_titles[SEC_COUNT] = {
	"Text", "Shapes", "Theme", "Icons",
	"Buttons", "Tabs", "Dropdown", "Progress", "Slider", "Inputs", "Dialogs",
	"Scroll", "Layout", "Cursors"
};

static const char *const sec_descs[SEC_COUNT] = {
	"styles, truncation and measurement",
	"rectangles, frames, lines and clipping",
	"the ngui_theme_dark palette",
	"every Adwaita symbolic icon",
	"buttons and icon buttons",
	"horizontal tab strips and fresh-output dots",
	"a select box with a popup list",
	"a plain bar with a soft busy highlight",
	"a draggable value control",
	"single-line fields, the text area and file dialog",
	"dialog windows: modal, non-modal and nested",
	"a nested draggable scroll pane",
	"ngui_cut_* layout helpers",
	"every mouse cursor shape"
};

/* Short sidebar captions: the section heads show sec_descs in full. */
static const char *const sec_subs[SEC_COUNT] = {
	"type and measurement",
	"primitives and clipping",
	"the dark palette",
	"Adwaita symbols",
	"buttons and icon buttons",
	"tabs and fresh dots",
	"select and popup list",
	"track, fill and shimmer",
	"drag a value",
	"fields, editor, files",
	"modal and non-modal",
	"nested scroll panes",
	"cut helpers",
	"every cursor shape"
};

static const char *const color_names[15] = {
	"bg", "panel", "panel_alt", "border", "text",
	"text_dim", "accent", "selection", "button", "button_hot",
	"button_down", "icon_folder", "icon_file", "icon_disk", "error"
};

static const char *const list_items[LIST_ROWS] = {
	"ngui_fill_rect", "ngui_frame", "ngui_line", "ngui_text",
	"ngui_text_styled", "ngui_icon", "ngui_button",
	"ngui_icon_button", "ngui_text_input", "ngui_scroll_begin",
	"ngui_scroll_end", "ngui_cut_left"
};

static struct ngui ui;
static struct ngui_scroll page;
static struct ngui_sidebar sections;
static struct ngui_side_item section_items[SEC_COUNT + NAV_HEADERS];
static int section_nav[SEC_COUNT];
static struct ngui_scroll list_scroll;
static struct ngui_rect scroll_pane_rect;
static int scroll_pane_valid;
static struct ngui_input name_in;
static struct ngui_input email_in;
static struct ngui_input events_in;
static struct ngui_input disabled_in;
static struct ngui_text_area area_in;
static char area_text[512];
static struct ngui_file_dialog file_dlg;

/* Dialogs demo.  msg_dlg and form_dlg are modal over the gallery; tool_dlg
 * is non-modal (the gallery stays usable and follows its slider live);
 * reset_dlg is modal over the tool window only, so it blocks the tool but
 * not the gallery. */
static struct ngui_dialog msg_dlg, form_dlg, tool_dlg, reset_dlg;
static struct ngui_input form_name;
static int form_size = 1;
static struct ngui_slider tool_slider;
static int tool_level = 40;
static int tool_hue;
static char dialog_feedback[96];
static const char *const msg_buttons[3] = { "Cancel", "No", "Yes" };
static const struct ngui_message msg_box = {
	"Save the changes to Untitled?",
	"A message box is ngui_dialog_open_message() + ngui_dialog_message(): "
	"a modal window sized to its wrapped text. The gallery below gets no "
	"clicks or keys until you answer. Enter picks Yes, Esc cancels.",
	msg_buttons, 3, 2, -1
};
static const char *const reset_buttons[2] = { "Keep", "Reset" };
static const struct ngui_message reset_box = {
	"Reset the tool?",
	"This dialog is modal for the tool window only: the tool is blocked, "
	"the gallery is not.",
	reset_buttons, 2, 1, 1
};

static int sec_y[SEC_COUNT];
static int sec_content_h;

static int button_clicks;
static int icon_clicks;
static int list_selected = 2;
static int feedback_error;
static char event_text[96];
static char input_feedback[160];
static int quit;

/* Live ngui_tabs demo: four tabs, one marked with unseen output. */
static struct ngui_tabs demo_tabs;
static struct ngui_tab demo_tab_list[4] = {
	{ "Overview", 0 },
	{ "Activity", 1 },
	{ "Members", 0 },
	{ "Settings", 0 },
};

/* Live ngui_progress_bar demo: the slider drives the partial bar; the
 * second one is complete and therefore does not shimmer. */
static struct ngui_slider progress_slider;
static int progress_value = 38;

/* Live ngui_slider section: two independent sliders with their own ranges. */
static struct ngui_slider demo_slider_volume;
static struct ngui_slider demo_slider_zoom;
static int demo_volume = 42;
static int demo_zoom = 4;

static const char *const demo_tab_bodies[4] = {
	"The active tab fills its background and underlines in the accent colour.",
	"The dot marks a hidden tab that received new output; clicking clears it.",
	"ngui_tabs() returns 1 when the user clicks a different tab.",
	"The caller owns the selection, content and fresh flags.",
};

/* Live ngui_dropdown demo: the caller owns the selected index. */
static struct ngui_dropdown demo_dd;
static int demo_dd_selected = 1;
static int demo_dd_drawn;
static const char *const demo_dd_items[4] = {
	"FAT", "ext4 (Linux)", "exFAT", "NTFS"
};

/* ---- tiny freestanding string helpers ---- */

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

static void s_append(char *d, unsigned int *n, const char *s,
		     unsigned int cap)
{
	while (s && *s && *n + 1 < cap)
		d[(*n)++] = *s++;
	d[*n] = '\0';
}

static void s_append_uint(char *d, unsigned int *n, unsigned int v,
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

static void event_set(const char *s)
{
	s_copy(event_text, s, sizeof(event_text));
}

static struct ngui_rect rect_make(int x, int y, int w, int h)
{
	struct ngui_rect r;

	r.x = x;
	r.y = y;
	r.w = w;
	r.h = h;
	return r;
}

/* ---- layout ---- */

static void gallery_layout(void)
{
	int i, y = 0;

	for (i = 0; i < SEC_COUNT; i++) {
		sec_y[i] = y;
		y += SEC_HEAD_H + sec_card_h[i] + SEC_GAP;
	}
	y -= SEC_GAP;
	sec_content_h = y + PAGE_BOTTOM;
}

static int page_percent(void)
{
	int max = page.content_h - page.view_h;

	if (max <= 0)
		return 0;
	return page.offset * 100 / max;
}

static int active_section(void)
{
	int max = page.content_h - page.view_h;
	int probe = page.offset + 60;
	int i, active = 0;

	if (max > 0 && page.offset >= max - 1)
		return SEC_COUNT - 1;
	for (i = 0; i < SEC_COUNT; i++)
		if (sec_y[i] <= probe)
			active = i;
	return active;
}

static const char *focus_name(void)
{
	switch (ngui_focus(&ui)) {
	case ID_IN_NAME:
		return "name";
	case ID_IN_EMAIL:
		return "prefilled";
	case ID_IN_EVENTS:
		return "events";
	case ID_IN_TEXTAREA:
		return "text area";
	default:
		return "none";
	}
}

/* Every widget is clipped by the scroll pane, but ngui's hit tests use the
 * widget rectangle directly.  Skip widgets that are completely outside the
 * current clip so a click on the status bar can never reach a scrolled-away
 * control. */
static int rect_visible(struct ngui *g, struct ngui_rect r)
{
	struct ngui_rect c;

	if (g->nclip > 0)
		c = g->clip[g->nclip - 1];
	else
		c = rect_make(0, 0, g->w, g->h);
	return r.x < c.x + c.w && r.x + r.w > c.x &&
	       r.y < c.y + c.h && r.y + r.h > c.y;
}

static int gallery_button(struct ngui *g, unsigned int id,
			  struct ngui_rect r, const char *label)
{
	if (!rect_visible(g, r))
		return 0;
	return ngui_button(g, id, r, label);
}

static int gallery_icon_button(struct ngui *g, unsigned int id,
			       struct ngui_rect r, enum ngui_icon icon)
{
	if (!rect_visible(g, r))
		return 0;
	return ngui_icon_button(g, id, r, icon);
}

static int gallery_input(struct ngui *g, unsigned int id,
			 struct ngui_rect r, struct ngui_input *in)
{
	if (!rect_visible(g, r))
		return 0;
	return ngui_text_input(g, id, r, in);
}

static void center_text(struct ngui *g, struct ngui_rect r, const char *s,
			unsigned short color)
{
	int tw = (int)ngui_text_width_ui(g, s);
	int x = r.x + (r.w - tw) / 2;
	int y = r.y + (r.h - 16) / 2;

	ngui_push_clip(g, r);
	ngui_text(g, x, y, s, color);
	ngui_pop_clip(g);
}

/* ---- state ---- */

static void reset_demo(struct ngui *g)
{
	button_clicks = 0;
	icon_clicks = 0;
	list_selected = 2;
	progress_value = 38;
	progress_slider.dragging = 0;
	demo_volume = 42;
	demo_zoom = 4;
	demo_slider_volume.dragging = 0;
	demo_slider_zoom.dragging = 0;
	demo_dd.open = 0;
	demo_dd.press = 0;
	demo_dd_selected = 1;
	ngui_input_set(&name_in, "");
	ngui_input_set(&email_in, "ada@nebos.org");
	ngui_input_set(&events_in, "");
	ngui_input_set(&disabled_in, "Read-only value");
	ngui_set_focus(g, 0);
	s_copy(input_feedback, "No events yet - edit a field.",
		sizeof(input_feedback));
	feedback_error = 0;
	event_set("widgets reset");
	list_scroll.offset = 0;
	ngui_scroll_to(&page, 0);
	ngui_invalidate(g);
}

static void note_input(struct ngui *g, int result, const char *field,
		       const struct ngui_input *in)
{
	char b[160];
	unsigned int n = 0;

	(void)g;
	if (!result)
		return;
	if (result & NGUI_INPUT_SUBMIT) {
		s_append(b, &n, "SUBMIT ", sizeof(b));
		s_append(b, &n, field, sizeof(b));
		s_append(b, &n, ": ", sizeof(b));
		s_append(b, &n, in->text, sizeof(b));
		feedback_error = 0;
	} else if (result & NGUI_INPUT_CANCEL) {
		s_append(b, &n, "CANCEL ", sizeof(b));
		s_append(b, &n, field, sizeof(b));
		s_append(b, &n, " - focus released", sizeof(b));
		feedback_error = 1;
	} else if (result & NGUI_INPUT_CHANGED) {
		s_append(b, &n, "CHANGED ", sizeof(b));
		s_append(b, &n, field, sizeof(b));
		s_append(b, &n, ": ", sizeof(b));
		s_append(b, &n, in->text, sizeof(b));
		feedback_error = 0;
	} else {
		return;
	}
	s_copy(input_feedback, b, sizeof(input_feedback));
	s_copy(event_text, b, sizeof(event_text));
}

/* ---- header and navigation ---- */

static void draw_header(struct ngui *g, struct ngui_rect r)
{
	int bx = r.x + r.w - 16 - (3 * 30 + 2 * 8);
	int by = r.y + 18;
	int sub_right = bx > r.x + 560 ? bx - 14 : r.x + r.w - 18;
	int step;

	ngui_fill_rect(g, r, g->theme.panel);
	ngui_fill_rect(g, rect_make(r.x, r.y, r.w, 2), g->theme.accent);

	ngui_text_styled(g, r.x + 18, r.y + 9, "ngui", 4,
			 g->theme.accent, 2, 1);
	ngui_text_styled(g, r.x + 18 + 64 + 10, r.y + 9,
			 "widget gallery", 14, g->theme.text, 2, 0);
	ngui_text_ellipsis(g, rect_make(r.x + 18, r.y + 40,
					sub_right - (r.x + 18), 16),
			   r.x + 18, r.y + 40,
			   "Every control and primitive exported by ngui.h - pick a section on the left",
			   g->theme.text_dim);
	ngui_fill_rect(g, rect_make(r.x, r.y + r.h - 1, r.w, 1),
		       g->theme.border);

	if (bx < r.x + 560)
		return;

	ngui_fill_rect(g, rect_make(bx - 14, r.y + 18, 1, 28),
		       g->theme.panel_alt);

	if (gallery_icon_button(g, ID_HEADER_HOME,
				rect_make(bx, by, 30, 28),
				NGUI_ICON_HOME)) {
		ngui_scroll_to(&page, 0);
		event_set("jumped to top");
		ngui_invalidate(g);
	}
	if (gallery_icon_button(g, ID_HEADER_PAGE_UP,
				rect_make(bx + 38, by, 30, 28),
				NGUI_ICON_UP)) {
		step = page.view_h > 120 ? page.view_h * 2 / 3 : 120;
		ngui_scroll_to(&page, page.offset - step);
		event_set("scrolled up");
		ngui_invalidate(g);
	}
	if (gallery_icon_button(g, ID_HEADER_RESET,
				rect_make(bx + 76, by, 30, 28),
				NGUI_ICON_REFRESH)) {
		reset_demo(g);
	}
}

static int sidebar_width(struct ngui *g)
{
	int w = g->w / 4;

	if (w < SIDEBAR_MIN_W)
		w = SIDEBAR_MIN_W;
	if (w > SIDEBAR_MAX_W)
		w = SIDEBAR_MAX_W;
	return w;
}

static void add_nav_header(int *n, const char *label)
{
	struct ngui_side_item *it = &section_items[(*n)++];

	it->label = label;
	it->subtitle = 0;
	it->icon = NGUI_SIDEBAR_NO_ICON;
	it->fresh = 0;
	it->header = 1;
}

static void add_nav_row(int *n, int sec)
{
	struct ngui_side_item *it = &section_items[(*n)++];

	it->label = sec_titles[sec];
	it->subtitle = sec_subs[sec];
	it->icon = NGUI_SIDEBAR_NO_ICON;
	it->fresh = 0;
	it->header = 0;
	section_nav[sec] = *n - 1;
}

static void build_section_nav(void)
{
	int i, n = 0;

	add_nav_header(&n, "Foundations");
	for (i = SEC_TEXT; i <= SEC_ICONS; i++)
		add_nav_row(&n, i);
	add_nav_header(&n, "Components");
	for (i = SEC_BUTTONS; i < SEC_COUNT; i++)
		add_nav_row(&n, i);
}

static int section_from_nav(int nav)
{
	int i;

	for (i = 0; i < SEC_COUNT; i++)
		if (section_nav[i] == nav)
			return i;
	return 0;
}

static void draw_sidebar(struct ngui *g, struct ngui_rect r)
{
	sections.active = section_nav[active_section()];
	if (ngui_sidebar(g, &sections, r, section_items,
			 SEC_COUNT + NAV_HEADERS)) {
		char b[96];
		unsigned int n = 0;
		int i = section_from_nav(sections.active);

		ngui_scroll_to(&page, sec_y[i]);
		s_append(b, &n, "jumped to ", sizeof(b));
		s_append(b, &n, sec_titles[i], sizeof(b));
		event_set(b);
		ngui_invalidate(g);
	}
}

/* ---- sections ---- */

static void draw_section_head(struct ngui *g, int x, int y, int w, int idx)
{
	char num[3];
	int dx;

	num[0] = (char)('0' + (idx + 1) / 10);
	num[1] = (char)('0' + (idx + 1) % 10);
	num[2] = '\0';

	ngui_fill_rect(g, rect_make(x, y + 5, 3, 18), g->theme.accent);
	ngui_text(g, x + 12, y + 6, num, g->theme.accent);
	ngui_text_styled(g, x + 34, y + 6, sec_titles[idx],
			 s_len(sec_titles[idx]), g->theme.text, 1, 1);

	dx = x + 34 + (int)ngui_text_width_ui(g, sec_titles[idx]) + 14;
	if (dx < x + w - 16)
		ngui_text_ellipsis(g, rect_make(dx, y + 6, x + w - dx, 16),
				   dx, y + 6, sec_descs[idx],
				   g->theme.text_dim);
}

static void draw_typography(struct ngui *g, struct ngui_rect card)
{
	int x = card.x + CARD_PAD;
	int y = card.y + 14;
	int label_w = 190;
	int value_x = x + label_w;
	int value_w = card.x + card.w - CARD_PAD - value_x;
	char buf[64];
	unsigned int n = 0;

	ngui_text(g, x, y + 4, "Heading", g->theme.text_dim);
	ngui_push_clip(g, rect_make(value_x, y, value_w, 32));
	ngui_text_styled(g, value_x, y, "Widget gallery", 14,
			 g->theme.text, 2, 1);
	ngui_pop_clip(g);
	y += 38;

	ngui_text(g, x, y + 2, "Body", g->theme.text_dim);
	ngui_text_ellipsis(g, rect_make(value_x, y + 2, value_w, 16),
			   value_x, y + 2,
			   "The quick brown fox jumps over the lazy dog.",
			   g->theme.text);
	y += 22;

	ngui_text(g, x, y + 2, "Dim / secondary", g->theme.text_dim);
	ngui_text_ellipsis(g, rect_make(value_x, y + 2, value_w, 16),
			   value_x, y + 2,
			   "Secondary text recedes into the background.",
			   g->theme.text_dim);
	y += 22;

	ngui_text(g, x, y + 2, "Accent", g->theme.text_dim);
	ngui_text_ellipsis(g, rect_make(value_x, y + 2, value_w, 16),
			   value_x, y + 2,
			   "Accent: selection, focus and interactive detail.",
			   g->theme.accent);
	y += 22;

	ngui_text(g, x, y + 2, "Error", g->theme.text_dim);
	ngui_text_ellipsis(g, rect_make(value_x, y + 2, value_w, 16),
			   value_x, y + 2,
			   "Error: the widget could not be opened.",
			   g->theme.error);
	y += 22;

	ngui_text(g, x, y + 2, "ngui_text_n (n = 17)", g->theme.text_dim);
	ngui_push_clip(g, rect_make(value_x, y + 2, value_w, 16));
	ngui_text_n(g, value_x, y + 2, "draws only seventeen chars", 17,
		    g->theme.text);
	ngui_pop_clip(g);
	y += 22;

	ngui_text(g, x, y + 2, "ngui_text_ellipsis", g->theme.text_dim);
	ngui_text_ellipsis(g, rect_make(value_x, y + 2, value_w, 16),
			   value_x, y + 2,
			   "This caption is deliberately much too long to fit inside its rectangle, so ngui crops it with three dots.",
			   g->theme.text);
	y += 22;

	ngui_text(g, x, y + 2, "ngui_text_width", g->theme.text_dim);
	n = 0;
	s_append(buf, &n, "ngui_text_width(\"ngui\") = ", sizeof(buf));
	s_append_uint(buf, &n, ngui_text_width_ui(g, "ngui"), sizeof(buf));
	s_append(buf, &n, " px", sizeof(buf));
	ngui_text_ellipsis(g, rect_make(value_x, y + 2, value_w, 16),
			   value_x, y + 2, buf, g->theme.text);
}

static void draw_shapes(struct ngui *g, struct ngui_rect card)
{
	int x = card.x + CARD_PAD;
	int top = card.y + 16;
	int label_w = 120;
	int right_x = card.x + card.w / 2 + 8;
	int right_w = card.x + card.w - CARD_PAD - right_x;
	struct ngui_rect fr, inner;
	int px[7] = {0, 22, 44, 66, 88, 110, 132};
	int py[7] = {32, 18, 26, 8, 16, 4, 12};
	int i;

	ngui_text(g, x, top + 3, "fill_rect", g->theme.text_dim);
	for (i = 0; i < 5; i++) {
		unsigned short colors[5];
		struct ngui_rect sw;

		colors[0] = g->theme.accent;
		colors[1] = g->theme.selection;
		colors[2] = g->theme.icon_folder;
		colors[3] = g->theme.error;
		colors[4] = g->theme.panel_alt;
		sw = rect_make(x + label_w + i * 28, top, 22, 22);
		ngui_fill_rect(g, sw, colors[i]);
		ngui_frame(g, sw, g->theme.border);
	}

	ngui_text(g, x, top + 37, "frame / inset", g->theme.text_dim);
	fr = rect_make(x + label_w, top + 34, 150, 28);
	ngui_fill_rect(g, fr, g->theme.panel_alt);
	ngui_frame(g, fr, g->theme.border);
	inner = fr;
	ngui_inset(&inner, 5);
	ngui_frame(g, inner, g->theme.accent);

	ngui_text(g, x, top + 75, "ngui_line", g->theme.text_dim);
	for (i = 0; i < 6; i++)
		ngui_line(g, x + label_w + px[i], top + 72 + py[i],
			  x + label_w + px[i + 1], top + 72 + py[i + 1],
			  g->theme.accent);

	if (right_w < 160)
		return;

	ngui_text(g, right_x, card.y + 16, "push_clip / pop_clip",
		  g->theme.text_dim);
	{
		struct ngui_rect vp = rect_make(right_x, card.y + 36,
						right_w, card.h - 52);

		ngui_fill_rect(g, vp, g->theme.bg);
		ngui_push_clip(g, vp);
		for (i = -vp.h; i < vp.w; i += 16) {
			unsigned short c = ((i / 16) & 1) ?
				g->theme.panel_alt : g->theme.button;

			ngui_line(g, vp.x + i, vp.y,
				  vp.x + i + vp.h, vp.y + vp.h, c);
		}
		ngui_fill_rect(g, rect_make(vp.x - 20, vp.y + 14, 60, 30),
			       g->theme.icon_folder);
		ngui_text_styled(g, vp.x - 24, vp.y + vp.h / 2 - 24,
				 "CLIPPED", 7, g->theme.accent, 3, 1);
		ngui_pop_clip(g);
		ngui_frame(g, vp, g->theme.accent);
	}
}

static void draw_theme(struct ngui *g, struct ngui_rect card)
{
	unsigned short colors[15];
	int colw = (card.w - 2 * CARD_PAD) / 3;
	int i;

	colors[0] = g->theme.bg;
	colors[1] = g->theme.panel;
	colors[2] = g->theme.panel_alt;
	colors[3] = g->theme.border;
	colors[4] = g->theme.text;
	colors[5] = g->theme.text_dim;
	colors[6] = g->theme.accent;
	colors[7] = g->theme.selection;
	colors[8] = g->theme.button;
	colors[9] = g->theme.button_hot;
	colors[10] = g->theme.button_down;
	colors[11] = g->theme.icon_folder;
	colors[12] = g->theme.icon_file;
	colors[13] = g->theme.icon_disk;
	colors[14] = g->theme.error;

	for (i = 0; i < 15; i++) {
		int cx = card.x + CARD_PAD + (i % 3) * colw;
		int cy = card.y + 14 + (i / 3) * 22;
		struct ngui_rect sw = rect_make(cx, cy, 16, 16);

		ngui_fill_rect(g, sw, colors[i]);
		ngui_frame(g, sw, g->theme.border);
		if (colw > 20)
			ngui_text_ellipsis(g, rect_make(cx + 24, cy,
							colw - 24, 16),
					   cx + 24, cy, color_names[i],
					   g->theme.text);
	}
}

static void draw_icons(struct ngui *g, struct ngui_rect card)
{
	int cell = (card.w - 2 * CARD_PAD) / NGUI_ICON_COUNT;
	int bs = cell >= 56 ? 40 : 30;
	int y = card.y + 12;
	int i;
	char count[24];
	unsigned int n = 0;

	if (cell < 20)
		return;
	if (bs > cell - 4)
		bs = cell - 4;
	for (i = 0; i < NGUI_ICON_COUNT; i++) {
		const char *name = ngui_icon_name((enum ngui_icon)i);
		int cx = card.x + CARD_PAD + i * cell;
		int bx = cx + (cell - bs) / 2;
		int tw, tx, ly = y + bs + 4;
		struct ngui_rect lr;

		if (gallery_icon_button(g, ID_ICON_BASE + (unsigned int)i,
					rect_make(bx, y, bs, bs),
					(enum ngui_icon)i)) {
			char b[64];
			unsigned int m = 0;

			icon_clicks++;
			s_append(b, &m, "icon '", sizeof(b));
			s_append(b, &m, name, sizeof(b));
			s_append(b, &m, "' - ", sizeof(b));
			s_append_uint(b, &m, (unsigned int)icon_clicks,
				      sizeof(b));
			s_append(b, &m, icon_clicks == 1 ?
				  " click" : " clicks", sizeof(b));
			event_set(b);
			ngui_invalidate(g);
		}

		tw = (int)ngui_text_width_ui(g, name);
		tx = cx + (cell - tw) / 2;
		lr = rect_make(cx + 2, ly, cell - 4, 16);
		if (tx < lr.x)
			tx = lr.x;
		ngui_text_ellipsis(g, lr, tx, ly, name,
				   g->theme.text_dim);
	}

	s_append(count, &n, "icon clicks: ", sizeof(count));
	s_append_uint(count, &n, (unsigned int)icon_clicks, sizeof(count));
	ngui_text_ellipsis(g, rect_make(card.x + CARD_PAD, card.y + 74,
					card.w - 2 * CARD_PAD, 16),
			   card.x + CARD_PAD, card.y + 74,
			   "Click an icon button - every one is live",
			   g->theme.text_dim);
	if (card.w > 650) {
		int cw = (int)ngui_text_width_ui(g, count);

		ngui_text(g, card.x + card.w - CARD_PAD - cw,
			  card.y + 74, count, g->theme.text_dim);
	}
}

static void draw_buttons(struct ngui *g, struct ngui_rect card)
{
	int x = card.x + CARD_PAD;
	int y = card.y + 18;
	char num[16];
	char buf[32];
	unsigned int n;

	if (gallery_button(g, ID_BTN_CLICK,
			   rect_make(x, y, 96, NGUI_BUTTON_H), "Click me")) {
		char b[64];
		unsigned int m = 0;

		button_clicks++;
		s_append(b, &m, "button clicked - total ", sizeof(b));
		s_append_uint(b, &m, (unsigned int)button_clicks, sizeof(b));
		event_set(b);
	}
	if (gallery_button(g, ID_BTN_RESET,
			   rect_make(x + 104, y, 80, NGUI_BUTTON_H),
			   "Reset")) {
		button_clicks = 0;
		event_set("button counter reset");
	}
	if (gallery_icon_button(g, ID_ICON_PLUS,
				rect_make(x + 192, y, 30, NGUI_BUTTON_H),
				NGUI_ICON_PLUS)) {
		char b[64];
		unsigned int m = 0;

		button_clicks++;
		s_append(b, &m, "icon button '+' - total ", sizeof(b));
		s_append_uint(b, &m, (unsigned int)button_clicks, sizeof(b));
		event_set(b);
	}
	if (gallery_icon_button(g, ID_ICON_REFRESH,
				rect_make(x + 228, y, 30, NGUI_BUTTON_H),
				NGUI_ICON_REFRESH)) {
		button_clicks = 0;
		event_set("button counter reset");
	}
	if (gallery_icon_button(g, ID_ICON_PREV,
				rect_make(x + 264, y, 30, NGUI_BUTTON_H),
				NGUI_ICON_CHEVRON_LEFT))
		event_set("chevron left pressed");
	if (gallery_icon_button(g, ID_ICON_NEXT,
				rect_make(x + 300, y, 30, NGUI_BUTTON_H),
				NGUI_ICON_CHEVRON_RIGHT))
		event_set("chevron right pressed");

	n = 0;
	s_append_uint(num, &n, (unsigned int)button_clicks, sizeof(num));
	if (card.w > 620) {
		int right = card.x + card.w - CARD_PAD;
		int vw = (int)ngui_text_width_px(g, num, n, g->font_px * 2, 1, 0, 0);

		ngui_text(g, right - 96, card.y + 18, "TOTAL CLICKS",
			  g->theme.text_dim);
		ngui_text_styled(g, right - vw, card.y + 40, num, n,
				 g->theme.accent, 2, 1);
	} else {
		unsigned int m = 0;

		s_append(buf, &m, "clicks: ", sizeof(buf));
		s_append_uint(buf, &m, (unsigned int)button_clicks,
			      sizeof(buf));
		ngui_text(g, x, card.y + 56, buf, g->theme.accent);
	}

	ngui_text_ellipsis(g, rect_make(x, card.y + 72, card.w - 2 * CARD_PAD,
					16),
			   x, card.y + 72,
			   "Buttons fire on release inside; hover lights the raised edge.",
			   g->theme.text_dim);
	ngui_text_ellipsis(g, rect_make(x, card.y + 94, card.w - 2 * CARD_PAD,
					16),
			   x, card.y + 94,
			   "Pressed buttons keep the accent fill until you let go.",
			   g->theme.text_dim);
	ngui_text_ellipsis(g, rect_make(x, card.y + 116, card.w - 2 * CARD_PAD,
					16),
			   x, card.y + 116,
			   "ngui_button(ui, id, rect, label) / ngui_icon_button(ui, id, rect, icon)",
			   g->theme.border);
}

static void draw_tabs_demo(struct ngui *g, struct ngui_rect card)
{
	int x = card.x + CARD_PAD;
	int y = card.y + 12;
	int w = card.w - 2 * CARD_PAD;
	struct ngui_rect strip, panel;

	ngui_text_ellipsis(g, rect_make(x, y, w, 16), x, y,
			   "ngui_tabs - click a tab; the dot marks unseen output.",
			   g->theme.text_dim);
	y += 22;

	strip = rect_make(x, y, w, 28);
	ngui_fill_rect(g, strip, g->theme.panel);
	ngui_fill_rect(g, rect_make(strip.x, strip.y + strip.h - 1,
				    strip.w, 1), g->theme.border);
	if (rect_visible(g, strip) &&
	    ngui_tabs(g, &demo_tabs, rect_make(x + 4, y + 2, w - 8, 24),
		      demo_tab_list, 4)) {
		char b[64];
		unsigned int n = 0;

		demo_tab_list[demo_tabs.active].fresh = 0;
		s_append(b, &n, "tabs: switched to ", sizeof(b));
		s_append(b, &n, demo_tab_list[demo_tabs.active].label,
			 sizeof(b));
		event_set(b);
	}
	y += 28 + 10;

	panel = rect_make(x, y, w, 48);
	ngui_fill_round_rect(g, panel, 6, 6, 6, 6, g->theme.panel_alt);
	ngui_text(g, panel.x + 12, panel.y + 9,
		  demo_tab_list[demo_tabs.active].label, g->theme.text);
	ngui_text_ellipsis(g, rect_make(panel.x + 12, panel.y + 28,
					panel.w - 24, 16),
			   panel.x + 12, panel.y + 28,
			   demo_tab_bodies[demo_tabs.active],
			   g->theme.text_dim);
	y += 48 + 10;

	if (gallery_button(g, ID_BTN_TAB_FRESH, rect_make(x, y, 170, 26),
			   "Mark a tab as unseen")) {
		int mark = (demo_tabs.active + 1) % 4;

		demo_tab_list[mark].fresh = 1;
		event_set("tabs: the next tab now shows an unseen dot");
		ngui_invalidate(g);
	}
	if (w > 380)
		ngui_text_ellipsis(g,
				   rect_make(x + 182, y + 5, w - 182, 16),
				   x + 182, y + 5,
				   "ngui_tabs() handles press/release and returns 1 on a change.",
				   g->theme.text_dim);
}

static void draw_dropdown_demo(struct ngui *g, struct ngui_rect card)
{
	int x = card.x + CARD_PAD;
	int y = card.y + 12;
	int w = card.w - 2 * CARD_PAD;
	struct ngui_rect box;
	char b[96];
	unsigned int n = 0;

	ngui_text_ellipsis(g, rect_make(x, y, w, 16), x, y,
			   "ngui_dropdown - click the button, then an item in the list.",
			   g->theme.text_dim);
	y += 24;

	ngui_text(g, x, y + 6, "Filesystem", g->theme.text);
	box = rect_make(x + 100, y, 220, NGUI_BUTTON_H);
	if (rect_visible(g, box)) {
		/* Mark the call: a section scrolled out of view closes its
		 * popup. */
		demo_dd_drawn = 1;
		if (ngui_dropdown(g, ID_DROPDOWN_FS, &demo_dd, box,
				  demo_dd_items, 4, &demo_dd_selected)) {
			s_append(b, &n, "dropdown: selected ", sizeof(b));
			s_append(b, &n, demo_dd_items[demo_dd_selected],
				 sizeof(b));
			event_set(b);
		}
	}
	y += 38;

	n = 0;
	s_append(b, &n, "Selected: ", sizeof(b));
	s_append(b, &n, demo_dd_items[demo_dd_selected], sizeof(b));
	ngui_text(g, x, y, b, g->theme.accent);
	y += 24;

	ngui_text_ellipsis(g, rect_make(x, y, w, 16), x, y,
			   "The list is painted over every other widget, so nothing can cover it.",
			   g->theme.text_dim);
	y += 20;
	ngui_text_ellipsis(g, rect_make(x, y, w, 16), x, y,
			   "It opens upward near the window bottom; an outside click closes it.",
			   g->theme.text_dim);
	y += 22;
	ngui_text_ellipsis(g, rect_make(x, y, w, 16), x, y,
			   "ngui_dropdown(ui, id, &state, rect, items, count, &selected)",
			   g->theme.border);
}

static void draw_progress(struct ngui *g, struct ngui_rect card)
{
	int x = card.x + CARD_PAD;
	int w = card.w - 2 * CARD_PAD;
	int label_w = 92;
	int bar_w = w - label_w - 54;
	int y = card.y + 12;
	char buf[24];
	unsigned int n = 0;

	if (bar_w < 40)
		bar_w = 40;
	ngui_text_ellipsis(g, rect_make(x, y, w, 16), x, y,
			   "ngui_progress_bar - a plain track and fill with a soft busy highlight.",
			   g->theme.text_dim);
	y += 24;

	ngui_text(g, x, y + 1, "Uploading", g->theme.text);
	ngui_progress_bar(g, rect_make(x + label_w, y, bar_w, 14),
			  progress_value, 100);
	s_append_uint(buf, &n, (unsigned int)progress_value, sizeof(buf));
	s_append(buf, &n, "%", sizeof(buf));
	ngui_text(g, x + w - 34, y + 1, buf, g->theme.text);
	y += 26;

	ngui_text(g, x, y + 1, "Complete", g->theme.text_dim);
	ngui_progress_bar(g, rect_make(x + label_w, y, bar_w, 14), 100, 100);
	ngui_text(g, x + w - 34, y + 1, "100%", g->theme.text_dim);
	y += 28;

	ngui_text(g, x, y + 3, "Value", g->theme.text_dim);
	if (rect_visible(g, rect_make(x + label_w, y, bar_w, 20)) &&
	    ngui_slider(g, ID_PROGRESS_SLIDER, &progress_slider,
			rect_make(x + label_w, y, bar_w, 20),
			&progress_value, 0, 100))
		event_set("progress: value changed");
	y += 30;

	ngui_text_ellipsis(g, rect_make(x, y, w, 16), x, y,
			   "The highlight crosses at a constant speed every ~3.4 s while the value is below max.",
			   g->theme.border);
}

static void draw_slider_demo(struct ngui *g, struct ngui_rect card)
{
	int x = card.x + CARD_PAD;
	int w = card.w - 2 * CARD_PAD;
	int label_w = 96;
	int value_w = 54;
	int track_w = w - label_w - value_w;
	int y = card.y + 12;
	char buf[24];
	unsigned int n;

	if (track_w < 40)
		track_w = 40;
	ngui_text_ellipsis(g, rect_make(x, y, w, 16), x, y,
			   "ngui_slider - click or drag the knob; the caller owns the value.",
			   g->theme.text_dim);
	y += 26;

	ngui_text(g, x, y + 2, "Volume", g->theme.text);
	if (rect_visible(g, rect_make(x + label_w, y, track_w, 20)) &&
	    ngui_slider(g, ID_SLIDER_VOLUME, &demo_slider_volume,
			rect_make(x + label_w, y, track_w, 20),
			&demo_volume, 0, 100))
		event_set("slider: volume changed");
	n = 0;
	s_append_uint(buf, &n, (unsigned int)demo_volume, sizeof(buf));
	s_append(buf, &n, "%", sizeof(buf));
	ngui_text(g, x + w - (int)ngui_text_width_ui(g, buf), y + 2, buf,
		  g->theme.text);
	y += 34;

	ngui_text(g, x, y + 2, "Zoom", g->theme.text);
	if (rect_visible(g, rect_make(x + label_w, y, track_w, 20)) &&
	    ngui_slider(g, ID_SLIDER_ZOOM, &demo_slider_zoom,
			rect_make(x + label_w, y, track_w, 20),
			&demo_zoom, 1, 8))
		event_set("slider: zoom changed");
	n = 0;
	s_append_uint(buf, &n, (unsigned int)demo_zoom, sizeof(buf));
	s_append(buf, &n, "x", sizeof(buf));
	ngui_text(g, x + w - (int)ngui_text_width_ui(g, buf), y + 2, buf,
		  g->theme.text);
	y += 34;

	ngui_text_ellipsis(g, rect_make(x, y, w, 16), x, y,
			   "A press anywhere jumps the knob there; the drag keeps following",
			   g->theme.border);
	y += 18;
	ngui_text_ellipsis(g, rect_make(x, y, w, 16), x, y,
			   "outside the window, and ngui_slider() returns 1 on a change.",
			   g->theme.border);
}

static void area_reset(void)
{
	static const char demo[] =
		"ngui_text_area is a multi-line editor.\n"
		"\n"
		"Click to place the caret, drag to select,\n"
		"double-click a word, or press Ctrl+A.\n"
		"Tab inserts a tab stop; the arrows, Home,\n"
		"End and PageUp/PageDown move around.\n"
		"Long lines soft-wrap at word boundaries.\n";

	s_copy(area_text, demo, sizeof(area_text));
	area_in.text = area_text;
	area_in.cap = sizeof(area_text);
	area_in.len = s_len(area_text);
	area_in.cursor = 0;
	area_in.anchor = 0;
	area_in.dragging = 0;
	area_in.scroll.offset = 0;
	area_in.scroll.bar_vis = 0;
	area_in.scroll.bar_target = 0;
	area_in.line = 1;
	area_in.column = 1;
}

static void draw_inputs(struct ngui *g, struct ngui_rect card)
{
	int x = card.x + CARD_PAD;
	int top = card.y + 16;
	int label_w = 126;
	int iw = card.w / 2 - 80;
	int field_y = top;
	int help_x, help_w, help_h;
	int result;
	int feedback_y = top + 144;

	if (iw < 220)
		iw = 220;
	if (iw > 340)
		iw = 340;

	ngui_text(g, x, field_y + 4, "Name", g->theme.text_dim);
	result = gallery_input(g, ID_IN_NAME,
			       rect_make(x + label_w, field_y, iw, 24),
			       &name_in);
	note_input(g, result, "name", &name_in);
	field_y += 36;

	ngui_text(g, x, field_y + 4, "Prefilled", g->theme.text_dim);
	result = gallery_input(g, ID_IN_EMAIL,
			       rect_make(x + label_w, field_y, iw, 24),
			       &email_in);
	note_input(g, result, "prefilled", &email_in);
	field_y += 36;

	ngui_text(g, x, field_y + 4, "Events", g->theme.text_dim);
	result = gallery_input(g, ID_IN_EVENTS,
			       rect_make(x + label_w, field_y, iw, 24),
			       &events_in);
	note_input(g, result, "events", &events_in);
	field_y += 36;

	ngui_text(g, x, field_y + 4, "Disabled", g->theme.text_dim);
	/* A disabled field ignores clicks and keys, so it never reports an
	 * event; the value stays in the same proportional face, dimmed. */
	gallery_input(g, ID_IN_DISABLED,
		      rect_make(x + label_w, field_y, iw, 24),
		      &disabled_in);

	help_x = x + label_w + iw + 24;
	help_w = card.x + card.w - CARD_PAD - help_x;
	help_h = 200;

	if (help_w >= 150) {
		int hx = help_x;
		int hy = top;

		ngui_fill_rect(g, rect_make(hx, hy, help_w, help_h),
			       g->theme.bg);
		ngui_frame(g, rect_make(hx, hy, help_w, help_h),
			   g->theme.border);
		ngui_text(g, hx + 10, hy + 9, "TEXT INPUT",
			  g->theme.accent);
		ngui_text(g, hx + 10, hy + 36, "Return - submit",
			  g->theme.text_dim);
		ngui_text(g, hx + 10, hy + 54, "Esc - cancel focus",
			  g->theme.text_dim);
		ngui_text(g, hx + 10, hy + 72, "Arrows - move caret",
			  g->theme.text_dim);
		ngui_text(g, hx + 10, hy + 90, "Ctrl+Left/Right - words",
			  g->theme.text_dim);
		ngui_text(g, hx + 10, hy + 108, "Ctrl+Del/Bksp - words",
			  g->theme.text_dim);
		ngui_text(g, hx + 10, hy + 126, "Drag - select, Ctrl+A all",
			  g->theme.text_dim);
		ngui_text(g, hx + 10, hy + 144, "Home/End, Ctrl+U - ends/clear",
			  g->theme.text_dim);
		ngui_text(g, hx + 10, hy + 162, "Tab - focus first",
			  g->theme.text_dim);
		ngui_text(g, hx + 10, hy + 180, "Disabled - no input",
			  g->theme.text_dim);
	}

	if (input_feedback[0])
		ngui_text_ellipsis(g, rect_make(x, feedback_y,
						(help_w >= 150 ?
						 help_x - x - 12 :
						 card.w - 2 * CARD_PAD),
						16),
				   x, feedback_y, input_feedback,
				   feedback_error ? g->theme.error :
						    g->theme.accent);
	ngui_text_ellipsis(g, rect_make(x, top + 166,
					(help_w >= 150 ?
					 help_x - x - 12 :
					 card.w - 2 * CARD_PAD), 16),
			   x, top + 166,
			   "Return submits, Esc cancels, Ctrl+U clears.",
			   g->theme.text_dim);

	if (gallery_button(g, ID_BTN_RESET_FIELDS,
			   rect_make(x, top + 186, 104, 26),
			   "Reset fields")) {
		ngui_input_set(&name_in, "");
		ngui_input_set(&email_in, "ada@nebos.org");
		ngui_input_set(&events_in, "");
		ngui_input_set(&disabled_in, "Read-only value");
		area_reset();
		ngui_set_focus(g, 0);
		s_copy(input_feedback, "Fields reset to their defaults.",
			sizeof(input_feedback));
		feedback_error = 0;
		event_set("input fields reset");
	}
	if (gallery_button(g, ID_BTN_FILE_DIALOG,
			   rect_make(x + 114, top + 186, 124, 26),
			   "Browse files...")) {
		ngui_file_dialog_open(&file_dlg, NGUI_FILE_OPEN, "/", "",
				      0x5000);
		ngui_invalidate(g);
	}
	if (help_w >= 150)
		ngui_text(g, x + 250, top + 192,
			  "ngui_file_dialog() opens a modal window.",
			  g->theme.border);

	{
		int area_y = top + 246;
		struct ngui_rect ar = rect_make(x, area_y,
						card.w - 2 * CARD_PAD,
						card.h -
						(area_y - card.y) - 14);

		ngui_text_ellipsis(g,
			rect_make(x, area_y - 20, ar.w, 16),
			x, area_y - 20,
			"Multi-line text area (ngui_text_area) - Esc leaves the field",
			g->theme.accent);
		if (rect_visible(g, ar)) {
			int r = ngui_text_area(g, ID_IN_TEXTAREA, ar,
					       &area_in);

			if (r & NGUI_TEXTAREA_CHANGED) {
				char b[96];
				unsigned int n = 0;

				s_append(b, &n, "text area: ", sizeof(b));
				s_append_uint(b, &n, area_in.len, sizeof(b));
				s_append(b, &n, " bytes, Ln ", sizeof(b));
				s_append_uint(b, &n, area_in.line, sizeof(b));
				s_append(b, &n, " Col ", sizeof(b));
				s_append_uint(b, &n, area_in.column,
					      sizeof(b));
				s_copy(input_feedback, b,
					sizeof(input_feedback));
				feedback_error = 0;
				event_set("text area changed");
			} else if (r & NGUI_TEXTAREA_CANCEL) {
				s_copy(input_feedback, "Text area focus left.",
					sizeof(input_feedback));
				feedback_error = 0;
				event_set("text area cancelled");
			}
		}
	}
}

static unsigned short tool_colour(void)
{
	static const unsigned short hues[4] = {
		NGUI_RGB(84, 132, 224), NGUI_RGB(110, 210, 130),
		NGUI_RGB(238, 198, 88), NGUI_RGB(238, 116, 116)
	};

	return hues[tool_hue & 3];
}

static void dialog_note(const char *s)
{
	s_copy(dialog_feedback, s, sizeof(dialog_feedback));
	event_set(s);
	ngui_invalidate(&ui);
}

static void draw_dialogs(struct ngui *g, struct ngui_rect card)
{
	int x = card.x + CARD_PAD;
	int top = card.y + CARD_PAD;
	int bw = 150, gap = 10, bar_w;
	struct ngui_rect bar;

	ngui_fill_round_rect(g, card, NGUI_RADIUS, NGUI_RADIUS, NGUI_RADIUS,
			     NGUI_RADIUS, g->theme.panel);
	ngui_text(g, x, top, "ngui_dialog opens a separate window of this "
		  "process, centred on and stacked above its parent.",
		  g->theme.text_dim);
	ngui_text(g, x, top + 20, "Modal dialogs block the parent window; "
		  "non-modal ones leave it usable.", g->theme.text_dim);

	if (gallery_button(g, ID_BTN_DLG_MESSAGE,
			   rect_make(x, top + 52, bw, 28), "Message box...") &&
	    !msg_dlg.open) {
		if (ngui_dialog_open_message(&msg_dlg, g, "Message box",
					     &msg_box, NGUI_DIALOG_MODAL) == 0)
			dialog_note("opened a modal message box");
		else
			dialog_note("could not open the dialog window");
	}
	if (gallery_button(g, ID_BTN_DLG_FORM,
			   rect_make(x + bw + gap, top + 52, bw, 28),
			   "Modal form...") && !form_dlg.open) {
		if (ngui_dialog_open(&form_dlg, g, 380, 230, "New project",
				     NGUI_DIALOG_MODAL) == 0) {
			ngui_input_set(&form_name, "");
			ngui_set_focus(&form_dlg.ui, ID_DLG_FORM_NAME);
			dialog_note("opened a modal form");
		} else {
			dialog_note("could not open the dialog window");
		}
	}
	if (gallery_button(g, ID_BTN_DLG_TOOL,
			   rect_make(x + 2 * (bw + gap), top + 52, bw, 28),
			   tool_dlg.open ? "Close tool" : "Tool window...")) {
		if (tool_dlg.open) {
			ngui_dialog_close(&reset_dlg);
			ngui_dialog_close(&tool_dlg);
			dialog_note("closed the non-modal tool");
		} else if (ngui_dialog_open(&tool_dlg, g, 300, 190, "Tool",
					    0) == 0) {
			dialog_note("opened a non-modal tool window");
		} else {
			dialog_note("could not open the dialog window");
		}
	}

	/* The tool window drives this bar live, so both windows visibly work
	 * at the same time. */
	ngui_text(g, x, top + 98, "Tool level", g->theme.text_dim);
	bar = rect_make(x + 90, top + 96, card.w - 2 * CARD_PAD - 90, 20);
	ngui_fill_round_rect(g, bar, 4, 4, 4, 4, g->theme.bg);
	bar_w = bar.w * tool_level / 100;
	if (bar_w > 0)
		ngui_fill_round_rect(g, rect_make(bar.x, bar.y, bar_w, bar.h),
				     4, 4, 4, 4, tool_colour());
	ngui_text(g, x, top + 132, dialog_feedback[0] ? dialog_feedback :
		  "No dialog yet.", g->theme.accent);
	ngui_text(g, x, top + 156, msg_dlg.open || form_dlg.open ?
		  "A modal dialog is open: this window ignores input." :
		  tool_dlg.open ? "The tool window is open and non-modal." :
		  "Open a dialog above.", g->theme.text_dim);
}

static void run_message_dialog(void)
{
	int r;

	if (!msg_dlg.open)
		return;
	r = ngui_dialog_message(&msg_dlg, &msg_box);
	if (r == NGUI_DIALOG_NONE)
		return;
	ngui_dialog_close(&msg_dlg);
	dialog_note(r == 2 ? "message box: Yes" : r == 1 ? "message box: No" :
		    "message box: cancelled");
}

static void run_form_dialog(void)
{
	static const char *const btns[2] = { "Cancel", "Create" };
	static const char *const sizes[3] = { "Small", "Medium", "Large" };
	struct ngui *g = &form_dlg.ui;
	int r = NGUI_DIALOG_NONE, i, res;

	if (!form_dlg.open)
		return;
	if (ngui_dialog_begin(&form_dlg)) {
		struct ngui_rect b = ngui_dialog_body(&form_dlg);

		ngui_text(g, b.x, b.y, "Name", g->theme.text_dim);
		res = ngui_text_input(g, ID_DLG_FORM_NAME,
				      rect_make(b.x, b.y + 20, b.w, 26),
				      &form_name);
		if (res & NGUI_INPUT_SUBMIT)
			r = 1;
		/* Esc in the field cancels the dialog, like Esc anywhere. */
		if ((res & NGUI_INPUT_CANCEL) && !(res & NGUI_INPUT_NEXT))
			r = NGUI_DIALOG_CANCEL;
		ngui_text(g, b.x, b.y + 58, "Size", g->theme.text_dim);
		for (i = 0; i < 3; i++)
			if (ngui_menu_item(g, ID_DLG_FORM_SIZE + 0x10 + i,
					   rect_make(b.x + 50 + i * 96,
						     b.y + 54, 90, 24),
					   sizes[i], 0, form_size == i))
				form_size = i;
		if (r == NGUI_DIALOG_NONE)
			r = ngui_dialog_buttons(&form_dlg, ID_DLG_BUTTONS,
						btns, 2, 1);
	}
	ngui_dialog_end(&form_dlg);
	if (r == NGUI_DIALOG_NONE || r == 1) {
		if (r == 1) {
			char b[96];
			unsigned int n = 0;

			if (!form_name.text[0]) {
				ngui_set_focus(g, ID_DLG_FORM_NAME);
				ngui_invalidate(g);
				return;
			}
			s_append(b, &n, "form: created ", sizeof(b));
			s_append(b, &n, form_name.text, sizeof(b));
			s_append(b, &n, " (", sizeof(b));
			s_append(b, &n, sizes[form_size], sizeof(b));
			s_append(b, &n, ")", sizeof(b));
			ngui_dialog_close(&form_dlg);
			dialog_note(b);
		}
		return;
	}
	ngui_dialog_close(&form_dlg);
	dialog_note("form: cancelled");
}

static void run_tool_dialog(void)
{
	static const char *const btns[1] = { "Close" };
	struct ngui *g = &tool_dlg.ui;
	int r = NGUI_DIALOG_NONE, rr;

	if (!tool_dlg.open)
		return;
	if (ngui_dialog_begin(&tool_dlg)) {
		struct ngui_rect b = ngui_dialog_body(&tool_dlg);
		char t[32];
		unsigned int n = 0;


		s_append(t, &n, "Level ", sizeof(t));
		s_append_uint(t, &n, (unsigned int)tool_level, sizeof(t));
		s_append(t, &n, "%", sizeof(t));
		ngui_text(g, b.x, b.y, t, g->theme.text);
		if (ngui_slider(g, ID_DLG_TOOL_SLIDER, &tool_slider,
				rect_make(b.x, b.y + 24, b.w, 22),
				&tool_level, 0, 100))
			ngui_invalidate(&ui);
		if (ngui_button(g, ID_DLG_TOOL_RANDOM,
				rect_make(b.x, b.y + 60, 110, 26), "Colour")) {
			tool_hue++;
			ngui_invalidate(&ui);
		}
		if (ngui_button(g, ID_DLG_TOOL_RESET,
				rect_make(b.x + 120, b.y + 60, 110, 26),
				"Reset...") && !reset_dlg.open)
			ngui_dialog_open_message(&reset_dlg, g, "Reset",
						 &reset_box,
						 NGUI_DIALOG_MODAL);
		r = ngui_dialog_buttons(&tool_dlg, ID_DLG_BUTTONS, btns, 1, 0);
	}
	ngui_dialog_end(&tool_dlg);

	if (reset_dlg.open) {
		rr = ngui_dialog_message(&reset_dlg, &reset_box);
		if (rr != NGUI_DIALOG_NONE) {
			ngui_dialog_close(&reset_dlg);
			if (rr == 1) {
				tool_level = 40;
				tool_hue = 0;
				dialog_note("tool: reset");
			}
			ngui_invalidate(g);
		}
	}
	if (r != NGUI_DIALOG_NONE) {
		ngui_dialog_close(&reset_dlg);
		ngui_dialog_close(&tool_dlg);
		dialog_note("closed the non-modal tool");
	}
}

/* Every dialog window is serviced on each loop pass, whether or not the
 * gallery window itself redraws. */
static void run_dialogs(void)
{
	int r;

	if (file_dlg.active) {
		r = ngui_file_dialog(&ui, &file_dlg);
		if (r == NGUI_FILE_ACCEPTED) {
			char b[160];
			unsigned int n = 0;

			s_append(b, &n, "file dialog: ", sizeof(b));
			s_append(b, &n, ngui_file_dialog_result(&file_dlg),
				 sizeof(b));
			s_copy(input_feedback, b, sizeof(input_feedback));
			feedback_error = 0;
			event_set("file dialog accepted");
			ngui_file_dialog_close(&file_dlg);
			ngui_invalidate(&ui);
		} else if (r == NGUI_FILE_CANCELLED) {
			s_copy(input_feedback, "File dialog cancelled.",
				sizeof(input_feedback));
			feedback_error = 0;
			event_set("file dialog cancelled");
			ngui_invalidate(&ui);
		}
	}
	run_message_dialog();
	run_form_dialog();
	run_tool_dialog();
}

static void draw_scroll(struct ngui *g, struct ngui_rect card)
{
	int x = card.x + CARD_PAD;
	int top = card.y + 16;
	int pane_w = card.w - 2 * CARD_PAD - 190;
	int pane_h = card.h - 56;
	struct ngui_rect pane;
	int help_x, help_w;
	int i;

	scroll_pane_valid = 0;
	if (pane_w > 520)
		pane_w = 520;
	if (pane_w < 260)
		pane_w = 260;
	if (card.w < 590)
		pane_w = card.w - 2 * CARD_PAD;
	if (pane_w < 120)
		return;

	pane = rect_make(x, card.y + 40, pane_w, pane_h);
	scroll_pane_rect = pane;
	scroll_pane_valid = 1;
	ngui_text_ellipsis(g, rect_make(x, top, card.w - 2 * CARD_PAD, 16),
			   x, top,
			   "A nested pane: hover for its scrollbar, then drag it.",
			   g->theme.text_dim);

	list_scroll.content_h = LIST_ROWS * LIST_ROW_H;
	ngui_fill_rect(g, pane, g->theme.bg);
	ngui_scroll_begin(g, pane, &list_scroll);
	ngui_scroll_wheel(g, pane, &list_scroll);

	if (g->pressed && ngui_rect_contains(&pane, g->press_x, g->press_y)) {
		int idx = (g->press_y - pane.y + list_scroll.offset) /
			LIST_ROW_H;

		if (idx >= 0 && idx < LIST_ROWS) {
			char b[64];
			unsigned int n = 0;

			list_selected = idx;
			ngui_scroll_ensure_visible(&list_scroll,
						   idx * LIST_ROW_H,
						   LIST_ROW_H);
			s_append(b, &n, "row ", sizeof(b));
			s_append_uint(b, &n, (unsigned int)(idx + 1),
				      sizeof(b));
			s_append(b, &n, " - ", sizeof(b));
			s_append(b, &n, list_items[idx], sizeof(b));
			event_set(b);
			ngui_invalidate(g);
		}
	}

	for (i = 0; i < LIST_ROWS; i++) {
		int ry = pane.y + i * LIST_ROW_H - list_scroll.offset;
		struct ngui_rect row = rect_make(pane.x, ry, pane.w,
						 LIST_ROW_H);
		char label[64];
		unsigned int n = 0;
		unsigned short bg;
		int hover = g->inside &&
			ngui_rect_contains(&pane, g->mouse_x, g->mouse_y) &&
			(g->mouse_y - pane.y + list_scroll.offset) /
				LIST_ROW_H == i;

		if (i == list_selected)
			bg = g->theme.selection;
		else if (hover)
			bg = g->theme.button_hot;
		else
			bg = (i & 1) ? g->theme.panel : g->theme.bg;
		ngui_fill_rect(g, row, bg);
		ngui_icon(g, rect_make(pane.x + 8, ry + 4, 16, 16),
			  (i % 3) == 2 ? NGUI_ICON_DISK : NGUI_ICON_FILE,
			  i == list_selected ? g->theme.text :
					       g->theme.icon_file);
		s_append_uint(label, &n, (unsigned int)(i + 1), sizeof(label));
		if (i + 1 < 10)
			s_append(label, &n, "  ", sizeof(label));
		else
			s_append(label, &n, " ", sizeof(label));
		s_append(label, &n, list_items[i], sizeof(label));
		ngui_text_ellipsis(g, rect_make(pane.x + 32, ry + 4,
						pane.w - 44, 16),
				   pane.x + 32, ry + 4, label,
				   i == list_selected ? g->theme.text :
							g->theme.text_dim);
	}
	ngui_scroll_end(g, pane, &list_scroll);

	help_x = x + pane_w + 24;
	help_w = card.x + card.w - CARD_PAD - help_x;
	if (help_w >= 150) {
		char sel[32];
		unsigned int n = 0;
		int hy = card.y + 40;
		int hh = pane_h;

		ngui_fill_rect(g, rect_make(help_x, hy, help_w, hh),
			       g->theme.bg);
		ngui_frame(g, rect_make(help_x, hy, help_w, hh),
			   g->theme.border);
		ngui_text(g, help_x + 10, hy + 9, "ngui_scroll",
			  g->theme.accent);
		ngui_text(g, help_x + 10, hy + 36, "12 rows x 24 px",
			  g->theme.text_dim);
		ngui_text(g, help_x + 10, hy + 54, "view_h follows pane",
			  g->theme.text_dim);
		ngui_text(g, help_x + 10, hy + 72, "drag thumb or track",
			  g->theme.text_dim);
		ngui_text(g, help_x + 10, hy + 90, "clip hides overflow",
			  g->theme.text_dim);
		ngui_text(g, help_x + 10, hy + 108, "ensure_visible()",
			  g->theme.text_dim);
		n = 0;
		s_append(sel, &n, "selected: ", sizeof(sel));
		s_append_uint(sel, &n, (unsigned int)(list_selected + 1),
			      sizeof(sel));
		ngui_text(g, help_x + 10, hy + 126, sel,
			  g->theme.accent);
	}
}

static void draw_layout(struct ngui *g, struct ngui_rect card)
{
	int x = card.x + CARD_PAD;
	int y = card.y + 16;
	int ow = card.w - 2 * CARD_PAD;
	struct ngui_rect outer, top, bottom, left, right, center;
	int hx;

	if (ow > 520)
		ow = 520;
	outer = rect_make(x, y, ow, card.h - 32);
	if (outer.w < 200 || outer.h < 80)
		return;

	top = ngui_cut_top(&outer, 30);
	bottom = ngui_cut_bottom(&outer, 30);
	left = ngui_cut_left(&outer, 120);
	right = ngui_cut_right(&outer, 120);
	center = outer;

	ngui_fill_rect(g, top, g->theme.selection);
	ngui_frame(g, top, g->theme.border);
	center_text(g, top, "ngui_cut_top(r, 30)", g->theme.text);

	ngui_fill_rect(g, bottom, g->theme.button);
	ngui_frame(g, bottom, g->theme.border);
	center_text(g, bottom, "ngui_cut_bottom(r, 30)", g->theme.text);

	ngui_fill_rect(g, left, g->theme.panel_alt);
	ngui_frame(g, left, g->theme.border);
	center_text(g, left, "cut_left", g->theme.text);

	ngui_fill_rect(g, right, g->theme.panel_alt);
	ngui_frame(g, right, g->theme.border);
	center_text(g, right, "cut_right", g->theme.text);

	ngui_fill_rect(g, center, g->theme.bg);
	ngui_frame(g, center, g->theme.border);
	center_text(g, center, "leftover rect", g->theme.text_dim);

	hx = x + ow + 24;
	if (card.x + card.w - CARD_PAD - hx < 150)
		return;
	ngui_text(g, hx, card.y + 16, "layout helpers",
		  g->theme.accent);
	ngui_text(g, hx, card.y + 40, "ngui_cut_top(r, h)",
		  g->theme.text_dim);
	ngui_text(g, hx, card.y + 58, "ngui_cut_bottom(r, h)",
		  g->theme.text_dim);
	ngui_text(g, hx, card.y + 76, "ngui_cut_left(r, w)",
		  g->theme.text_dim);
	ngui_text(g, hx, card.y + 94, "ngui_cut_right(r, w)",
		  g->theme.text_dim);
	ngui_text(g, hx, card.y + 112, "ngui_inset(r, n)",
		  g->theme.text_dim);
	ngui_text(g, hx, card.y + 136, "Each cut shrinks r and",
		  g->theme.border);
	ngui_text(g, hx, card.y + 154, "returns the cut piece.",
		  g->theme.border);
}

#define CURSOR_NAME_(e, css, file) css,
static const char *const cursor_names[CURSOR_COUNT] = {
	CURSOR_LIST(CURSOR_NAME_)
};
#undef CURSOR_NAME_

/* One cell per cursor shape: hovering a cell shows that cursor (the
 * Adwaita set from /ramfs/cursors, see include/cursor_abi.h). */
static void draw_cursors(struct ngui *g, struct ngui_rect card)
{
	int inner_w = card.w - 2 * CARD_PAD;
	int cols = inner_w / 120;
	int rows, cell_w, cell_h, i;
	int y0 = card.y + 32;

	if (cols < 3)
		cols = 3;
	rows = (CURSOR_COUNT + cols - 1) / cols;
	cell_w = inner_w / cols;
	cell_h = (card.y + card.h - 10 - y0) / rows;
	if (cell_h > 30)
		cell_h = 30;
	if (cell_w < 20 || cell_h < 12)
		return;
	ngui_text(g, card.x + CARD_PAD, card.y + 10,
		  "Hover a cell to see the cursor (CSS cursor names).",
		  g->theme.text_dim);
	for (i = 0; i < CURSOR_COUNT; i++) {
		struct ngui_rect c = rect_make(
			card.x + CARD_PAD + (i % cols) * cell_w + 2,
			y0 + (i / cols) * cell_h + 2, cell_w - 4, cell_h - 4);
		int hot = ngui_cursor_rect(g, c, i);

		ngui_fill_rect(g, c, hot ? g->theme.button_hot :
					   g->theme.panel_alt);
		ngui_frame(g, c, hot ? g->theme.accent : g->theme.border);
		ngui_text_ellipsis(g, rect_make(c.x + 6, c.y, c.w - 12, c.h),
				   c.x + 6, c.y + (c.h - 16) / 2,
				   cursor_names[i],
				   hot ? g->theme.text : g->theme.text_dim);
	}
}

static void draw_body(struct ngui *g, struct ngui_rect body)
{
	int x = body.x + PAGE_PAD;
	int w = body.w - PAGE_PAD * 2;
	int i;

	page.content_h = sec_content_h;
	ngui_fill_rect(g, body, g->theme.bg);
	ngui_scroll_begin(g, body, &page);
	/* Inert text and empty space: the interactive demos inside record
	 * their own regions when the pointer is over them. */
	ngui_hot_rect(g, body);
	/* Leave wheel scroll for the nested pane when the pointer is over it;
	 * the rect comes from the previous frame, before this one redraws it. */
	if (!(scroll_pane_valid &&
	      ngui_rect_contains(&scroll_pane_rect, g->mouse_x, g->mouse_y)))
		ngui_scroll_wheel(g, body, &page);
	scroll_pane_valid = 0;
	demo_dd_drawn = 0;

	for (i = 0; i < SEC_COUNT; i++) {
		int sy = body.y - page.offset + sec_y[i];
		struct ngui_rect card;

		if (sy + SEC_HEAD_H + sec_card_h[i] < body.y - 4 ||
		    sy > body.y + body.h + 4)
			continue;
		draw_section_head(g, x, sy, w, i);
		card = rect_make(x, sy + SEC_HEAD_H, w, sec_card_h[i]);
		switch (i) {
		case SEC_TEXT:
			draw_typography(g, card);
			break;
		case SEC_SHAPES:
			draw_shapes(g, card);
			break;
		case SEC_THEME:
			draw_theme(g, card);
			break;
		case SEC_ICONS:
			draw_icons(g, card);
			break;
		case SEC_BUTTONS:
			draw_buttons(g, card);
			break;
		case SEC_TABS:
			draw_tabs_demo(g, card);
			break;
		case SEC_DROPDOWN:
			draw_dropdown_demo(g, card);
			break;
		case SEC_PROGRESS:
			draw_progress(g, card);
			break;
		case SEC_SLIDER:
			draw_slider_demo(g, card);
			break;
		case SEC_INPUTS:
			draw_inputs(g, card);
			break;
		case SEC_DIALOGS:
			draw_dialogs(g, card);
			break;
		case SEC_SCROLL:
			draw_scroll(g, card);
			break;
		case SEC_LAYOUT:
			draw_layout(g, card);
			break;
		case SEC_CURSORS:
			draw_cursors(g, card);
			break;
		default:
			break;
		}
	}
	ngui_scroll_end(g, body, &page);
	if (!demo_dd_drawn) {
		demo_dd.open = 0;
		demo_dd.press = 0;
	}
}

static void draw_status(struct ngui *g, struct ngui_rect r)
{
	char left[160];
	char right[64];
	unsigned int n = 0, m = 0;
	int rw, rx;

	ngui_fill_rect(g, r, g->theme.panel);
	ngui_fill_rect(g, rect_make(r.x, r.y, r.w, 1), g->theme.border);

	if (g->inside) {
		s_append(right, &m, "x ", sizeof(right));
		s_append_uint(right, &m, (unsigned int)g->mouse_x,
			      sizeof(right));
		s_append(right, &m, "  y ", sizeof(right));
		s_append_uint(right, &m, (unsigned int)g->mouse_y,
			      sizeof(right));
	} else {
		s_append(right, &m, "pointer outside", sizeof(right));
	}
	s_append(right, &m, "   ", sizeof(right));
	s_append_uint(right, &m, (unsigned int)page_percent(),
		      sizeof(right));
	s_append(right, &m, "%", sizeof(right));

	rw = (int)ngui_text_width_ui(g, right);
	rx = r.x + r.w - rw - 10;
	ngui_text(g, rx, r.y + 4, right, g->theme.text_dim);

	if (ngui_focus(&ui)) {
		s_append(left, &n, "editing ", sizeof(left));
		s_append(left, &n, focus_name(), sizeof(left));
		s_append(left, &n, "  |  ", sizeof(left));
	}
	if (event_text[0])
		s_append(left, &n, event_text, sizeof(left));
	else
		s_append(left, &n, "Ready - every ngui control on one page",
			 sizeof(left));

	if (rx - (r.x + 10) > 40)
		ngui_text_ellipsis(g, rect_make(r.x + 10, r.y,
						rx - r.x - 20, r.h),
				   r.x + 10, r.y + 4, left, g->theme.text);
}

static void draw(struct ngui *g)
{
	struct ngui_rect all = {0, 0, g->w, g->h};
	struct ngui_rect header, side, status, body;

	if (g->w < 420 || g->h < 300) {
		ngui_fill_rect(g, all, g->theme.bg);
		ngui_text(g, 16, 16, "The gallery needs a larger window.",
			  g->theme.text);
		ngui_text(g, 16, 38, "Resize the window to continue.",
			  g->theme.text_dim);
		return;
	}

	header = ngui_cut_top(&all, HEADER_H);
	status = ngui_cut_bottom(&all, STATUS_H);
	side = ngui_cut_left(&all, sidebar_width(g));
	body = all;

	draw_header(g, header);
	draw_sidebar(g, side);
	draw_body(g, body);
	draw_status(g, status);
}

static void handle_keys(struct ngui *g)
{
	int k;

	if (ngui_focus(g)) {
		/* A focused field consumed its keys; Ctrl+C is never consumed. */
		while ((k = ngui_key(g)) != 0)
			if (k == 0x03)
				quit = 1;
		return;
	}

	k = ngui_key_peek(g);
	if (k == NGUI_KEY_PAGE_UP || k == NGUI_KEY_PAGE_DOWN) {
		if (ngui_scroll_keys(g, &page)) {
			event_set(k == NGUI_KEY_PAGE_UP ?
				  "page up" : "page down");
			ngui_invalidate(g);
		}
		return;
	}

	while ((k = ngui_key(g)) != 0) {
		switch (k) {
		case 0x03:              /* Ctrl+C */
		case NGUI_KEY_ESC:
			quit = 1;
			return;
		case NGUI_KEY_UP:
			ngui_scroll_to(&page, page.offset - 36);
			ngui_invalidate(g);
			break;
		case NGUI_KEY_DOWN:
			ngui_scroll_to(&page, page.offset + 36);
			ngui_invalidate(g);
			break;
		case NGUI_KEY_HOME:
			ngui_scroll_to(&page, 0);
			event_set("jumped to top");
			ngui_invalidate(g);
			break;
		case NGUI_KEY_END:
			ngui_scroll_to(&page, page.content_h - page.view_h);
			event_set("jumped to the end");
			ngui_invalidate(g);
			break;
		case NGUI_KEY_TAB:
			ngui_set_focus(g, ID_IN_NAME);
			ngui_scroll_to(&page, sec_y[SEC_INPUTS]);
			event_set("focused the name field");
			ngui_invalidate(g);
			break;
		default:
			break;
		}
	}
}

void _start(const char *arg)
{
	struct win_info wi;

	(void)arg;
	if (u_win_create(START_W, START_H, "ngui gallery", &wi) != 0) {
		u_puts("gallery: no graphics window\n");
		u_exit(1);
	}

	ngui_init(&ui, (unsigned short *)wi.fb, (int)wi.width,
		  (int)wi.height);
	ngui_font_attach(&ui);
	build_section_nav();

	name_in.placeholder = "Type a name";
	email_in.placeholder = "you@example.com";
	events_in.placeholder = "Type and press Return";
	disabled_in.placeholder = "Cannot edit";
	disabled_in.disabled = 1;
	ngui_input_set(&disabled_in, "Read-only value");
	area_reset();

	gallery_layout();
	page.content_h = sec_content_h;
	page.view_h = START_H - HEADER_H - STATUS_H;
	ngui_input_set(&email_in, "ada@nebos.org");
	s_copy(input_feedback, "No events yet - edit a field.",
		sizeof(input_feedback));
	s_copy(event_text, "Ready - every ngui control on one page",
		sizeof(event_text));

	for (;;) {
		int want = ngui_begin(&ui);

		if (quit)
			break;
		if (want) {
			draw(&ui);
			handle_keys(&ui);
		}
		if (quit)
			break;
		ngui_end_ex(&ui, want);
		run_dialogs();
		u_sleep_ms(10);
	}
	u_win_close();
	u_exit(0);
}
