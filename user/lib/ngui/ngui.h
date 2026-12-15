/* ngui: tiny immediate-mode GUI toolkit for ring-3 canvas windows.
 *
 * There is no retained widget tree: the app passes its framebuffer and keeps
 * the state structs for text fields and scroll panes, and redraws from state.
 * The toolkit allocates a per-window damage shadow and a small app-icon
 * sprite cache lazily (ngui_release() and ngui_font_detach() free them);
 * everything is RGB565 and Latin-1/UTF-8, using the bundled TrueType faces
 * (or the kernel's 8x16 font as a fallback).  See ucmd_files.c for a user. */
#ifndef NGUI_H
#define NGUI_H

#include "syscall.h"
#include "wm_abi.h"
#include "icon_abi.h"
#include "app_icon_abi.h"

#define NGUI_INPUT_MAX 512
#define NGUI_MOTION_REDRAW_MS 33
/* Upper bound for the hover repaint interval on a slow CPU: ngui_begin()
 * stretches the interval by twice the measured frame cost. */
#define NGUI_MOTION_REDRAW_MAX_MS 200

/* Corner radius shared by cards, tiles, list rows and dialogs. */
#define NGUI_RADIUS 6

/* Conventional height of a toolbar or dialog button.  ngui_button() itself
 * draws whatever rect the caller passes; use this for buttons and for
 * controls that should line up with them (the dropdown, for example). */
#define NGUI_BUTTON_H 28

#define NGUI_INPUT_CHANGED 1
#define NGUI_INPUT_SUBMIT  2
#define NGUI_INPUT_CANCEL  4
#define NGUI_INPUT_NEXT    8   /* Tab: move to the next field (with CANCEL) */

/* Key codes from io.c.  Arrows are 0x100..; the page/home/end keys are
 * produced by the extended PS/2 path. */
#define NGUI_KEY_ESC        0x1B
#define NGUI_KEY_BACKSPACE  0x08
#define NGUI_KEY_TAB        0x09
#define NGUI_KEY_LEFT       0x100
#define NGUI_KEY_RIGHT      0x101
#define NGUI_KEY_UP         0x102
#define NGUI_KEY_DOWN       0x103
#define NGUI_KEY_PAGE_UP    0x104
#define NGUI_KEY_PAGE_DOWN  0x105
#define NGUI_KEY_HOME       0x106
#define NGUI_KEY_END        0x107
#define NGUI_KEY_DELETE     0x108
#define NGUI_KEY_CTRL_LEFT  0x109
#define NGUI_KEY_CTRL_RIGHT 0x10A
#define NGUI_KEY_CTRL_DELETE 0x10B
#define NGUI_KEY_CTRL_BACKSPACE 0x10C

#define NGUI_RGB(r, g, b) \
	((unsigned short)((((r) >> 3) << 11) | (((g) >> 2) << 5) | ((b) >> 3)))

struct ufont_face;

struct ngui_rect {
	int x, y, w, h;
};

struct ngui_theme {
	unsigned short bg;
	unsigned short panel;
	unsigned short panel_alt;
	unsigned short border;
	unsigned short text;
	unsigned short text_dim;
	unsigned short accent;
	unsigned short selection;
	unsigned short button;
	unsigned short button_hot;
	unsigned short button_down;
	unsigned short icon_folder;
	unsigned short icon_file;
	unsigned short icon_disk;
	unsigned short error;
	unsigned short success;
	unsigned short warning;
};

extern const struct ngui_theme ngui_theme_dark;

/* Icons come from the Adwaita symbolic set (include/icon_abi.h): ngui loads
 * /ramfs/icons/adwaita16.icn on first use and tints the 16 px masks with the
 * colour passed to ngui_icon().  Both packs carry the bundle; without it
 * ngui_icon() draws nothing. */
#define NGUI_ICON_ENUM_(e, name, file) NGUI_ICON_##e,
enum ngui_icon {
	ICON_LIST(NGUI_ICON_ENUM_)
	NGUI_ICON_COUNT
};
#undef NGUI_ICON_ENUM_

#define NGUI_ICON_PATH ICON_BUNDLE_PATH

/* Short display name of an icon ("folder", "back", ...). */
const char *ngui_icon_name(enum ngui_icon icon);

struct ngui_input {
	char text[NGUI_INPUT_MAX];
	unsigned int len;
	unsigned int cursor;
	unsigned int scroll;          /* first visible character */
	unsigned int anchor;          /* mouse selection anchor (== cursor: none) */
	int dragging;                 /* a press in the field is extending a selection */
	int disabled;                 /* ignore input and paint the value dimmed */
	int secret;                   /* paint '*' per character (passwords) */
	const char *placeholder;
	unsigned int last_click_ms;   /* previous press, for double-click select-all */
};

struct ngui_scroll {
	int offset;                   /* pixels scrolled from the top */
	int content_h;
	int view_h;
	int dragging;
	int drag_dy;
	int hide_bar;                 /* wheel/keys only; draw no scrollbar */
	/* The bar is an overlay: it reserves no layout width, stays hidden
	 * while the pointer is outside the pane and slides in on hover. */
	int bar_vis;                  /* 0 hidden .. animation target shown */
	int bar_target;               /* requested visibility (0 or full) */
	int bar_hot;                  /* pointer is over the scrollbar strip */
	unsigned int bar_ms;          /* last animation step (u_ticks_ms) */
	int last_offset;              /* offset of the last drawn frame */
};

/* A multi-line, soft-wrapping plain-text editor.  The caller owns the text
 * buffer and keeps the state; the widget edits it in place, supports a caret,
 * mouse drag selection, double-click word selection, Ctrl+A, the arrow /
 * Home / End / PageUp / PageDown / word-jump keys, Backspace/Delete and
 * Ctrl+Backspace/Delete, inserts Tab, scrolls to the caret and draws its own
 * vertical scrollbar.  The NUL at text[len] is maintained.  Esc is consumed:
 * it clears the focus and returns NGUI_TEXTAREA_CANCEL so the app can close a
 * dialog or quit.  Other Ctrl shortcuts are left in the key queue for the
 * app.  line/column are 1-based and updated by every call. */
struct ngui_text_area {
	char *text;
	unsigned int cap;            /* bytes available in text, including NUL */
	unsigned int len;
	unsigned int cursor;
	unsigned int anchor;         /* selection anchor (== cursor: none) */
	int dragging;
	int read_only;
	struct ngui_scroll scroll;
	unsigned int last_click_ms;  /* previous press, for double-click word select */
	unsigned int line, column;   /* caret position after the last call */
};

#define NGUI_TEXTAREA_CHANGED 1
#define NGUI_TEXTAREA_CANCEL  2

/* A horizontal slider.  The caller owns the value and its range; `r` is the
 * whole hit area, with a 4 px track centred in it and a 14 px knob.  A press
 * anywhere in r jumps the knob there and starts a drag, which follows the
 * pointer (also outside the window) until the button is released.
 * ngui_slider() clamps *value to min..max, writes it while dragging and
 * returns 1 on the frame the value changed.  `dragging` is component state
 * and may be left zero. */
struct ngui_slider {
	int dragging;
};

/* A horizontal tab strip.  `label` is required; `fresh` draws a small accent
 * dot for a hidden tab that received new output.  The caller paints the strip
 * background and owns `active`; `press` is component state and may be left
 * zero.  r is the tab row (the caller leaves room for its own border). */
struct ngui_tab {
	const char *label;
	int fresh;
};

struct ngui_tabs {
	int active;     /* in/out: selected tab index */
	int press;      /* internal: pressed index + 1, 0 = none */
};

/* A vertical navigation sidebar: a panel surface with one two-line row per
 * item, the active row highlighted, hover feedback, optional 16 px icons and
 * fresh markers, optional section captions and its own overlay scrollbar
 * when the rows overflow.  `label` is required; `subtitle` is an optional
 * second line; `icon` is an enum ngui_icon or NGUI_SIDEBAR_NO_ICON.  An item
 * with `header` set is a dim section caption: it is not selectable and
 * ignores the other fields.  The caller owns `active` (an item-array index,
 * including any headers before it); `press`, `shown_active` and `scroll` are
 * component state and may be left zero.  A change of `active` scrolls that
 * row into view.  Returns 1 when the user picked a selectable item (also
 * when it was already active). */
#define NGUI_SIDEBAR_NO_ICON (-1)

struct ngui_side_item {
	const char *label;
	const char *subtitle;
	int icon;
	int fresh;
	int header;
};

struct ngui_sidebar {
	int active;     /* in/out: selected item index */
	int press;      /* internal: pressed index + 1, 0 = none */
	int shown_active; /* internal: last active drawn, auto-follows it */
	struct ngui_scroll scroll;
};

/* A flat menu panel: the surface, a body rectangle for the caller's widgets
 * and a one-line footer for status text.  There is no title bar or close
 * button; the app is dismissed by clicking outside it or pressing Esc.  Use
 * on one chromeless canvas window created with u_win_create_popover(). */
struct ngui_popover {
	struct ngui_rect body;
	struct ngui_rect footer;
};

/* A dropdown / select: the closed control is a square button showing the
 * selected item and a dropdown arrow; clicking it opens a popup list, clicking
 * an item selects it and closes the list, and a click anywhere else closes it
 * (that first click is swallowed, so it cannot activate a button beneath the
 * list).  The caller owns `selected` (an item index) and keeps the state
 * struct, which may be left zeroed.  `items` must stay valid for the call.
 * The popup is painted by ngui_end_ex() after every other widget, so it is
 * never covered by another widget; a click on the open list is consumed
 * before the widgets drawn after it see it.  Returns 1 when the selection
 * changed.  The widget must be called on every frame that draws the control
 * (an open list follows its box). */
struct ngui_dropdown {
	int open;                 /* the popup list is shown */
	int press;                /* internal: pressed row + 1, 0 = none */
	int sel;                  /* internal: selection at draw time */
	struct ngui_rect list;    /* internal: popup geometry */
	const char *const *items; /* internal: caller's item array */
	int count;                /* internal: item count */
};

/* A two-line list row with optional signal bars and right-aligned text. */
struct ngui_row {
	const char *title;
	const char *subtitle;
	const char *trailing;
	int bars;                     /* -1 none, 0..4 signal strength bars */
	int selected;
};

struct ngui {
	unsigned short *px;
	int w, h;
	struct ngui_theme theme;

	/* Fonts are owned by ufont.c's heap arena.  ngui_font_attach() opens
	 * them; ngui_font_detach() frees the arena (the browser calls it before
	 * heap_reset()).  NULL means the 8x16 bitmap fallback. */
	struct ufont_face *font;
	struct ufont_face *font_bold;
	struct ufont_face *font_italic;
	struct ufont_face *font_bold_italic;
	struct ufont_face *font_mono;
	struct ufont_face *font_emoji;      /* lazy fallback face */
	int emoji_loaded;
	int font_px;

	/* Current pointer state, content-relative. */
	int mouse_x, mouse_y;
	unsigned int buttons;
	int inside;
	int focused;
	/* Scroll accumulated since the previous frame, in pixels. */
	int scroll_x, scroll_y;

	/* Press/release edges collected by ngui_begin().  `pressed` and
	 * `released` are the left button; the right-button edges let an app
	 * open a context menu without taking the normal click path. */
	unsigned int pressed;
	unsigned int released;
	unsigned int right_pressed;
	unsigned int right_released;
	int press_x, press_y;
	int release_x, release_y;
	int right_press_x, right_press_y;
	int right_release_x, right_release_y;
	int clicked;
	int focus_claimed;

	unsigned int hot;
	unsigned int active;
	unsigned int focus;

#define NGUI_CLIP_MAX 16
	struct ngui_rect clip[NGUI_CLIP_MAX];
	int nclip;

	int dirty;
	/* Earliest u_ticks_ms() at which an animated widget needs the next
	 * frame; 0 = none.  A widget sets it to its next step (the progress
	 * shimmer does) and ngui_begin() turns a due deadline into a redraw,
	 * so an otherwise idle window still animates. */
	unsigned int anim_at;
	unsigned int last_blink;
	int caret_on;

	int keys[32];
	unsigned int key_head, key_tail;

	int last_mouse_x, last_mouse_y;
	int last_inside, last_focused;

	/* Pointer motion is throttled: a redraw is needed for hover feedback,
	 * but not for every 200 Hz mouse report.  A pending motion is flushed
	 * once 33 ms have passed, so the final hover state still appears. */
	unsigned int motion_ms;
	int motion_pending;
	/* The topmost region painted as hovered under the pointer in the last
	 * drawn frame.  Motion that stays inside it uses a longer repaint
	 * interval (up to NGUI_MOTION_REDRAW_MAX_MS), but is never skipped:
	 * a container region can hold interactive widgets whose hover must
	 * still appear.  Widgets record themselves with ngui_hot_rect();
	 * whatever is not recorded falls back to the ordinary throttled
	 * repaint. */
	struct ngui_rect hot_region;
	int hot_region_valid;
	struct ngui_rect hot_painted;
	int hot_painted_valid;
	/* Smoothed cost of one drawn frame, in ms.  A slow CPU raises the hover
	 * repaint interval so crossing widgets stays affordable. */
	unsigned int frame_ms;
	unsigned int frame_t0;
	/* Last presented canvas, for the damage diff in ngui_end_ex().
	 * Allocated lazily; NULL or prev_valid == 0 means the next present
	 * has to copy the whole canvas.  ngui_release() frees it. */
	unsigned short *prev;
	unsigned int prev_w, prev_h;
	int prev_valid;
	/* A press this window received (the pointer capture) is still held:
	 * motion keeps redrawing outside the window, so a scrollbar or
	 * selection drag follows the pointer past the window edge. */
	int held;
	/* A scroll pane changed its offset during this frame: most of the
	 * window is new, so present the whole canvas and skip the shadow
	 * diff/copy (the next non-scroll frame refreshes the shadow). */
	int frame_full;
	/* 1 when this frame was requested solely by pointer motion (hover),
	 * with no dirty state, key, button, scroll, timer or focus change.
	 * Apps can then supply damage hints covering the old/new hot rects
	 * (and any hover tooltip) instead of a full-window diff. */
	int frame_motion_only;
	/* Explicit damage rectangles for this frame (ngui_damage_rect()).
	 * When non-empty and the shadow is valid, ngui_end_ex() presents and
	 * refreshes only these rectangles instead of scanning the whole
	 * canvas for the changed bounding box.  More than eight rectangles
	 * falls back to the normal diff. */
#define NGUI_FRAME_DMG_MAX 8
	struct ngui_rect frame_dmg[NGUI_FRAME_DMG_MAX];
	int frame_dmg_n;

	/* Mouse cursor (enum cursor_shape): widgets set `cursor` while they
	 * draw a frame (a text field under the pointer asks for the I-beam);
	 * ngui_begin() resets it to the arrow for every redrawn frame and
	 * ngui_end_ex() sends it to the kernel when it changed. */
	int cursor;
	int cursor_sent;
	int cursor_frame;      /* this frame was redrawn (begin returned 1) */

	/* Window binding.  win_id is the window's id (struct win_info.id),
	 * refreshed by ngui_begin(); -1 until then.  win_select >= 0 makes
	 * begin/end select that window first and fall back to the primary
	 * window afterwards (dialogs use it; the main window keeps -1). */
	int win_id;
	int win_select;
	/* The dropdown whose popup is open in this frame: ngui_dropdown()
	 * sets it and ngui_end_ex() paints the list after every widget. */
	struct ngui_dropdown *dropdown;
	/* The title-bar close button of a dialog window was pressed. */
	int close_requested;
};

/* Dialog windows.  A dialog is a separate canvas window of this process,
 * transient for a parent window: the WM centres it on the parent, always
 * stacks it above the parent, gives it a title bar and a close button but
 * no resize/maximize, and leaves it out of Alt+Tab.  With NGUI_DIALOG_MODAL
 * the parent is blocked while the dialog is open: the WM focuses the dialog
 * instead and the parent receives no presses, hover, scroll or keys (its
 * ngui_begin() keeps working, so it can still redraw).  Without it both
 * windows stay usable and the user can work in the parent meanwhile.
 *
 * The dialog has its own struct ngui (d->ui) sharing the parent's theme and
 * font faces, so every widget and primitive draws in it.  Service it on
 * every pass of the app's main loop, next to the parent's begin/end:
 *
 *	if (ngui_dialog_begin(&d)) {
 *		struct ngui_rect body = ngui_dialog_body(&d);
 *		... widgets in &d.ui ...
 *		r = ngui_dialog_buttons(&d, ID_BASE, labels, 2, 1);
 *	}
 *	ngui_dialog_end(&d);
 *
 * begin returns 1 when the dialog must redraw (0 also when it is closed);
 * ngui_dialog_end() is a no-op for a closed dialog.  The title-bar close
 * button sets close_requested; ngui_dialog_buttons() turns it, and Esc, into
 * NGUI_DIALOG_CANCEL.  Close the window with ngui_dialog_close().  A process
 * owns at most WM_PROC_WINDOWS windows, so up to three dialogs at a time. */
#define NGUI_DIALOG_MODAL  1

#define NGUI_DIALOG_NONE   (-1)  /* nothing happened this frame */
#define NGUI_DIALOG_CANCEL (-2)  /* Esc or the title-bar close button */

struct ngui_dialog {
	struct ngui ui;
	int open;
	int modal;
	int win;                 /* kernel window id */
	int drawing;             /* begin returned 1: end presents */
	int close_requested;     /* WIN_EV_CLOSE seen, not consumed yet */
};

/* A message box: an optional bold heading, wrapped text ('\n' starts a
 * paragraph) and a right-aligned row of buttons.  `def` is the Enter
 * button, `destructive` (or -1) is painted in the error colour. */
struct ngui_message {
	const char *heading;
	const char *text;
	const char *const *buttons;
	int nbuttons;
	int def;
	int destructive;
};

/* A modal file Open/Save dialog in its own window.  The caller owns the
 * state; open it with a directory or file path (and optionally a suggested
 * file name), then call ngui_file_dialog(parent_ui, fd) on every pass of
 * the main loop (not only on redraw frames: the dialog window has its own
 * input and redraws).  The first call opens a modal dialog window over the
 * parent; it lists the current directory (the VFS root shows the mount
 * table), with Up/Home/Refresh, a scrollable list, a file-name field and
 * Cancel/Open|Save buttons.  Click a folder to enter it, click a file to
 * select it, double-click a file (or press Enter) to accept, Esc or the
 * title-bar close button to cancel.
 *
 * The returned result path is absolute and shorter than NGUI_FILE_PATH_MAX.
 * NGUI_FILE_ACCEPTED leaves the dialog active so the app can perform the I/O
 * and then either ngui_file_dialog_close() it or ngui_file_dialog_error() it
 * (which keeps it open for another try).  NGUI_FILE_CANCELLED closes it. */
#define NGUI_FILE_OPEN       0
#define NGUI_FILE_SAVE       1

#define NGUI_FILE_NONE       0
#define NGUI_FILE_ACCEPTED   1
#define NGUI_FILE_CANCELLED  2

#define NGUI_FILE_PATH_MAX   256
#define NGUI_FILE_NAME_MAX   256
#define NGUI_FILE_MAX_ENTRIES 128

struct ngui_file_entry {
	char name[NGUI_FILE_NAME_MAX];
	unsigned int size;
	unsigned char is_dir;
	unsigned char is_mount;
};

struct ngui_file_dialog {
	int active;
	int mode;
	unsigned int id_base;
	char path[NGUI_FILE_PATH_MAX];
	struct ngui_file_entry entries[NGUI_FILE_MAX_ENTRIES];
	unsigned int count;
	int selected;
	int truncated;
	struct ngui_scroll scroll;
	struct ngui_input name;
	char error[96];
	char result[NGUI_FILE_PATH_MAX];
	int last_click;
	unsigned int last_click_ms;
	int need_focus;
	struct ngui_dialog win;       /* the dialog window (internal) */
};

void ngui_init(struct ngui *ui, unsigned short *fb, int w, int h);
void ngui_font_attach(struct ngui *ui);  /* opens /ramfs/fonts; no-op if absent */
void ngui_font_detach(struct ngui *ui);  /* frees the ufont arena */
/* Release the per-window damage shadow (allocation failure is handled by
 * falling back to a full present).  Call before heap_reset(), like
 * ngui_font_detach(); dialog windows do this in ngui_dialog_close(). */
void ngui_release(struct ngui *ui);
int  ngui_begin(struct ngui *ui);       /* 1 = app should redraw */
void ngui_end(struct ngui *ui);
/* Same bookkeeping, but only publish the canvas when `present` is nonzero.
 * Lets an app poll input without copying an unchanged frame every loop; a
 * presented frame itself publishes only the rectangle that changed. */
void ngui_end_ex(struct ngui *ui, int present);
void ngui_invalidate(struct ngui *ui);
/* Tell ngui_end_ex() which rectangle(s) this frame changed, so a frame
 * with a known small update skips the full-canvas damage scan.  Call after
 * ngui_begin() and before ngui_end_ex(); five rectangles fall back to the
 * diff. */
void ngui_damage_rect(struct ngui *ui, struct ngui_rect r);
void ngui_set_focus(struct ngui *ui, unsigned int id);
unsigned int ngui_focus(struct ngui *ui);
int  ngui_key(struct ngui *ui);
int  ngui_key_peek(struct ngui *ui);

/* Layout: cut a rectangle off one side of `r` and return the piece. */
struct ngui_rect ngui_cut_top(struct ngui_rect *r, int h);
struct ngui_rect ngui_cut_bottom(struct ngui_rect *r, int h);
struct ngui_rect ngui_cut_left(struct ngui_rect *r, int w);
struct ngui_rect ngui_cut_right(struct ngui_rect *r, int w);
void ngui_inset(struct ngui_rect *r, int n);
int  ngui_rect_contains(const struct ngui_rect *r, int x, int y);

/* Primitives.  All drawing is clipped to the current clip stack and canvas. */
void ngui_push_clip(struct ngui *ui, struct ngui_rect r);
void ngui_pop_clip(struct ngui *ui);
void ngui_fill_rect(struct ngui *ui, struct ngui_rect r, unsigned short color);
void ngui_frame(struct ngui *ui, struct ngui_rect r, unsigned short color);
/* Antialiased rounded shapes: the corner radii are clamped to half the
 * smaller side, and partial edge pixels blend over the canvas. */
void ngui_fill_round_rect(struct ngui *ui, struct ngui_rect r,
			  int tl, int tr, int br, int bl,
			  unsigned short color);
/* Coverage (0..32) of pixel x,y inside the same rounded rectangle
 * ngui_fill_round_rect() paints; used to clip descendant pixels. */
int ngui_round_coverage(struct ngui_rect r, int tl, int tr, int br, int bl,
			int x, int y);
void ngui_frame_round(struct ngui *ui, struct ngui_rect r,
		      int tl, int tr, int br, int bl, int thickness,
		      unsigned short color);
void ngui_line(struct ngui *ui, int x0, int y0, int x1, int y1,
	       unsigned short color);
void ngui_text(struct ngui *ui, int x, int y, const char *s,
	       unsigned short color);
void ngui_text_n(struct ngui *ui, int x, int y, const char *s,
		 unsigned int n, unsigned short color);
/* UTF-8 variants with the primary face -> emoji fallback stack. */
void ngui_text_utf8(struct ngui *ui, int x, int y, const char *s,
		    unsigned short color);
void ngui_text_n_utf8(struct ngui *ui, int x, int y, const char *s,
		      unsigned int n, unsigned short color);
unsigned int ngui_text_width_utf8(struct ngui *ui, const char *s);
void ngui_text_ellipsis_utf8(struct ngui *ui, struct ngui_rect r,
			     int x, int y, const char *s,
			     unsigned short color);
void ngui_text_styled(struct ngui *ui, int x, int y, const char *s,
		      unsigned int n, unsigned short color, int scale, int bold);
/* Browser-oriented style: arbitrary pixel size, optional italic and mono. */
void ngui_text_px(struct ngui *ui, int x, int y, const char *s,
		  unsigned int n, unsigned short color, int px, int bold,
		  int italic, int mono);
void ngui_text_rot180(struct ngui *ui, int x, int y, const char *s,
		      unsigned int n, unsigned short color);
void ngui_text_ellipsis(struct ngui *ui, struct ngui_rect r, int x, int y,
			const char *s, unsigned short color);
unsigned int ngui_text_width(const char *s);
unsigned int ngui_text_width_n(const char *s, unsigned int n, int scale);
unsigned int ngui_text_width_ui(struct ngui *ui, const char *s);
unsigned int ngui_text_width_px(struct ngui *ui, const char *s, unsigned int n,
				int px, int bold, int italic, int mono);
int ngui_text_ascent(struct ngui *ui, int px, int mono);
int ngui_text_line_height(struct ngui *ui, int px, int mono);

/* Face-aware variants: a non-NULL `face` (an @font-face loaded by the
 * caller) overrides the built-in regular/bold/italic/mono selection. */
unsigned int ngui_text_width_face(struct ngui *ui, struct ufont_face *face,
				  const char *s, unsigned int n, int px,
				  int bold, int italic, int mono);
/* UTF-8 counterparts of the two calls above, with the same primary face ->
 * emoji fallback stack as ngui_text_utf8(). */
unsigned int ngui_text_width_face_utf8(struct ngui *ui,
				       struct ufont_face *face,
				       const char *s, unsigned int n, int px,
				       int bold, int italic, int mono);
void ngui_text_px_face_utf8(struct ngui *ui, struct ufont_face *face,
			    int x, int y, const char *s, unsigned int n,
			    unsigned short color, int px, int bold,
			    int italic, int mono);
void ngui_text_px_face_utf8_ex(struct ngui *ui, struct ufont_face *face,
			       int x, int y, const char *s, unsigned int n,
			       unsigned short color, int px, int bold,
			       int italic, int mono, int embolden);
int ngui_text_ascent_face(struct ngui *ui, struct ufont_face *face, int px,
			  int mono);
int ngui_text_line_height_face(struct ngui *ui, struct ufont_face *face,
			       int px, int mono);
void ngui_text_px_face(struct ngui *ui, struct ufont_face *face, int x,
		       int y, const char *s, unsigned int n,
		       unsigned short color, int px, int bold, int italic,
		       int mono);
void ngui_icon(struct ngui *ui, struct ngui_rect r, enum ngui_icon icon,
	       unsigned short color);
/* Draw one full-colour app icon from /ramfs/icons/apps96.icn into r,
 * scaled (box-filtered down, bilinear up) with premultiplied source-over. */
void ngui_app_icon(struct ngui *ui, struct ngui_rect r, enum app_icon icon);

/* Widgets.  IDs must be stable across frames. */
int ngui_button(struct ngui *ui, unsigned int id, struct ngui_rect r,
		const char *label);
int ngui_menu_item(struct ngui *ui, unsigned int id, struct ngui_rect r,
		   const char *label, const char *shortcut, int checked);
int ngui_menu_item_utf8(struct ngui *ui, unsigned int id, struct ngui_rect r,
			const char *label, const char *shortcut, int checked);
int ngui_icon_button(struct ngui *ui, unsigned int id, struct ngui_rect r,
		     enum ngui_icon icon);

/* Menu panel component (see struct ngui_popover). */
void ngui_popover_begin(struct ngui *ui, struct ngui_popover *p);
void ngui_popover_footer(struct ngui *ui, const struct ngui_popover *p,
			 const char *text, unsigned short color);
/* Section caption with an optional right-aligned action button; returns 1
 * when the action fired. */
int  ngui_section(struct ngui *ui, struct ngui_rect r, const char *caption,
		  unsigned int action_id, const char *action);
int  ngui_list_row(struct ngui *ui, unsigned int id, struct ngui_rect r,
		   const struct ngui_row *row);
int  ngui_list_row_utf8(struct ngui *ui, unsigned int id, struct ngui_rect r,
			const struct ngui_row *row);
/* The same row with a leading 8 px status dot in `dot` (0 = no dot), which
 * indents the title and subtitle past it.  Only the colour is a parameter:
 * the caller owns the state-to-colour mapping. */
int  ngui_list_row_dot(struct ngui *ui, unsigned int id, struct ngui_rect r,
		       const struct ngui_row *row, unsigned short dot);
void ngui_signal_bars(struct ngui *ui, struct ngui_rect r, int bars,
		      unsigned short color);
/* A two-line quick-settings tile (rounded, active when `on`). */
int  ngui_tile(struct ngui *ui, unsigned int id, struct ngui_rect r,
	       const char *title, const char *subtitle, int on);
/* Horizontal slider (see struct ngui_slider): writes *value and returns 1
 * when it changed. */
int  ngui_slider(struct ngui *ui, unsigned int id, struct ngui_slider *s,
		 struct ngui_rect r, int *value, int min, int max);
/* Plain horizontal progress bar: a capsule track and an accent fill set by
 * value/max.  While the bar is incomplete a soft highlight sweeps left to
 * right across the filled part, rounded caps included, at a fixed pixel
 * speed (a full bar takes about 1.3 seconds), repeated every 3.4 seconds.
 * The widget arms the window's animation deadline so an idle loop still
 * repaints for each sweep; a complete bar is static.  Draws only. */
void ngui_progress_bar(struct ngui *ui, struct ngui_rect r, int value,
		       int max);
/* Horizontal tab strip: draws every tab that fits in r, the active accent
 * underline and the fresh dots, and handles press/release selection.  Updates
 * t->active and returns 1 when the user clicked another tab. */
int  ngui_tabs(struct ngui *ui, struct ngui_tabs *t, struct ngui_rect r,
	       const struct ngui_tab *tabs, int count);
/* Dropdown / select box (see struct ngui_dropdown).  `r` is the closed box;
 * the popup list is placed below it, or above when there is no room. */
int  ngui_dropdown(struct ngui *ui, unsigned int id, struct ngui_dropdown *d,
		   struct ngui_rect r, const char *const *items, int count,
		   int *selected);
/* Vertical navigation sidebar (see struct ngui_sidebar). */
int  ngui_sidebar(struct ngui *ui, struct ngui_sidebar *s, struct ngui_rect r,
		  const struct ngui_side_item *items, int count);
int ngui_text_input(struct ngui *ui, unsigned int id, struct ngui_rect r,
		    struct ngui_input *in);
int ngui_text_area(struct ngui *ui, unsigned int id, struct ngui_rect r,
		   struct ngui_text_area *ta);
void ngui_file_dialog_open(struct ngui_file_dialog *fd, int mode,
			   const char *start_path,
			   const char *suggested_name,
			   unsigned int id_base);
int  ngui_file_dialog(struct ngui *ui, struct ngui_file_dialog *fd);
void ngui_file_dialog_close(struct ngui_file_dialog *fd);
void ngui_file_dialog_error(struct ngui_file_dialog *fd, const char *msg);
const char *ngui_file_dialog_result(const struct ngui_file_dialog *fd);

/* Dialog windows (see struct ngui_dialog). */
int  ngui_dialog_open(struct ngui_dialog *d, struct ngui *parent, int w,
		      int h, const char *title, int flags);
void ngui_dialog_close(struct ngui_dialog *d);
int  ngui_dialog_begin(struct ngui_dialog *d);
void ngui_dialog_end(struct ngui_dialog *d);
/* Fill the dialog background and return the padded content area above the
 * button row. */
struct ngui_rect ngui_dialog_body(struct ngui_dialog *d);
/* Right-aligned button row at the bottom; ids are id_base + index.  Returns
 * the index clicked (or `def` on Enter), NGUI_DIALOG_CANCEL on Esc or the
 * close button, else NGUI_DIALOG_NONE.  Call it after the body widgets, so a
 * focused text field gets its keys first. */
int  ngui_dialog_buttons(struct ngui_dialog *d, unsigned int id_base,
			 const char *const *labels, int n, int def);
/* Same, with an index painted as a destructive (error-coloured) action. */
int  ngui_dialog_buttons_ex(struct ngui_dialog *d, unsigned int id_base,
			    const char *const *labels, int n, int def,
			    int destructive);
/* Draw wrapped text in r ('\n' separates paragraphs) and return its height;
 * with draw == 0 only measure. */
int  ngui_text_wrap(struct ngui *ui, struct ngui_rect r, const char *s,
		    unsigned short color, int draw);
/* Message box: open sizes the window to the text (about 420 px wide);
 * ngui_dialog_message() runs the dialog's whole frame (begin..end) and
 * returns like ngui_dialog_buttons().  It does not close the window. */
int  ngui_dialog_open_message(struct ngui_dialog *d, struct ngui *parent,
			      const char *title, const struct ngui_message *m,
			      int flags);
int  ngui_dialog_message(struct ngui_dialog *d, const struct ngui_message *m);
/* Ask for `shape` (enum cursor_shape) while the pointer is in `r` (and in
 * the current clip); returns 1 when it is.  ngui_set_cursor() sets it
 * unconditionally for the current frame. */
int  ngui_cursor_rect(struct ngui *ui, struct ngui_rect r, int shape);
void ngui_set_cursor(struct ngui *ui, int shape);
/* Record the hover-sensitive region under the pointer: a redraw is needed
 * when the pointer enters or leaves it, but not while it moves inside, so
 * ngui_begin() skips the full-window repaint there.  Later calls (widgets
 * painted on top) win.  A widget that draws hover feedback or sets a cursor
 * should call this; anything not recorded keeps the throttled repaint. */
void ngui_hot_rect(struct ngui *ui, struct ngui_rect r);
void ngui_input_set(struct ngui_input *in, const char *s);
/* Copy a field's real value out (a secret field's '*' mask is bypassed). */
void ngui_input_value(const struct ngui_input *in, char *out,
		      unsigned int max);

/* Scrolling pane: call begin, draw the content with scroll->offset, end. */
void ngui_scroll_begin(struct ngui *ui, struct ngui_rect r,
		       struct ngui_scroll *s);
void ngui_scroll_end(struct ngui *ui, struct ngui_rect r,
		     struct ngui_scroll *s);
/* Apply pending wheel/touchpad scroll to s when the pointer is over r and
 * consume it.  Call after ngui_scroll_begin() set view_h/content_h. */
int  ngui_scroll_wheel(struct ngui *ui, struct ngui_rect r,
		       struct ngui_scroll *s);
void ngui_scroll_to(struct ngui_scroll *s, int offset);
void ngui_scroll_ensure_visible(struct ngui_scroll *s, int y, int h);
int  ngui_scroll_keys(struct ngui *ui, struct ngui_scroll *s);

#endif
