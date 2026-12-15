/* Ring-3 window manager: maps the shadow buffer and each window's content,
 * draws the desktop/chrome and composites the terminal cell grids or gfx
 * canvases.  All glyphs and colours are userland; the kernel only routes
 * input, stores window state and copies damage to VRAM. */

#include "ucmd_lib.h"
#include "uwm_lib.h"
#include "version.h"

#define COL_BG        0x202030u
/* The active title bar uses the toolkit highlight (ngui_theme_dark.selection);
 * the inactive one stays neutral.  A one-pixel raised bevel (lit top/left,
 * shaded bottom/right, the same edge an ngui button draws) frames the whole
 * window in a shade of that title colour. */
#define COL_TITLE_ON  0x365CA6u
#define COL_TITLE_OFF 0x646464u
/* The close control is a bare window-close icon in the title bar: dimmed
 * while idle, bright white while the pointer is over it. */
#define COL_CLOSE_ICON 0xD3DAE6u
#define COL_CLOSE_HOT  0xFFFFFFu
#define COL_WHITE     0xFFFFFFu

/* Title-bar text inset from the window's left edge, and the close icon's
 * inset from its right edge.  The Adwaita symbolic icon mask is 16x16. */
#define WM_TITLE_PAD      8
#define WM_CLOSE_INSET    3
#define WM_CLOSE_ICON_PX  16

struct uwin {
	struct wm_window_info info;
	struct wm_map_info map;
	int mapped;
	unsigned int ack_seq;
	/* WIN_NORMAL, or maximized/snapped to a screen half; restore_* is the
	 * geometry to return to when the window leaves that state. */
	int state;
	int restore_x, restore_y;
	unsigned int restore_w, restore_h;
};

/* Double-click detection on the title bar. */
#define WM_DBLCLICK_MS   500
#define WM_DBLCLICK_SLOP 8
/* A maximized window restores only after the pointer actually starts a drag,
 * so a plain click on its title bar leaves it maximized. */
#define WM_DRAG_START    3

/* Window placement states.  Maximize fills the work area below the bar; the
 * snap states fill its left or right half at full height. */
#define WIN_NORMAL     0
#define WIN_MAXIMIZED  1
#define WIN_SNAP_LEFT  2
#define WIN_SNAP_RIGHT 3

/* Releasing a title-bar drag with the pointer this close to the left/right
 * screen edge snaps the window to that half; at the top edge it maximizes. */
#define WM_SNAP_EDGE     2
/* Edge resistance: a dragged window's edge stops at a screen edge or at the
 * facing edge of another window until the pointer overshoots it by this
 * many pixels, which makes exact side-by-side placement easy. */
#define WM_RESIST        24

static struct usurf screen;
static struct uwin wins[WM_MAX_WINDOWS];
static unsigned int fbw, fbh;

/* Desktop wallpaper: the viewer stores a header plus RGB565 pixels; the WM
 * only has to stretch that small buffer to the framebuffer, so no image
 * decoder is linked in.  The static buffer avoids pulling malloc into the
 * WM and stays within the 4 MB user image window. */
#define WALL_MAP_MAX 2048
static unsigned char wall_data[sizeof(struct wm_wallpaper_hdr) +
	(unsigned int)WM_WALLPAPER_MAX_W * WM_WALLPAPER_MAX_H * 2u + 512];
static unsigned int wall_w, wall_h;
static int wall_ready;
static unsigned int wall_seq_seen;
static int wall_boot_seen;
static int wall_retries;
static unsigned int wall_retry_ms;
static unsigned short wall_xmap[WALL_MAP_MAX];
static unsigned short wall_ymap[WALL_MAP_MAX];
/* RGB565 -> 0xFFRRGGBB, built when the wallpaper loads so the 32 bpp
 * desktop path is a table lookup instead of per-pixel shifts. */
static unsigned int wall_rgb32[65536];
/* Settings pushed by the Settings app through SYS_WM_PREFS.  The kernel
 * keeps them across a WM restart; the app loads the file at boot and pushes
 * it here. */
static struct wm_prefs prefs = { 1, 1, WM_DEFAULT_BG_RGB,
				 PTR_SPEED_DEF, PTR_ACCEL_DEF, PTR_SCROLL_OFF };
static unsigned int prefs_seq_seen;
static int prefs_seen_valid;
static unsigned int desktop_rgb = WM_DEFAULT_BG_RGB;
/* Settings app launcher: SYS_WM_OPEN_SETTINGS bumps a request counter in
 * wm_status.  One window is reused, and a section request for a running app
 * goes through /share/settings.req so it switches panes. */
static int settings_pid;
static unsigned int settings_req_seen;
static int settings_req_seen_valid;
static int prefs_boot_seen;
static int prefs_retries;
static unsigned int prefs_retry_ms;
static int prefs_loaded;
static int drag_id = -1;
static int drag_dx, drag_dy;
static int drag_mx, drag_my;       /* press position, for restore-on-drag */
static int drag_moved;             /* the pointer passed WM_DRAG_START */
static int resize_id = -1;
static int resize_edges;           /* WM_EDGE_* bits captured at the press */
static int resize_ox, resize_oy;
static unsigned int resize_mx, resize_my, resize_ow, resize_oh;
/* A live resize step reallocates both canvases and wakes the client to
 * reflow, so pointer-rate commits starve it (and make the content blink).
 * Commit when the edge moved at least WM_RESIZE_MIN_STEP pixels, else at
 * most every WM_RESIZE_COMMIT_MS; the button release forces the final one. */
#define WM_RESIZE_COMMIT_MS 30
#define WM_RESIZE_MIN_STEP  8
static unsigned int resize_last_ms;
static unsigned int last_title_ms;
static int last_title_id = -1, last_title_x, last_title_y;
/* Window whose close icon is under the pointer (-1 for none); a change
 * repaints only that button instead of the whole desktop. */
static int close_hot = -1;
static int close_hot_old = -1;
static int close_dirty;
static unsigned int prev_buttons;
static int full_redraw = 1;
static int boot_term_spawned;
static int boot_chime_started;
static int boot_frame_presented;
static int boot_defer_sent;
static int boot_term_ready;
static unsigned int boot_term_deadline;
static int boot_scan_spawned;
static int boot_scan_pid;
static int boot_scan_placed;
static unsigned int boot_scan_deadline;
static unsigned int bar_kexec_busy, bar_kexec_progress, bar_kexec_total;
static void remap_window_contents(void);
static int bar_temp_c = -1;
static int bar_batt_pct = -1;
static int bar_batt_charging;
static int bar_ac_online = -1;
/* Both top-bar buttons share this geometry: the whole bar height and flush
 * with the screen edges, so a click on the very top row or the outermost
 * pixel is still inside the button. */
#define BAR_BTN_Y 0
#define BAR_BTN_H WM_BAR_H

/* Battery/AC status icon: the Adwaita AC adapter on AC, the battery outline
 * with our own level fill otherwise.  The rightmost bar item. */
#define BAR_PWR_W 24
#define BAR_PWR_Y 7
/* The clock, temperature, network and AC/battery labels are one status
 * button.  draw_bar() records their bounding rectangle; only that rectangle
 * opens the control panel, so the empty part of the bar is not clickable. */
static int bar_status_x = -1;
static unsigned int bar_status_w;
static int bar_status_hot;
/* Brightness OSD: a centered bubble shown after the kernel's backlight
 * seq changes, then hidden after OSD_MS. */
#define OSD_MS    3000
#define OSD_W     210
#define OSD_H     60
static int osd_show;               /* should be visible this frame */
static int osd_visible;            /* pixels are on screen */
static int osd_level;
static unsigned int osd_until;
static unsigned int osd_seen_seq;
static int osd_seen_valid;
static int osd_x, osd_y;
static unsigned int osd_w, osd_h;
/* Alt+Tab switcher: the kernel consumes the chord (so the focused window
 * never sees the Tab) and queues WM_CHORD_NEXT/PREV events plus the Alt
 * held state in wm_status.  The WM keeps the MRU order and the selection,
 * draws the icon strip, and focuses the selected window when Alt is
 * released.  sw_visible tracks pixels on screen so a window drag under it
 * takes the full repaint path. */
#define SW_ICON_MAX   48
#define SW_CELL_W     68
#define SW_PAD        16
#define SW_LABEL_H    24
static int sw_active;
static unsigned int sw_sel;
static unsigned int sw_count;
static unsigned int sw_slots[WM_MAX_WINDOWS];
static int sw_visible;
static int sw_x, sw_y;
static unsigned int sw_w, sw_h;
/* Most-recently-focused order, maintained from the window focus flags (the
 * WM is the only process that moves focus, but the kernel can pick a new
 * focused window when one closes).  Popovers are filtered out of the list. */
static unsigned int sw_mru[WM_MAX_WINDOWS];
static unsigned int sw_mru_count;
static int sw_last_focus = -1;
static unsigned int sw_chord_seen;
static int sw_chord_seen_valid;
/* Win/Super app runner: a centered query field with ranked app suggestions.
 * The kernel toggles the keyboard grab; this side mirrors
 * wm_status.runner_active, consumes the raw keys from the same chord ring
 * (WM_CHORD_KEY | key), and launches the selected app through sm_launch().
 * Enter/Esc are also released by the kernel, so a crashed WM cannot leave
 * the keyboard grabbed. */
#define RUN_QUERY_MAX 48
#define RUN_ROWS_MAX  7
#define RUN_ROW_H     28
#define RUN_FIELD_H   34
#define RUN_HINT_H    18
#define RUN_PAD       14
#define RUN_W         560
#define RUN_ICON      20
#define RUN_MAX_APPS  32
static int run_open;
static char run_query[RUN_QUERY_MAX];
static unsigned int run_len, run_caret;
static int run_sel, run_top;
static int run_matches[RUN_MAX_APPS];
static int run_scores[RUN_MAX_APPS];
static int run_nmatch;
static int run_visible;
static int run_x, run_y;
static unsigned int run_w, run_h;
/* The panel height depends on the match count, so a query edit can move and
 * resize it.  Remember the painted rectangle and damage both the old and new
 * one, otherwise the old panel stays on screen. */
static int run_prev_x, run_prev_y;
static unsigned int run_prev_w, run_prev_h;
static int run_prev_valid;
static char bar_msg[24];
static unsigned int bar_msg_until;
static int bar_msg_dirty;
static unsigned int stat_frames, stat_ms, stat_px, stat_max, stat_last;
static unsigned int stat_dock_px;

/* ---- Start menu --------------------------------------------------------
 * The NebOS banner in the top-left corner is the start button.  It opens a
 * Windows-like panel drawn by the WM itself (not a window, so it never
 * consumes a WM_MAX_WINDOWS slot and floats above every canvas).  The panel
 * lists every GUI app in the pack; reboot and shut down live in the
 * quick-settings popover. */
/* The panel mirrors ngui_theme_dark and the netmenu popover: a flat
 * theme.bg surface without a rim and theme.panel_alt hover rows. */
#define SM_BG       0x181C28u
#define SM_PANEL_ALT 0x32384Au
#define SM_TEXT     0xE4E6F0u
#define SM_TEXT_DIM 0x9197AAu
#define SM_SEL      0x365CA6u

#define SM_W        252
#define SM_PAD      12
#define SM_TOP      10
#define SM_SECT_H   22
#define SM_ROW_H    26
#define SM_MIN_ROW  20
#define SM_BOTTOM   10
#define SM_RADIUS   6
#define SM_TILE     18

#define SM_HIT_NONE     (-1)
#define SM_HIT_START    (-2)
#define SM_HIT_MENU     (-3)   /* inside the panel but not on an entry */

#define SM_ACT_SPAWN    0
#define SM_ACT_TERM     1
#define SM_ACT_SETTINGS 2
#define SM_ACT_DATETIME 3

struct sm_app {
	const char *label;
	const char *path;
	const char *arg;
	unsigned int tile;
	char letter;
	unsigned char action;
	unsigned char icon;        /* APP_ICON_* */
	const char *win_title;     /* exact canvas title for running/focus */
};

/* Every GUI application in the pack.  Terminal and Settings are WM actions
 * (a new terminal canvas and the Settings window), and Date & Time opens the
 * Settings window on its clock page; Textedit
 * starts with an empty Untitled buffer and prompts for a path when saved. */
static const struct sm_app sm_apps[] = {
	{ "Terminal",    "",                    "",                     0x3C8CD2u, 'T', SM_ACT_TERM,     APP_ICON_TERMINAL, "term" },
	{ "Files",       "/ramfs/bin/files",    "",                     0xE0A030u, 'F', SM_ACT_SPAWN,    APP_ICON_FILES,    "Files" },
	{ "Web",         "/ramfs/bin/browser",  "",                     0x4CA0E0u, 'W', SM_ACT_SPAWN,    APP_ICON_WEB,      "Browser" },
	{ "Gallery",     "/ramfs/bin/gallery",  "",                     0xC864B4u, 'G', SM_ACT_SPAWN,    APP_ICON_GALLERY,  "ngui gallery" },
	{ "Chat",        "/ramfs/bin/chat",     "",                     0x55A055u, 'C', SM_ACT_SPAWN,    APP_ICON_CHAT,     "Chat" },
	{ "Clock",       "/ramfs/bin/clock",    "",                     0x8C8C9Cu, 'C', SM_ACT_SPAWN,    APP_ICON_CLOCK,    "clock" },
	{ "Textedit",    "/ramfs/bin/textedit", "",                     0xD27850u, 'E', SM_ACT_SPAWN,    APP_ICON_EDITOR,   "Textedit" },
	{ "Colors",      "/ramfs/bin/colors",   "",                     0xC85A5Au, 'P', SM_ACT_SPAWN,    APP_ICON_COLORS,   "colors" },
	{ "Mines",       "/ramfs/bin/mines",    "",                     0x8C6CD2u, 'M', SM_ACT_SPAWN,    APP_ICON_MINES,    "mines" },
	{ "Cards",       "/ramfs/bin/solitaire","",                     0x3CA08Cu, 'S', SM_ACT_SPAWN,    APP_ICON_CARDS,    "Solitaire" },
	{ "Starship",    "/ramfs/bin/starship", "",                     0x2A789Au, 'S', SM_ACT_SPAWN,    APP_ICON_COUNT,    "Starship" },
	{ "Disks",       "/ramfs/bin/disks",    "",                     0x5A8CC8u, 'D', SM_ACT_SPAWN,    APP_ICON_DISKS,    "Disks" },
	{ "Tasks",       "/ramfs/bin/process",  "",                     0xE0B040u, 'P', SM_ACT_SPAWN,    APP_ICON_TASKS,    "Processes" },
	{ "Services",    "/ramfs/bin/service",  "--gui",                0x9A6AC8u, 'V', SM_ACT_SPAWN,    APP_ICON_SERVICES, "Services" },
	{ "Settings",    "",                    "",                     0x7A7A9Au, 'S', SM_ACT_SETTINGS, APP_ICON_SETTINGS, "Settings" },
	{ "Date & Time", "",                    "",                     0x5AA0A0u, 'D', SM_ACT_DATETIME, APP_ICON_DATETIME, "Settings" },
	{ "Player",      "/ramfs/bin/player",   "",                     0x4C7CC8u, 'P', SM_ACT_SPAWN,    APP_ICON_COUNT,    "Player" },
	{ "Scan",        "/ramfs/bin/scanner",  "",                     0x55A0C8u, 'S', SM_ACT_SPAWN,    APP_ICON_SCANNER,  "Scan" },
};
#define SM_NAPP ((int)(sizeof(sm_apps) / sizeof(sm_apps[0])))

struct sm_layout {
	int x, y, w, h;
	int row_h;
	int sect_y;
	int row_x, row_w;
	int list_y;
};

static int sm_open;
static int sm_start_hot;
static int sm_hot;              /* hovered app index, -1 = none */

static void sm_layout_get(struct sm_layout *l);
static void sm_draw(void);
static void sm_add_present(struct wm_present_info *p);
static int sm_update_hover(unsigned int mx, unsigned int my);
static void sm_close(void);
static void sm_launch(int idx);
static void sm_tile(int x, int y, int size, unsigned int rgb, char letter);

/* Alt+Tab switcher overlay (defined next to the app-icon helpers). */
static void sw_geom(void);
static void sw_draw(void);
static void sw_add_present(struct wm_present_info *p);

/* Win/Super app runner overlay (defined with the switcher state). */
static void run_geom(void);
static void run_draw(void);
static void run_add_present(struct wm_present_info *p);

/* Bottom dock (defined with the start-menu/launch helpers further down). */
static void dock_update(unsigned int mx, unsigned int my);
static void dock_draw(void);
static void dock_damage(struct wm_present_info *p);
static void dock_mark_drawn(void);
static int dock_click_at(unsigned int mx, unsigned int my);
static void dock_capture_update(unsigned int mx, unsigned int my,
				unsigned int buttons);
static int dock_icon_at(unsigned int mx, unsigned int my);
static int dock_pointer_inside(unsigned int mx, unsigned int my);

/* Network status icon (right side of the bar). */
#define BAR_NET_W 24
#define BAR_NET_Y 7
#define BAR_NET_NONE  0
#define BAR_NET_WIRED 1
#define BAR_NET_WIFI  2
#define BAR_NET_USB   3
static int bar_net_kind;
static int bar_net_bars;
static unsigned int bar_net_color = 0xFF5050u;
static int control_pid;

/* Bottom dock (the drawing and hit-test code lives near the launch
 * helpers, after the start menu; do_update needs the state earlier). */
#define DOCK_BASE_MAX   48
#define DOCK_BASE_MIN   24
#define DOCK_PAD        14
#define DOCK_PANEL_EXTRA 14
#define DOCK_BOTTOM      8
#define DOCK_ICON_BOTTOM 7
#define DOCK_SCALE_ONE  256
#define DOCK_SCALE_MAX  448      /* 1.75x in 8.8 fixed point */
#define DOCK_SEP_GAP     6
#define DOCK_LABEL_H    26
#define DOCK_LABEL_GAP  32

static const unsigned char dock_apps[] = {
	0, 1, 2, 4, 6, 3, 5, 7, 8, 9, 11, 12, 13
};
#define DOCK_N ((int)(sizeof(dock_apps) / sizeof(dock_apps[0])))

struct dock_layout {
	int base, gap, pad;
	int panel_x, panel_y, panel_w, panel_h, panel_bottom;
	int icon_bottom;
	int x[DOCK_N], y[DOCK_N], size[DOCK_N];
	int base_center[DOCK_N];
	int label_idx, label_x, label_y, label_w, label_h;
	struct wm_rect visual;
};

static struct dock_layout dock;
static unsigned short dock_scale[DOCK_N];
/* Cached premultiplied sprites: rebuilt only when an icon's magnified size
 * changes, so the icons outside the pointer's wave are blitted, not resampled
 * on every animation frame. */
static struct uwm_sprite dock_sprite[DOCK_N];
static unsigned int dock_px;      /* pixels the last dock_draw() painted */
static int dock_scale_ready;
static int dock_active;
static int dock_hover;
static int dock_dirty;
static int dock_captured;
static struct wm_rect dock_prev;
static int dock_prev_valid;
static unsigned int dock_last_paint_ms;
static int dock_unpainted;

static void bar_notice(const char *msg)
{
	unsigned int i;

	for (i = 0; msg[i] && i + 1 < sizeof(bar_msg); i++)
		bar_msg[i] = msg[i];
	bar_msg[i] = '\0';
	bar_msg_until = u_ticks_ms() + 2000;
	bar_msg_dirty = 1;
}

static int free_window_slot(void)
{
	unsigned int i;

	for (i = 0; i < WM_MAX_WINDOWS; i++)
		if (!wins[i].info.used)
			return 1;
	return 0;
}

/* Find a window by owner pid without waiting for the cached sync state:
 * boot ordering needs it before the terminal is spawned. */
static int window_index_pid(int pid, struct wm_window_info *out)
{
	unsigned int i;

	for (i = 0; i < WM_MAX_WINDOWS; i++) {
		struct wm_window_info info;

		if (u_wm_info(i, &info) == 1 && info.used &&
		    (int)info.pid == pid) {
			if (out)
				*out = info;
			return (int)i;
		}
	}
	return -1;
}

static void fill_clip(int x, int y, unsigned int w, unsigned int h,
		      unsigned int rgb, int cx, int cy,
		      unsigned int cw, unsigned int ch)
{
	int x0 = x, y0 = y, x1 = x + (int)w, y1 = y + (int)h;

	if (x0 < cx) x0 = cx;
	if (y0 < cy) y0 = cy;
	if (x1 > cx + (int)cw) x1 = cx + (int)cw;
	if (y1 > cy + (int)ch) y1 = cy + (int)ch;
	if (x1 > x0 && y1 > y0)
		usurf_fill(&screen, x0, y0, (unsigned int)(x1 - x0),
			   (unsigned int)(y1 - y0), rgb);
}

/* Brighten (step > 0) or darken (step < 0) an 0xRRGGBB colour, the 24-bit
 * counterpart of ngui's shade565() used for the button bevel. */
static unsigned int shade_rgb(unsigned int c, int step)
{
	int r = (int)((c >> 16) & 0xFF) + step;
	int g = (int)((c >> 8) & 0xFF) + step;
	int b = (int)(c & 0xFF) + step;

	if (r < 0) r = 0;
	if (r > 255) r = 255;
	if (g < 0) g = 0;
	if (g > 255) g = 255;
	if (b < 0) b = 0;
	if (b > 255) b = 255;
	return ((unsigned int)r << 16) | ((unsigned int)g << 8) |
	       (unsigned int)b;
}

/* The one-pixel window frame: lit along the top/left and shaded along the
 * bottom/right, the same orientation as an ngui button's bevel. */
static void frame_clip(int x, int y, unsigned int w, unsigned int h,
		       unsigned int tl, unsigned int br,
		       int cx, int cy, unsigned int cw, unsigned int ch)
{
	if (w == 0 || h == 0)
		return;
	fill_clip(x, y, w, 1, tl, cx, cy, cw, ch);
	if (h > 1)
		fill_clip(x, y + (int)h - 1, w, 1, br, cx, cy, cw, ch);
	if (h > 2) {
		fill_clip(x, y + 1, 1, h - 2, tl, cx, cy, cw, ch);
		fill_clip(x + (int)w - 1, y + 1, 1, h - 2, br, cx, cy, cw,
			  ch);
	}
}

/* Rounded rectangle fill through the shared antialiased uwm_lib path (the
 * popover's cards and tiles use a 6 px radius). */
static void sm_fill_round(int x, int y, int w, int h, int r,
			  unsigned int rgb)
{
	usurf_fill_round_alpha(&screen, x, y, w, h, r, rgb, 255);
}

/* One shared renderer for the start and status buttons: the full bar height
 * and hover/active colours, flush with the screen edges so the highlight
 * reaches them too. */
static void bar_button_bg(int x, int w, int active, int hot)
{
	if (active)
		usurf_fill(&screen, x, BAR_BTN_Y, (unsigned int)w, BAR_BTN_H,
			   SM_SEL);
	else if (hot)
		usurf_fill(&screen, x, BAR_BTN_Y, (unsigned int)w, BAR_BTN_H,
			   SM_PANEL_ALT);
}

/* The NebOS banner doubles as the start button: the docs-site mark (the
 * in-tree `nebos` app icon) followed by the version label.  Its width
 * follows the proportional font, so the hit area and the highlight use the
 * same geometry. */
#define BAR_START_ICON 20
#define BAR_START_GAP  6

static void bar_start_geom(int *x, int *y, int *w, int *h)
{
	*x = 0;
	*y = BAR_BTN_Y;
	*h = BAR_BTN_H;
	*w = (int)usurf_text_width(&screen, OS_NAME " v" OS_VERSION) +
	     BAR_START_ICON + BAR_START_GAP + 20;
}

static int bar_start_hit(unsigned int mx, unsigned int my)
{
	int x, y, w, h;

	bar_start_geom(&x, &y, &w, &h);
	return (int)mx >= x && (int)mx < x + w &&
	       (int)my >= y && (int)my < y + h;
}

static void bar_start_button(void)
{
	int x, y, w, h;
	int ix, iy;

	bar_start_geom(&x, &y, &w, &h);
	bar_button_bg(x, w, sm_open, sm_start_hot);
	ix = x + 10;
	iy = y + (h - BAR_START_ICON) / 2;
	if (!usurf_app_icon(&screen, ix, iy, BAR_START_ICON,
			    APP_ICON_BANNER))
		sm_tile(ix, iy, BAR_START_ICON, 0x8B5CF6u, 'N');
	usurf_text(&screen, ix + BAR_START_ICON + BAR_START_GAP,
		   y + (h - 16) / 2, OS_NAME " v" OS_VERSION,
		   sm_open ? COL_WHITE : SM_TEXT, 0, 0, fbw, WM_BAR_H);
}

static int name_is(const char *a, const char *b)
{
	while (*a && *b) {
		if (*a != *b)
			return 0;
		a++;
		b++;
	}
	return *a == *b;
}

static int net_rssi_bars(int rssi)
{
	if (rssi >= -55)
		return 4;
	if (rssi >= -65)
		return 3;
	if (rssi >= -75)
		return 2;
	return 1;
}

/* Small top-bar pictograms: Adwaita symbolic masks from the pack, centered
 * in their 24 px hit slots. */
static void bar_draw_net_icon(int x, int y)
{
	enum uwm_icon ic;

	switch (bar_net_kind) {
	case BAR_NET_WIRED:
		ic = UWM_ICON_NET_WIRED;
		break;
	case BAR_NET_WIFI:
		ic = bar_net_bars > 0 ? UWM_ICON_NET_WIFI_0 + bar_net_bars :
					UWM_ICON_NET_WIFI_OFF;
		break;
	case BAR_NET_USB:
		ic = UWM_ICON_NET_USB;
		break;
	default:
		ic = UWM_ICON_NET_WIRED_OFF;
		break;
	}
	(void)usurf_icon(&screen, x + 4, y, ic, bar_net_color);
}

/* 1 Hz poll: cached state -> the bar's network icon.  The WiFi status call is
 * only made when WiFi is the active netdev, so a machine without a card does
 * not run a PCI scan on every tick. */
static int poll_net_status(void)
{
	struct sys_netinfo ni;
	int kind = BAR_NET_NONE, bars = 0, have_ip = 0;
	unsigned int color = 0xFF5050u;
	int changed;
	int i;

	if (u_net_info(&ni) == 1 && ni.present) {
		for (i = 0; i < 4; i++)
			if (ni.ip[i])
				have_ip = 1;
		if (name_is(ni.name, "wifi")) {
			struct sys_wifi_status ws;

			if (u_wifi(SYS_WIFI_STATUS, (int)&ws, 0) == 0 &&
			    ws.present) {
				kind = BAR_NET_WIFI;
				if (ws.state >= SYS_WIFI_ST_ASSOC) {
					bars = net_rssi_bars(ws.rssi);
					color = (ws.state >= SYS_WIFI_ST_LINK &&
						 have_ip) ?
						0x55FF55u : 0xFFD250u;
				} else {
					/* Card present, not associated. */
					bars = 0;
					color = 0xFF5050u;
				}
			}
		} else if (name_is(ni.name, "rndis")) {
			kind = BAR_NET_USB;
			color = have_ip ? 0x55FF55u : 0xFFD250u;
		} else {
			kind = BAR_NET_WIRED;
			color = have_ip ? 0x55FF55u : 0xFFD250u;
		}
	}

	changed = kind != bar_net_kind || bars != bar_net_bars ||
		  color != bar_net_color;
	bar_net_kind = kind;
	bar_net_bars = bars;
	bar_net_color = color;
	return changed;
}

static unsigned int temp_color(int c)
{
	if (c >= 80)
		return 0xFF5050u;
	if (c >= 60)
		return 0xFFD250u;
	return 0x55FF55u;
}

/* "43C" (no libc printf here). */
static unsigned int temp_text(char *b, int c)
{
	unsigned int n = 0, v = (unsigned int)c;

	if (v >= 100)
		b[n++] = (char)('0' + (v / 100) % 10);
	if (v >= 10)
		b[n++] = (char)('0' + (v / 10) % 10);
	b[n++] = (char)('0' + v % 10);
	b[n++] = 'C';
	b[n] = '\0';
	return n;
}

static unsigned int batt_color(int pct)
{
	if (pct <= 10)
		return 0xFF5050u;
	return 0x55FF55u;
}

/* Battery: the Adwaita outline with our own level fill over the lower
 * interior.  The symbol's body is striped, so the interior is cleared to a
 * dim shade of the state colour first; the level then reads as a bright
 * block inside the outline.  A critical charge turns the outline red too.
 * Geometry of battery-symbolic at 16 px: body x2..13, cavity x4..11 and
 * y4..13. */
static unsigned int batt_dim(unsigned int c)
{
	return (c >> 2) & 0x3F3F3F;
}

static void bar_icon_battery(int x, int y, int pct, unsigned int c)
{
	unsigned int fill = (unsigned int)((10 * pct + 99) / 100);
	int ix = x + 4;

	if (fill > 10)
		fill = 10;
	if (!usurf_icon(&screen, ix, y, UWM_ICON_BATTERY, c))
		return;
	usurf_fill(&screen, ix + 4, y + 4, 8, 10, batt_dim(c));
	if (fill)
		usurf_fill(&screen, ix + 4, y + 14 - (int)fill, 8, fill, c);
}

/* AC adapter: the Adwaita plug symbol. */
static void bar_icon_ac(int x, int y, unsigned int c)
{
	(void)usurf_icon(&screen, x + 4, y, UWM_ICON_AC, c);
}

static void draw_bar(void)
{
	char dt[48];
	unsigned int n, i;

	usurf_fill(&screen, 0, 0, fbw, WM_BAR_H, COL_BG);
	bar_start_button();
	if (bar_msg_until &&
	    (int)(u_ticks_ms() - bar_msg_until) < 0)
		usurf_text(&screen, (int)(WM_BAR_LEFT_END + 8),
			   7, bar_msg, 0xFFD250u, 0, 0, fbw, WM_BAR_H);

	if (bar_kexec_busy) {
		static const char msg[] = "loading new kernel over serial";
		unsigned int dots = bar_kexec_total ?
			(bar_kexec_progress * 12 / bar_kexec_total) : 0;

		bar_status_x = -1;
		bar_status_w = 0;
		n = 0;
		while (msg[n])
			dt[n] = msg[n], n++;
		for (i = 0; i < 12; i++)
			dt[n + i] = (i < dots) ? '.' : ' ';
		n += 12;
		dt[n] = '\0';
		usurf_text(&screen,
			   (int)fbw - (int)usurf_text_width(&screen, dt) - 4,
			   7, dt, 0xFFC864u, 0, 0, fbw, WM_BAR_H);
	} else {
		int right = (int)fbw - 4;
		int min_x = (int)WM_BAR_LEFT_END + 4;
		int pwr_px = -1, net_nx = -1, clock_tx = -1, temp_tx = -1;
		int temp_tw;
		int left;
		char cdt[12], tb[12];
		const char *clock_txt = dt;

		/* Lay the cluster out right to left: AC/battery, network, the
		 * date/time and the CPU temperature. */
		if (bar_batt_pct >= 0 || bar_ac_online > 0) {
			pwr_px = right - BAR_PWR_W;
			if (pwr_px >= min_x)
				right = pwr_px - 8;
			else
				pwr_px = -1;
		}
		net_nx = right - BAR_NET_W;
		if (net_nx >= min_x)
			right = net_nx - 8;
		else
			net_nx = -1;
		if (u_rtc_datetime(dt, sizeof(dt)) == 0) {
			int tw = (int)usurf_text_width(&screen, dt);
			int tx = right - tw;
			unsigned int k;

			if (tx < min_x) {
				/* Compact form "MM-DD HH:MM" from
				 * "YYYY-MM-DD HH:MM:SS" when the status
				 * cluster is too wide for the full date. */
				for (k = 0; k < 11 && dt[5 + k]; k++)
					cdt[k] = dt[5 + k];
				cdt[k] = '\0';
				clock_txt = cdt;
				tw = (int)usurf_text_width(&screen, cdt);
				tx = right - tw;
			}
			if (tx >= min_x) {
				clock_tx = tx;
				right = tx - 8;
			}
		}
		if (bar_temp_c >= 0) {
			(void)temp_text(tb, bar_temp_c);
			temp_tw = (int)usurf_text_width(&screen, tb);
			temp_tx = right - temp_tw;
			if (temp_tx < min_x)
				temp_tx = -1;
		}

		/* The status labels form one click target: record the whole
		 * cluster, which runs flush to the right screen edge, and
		 * paint one hover fill behind it. */
		left = pwr_px;
		if (net_nx >= 0)
			left = net_nx;
		if (clock_tx >= 0)
			left = clock_tx;
		if (temp_tx >= 0)
			left = temp_tx;
		if (left >= 0) {
			bar_status_x = left - 4;
			if (bar_status_x < 0)
				bar_status_x = 0;
			bar_status_w = (unsigned int)((int)fbw -
						      bar_status_x);
			bar_button_bg(bar_status_x, (int)bar_status_w,
				      control_pid > 0, bar_status_hot);
		} else {
			bar_status_x = -1;
			bar_status_w = 0;
		}

		if (pwr_px >= 0) {
			if (bar_ac_online > 0)
				bar_icon_ac(pwr_px, BAR_PWR_Y, 0x55FF55u);
			else
				bar_icon_battery(pwr_px, BAR_PWR_Y,
						 bar_batt_pct,
						 batt_color(bar_batt_pct));
		}
		if (net_nx >= 0)
			bar_draw_net_icon(net_nx, BAR_NET_Y);
		if (clock_tx >= 0)
			usurf_text(&screen, clock_tx, 7, clock_txt, SM_TEXT,
				   0, 0, fbw, WM_BAR_H);
		if (temp_tx >= 0)
			usurf_text(&screen, temp_tx, 7, tb,
				   temp_color(bar_temp_c), 0, 0, fbw,
				   WM_BAR_H);
	}
}

/* Composite a window canvas from a VRAM surface with the 2D engine; returns
 * 0 when the caller must use the mapped-canvas CPU path instead. */
static int draw_canvas_gpu(unsigned int idx, int x0, int y0,
			   int cx, int cy, unsigned int cw, unsigned int ch,
			   const struct uwm_canvas *c)
{
	struct wm_gfx_canvas g;
	int sx0 = 0, sy0 = 0, sx1 = (int)c->w, sy1 = (int)c->h;

	if (!wins[idx].map.vram)
		return 0;
	g.index = idx;
	g.x0 = x0;
	g.y0 = y0;
	g.cx = cx;
	g.cy = cy;
	g.cw = (int)cw;
	g.ch = (int)ch;
	if (u_wm_gfx_canvas(&g) != 0)
		return 0;
	if (cx > x0)
		sx0 = cx - x0;
	if (cy > y0)
		sy0 = cy - y0;
	if (cx + (int)cw < x0 + sx1)
		sx1 = cx + (int)cw - x0;
	if (cy + (int)ch < y0 + sy1)
		sy1 = cy + (int)ch - y0;
	if (sx1 > sx0 && sy1 > sy0)
		usurf_pixels += (unsigned int)(sx1 - sx0) *
				(unsigned int)(sy1 - sy0);
	return 1;
}

/* A popover is a flat, chromeless panel: the canvas fills the window. */
static void draw_popover_clip(unsigned int idx, int cx, int cy,
			      unsigned int cw, unsigned int ch)
{
	struct uwin *u = &wins[idx];
	struct wm_window_info *w = &u->info;
	unsigned int cwid = w->content_w, chei = w->content_h;

	if (u->mapped && u->map.kind == WM_KIND_GFX) {
		struct uwm_canvas c;

		c.px = (const unsigned short *)u->map.va;
		c.w = u->map.w;
		c.h = u->map.h;
		c.stride = u->map.stride ? u->map.stride : c.w * 2u;
		if (c.w == cwid && c.h == chei) {
			if (!draw_canvas_gpu(idx, w->x, w->y, cx, cy, cw, ch, &c))
				usurf_canvas(&screen, &c, w->x, w->y,
					     cx, cy, cw, ch);
			return;
		}
	}
	fill_clip(w->x, w->y, cwid, chei, 0x181C28u, cx, cy, cw, ch);
}

static void draw_window_clip(unsigned int idx, int cx, int cy,
			     unsigned int cw, unsigned int ch)
{
	struct uwin *u = &wins[idx];
	struct wm_window_info *w = &u->info;
	int x = w->x, y = w->y;
	unsigned int pw = w->w;
	int bx = x + (int)pw - WM_BORDER_W - WM_CLOSE_W - WM_CLOSE_INSET;
	int cony = y + WM_BORDER_W + WM_TITLE_H;
	int content_x = x + WM_BORDER_W;
	unsigned int content_w = w->content_w;
	unsigned int content_h = w->content_h;
	unsigned int frame = w->focused ? COL_TITLE_ON : COL_TITLE_OFF;

	if (w->popover) {
		draw_popover_clip(idx, cx, cy, cw, ch);
		return;
	}

	/* Title bar and close icon.  The title text is clipped where the icon
	 * starts, so a long title never runs under the button. */
	fill_clip(x + WM_BORDER_W, y + WM_BORDER_W,
		  pw - 2 * WM_BORDER_W, WM_TITLE_H, frame, cx, cy, cw, ch);
	{
		int tx0 = x + WM_BORDER_W + WM_TITLE_PAD;
		int ty0 = y + WM_BORDER_W;
		int tx1 = bx - 4, ty1 = y + WM_BORDER_W + WM_TITLE_H;

		if (tx0 < cx) tx0 = cx;
		if (ty0 < cy) ty0 = cy;
		if (tx1 > cx + (int)cw) tx1 = cx + (int)cw;
		if (ty1 > cy + (int)ch) ty1 = cy + (int)ch;
		if (tx1 > tx0 && ty1 > ty0)
			usurf_text(&screen, x + WM_BORDER_W + WM_TITLE_PAD,
				   y + WM_BORDER_W + 2, w->title, COL_WHITE,
				   tx0, ty0, (unsigned int)(tx1 - tx0),
				   (unsigned int)(ty1 - ty0));
	}
	(void)usurf_icon_clip(&screen, bx,
			      y + WM_BORDER_W + (WM_TITLE_H -
						 WM_CLOSE_ICON_PX) / 2,
			      UWM_ICON_CLOSE,
			      close_hot == (int)idx ? COL_CLOSE_HOT :
						     COL_CLOSE_ICON,
			      cx, cy, cw, ch);

	/* Content: every window presents an RGB565 canvas (the terminal
	 * renders its cells into one; gfx commands own theirs).  A mapped
	 * canvas covers the whole content area, so it does not need the black
	 * underlay. */
	if (u->mapped && u->map.kind == WM_KIND_GFX) {
		struct uwm_canvas c;

		c.px = (const unsigned short *)u->map.va;
		c.w = u->map.w;
		c.h = u->map.h;
		c.stride = u->map.stride ? u->map.stride : c.w * 2u;
		if (c.w != content_w || c.h != content_h) {
			fill_clip(content_x, cony, content_w, content_h,
				  0x000000u, cx, cy, cw, ch);
			usurf_canvas(&screen, &c, content_x, cony,
				     cx, cy, cw, ch);
		} else if (!draw_canvas_gpu(idx, content_x, cony,
					    cx, cy, cw, ch, &c)) {
			usurf_canvas(&screen, &c, content_x, cony,
				     cx, cy, cw, ch);
		}
	} else {
		fill_clip(content_x, cony, content_w, content_h,
			  0x000000u, cx, cy, cw, ch);
	}

	/* Raised outer edge: the same bevel an ngui button uses, in a shade of
	 * the title colour.  The window rectangle owns the frame ring, so the
	 * title bar and content stop one pixel short of it. */
	frame_clip(x, y, pw, w->h, shade_rgb(frame, 32), shade_rgb(frame, -32),
		   cx, cy, cw, ch);
}

/* A dialog (WIN_F_DIALOG) whose parent is gone counts as top-level. */
static int win_is_dialog_of(unsigned int i, int parent)
{
	return wins[i].info.used && (wins[i].info.flags & WIN_F_DIALOG) &&
	       wins[i].info.parent == parent;
}

static int win_is_root(unsigned int i)
{
	int p = wins[i].info.parent;

	return !(wins[i].info.flags & WIN_F_DIALOG) || p < 0 ||
	       p >= WM_MAX_WINDOWS || !wins[p].info.used;
}

static unsigned int order_emit(int idx, int *order, unsigned int n,
			       const unsigned char *onpath, int depth)
{
	unsigned int i;

	if (depth < 4) {
		for (i = 0; i < WM_MAX_WINDOWS; i++)
			if (win_is_dialog_of(i, idx) && onpath[i])
				n = order_emit((int)i, order, n, onpath,
					       depth + 1);
		for (i = WM_MAX_WINDOWS; i-- > 0;)
			if (win_is_dialog_of(i, idx) && !onpath[i])
				n = order_emit((int)i, order, n, onpath,
					       depth + 1);
	}
	if (n < WM_MAX_WINDOWS)
		order[n++] = idx;
	return n;
}

/* Front-to-back window order: popovers float above everything, then the
 * top-level window whose branch has the focus, then the others in
 * descending slot order; every window is preceded by its dialogs (the
 * focused branch first), so a dialog always stays above its parent.
 * Painting and hit-testing share it, and kernel/wm.c's wm_order() is the
 * same rule. */
static unsigned int build_order(int *order)
{
	unsigned char onpath[WM_MAX_WINDOWS];
	unsigned int i, n = 0, d;
	int f = -1;

	for (i = 0; i < WM_MAX_WINDOWS; i++) {
		onpath[i] = 0;
		if (wins[i].info.used && wins[i].info.focused &&
		    !wins[i].info.popover)
			f = (int)i;
	}
	for (d = 0; f >= 0 && d < WM_MAX_WINDOWS && !onpath[f]; d++) {
		onpath[f] = 1;
		if (win_is_root((unsigned int)f))
			break;
		f = wins[f].info.parent;
	}
	for (i = 0; i < WM_MAX_WINDOWS; i++)
		if (wins[i].info.used && wins[i].info.popover &&
		    n < WM_MAX_WINDOWS)
			order[n++] = (int)i;
	for (i = 0; i < WM_MAX_WINDOWS; i++)
		if (wins[i].info.used && !wins[i].info.popover &&
		    win_is_root(i) && onpath[i])
			n = order_emit((int)i, order, n, onpath, 0);
	for (i = WM_MAX_WINDOWS; i-- > 0;)
		if (wins[i].info.used && !wins[i].info.popover &&
		    win_is_root(i) && !onpath[i])
			n = order_emit((int)i, order, n, onpath, 0);
	return n;
}

struct orect {
	int x, y;
	unsigned int w, h;
};

#define OCC_MAX 64

/* r minus cut, split into up to four disjoint rectangles. */
static unsigned int rect_sub(struct orect *out, const struct orect *r,
			     const struct orect *cut)
{
	int rx0 = r->x, ry0 = r->y;
	int rx1 = r->x + (int)r->w, ry1 = r->y + (int)r->h;
	int cx0 = cut->x, cy0 = cut->y;
	int cx1 = cut->x + (int)cut->w, cy1 = cut->y + (int)cut->h;
	unsigned int n = 0;

	if (cx0 < rx0) cx0 = rx0;
	if (cy0 < ry0) cy0 = ry0;
	if (cx1 > rx1) cx1 = rx1;
	if (cy1 > ry1) cy1 = ry1;
	if (cx1 <= cx0 || cy1 <= cy0) {
		out[0] = *r;
		return 1;
	}
	if (cy0 > ry0) {
		out[n].x = rx0;
		out[n].y = ry0;
		out[n].w = (unsigned int)(rx1 - rx0);
		out[n].h = (unsigned int)(cy0 - ry0);
		n++;
	}
	if (cy1 < ry1) {
		out[n].x = rx0;
		out[n].y = cy1;
		out[n].w = (unsigned int)(rx1 - rx0);
		out[n].h = (unsigned int)(ry1 - cy1);
		n++;
	}
	if (cx0 > rx0) {
		out[n].x = rx0;
		out[n].y = cy0;
		out[n].w = (unsigned int)(cx0 - rx0);
		out[n].h = (unsigned int)(cy1 - cy0);
		n++;
	}
	if (cx1 < rx1) {
		out[n].x = cx1;
		out[n].y = cy0;
		out[n].w = (unsigned int)(rx1 - cx1);
		out[n].h = (unsigned int)(cy1 - cy0);
		n++;
	}
	return n;
}

static void wall_build_maps(void)
{
	unsigned int i;

	if (screen.bpp == 32) {
		for (i = 0; i < 65536; i++) {
			unsigned int r = (i >> 11) & 31;
			unsigned int g = (i >> 5) & 63;
			unsigned int b = i & 31;

			wall_rgb32[i] = 0xFF000000u |
				((r << 3 | r >> 2) << 16) |
				((g << 2 | g >> 4) << 8) |
				(b << 3 | b >> 2);
		}
	}
	for (i = 0; i < WALL_MAP_MAX; i++) {
		unsigned int sx = 0, sy = 0;

		if (fbw && i < fbw)
			sx = (unsigned int)((unsigned long long)i * wall_w / fbw);
		if (fbh && i < fbh)
			sy = (unsigned int)((unsigned long long)i * wall_h / fbh);
		if (sx >= wall_w)
			sx = wall_w - 1;
		if (sy >= wall_h)
			sy = wall_h - 1;
		wall_xmap[i] = (unsigned short)sx;
		wall_ymap[i] = (unsigned short)sy;
	}
}

static int wall_magic_ok(const struct wm_wallpaper_hdr *h)
{
	unsigned int i;

	for (i = 0; i < sizeof(h->magic); i++)
		if (h->magic[i] != WM_WALLPAPER_MAGIC[i])
			return 0;
	return 1;
}

/* Read the persistent copy first, then the RAM copy.  The FAT driver may
 * write a final partial sector past the requested length, so wall_data has
 * 512 bytes of slack and the read is capped one sector below its size. */
static void wall_load(void)
{
	static const char *const paths[] = {
		WM_WALLPAPER_DATA, WM_WALLPAPER_SHARE
	};
	struct wm_wallpaper_hdr *h = (struct wm_wallpaper_hdr *)wall_data;
	unsigned int i, pixbytes;
	int rn;

	wall_ready = 0;
	for (i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
		rn = u_read_file(paths[i], wall_data, sizeof(wall_data) - 512);
		if (rn < (int)sizeof(*h) || !wall_magic_ok(h))
			continue;
		if (!h->width || !h->height ||
		    h->width > WM_WALLPAPER_MAX_W ||
		    h->height > WM_WALLPAPER_MAX_H)
			continue;
		pixbytes = h->width * h->height * 2u;
		if ((unsigned int)rn < sizeof(*h) + pixbytes)
			continue;
		wall_w = h->width;
		wall_h = h->height;
		wall_ready = 1;
		wall_build_maps();
		return;
	}
}

static void apply_prefs(void)
{
	desktop_rgb = prefs.bg_rgb & 0x00FFFFFFu;
}

static int prefs_file_magic_ok(const struct wm_prefs_file *f)
{
	unsigned int i;

	for (i = 0; i < sizeof(f->magic); i++)
		if (f->magic[i] != WM_PREFS_MAGIC[i])
			return 0;
	return 1;
}

/* Read one preference file and push it through the kernel, which also
 * updates this WM on the next poll.  Returns 0 when a file was accepted. */
static int prefs_read_file(const char *path)
{
	/* Leave a sector of slack: the FAT driver may write the final partial
	 * sector past the requested length. */
	unsigned char buf[sizeof(struct wm_prefs_file) + 512];
	struct wm_prefs_file *f = (struct wm_prefs_file *)buf;
	int n;

	n = u_read_file(path, buf, sizeof(*f));
	if (n < (int)sizeof(*f) || !prefs_file_magic_ok(f) ||
	    f->version != WM_PREFS_VERSION)
		return -1;
	return u_wm_set_prefs(&f->prefs);
}

static int prefs_load(void)
{
	if (prefs_read_file(WM_PREFS_DATA) == 0)
		return 0;
	return prefs_read_file(WM_PREFS_SHARE);
}

/* Paint the desktop part of one damage rectangle. */
static void wall_draw(int x, int y, unsigned int w, unsigned int h)
{
	const unsigned short *src = (const unsigned short *)(wall_data +
		sizeof(struct wm_wallpaper_hdr));
	int x0 = x, y0 = y, x1 = x + (int)w, y1 = y + (int)h;
	unsigned int yy, xx;

	if (!wall_ready) {
		usurf_fill(&screen, x, y, w, h, desktop_rgb);
		return;
	}
	if (x0 < 0) x0 = 0;
	if (y0 < 0) y0 = 0;
	if (x1 > (int)fbw) x1 = (int)fbw;
	if (y1 > (int)fbh) y1 = (int)fbh;
	if (x1 > WALL_MAP_MAX) x1 = WALL_MAP_MAX;
	if (y1 > WALL_MAP_MAX) y1 = WALL_MAP_MAX;
	if (x1 <= x0 || y1 <= y0)
		return;
	usurf_pixels += (unsigned int)(x1 - x0) * (unsigned int)(y1 - y0);
	for (yy = (unsigned int)y0; yy < (unsigned int)y1; yy++) {
		const unsigned short *srow = src + (unsigned int)wall_ymap[yy] *
						 wall_w;

		/* d points at the start of the row; the loops index it with
		 * absolute screen x.  Pointing d at x0 and still indexing with
		 * x shifted every damage rect's wallpaper right by x0, which
		 * left old window pixels in the uncovered strip and made
		 * dragging windows leave a trail. */
		if (screen.bpp == 16) {
			if (screen.slow_vram &&
			    (unsigned int)(x1 - x0) <= UWM_ROW_MAX) {
				unsigned short *d = uwm_rowbuf;

				for (xx = (unsigned int)x0;
				     xx < (unsigned int)x1; xx++)
					d[xx - (unsigned int)x0] =
						srow[wall_xmap[xx]];
				uwm_row_store(&screen, x0, (int)yy,
					      (unsigned int)(x1 - x0));
			} else {
				unsigned short *d = (unsigned short *)(screen.px +
					(unsigned long)yy * screen.pitch);

				for (xx = (unsigned int)x0;
				     xx < (unsigned int)x1; xx++)
					d[xx] = srow[wall_xmap[xx]];
			}
		} else if (screen.bpp == 32) {
			unsigned int *d = (unsigned int *)(screen.px +
				(unsigned long)yy * screen.pitch);

			for (xx = (unsigned int)x0; xx < (unsigned int)x1; xx++)
				d[xx] = wall_rgb32[srow[wall_xmap[xx]]];
		} else {
			unsigned char *d = screen.px +
				(unsigned long)yy * screen.pitch + x0 * 3;

			for (xx = (unsigned int)x0; xx < (unsigned int)x1; xx++) {
				unsigned int c = srow[wall_xmap[xx]];
				unsigned int r = (c >> 11) & 31;
				unsigned int g = (c >> 5) & 63;
				unsigned int b = c & 31;

				d[0] = (unsigned char)(b << 3 | b >> 2);
				d[1] = (unsigned char)(g << 2 | g >> 4);
				d[2] = (unsigned char)(r << 3 | r >> 2);
				d += 3;
			}
		}
	}
}

/* Back-to-front repaint, used only if the visible-region list overflows. */
static void draw_rect_naive(int x, int y, unsigned int w, unsigned int h)
{
	int order[WM_MAX_WINDOWS];
	unsigned int n = build_order(order), j;

	wall_draw(x, y, w, h);
	for (j = n; j-- > 0;) {
		unsigned int i = (unsigned int)order[j];

		if (x < wins[i].info.x + (int)wins[i].info.w &&
		    x + (int)w > wins[i].info.x &&
		    y < wins[i].info.y + (int)wins[i].info.h &&
		    y + (int)h > wins[i].info.y)
			draw_window_clip(i, x, y, w, h);
	}
}

static void draw_rect(int x, int y, unsigned int w, unsigned int h)
{
	static struct orect cur[OCC_MAX], nxt[OCC_MAX];
	struct orect dmg;
	int order[WM_MAX_WINDOWS];
	unsigned int n, i, j, ncur, nnext;
	int overflow = 0;
	int x0 = x, y0 = y, x1 = x + (int)w, y1 = y + (int)h;

	if (w == 0 || h == 0)
		return;
	if (x0 < 0) x0 = 0;
	if (y0 < 0) y0 = 0;
	if (x1 > (int)fbw) x1 = (int)fbw;
	if (y1 > (int)fbh) y1 = (int)fbh;
	if (x1 <= x0 || y1 <= y0)
		return;
	dmg.x = x0;
	dmg.y = y0;
	dmg.w = (unsigned int)(x1 - x0);
	dmg.h = (unsigned int)(y1 - y0);
	wall_draw(dmg.x, dmg.y, dmg.w, dmg.h);

	n = build_order(order);
	for (i = 0; i < n; i++) {
		struct uwin *u = &wins[order[i]];
		int wx0 = u->info.x, wy0 = u->info.y;
		int wx1 = wx0 + (int)u->info.w, wy1 = wy0 + (int)u->info.h;

		if (wx0 < dmg.x) wx0 = dmg.x;
		if (wy0 < dmg.y) wy0 = dmg.y;
		if (wx1 > x1) wx1 = x1;
		if (wy1 > y1) wy1 = y1;
		if (wx1 <= wx0 || wy1 <= wy0)
			continue;
		cur[0].x = wx0;
		cur[0].y = wy0;
		cur[0].w = (unsigned int)(wx1 - wx0);
		cur[0].h = (unsigned int)(wy1 - wy0);
		ncur = 1;
		for (j = 0; j < i && ncur; j++) {
			struct uwin *f = &wins[order[j]];
			struct orect fr;
			unsigned int k;

			fr.x = f->info.x;
			fr.y = f->info.y;
			fr.w = f->info.w;
			fr.h = f->info.h;
			nnext = 0;
			for (k = 0; k < ncur; k++) {
				if (nnext + 4 > OCC_MAX) {
					overflow = 1;
					break;
				}
				nnext += rect_sub(&nxt[nnext], &cur[k], &fr);
			}
			if (overflow)
				break;
			for (k = 0; k < nnext; k++)
				cur[k] = nxt[k];
			ncur = nnext;
		}
		if (overflow)
			break;
		for (j = 0; j < ncur; j++)
			draw_window_clip((unsigned int)order[i], cur[j].x,
					 cur[j].y, cur[j].w, cur[j].h);
	}
	if (overflow)
		draw_rect_naive(dmg.x, dmg.y, dmg.w, dmg.h);
}

/* Invisible resize border: edge bits for a point in the band around the
 * window's outer edge (WM_RESIZE_IN px inside and WM_RESIZE_OUT px outside).
 * The corner squares reach WM_CORNER_IN px along both edges.  Popovers have
 * no chrome and never resize. */
#define WM_EDGE_LEFT   1
#define WM_EDGE_RIGHT  2
#define WM_EDGE_TOP    4
#define WM_EDGE_BOTTOM 8

static int resize_edges_at(const struct uwin *u, int mx, int my)
{
	const struct wm_window_info *w = &u->info;
	int l = w->x, t = w->y;
	int r = l + (int)w->w, b = t + (int)w->h;
	int near_x, near_y, e = 0;

	/* Popovers and dialogs keep the size their app gave them. */
	if (w->popover || (w->flags & WIN_F_DIALOG))
		return 0;
	/* Corners win over the thin edge bands so the diagonal grab is easy. */
	if (mx >= l - WM_RESIZE_OUT && mx < l + WM_CORNER_IN &&
	    my >= t - WM_RESIZE_OUT && my < t + WM_CORNER_IN)
		return WM_EDGE_LEFT | WM_EDGE_TOP;
	if (mx >= r - WM_CORNER_IN && mx < r + WM_RESIZE_OUT &&
	    my >= t - WM_RESIZE_OUT && my < t + WM_CORNER_IN)
		return WM_EDGE_RIGHT | WM_EDGE_TOP;
	if (mx >= l - WM_RESIZE_OUT && mx < l + WM_CORNER_IN &&
	    my >= b - WM_CORNER_IN && my < b + WM_RESIZE_OUT)
		return WM_EDGE_LEFT | WM_EDGE_BOTTOM;
	if (mx >= r - WM_CORNER_IN && mx < r + WM_RESIZE_OUT &&
	    my >= b - WM_CORNER_IN && my < b + WM_RESIZE_OUT)
		return WM_EDGE_RIGHT | WM_EDGE_BOTTOM;
	near_x = mx >= l - WM_RESIZE_OUT && mx < r + WM_RESIZE_OUT;
	near_y = my >= t - WM_RESIZE_OUT && my < b + WM_RESIZE_OUT;
	if (near_y && mx >= l - WM_RESIZE_OUT && mx < l + WM_RESIZE_IN)
		e |= WM_EDGE_LEFT;
	if (near_y && mx >= r - WM_RESIZE_IN && mx < r + WM_RESIZE_OUT)
		e |= WM_EDGE_RIGHT;
	if (near_x && my >= t - WM_RESIZE_OUT && my < t + WM_RESIZE_IN)
		e |= WM_EDGE_TOP;
	if (near_x && my >= b - WM_RESIZE_IN && my < b + WM_RESIZE_OUT)
		e |= WM_EDGE_BOTTOM;
	return e;
}

/* Topmost window at (mx,my): its resize band when the point is inside one,
 * otherwise the window rectangle.  *edges is 0 for a plain rectangle hit.
 * Bands are not considered inside the top bar, which the WM owns. */
static int resize_hit(int mx, int my, int *edges)
{
	int order[WM_MAX_WINDOWS];
	unsigned int n = build_order(order), i;

	*edges = 0;
	for (i = 0; i < n; i++) {
		struct uwin *u = &wins[order[i]];
		int e = 0;

		if (!u->info.used)
			continue;
		if (my >= WM_BAR_H)
			e = resize_edges_at(u, mx, my);
		if (e) {
			*edges = e;
			return order[i];
		}
		if (mx >= u->info.x && my >= u->info.y &&
		    mx < u->info.x + (int)u->info.w &&
		    my < u->info.y + (int)u->info.h)
			return order[i];
	}
	return -1;
}

static int resize_cursor(int edges)
{
	switch (edges) {
	case WM_EDGE_LEFT:
	case WM_EDGE_RIGHT:
		return CURSOR_EW_RESIZE;
	case WM_EDGE_TOP:
	case WM_EDGE_BOTTOM:
		return CURSOR_NS_RESIZE;
	case WM_EDGE_LEFT | WM_EDGE_TOP:
	case WM_EDGE_RIGHT | WM_EDGE_BOTTOM:
		return CURSOR_NWSE_RESIZE;
	case WM_EDGE_RIGHT | WM_EDGE_TOP:
	case WM_EDGE_LEFT | WM_EDGE_BOTTOM:
		return CURSOR_NESW_RESIZE;
	default:
		return CURSOR_DEFAULT;
	}
}

/* Close button hit area (the top-right WM_CLOSE_W columns of the title bar). */
static int close_hit(const struct wm_window_info *w, int mx, int my)
{
	int bx;

	if (w->popover)
		return 0;
	bx = w->x + (int)w->w - WM_BORDER_W - WM_CLOSE_W - WM_CLOSE_INSET;
	return mx >= bx && mx < bx + WM_CLOSE_W &&
	       my >= w->y + WM_BORDER_W &&
	       my < w->y + WM_BORDER_W + WM_TITLE_H;
}

/* Window whose close icon is under the pointer, or -1.  The topmost window
 * decides, like a press does, so an icon covered by a popover or another
 * window does not react. */
static int close_window_at(int mx, int my)
{
	int edges = 0;
	int idx = resize_hit(mx, my, &edges);

	if (idx < 0 || !close_hit(&wins[idx].info, mx, my))
		return -1;
	return idx;
}

static void clamp_geom(struct uwin *u, int *x, int *y)
{
	/* Match wm_clamp_window(): allow the window to hang off the left,
	 * right and bottom edges but keep the title bar reachable and below
	 * the system bar. */
	int minx = WM_DRAG_VISIBLE - (int)u->info.w;
	int maxx = (int)fbw - WM_DRAG_VISIBLE;
	int miny = WM_BAR_H;
	int maxy = (int)fbh - WM_BORDER_W - WM_TITLE_H;

	if (minx > maxx)
		minx = maxx = 0;
	if (miny > maxy)
		miny = maxy = WM_BAR_H;
	if (*x < minx)
		*x = minx;
	else if (*x > maxx)
		*x = maxx;
	if (*y < miny)
		*y = miny;
	else if (*y > maxy)
		*y = maxy;
}

static unsigned long rect_area(int x, int y, unsigned int w, unsigned int h)
{
	(void)x;
	(void)y;
	return (unsigned long)w * (unsigned long)h;
}

static unsigned long rect_union_area(int ax, int ay, unsigned int aw,
				     unsigned int ah, int bx, int by,
				     unsigned int bw, unsigned int bh)
{
	int x0 = ax < bx ? ax : bx;
	int y0 = ay < by ? ay : by;
	int ax1 = ax + (int)aw, ay1 = ay + (int)ah;
	int bx1 = bx + (int)bw, by1 = by + (int)bh;
	int x1 = ax1 > bx1 ? ax1 : bx1;
	int y1 = ay1 > by1 ? ay1 : by1;

	return (unsigned long)(x1 - x0) * (unsigned long)(y1 - y0);
}

static void rect_union_bounds(struct wm_rect *dst, int x, int y,
			      unsigned int w, unsigned int h)
{
	int x0 = dst->x < x ? dst->x : x;
	int y0 = dst->y < y ? dst->y : y;
	int x1 = dst->x + (int)dst->w > x + (int)w ?
		 dst->x + (int)dst->w : x + (int)w;
	int y1 = dst->y + (int)dst->h > y + (int)h ?
		 dst->y + (int)dst->h : y + (int)h;

	dst->x = x0;
	dst->y = y0;
	dst->w = (unsigned int)(x1 - x0);
	dst->h = (unsigned int)(y1 - y0);
}

/* Collect screen damage.  Duplicates/contained rects are dropped, touching
 * or overlapping rects merge when the bounding box does not cost extra
 * pixels, and when the list is full the pair with the smallest added area is
 * coalesced instead of folding everything into one giant rectangle. */
static void add_rect(struct wm_present_info *p, int x, int y,
		     unsigned int w, unsigned int h)
{
	unsigned int i, j;
	unsigned long area, best;
	int bi, bj, bnew, nx1, ny1;

	if (w == 0 || h == 0)
		return;
	if (p->count > WM_PRESENT_RECT_MAX)
		p->count = WM_PRESENT_RECT_MAX;
	nx1 = x + (int)w;
	ny1 = y + (int)h;
	for (i = 0; i < p->count; i++) {
		const struct wm_rect *r = &p->rect[i];

		if (x >= r->x && y >= r->y && nx1 <= r->x + (int)r->w &&
		    ny1 <= r->y + (int)r->h)
			return;
	}
	/* Drop existing rects wholly contained in the new one. */
	for (i = 0; i < p->count; ) {
		const struct wm_rect *r = &p->rect[i];

		if (r->x >= x && r->y >= y &&
		    r->x + (int)r->w <= nx1 &&
		    r->y + (int)r->h <= ny1) {
			for (j = i; j + 1 < p->count; j++)
				p->rect[j] = p->rect[j + 1];
			p->count--;
			continue;
		}
		i++;
	}
	area = rect_area(x, y, w, h);
	/* Free merge: the union bounding box is no larger than the two
	 * pieces, so the merge only removes duplicate copy work and a list
	 * slot. */
	for (i = 0; i < p->count; i++) {
		struct wm_rect *r = &p->rect[i];
		unsigned long a2 = rect_area(r->x, r->y, r->w, r->h);

		if (rect_union_area(x, y, w, h, r->x, r->y, r->w, r->h) <=
		    area + a2) {
			rect_union_bounds(r, x, y, w, h);
			return;
		}
	}
	if (p->count < WM_PRESENT_RECT_MAX) {
		p->rect[p->count].x = x;
		p->rect[p->count].y = y;
		p->rect[p->count].w = w;
		p->rect[p->count].h = h;
		p->count++;
		return;
	}
	/* List full: coalesce the pair (including the new rect) whose union
	 * adds the fewest pixels. */
	best = (unsigned long)~0ul;
	bi = bj = -1;
	bnew = 0;
	for (i = 0; i < p->count; i++) {
		const struct wm_rect *a = &p->rect[i];
		unsigned long ai = rect_area(a->x, a->y, a->w, a->h);

		for (j = i + 1; j < p->count; j++) {
			const struct wm_rect *b = &p->rect[j];
			unsigned long aj = rect_area(b->x, b->y, b->w, b->h);
			unsigned long ua = rect_union_area(a->x, a->y, a->w,
							   a->h, b->x, b->y,
							   b->w, b->h);
			unsigned long waste = ua > ai + aj ? ua - ai - aj : 0;

			if (waste < best) {
				best = waste;
				bi = (int)i;
				bj = (int)j;
				bnew = 0;
			}
		}
		{
			unsigned long ua = rect_union_area(a->x, a->y, a->w,
							   a->h, x, y, w, h);
			unsigned long waste = ua > ai + area ?
					      ua - ai - area : 0;

			if (waste < best) {
				best = waste;
				bi = (int)i;
				bj = -1;
				bnew = 1;
			}
		}
	}
	if (bnew) {
		rect_union_bounds(&p->rect[bi], x, y, w, h);
		return;
	}
	if (bi >= 0 && bj >= 0) {
		rect_union_bounds(&p->rect[bi], p->rect[bj].x,
				  p->rect[bj].y, p->rect[bj].w,
				  p->rect[bj].h);
		for (j = (unsigned int)bj; j + 1 < p->count; j++)
			p->rect[j] = p->rect[j + 1];
		p->count--;
		p->rect[p->count].x = x;
		p->rect[p->count].y = y;
		p->rect[p->count].w = w;
		p->rect[p->count].h = h;
		p->count++;
	}
}

/* Damage rectangle covering one window's close button, for a hover change. */
static void close_add_damage(struct wm_present_info *p, int idx)
{
	struct wm_window_info *w;

	if (idx < 0 || idx >= WM_MAX_WINDOWS)
		return;
	w = &wins[idx].info;
	if (!w->used || w->popover)
		return;
	add_rect(p, w->x + (int)w->w - WM_BORDER_W - WM_CLOSE_W -
		 WM_CLOSE_INSET, w->y + WM_BORDER_W, WM_CLOSE_W,
		 WM_TITLE_H);
}

/* Center the brightness bubble in the work area, clamped on small screens. */
static void osd_geom(void)
{
	int x, y;

	osd_w = OSD_W;
	osd_h = OSD_H;
	x = ((int)fbw - (int)osd_w) / 2;
	y = WM_BAR_H + ((int)fbh - WM_BAR_H - (int)osd_h) * 3 / 5;
	if (x < 0)
		x = 0;
	if (x + (int)osd_w > (int)fbw)
		x = (int)fbw - (int)osd_w;
	if (y < WM_BAR_H)
		y = WM_BAR_H;
	if (y + (int)osd_h > (int)fbh)
		y = (int)fbh - (int)osd_h;
	osd_x = x;
	osd_y = y;
}

/* A small sun: a filled circle plus four rays, all from 1-pixel fills. */
static void osd_sun(int cx, int cy)
{
	static const unsigned char half[11] = { 2, 4, 5, 6, 6, 6, 6, 6, 5, 4, 2 };
	int i;

	for (i = -5; i <= 5; i++)
		usurf_fill(&screen, cx - half[i + 5], cy + i,
			   half[i + 5] * 2 + 1, 1, 0xFFD250u);
	usurf_fill(&screen, cx - 1, cy - 9, 2, 3, 0xFFD250u);
	usurf_fill(&screen, cx - 1, cy + 7, 2, 3, 0xFFD250u);
	usurf_fill(&screen, cx - 9, cy - 1, 3, 2, 0xFFD250u);
	usurf_fill(&screen, cx + 7, cy - 1, 3, 2, 0xFFD250u);
}

static void osd_draw(void)
{
	char pct[8];
	unsigned int n = 0;
	unsigned int bar_x, bar_y, bar_w;
	int x, y, tw;

	osd_geom();
	x = osd_x;
	y = osd_y;
	usurf_fill(&screen, x, y, osd_w, osd_h, 0x26263Au);
	usurf_fill(&screen, x, y, osd_w, 1, 0x70709Au);
	usurf_fill(&screen, x, y + (int)osd_h - 1, osd_w, 1, 0x70709Au);
	usurf_fill(&screen, x, y + 1, 1, osd_h - 2, 0x70709Au);
	usurf_fill(&screen, x + (int)osd_w - 1, y + 1, 1, osd_h - 2,
		   0x70709Au);
	osd_sun(x + 22, y + (int)osd_h / 2);

	if (osd_level >= 100) {
		pct[n++] = '1';
		pct[n++] = '0';
		pct[n++] = '0';
	} else {
		if (osd_level >= 10)
			pct[n++] = (char)('0' + osd_level / 10);
		pct[n++] = (char)('0' + osd_level % 10);
	}
	pct[n++] = '%';
	pct[n] = '\0';

	usurf_text(&screen, x + 42, y + 9, "Brightness", 0xE8E8F6u,
		   x, y, osd_w, osd_h);
	tw = (int)usurf_text_width(&screen, pct);
	usurf_text(&screen, x + (int)osd_w - 14 - tw, y + 9, pct,
		   0xFFD250u, x, y, osd_w, osd_h);

	bar_x = (unsigned int)(x + 42);
	bar_y = (unsigned int)(y + 35);
	bar_w = osd_w - 42 - 14;
	usurf_fill(&screen, (int)bar_x, (int)bar_y, bar_w, 10, 0x44445Au);
	usurf_fill(&screen, (int)bar_x, (int)bar_y,
		   (bar_w * (unsigned int)osd_level + 50) / 100, 10,
		   0xFFD250u);
}

/* Put the brightness OSD and the start menu back on top after a render pass
 * that may have overwritten them. */
/* True when one of the presented rectangles reaches the dock.  The dock sits
 * above the windows, so it only has to be repainted when moved pixels touch
 * it; redrawing all fourteen scaled app icons on every drag step was most of
 * the drag cost on a slow machine. */
static int present_overlaps_dock(const struct wm_present_info *p)
{
	int i;

	if (!dock.visual.w || !dock.visual.h)
		return 0;
	for (i = 0; i < (int)p->count; i++) {
		const struct wm_rect *r = &p->rect[i];

		if (r->x < dock.visual.x + (int)dock.visual.w &&
		    r->x + (int)r->w > dock.visual.x &&
		    r->y < dock.visual.y + (int)dock.visual.h &&
		    r->y + (int)r->h > dock.visual.y)
			return 1;
	}
	return 0;
}

/* Repaint the overlays that sit above the windows. */
static void wm_overlays(struct wm_present_info *p, int may_cover_overlays)
{
	if (dock_dirty || (may_cover_overlays && present_overlaps_dock(p))) {
		dock_damage(p);
		dock_draw();
		dock_mark_drawn();
	}
	if (osd_show) {
		osd_draw();
		add_rect(p, osd_x, osd_y, osd_w, osd_h);
	}
	if (sm_open) {
		sm_draw();
		sm_add_present(p);
	}
	if (sw_active) {
		sw_draw();
		sw_add_present(p);
	}
	if (run_open) {
		run_draw();
		run_add_present(p);
	}
}

/* True when a screen rectangle contains pixels from an overlay rather than
 * the desktop/window stack.  The dock is always on top, and the brightness
 * OSD is drawn above the windows while it is visible; copying such a block
 * as if it were the window would drag the overlay along with it. */
static int shadow_overlay_covers(int x, int y, int w, int h)
{
	if (dock.visual.w && dock.visual.h &&
	    x < dock.visual.x + (int)dock.visual.w &&
	    x + w > dock.visual.x &&
	    y < dock.visual.y + (int)dock.visual.h &&
	    y + h > dock.visual.y)
		return 1;
	if (osd_visible &&
	    x < osd_x + (int)osd_w && x + w > osd_x &&
	    y < osd_y + (int)osd_h && y + h > osd_y)
		return 1;
	if (sw_visible &&
	    x < sw_x + (int)sw_w && x + w > sw_x &&
	    y < sw_y + (int)sw_h && y + h > sw_y)
		return 1;
	if (run_visible &&
	    x < run_x + (int)run_w && x + w > run_x &&
	    y < run_y + (int)run_h && y + h > run_y)
		return 1;
	return 0;
}

/* Clip a window rectangle to the visible screen. */
static int visible_clip(struct orect *out, int x, int y, int w, int h)
{
	int x0 = x, y0 = y, x1 = x + w, y1 = y + h;

	if (x0 < 0) x0 = 0;
	if (y0 < 0) y0 = 0;
	if (x1 > (int)fbw) x1 = (int)fbw;
	if (y1 > (int)fbh) y1 = (int)fbh;
	if (x1 <= x0 || y1 <= y0)
		return 0;
	out->x = x0;
	out->y = y0;
	out->w = (unsigned int)(x1 - x0);
	out->h = (unsigned int)(y1 - y0);
	return 1;
}

/* Collect the screen rectangles currently covered by floating overlays
 * (dock, brightness OSD, Alt+Tab strip, app runner).  Window pixels under
 * them are not present in the draw surface, so block copies must not use
 * them as a source. */
static int collect_overlays(struct orect *ov)
{
	int n = 0;

	if (dock.visual.w && dock.visual.h) {
		ov[n].x = dock.visual.x;
		ov[n].y = dock.visual.y;
		ov[n].w = dock.visual.w;
		ov[n].h = dock.visual.h;
		n++;
	}
	if (osd_visible) {
		ov[n].x = osd_x; ov[n].y = osd_y;
		ov[n].w = osd_w; ov[n].h = osd_h;
		n++;
	}
	if (sw_visible) {
		ov[n].x = sw_x; ov[n].y = sw_y;
		ov[n].w = sw_w; ov[n].h = sw_h;
		n++;
	}
	if (run_visible) {
		ov[n].x = run_x; ov[n].y = run_y;
		ov[n].w = run_w; ov[n].h = run_h;
		n++;
	}
	return n;
}

/* Subtract the floating overlays from one rectangle, leaving up to `max`
 * disjoint pieces.  Returns -1 on overflow. */
static int subtract_overlays(struct orect *out, unsigned int max,
			     const struct orect *r, const struct orect *ov,
			     int ncol)
{
	struct orect nxt[64];
	unsigned int n = 1, j, k;

	if (max < 1)
		return -1;
	out[0] = *r;
	for (j = 0; j < (unsigned int)ncol && n; j++) {
		unsigned int nn = 0;

		for (k = 0; k < n; k++) {
			if (nn + 4 > max || nn + 4 > 64)
				return -1;
			nn += rect_sub(&nxt[nn], &out[k], &ov[j]);
		}
		for (k = 0; k < nn; k++)
			out[k] = nxt[k];
		n = nn;
	}
	return (int)n;
}

/* Draw a rectangle while leaving visible overlay pixels untouched. */
static void draw_rect_overlays(struct orect *ov, int ncol,
			       int x, int y, unsigned int w, unsigned int h)
{
	struct orect r, pieces[64];
	int n, k;

	r.x = x; r.y = y; r.w = w; r.h = h;
	n = subtract_overlays(pieces, 64, &r, ov, ncol);
	if (n < 0) {
		draw_rect(x, y, w, h);
		return;
	}
	for (k = 0; k < n; k++)
		draw_rect(pieces[k].x, pieces[k].y, pieces[k].w, pieces[k].h);
}

/* Window drags clip their copies/repaints away from the whole dock visual
 * rectangle.  The dock panel has rounded corners where the dock itself has no
 * pixels, so after a drag step redraw the underlying scene in those corner
 * regions and re-blend just the dock's rounded border over it.  The eight
 * small rectangles avoid the first/last icon slivers (icons start 14 px in
 * and 7 px down). */
static void dock_repair_corners(void)
{
	int px = dock.panel_x, py = dock.panel_y;
	int pw = dock.panel_w, ph = dock.panel_h;
	struct orect r[8];
	int n = 0, k;

	if (pw < 32 || ph < 32)
		return;
	r[n].x = px; r[n].y = py;
	r[n].w = 16; r[n].h = 7; n++;
	r[n].x = px; r[n].y = py + 7;
	r[n].w = 14; r[n].h = 9; n++;
	r[n].x = px + pw - 16; r[n].y = py;
	r[n].w = 16; r[n].h = 7; n++;
	r[n].x = px + pw - 14; r[n].y = py + 7;
	r[n].w = 14; r[n].h = 9; n++;
	r[n].x = px; r[n].y = py + ph - 7;
	r[n].w = 16; r[n].h = 7; n++;
	r[n].x = px; r[n].y = py + ph - 16;
	r[n].w = 14; r[n].h = 9; n++;
	r[n].x = px + pw - 16; r[n].y = py + ph - 7;
	r[n].w = 16; r[n].h = 7; n++;
	r[n].x = px + pw - 14; r[n].y = py + ph - 16;
	r[n].w = 14; r[n].h = 9; n++;
	for (k = 0; k < n; k++)
		draw_rect(r[k].x, r[k].y, r[k].w, r[k].h);
	for (k = 0; k < n; k++) {
		usurf_fill_round_alpha_clip(&screen, px, py, pw, ph, 16,
					    0x46506Cu, 190,
					    r[k].x, r[k].y, r[k].w, r[k].h);
		usurf_fill_round_alpha_clip(&screen, px + 1, py + 1,
					    pw - 2, ph - 2, 15,
					    0x181C28u, 205,
					    r[k].x, r[k].y, r[k].w, r[k].h);
	}
}

/* A focused window is topmost, so the draw surface contains its pixels in
 * the old visible rectangle except where a floating overlay covers them.
 * Copy every safe part of the visible intersection with the engine block
 * copy and repaint only the parts that could not be copied (exposed desktop
 * strips and window areas whose old pixels were hidden by an overlay or were
 * off-screen).  Overlay pixels are neither overwritten nor dragged: copying
 * into the dock and repainting the whole dock panel on every drag step was
 * the main cost when a window moved under it. */
static void move_window_pixels(struct uwin *u, int ox, int oy, int nx, int ny)
{
	struct wm_present_info present;
	struct orect oldv, newv, ov[4], safe[16];
	struct orect raw_dst[32], raw_src[32], moved[64], srcs[64];
	struct orect pieces[64], nxt[64];
	unsigned int ns, raw_n = 0, nm = 0, np, k, j, ncols;
	int done[64];
	int w = (int)u->info.w, h = (int)u->info.h;
	int dx = nx - ox, dy = ny - oy;
	int old_vis = visible_clip(&oldv, ox, oy, w, h);
	int new_vis = visible_clip(&newv, nx, ny, w, h);
	int ncol = collect_overlays(ov);
	int overflow = 0;
	int touch_dock = 0;

	if (dock.panel_w && dock.panel_h &&
	    ((old_vis && oldv.x < dock.panel_x + dock.panel_w &&
	      oldv.x + (int)oldv.w > dock.panel_x &&
	      oldv.y < dock.panel_y + dock.panel_h &&
	      oldv.y + (int)oldv.h > dock.panel_y) ||
	     (new_vis && newv.x < dock.panel_x + dock.panel_w &&
	      newv.x + (int)newv.w > dock.panel_x &&
	      newv.y < dock.panel_y + dock.panel_h &&
	      newv.y + (int)newv.h > dock.panel_y)))
		touch_dock = 1;
	if (u_wm_begin() != 0)
		return;
	remap_window_contents();
	if (old_vis && new_vis) {
		int sn = subtract_overlays(safe, 16, &oldv, ov, ncol);

		if (sn < 0)
			overflow = 1;
		else
			ns = (unsigned int)sn;
		if (!overflow) {
			/* Compute the shifted source/destination pairs inside the new
			 * visible rectangle first. */
			for (k = 0; k < ns; k++) {
				struct orect d;
				int x0 = safe[k].x + dx;
				int y0 = safe[k].y + dy;
				int x1 = x0 + (int)safe[k].w;
				int y1 = y0 + (int)safe[k].h;

				if (x0 < newv.x) x0 = newv.x;
				if (y0 < newv.y) y0 = newv.y;
				if (x1 > newv.x + (int)newv.w)
					x1 = newv.x + (int)newv.w;
				if (y1 > newv.y + (int)newv.h)
					y1 = newv.y + (int)newv.h;
				if (x1 <= x0 || y1 <= y0)
					continue;
				if (raw_n >= 32) {
					overflow = 1;
					break;
				}
				raw_dst[raw_n].x = x0;
				raw_dst[raw_n].y = y0;
				raw_dst[raw_n].w = (unsigned int)(x1 - x0);
				raw_dst[raw_n].h = (unsigned int)(y1 - y0);
				raw_src[raw_n].x = x0 - dx;
				raw_src[raw_n].y = y0 - dy;
				raw_src[raw_n].w = raw_dst[raw_n].w;
				raw_src[raw_n].h = raw_dst[raw_n].h;
				raw_n++;
			}
			/* Keep destination pixels out of the floating overlays too;
			 * the overlay already holds the visible pixels there. */
			for (k = 0; k < raw_n && !overflow; k++) {
				struct orect parts[64];
				int pn = subtract_overlays(parts, 64,
							   &raw_dst[k], ov, ncol);

				if (pn < 0) {
					overflow = 1;
					break;
				}
				for (j = 0; j < (unsigned int)pn; j++) {
					if (nm >= 64) {
						overflow = 1;
						break;
					}
					moved[nm] = parts[j];
					srcs[nm].x = parts[j].x - dx;
					srcs[nm].y = parts[j].y - dy;
					srcs[nm].w = parts[j].w;
					srcs[nm].h = parts[j].h;
					done[nm] = 0;
					nm++;
				}
			}
			/* Piece copies can clobber another piece's source when the
			 * movement overlaps.  Pick a piece whose destination does
			 * not overlap any unprocessed piece's source, so every
			 * source is read before it is overwritten. */
			for (j = 0; j < nm && !overflow; j++) {
				unsigned int pick = 64, a, b;
				int blocked;

				for (a = 0; a < nm; a++) {
					if (done[a])
						continue;
					blocked = 0;
					for (b = 0; b < nm; b++) {
						const struct orect *ad = &moved[a];
						const struct orect *bs = &srcs[b];

						if (b == a || done[b])
							continue;
						if (ad->x < bs->x + (int)bs->w &&
						    ad->x + (int)ad->w > bs->x &&
						    ad->y < bs->y + (int)bs->h &&
						    ad->y + (int)ad->h > bs->y) {
							blocked = 1;
							break;
						}
					}
					if (!blocked) {
						pick = a;
						break;
					}
				}
				if (pick == 64) {
					overflow = 1;
					break;
				}
				done[pick] = 1;
				usurf_copy(&screen, moved[pick].x, moved[pick].y,
					   srcs[pick].x, srcs[pick].y,
					   moved[pick].w, moved[pick].h);
			}
			np = rect_sub(pieces, &oldv, &newv);
			for (k = 0; k < np; k++)
				draw_rect_overlays(ov, ncol, pieces[k].x,
						    pieces[k].y, pieces[k].w,
						    pieces[k].h);
			pieces[0] = newv;
			np = 1;
			for (j = 0; j < nm && np; j++) {
				ncols = 0;
				for (k = 0; k < np; k++) {
					if (ncols + 4 > 64) {
						overflow = 1;
						break;
					}
					ncols += rect_sub(&nxt[ncols],
							  &pieces[k], &moved[j]);
				}
				if (overflow)
					break;
				for (k = 0; k < ncols; k++)
					pieces[k] = nxt[k];
				np = ncols;
			}
		}
		if (overflow) {
			draw_rect_overlays(ov, ncol, oldv.x, oldv.y,
					    oldv.w, oldv.h);
			draw_rect_overlays(ov, ncol, newv.x, newv.y,
					    newv.w, newv.h);
		} else {
			for (k = 0; k < np; k++)
				draw_rect_overlays(ov, ncol, pieces[k].x,
						    pieces[k].y, pieces[k].w,
						    pieces[k].h);
		}
	} else {
		if (old_vis)
			draw_rect_overlays(ov, ncol, oldv.x, oldv.y,
					    oldv.w, oldv.h);
		if (new_vis)
			draw_rect_overlays(ov, ncol, newv.x, newv.y,
					    newv.w, newv.h);
	}
	if (touch_dock)
		dock_repair_corners();
	present.count = 0;
	present.immediate = 1;
	/* Present the union of the old and new rectangles as one rect.  The
	 * window content moves with the block copy, so the overlap changes on
	 * screen too; O\N plus N is exactly O|N.  One rect also cannot be cut
	 * off by the kernel's four-entry present list. */
	{
		int ux0 = ox < nx ? ox : nx;
		int uy0 = oy < ny ? oy : ny;
		int ux1 = (ox > nx ? ox : nx) + w;
		int uy1 = (oy > ny ? oy : ny) + h;

		add_rect(&present, ux0, uy0, (unsigned int)(ux1 - ux0),
			 (unsigned int)(uy1 - uy0));
	}
	wm_overlays(&present, 0);
	u_wm_present(&present);
}

static int iabs(int v)
{
	return v < 0 ? -v : v;
}

/* Repaint the old and new rectangles of a geometry change. */
static void redraw_geom(struct uwin *u, int ox, int oy,
			unsigned int ow, unsigned int oh)
{
	struct wm_present_info present;
	unsigned int i;

	present.count = 0;
	present.immediate = 1;
	add_rect(&present, ox, oy, ow, oh);
	add_rect(&present, u->info.x, u->info.y, u->info.w, u->info.h);
	if (u_wm_begin() == 0) {
		remap_window_contents();
		for (i = 0; i < present.count; i++)
			draw_rect(present.rect[i].x, present.rect[i].y,
				  present.rect[i].w, present.rect[i].h);
		wm_overlays(&present, 1);
		u_wm_present(&present);
	}
}

/* Resize (when needed), move and remap a window in one step. */
static int set_window_geometry(struct uwin *u, unsigned int idx,
			       int nx, int ny, unsigned int nw, unsigned int nh)
{
	struct wm_window_info ni;
	int ox = u->info.x, oy = u->info.y;
	unsigned int ow = u->info.w, oh = u->info.h;

	if ((int)nw != (int)ow || (int)nh != (int)oh) {
		if (u_wm_resize(idx, nw - 2 * WM_BORDER_W,
				nh - WM_TITLE_H - 2 * WM_BORDER_W,
				nx - ox, ny - oy) != 0)
			return -1;
	}
	if (nx != ox || ny != oy)
		u_wm_set_geom(idx, nx, ny);
	u->mapped = 0;
	if (u_wm_info(idx, &ni) == 1)
		u->info = ni;
	if (u_wm_map(idx, &u->map) == 0)
		u->mapped = 1;
	redraw_geom(u, ox, oy, ow, oh);
	return 0;
}

static int restore_window(struct uwin *u, unsigned int idx)
{
	if (u->state == WIN_NORMAL)
		return 0;
	if (set_window_geometry(u, idx, u->restore_x, u->restore_y,
				u->restore_w, u->restore_h) != 0)
		return -1;
	u->state = WIN_NORMAL;
	return 0;
}

/* Maximize or snap a window to a half of the work area below the system
 * bar.  The restore geometry is recorded only when the window leaves the
 * normal state, so maximize -> snap -> restore returns to the original. */
static int place_window(struct uwin *u, unsigned int idx, int state)
{
	unsigned int half = fbw / 2;
	unsigned int h = fbh - WM_BAR_H;
	int x = 0;
	unsigned int w = fbw;

	if (state == u->state)
		return 0;
	if (state == WIN_SNAP_LEFT) {
		w = half;
	} else if (state == WIN_SNAP_RIGHT) {
		x = (int)half;
		w = fbw - half;
	}
	if (u->state == WIN_NORMAL) {
		u->restore_x = u->info.x;
		u->restore_y = u->info.y;
		u->restore_w = u->info.w;
		u->restore_h = u->info.h;
	}
	if (set_window_geometry(u, idx, x, WM_BAR_H, w, h) != 0)
		return -1;
	u->state = state;
	return 0;
}

/* Double-click title bar: fill the work area below the system bar, or go back
 * to the geometry the window had before it was maximized.  A snapped window
 * maximizes (keeping its pre-snap restore geometry). */
static int toggle_maximize(struct uwin *u, unsigned int idx)
{
	if (u->info.flags & WIN_F_DIALOG)
		return 0;
	if (u->state == WIN_MAXIMIZED)
		return restore_window(u, idx);
	return place_window(u, idx, WIN_MAXIMIZED);
}

/* One axis of edge resistance.  lo/len is the window's span on that axis
 * before the move, *pos the proposed start.  dir < 0: the window's start side
 * (left/top) resists edge e while moving towards lower coordinates; dir > 0:
 * its end side (right/bottom) while moving higher.  Within WM_RESIST pixels
 * of overshoot the window stays on the edge; *best keeps the nearest edge. */
static void resist_edge(int lo, int len, int *pos, int e, int dir, int *best)
{
	int over;

	if (dir < 0 && *pos < lo && lo >= e && *pos < e) {
		over = e - *pos;
		if (over <= WM_RESIST && over < *best) {
			*best = over;
			*pos = e;
		}
	} else if (dir > 0 && *pos > lo && lo + len <= e && *pos + len > e) {
		over = *pos + len - e;
		if (over <= WM_RESIST && over < *best) {
			*best = over;
			*pos = e - len;
		}
	}
}

/* Span overlap test: edges of another window only resist when the two
 * windows share some extent on the other axis (they would actually touch). */
static int spans_overlap(int a, int alen, int b, int blen)
{
	return a < b + blen && b < a + alen;
}

/* Apply edge resistance to a drag from (u->info.x, u->info.y) to (*nx, *ny):
 * screen edges and the facing edges of every other window.  The proposed
 * position is still pure pointer arithmetic, so once the overshoot passes
 * WM_RESIST the window jumps to follow the pointer again. */
static void resist_geom(struct uwin *u, int idx, int *nx, int *ny)
{
	int ox = u->info.x, oy = u->info.y;
	int w = (int)u->info.w, h = (int)u->info.h;
	int px = *nx, py = *ny;
	int bestx = WM_RESIST + 1, besty = WM_RESIST + 1;
	int i;

	resist_edge(ox, w, &px, 0, -1, &bestx);
	resist_edge(ox, w, &px, (int)fbw, 1, &bestx);
	resist_edge(oy, h, &py, (int)fbh, 1, &besty);
	for (i = 0; i < WM_MAX_WINDOWS; i++) {
		struct wm_window_info *o = &wins[i].info;
		int t;

		if (i == idx || !o->used)
			continue;
		if (spans_overlap(oy, h, o->y, (int)o->h)) {
			/* our left side against its right, our right
			 * side against its left */
			t = *nx;
			resist_edge(ox, w, &t, o->x + (int)o->w, -1, &bestx);
			resist_edge(ox, w, &t, o->x, 1, &bestx);
			if (t != *nx)
				px = t;
		}
		if (spans_overlap(ox, w, o->x, (int)o->w)) {
			t = *ny;
			resist_edge(oy, h, &t, o->y + (int)o->h, -1, &besty);
			resist_edge(oy, h, &t, o->y, 1, &besty);
			if (t != *ny)
				py = t;
		}
	}
	*nx = px;
	*ny = py;
}

/* The top-bar date/time text is also a button: it opens the Date & Time
 * editor.  The rectangle is recorded by draw_bar(). */
/* The whole right status cluster is one button: the clock, temperature,
 * network and power items plus the gaps between them.  Only the rectangle
 * draw_bar() recorded is clickable, so the empty bar between the start
 * button and the cluster does nothing. */
static int bar_status_hit(unsigned int mx, unsigned int my)
{
	return bar_status_w && bar_status_x >= 0 &&
	       (int)my >= BAR_BTN_Y && (int)my < BAR_BTN_Y + BAR_BTN_H &&
	       (int)mx >= bar_status_x &&
	       (int)mx < bar_status_x + (int)bar_status_w;
}

static void sm_layout_get(struct sm_layout *l)
{
	int avail = (int)fbh - WM_BAR_H - 8;
	int row = SM_ROW_H;
	int total = SM_TOP + SM_SECT_H + SM_NAPP * row + SM_BOTTOM;

	/* Shrink the rows to the work area, so a 540-600 px panel still fits
	 * the whole list.  The low bound is the smallest legible row. */
	while (row > SM_MIN_ROW && total > avail) {
		row--;
		total = SM_TOP + SM_SECT_H + SM_NAPP * row + SM_BOTTOM;
	}
	l->x = 4;
	l->y = WM_BAR_H + 2;
	l->w = SM_W;
	l->h = total;
	l->row_h = row;
	l->sect_y = l->y + SM_TOP;
	l->row_x = l->x + SM_PAD;
	l->row_w = l->w - 2 * SM_PAD;
	l->list_y = l->sect_y + SM_SECT_H;
}

static void sm_tile(int x, int y, int size, unsigned int rgb, char letter)
{
	char s[2];
	int tw, tx, ty;

	if (size < 12)
		size = 12;
	s[0] = letter;
	s[1] = '\0';
	sm_fill_round(x, y, size, size, 4, rgb);
	tw = (int)usurf_text_width(&screen, s);
	tx = x + (size - tw) / 2;
	ty = y + (size - 16) / 2;
	usurf_text(&screen, tx, ty, s, COL_WHITE,
		   x, y, (unsigned int)size, (unsigned int)size);
}

/* ---- Alt+Tab switcher -------------------------------------------------
 * The kernel consumes the chord and reports it plus the Alt held state in
 * wm_status; the WM keeps the MRU order and the selection, draws a
 * horizontal icon strip with the selected app's name below it, and focuses
 * the selection when Alt is released.  The overlay itself is display
 * only. */
static unsigned int sw_cell;
static unsigned int sw_icon;

/* Alt+Tab lists application windows; dialogs travel with their parent
 * (focusing a parent with a modal dialog focuses the dialog). */
static int sw_slot_usable(unsigned int idx)
{
	return idx < WM_MAX_WINDOWS && wins[idx].info.used &&
	       !wins[idx].info.popover &&
	       !(wins[idx].info.flags & WIN_F_DIALOG);
}

static void sw_mru_remove(unsigned int idx)
{
	unsigned int i, j;

	for (i = 0; i < sw_mru_count; i++) {
		if (sw_mru[i] != idx)
			continue;
		for (j = i; j + 1 < sw_mru_count; j++)
			sw_mru[j] = sw_mru[j + 1];
		sw_mru_count--;
		return;
	}
}

static void sw_mru_touch(unsigned int idx)
{
	unsigned int i;

	sw_mru_remove(idx);
	for (i = sw_mru_count < WM_MAX_WINDOWS ? sw_mru_count :
	     WM_MAX_WINDOWS - 1; i > 0; i--)
		sw_mru[i] = sw_mru[i - 1];
	sw_mru[0] = idx;
	if (sw_mru_count < WM_MAX_WINDOWS)
		sw_mru_count++;
}

/* Track focus transitions from the window info the WM refreshes every
 * frame.  The focused normal window goes to the front of the MRU; closed
 * entries are dropped. */
static void sw_track_focus(void)
{
	int f = -1;
	unsigned int i;

	for (i = 0; i < WM_MAX_WINDOWS; i++)
		if (wins[i].info.used && wins[i].info.focused &&
		    !wins[i].info.popover) {
			f = (int)i;
			break;
		}
	/* A focused dialog counts as its top-level window. */
	for (i = 0; f >= 0 && i < WM_MAX_WINDOWS && !win_is_root((unsigned int)f);
	     i++)
		f = wins[f].info.parent;
	if (f != sw_last_focus) {
		sw_last_focus = f;
		if (f >= 0)
			sw_mru_touch((unsigned int)f);
	}
	for (i = 0; i < sw_mru_count; ) {
		if (sw_slot_usable(sw_mru[i]))
			i++;
		else
			sw_mru_remove(sw_mru[i]);
	}
}

/* Build the switcher list in MRU order, then append any normal window the
 * MRU does not know yet. */
static void sw_build(void)
{
	unsigned int i, j, n = 0;

	for (i = 0; i < sw_mru_count && n < WM_MAX_WINDOWS; i++)
		if (sw_slot_usable(sw_mru[i]))
			sw_slots[n++] = sw_mru[i];
	for (i = 0; i < WM_MAX_WINDOWS && n < WM_MAX_WINDOWS; i++) {
		int seen = 0;

		if (!sw_slot_usable(i))
			continue;
		for (j = 0; j < n; j++)
			if (sw_slots[j] == i) {
				seen = 1;
				break;
			}
		if (!seen)
			sw_slots[n++] = i;
	}
	sw_count = n;
}

/* One chord step.  The first step opens the session with the focused window
 * as entry 0, so the selection moves to the previously used window. */
static void sw_step(int dir)
{
	if (run_open)
		return;
	if (!sw_active) {
		sw_build();
		if (sw_count < 2)
			return;
		sw_active = 1;
		sw_sel = 0;
		sm_close();
		full_redraw = 1;
	} else {
		sw_build();
		if (sw_count < 2) {
			sw_active = 0;
			sw_count = 0;
			full_redraw = 1;
			return;
		}
	}
	if (dir > 0)
		sw_sel = (sw_sel + 1) % sw_count;
	else
		sw_sel = (sw_sel + sw_count - 1) % sw_count;
}

/* Alt released: focus the selection.  A missing/closed entry is ignored. */
static void sw_commit(void)
{
	unsigned int idx;

	if (!sw_active)
		return;
	sw_active = 0;
	if (sw_sel < sw_count) {
		idx = sw_slots[sw_sel];
		if (sw_slot_usable(idx))
			u_wm_focus(idx);
	}
	sw_count = 0;
	sw_sel = 0;
	full_redraw = 1;
}

/* ---- Win/Super app runner -------------------------------------------- */

static char run_lower(char c)
{
	return c >= 'A' && c <= 'Z' ? (char)(c - 'A' + 'a') : c;
}

/* Case-insensitive prefix/substring tests for the app-name and command
 * matches.  The query length is known, so these avoid needing a lowered
 * copy of every string. */
static int run_prefix(const char *s, const char *q, unsigned int n)
{
	unsigned int i;

	for (i = 0; i < n; i++) {
		if (!s[i] || run_lower(s[i]) != run_lower(q[i]))
			return 0;
	}
	return 1;
}

static int run_contains(const char *s, const char *q, unsigned int n)
{
	unsigned int i;

	if (!n)
		return 1;
	for (; *s; s++) {
		for (i = 0; i < n; i++)
			if (!s[i] || run_lower(s[i]) != run_lower(q[i]))
				break;
		if (i == n)
			return 1;
	}
	return 0;
}

static const char *run_basename(const char *path)
{
	const char *base = path;

	while (*path) {
		if (*path == '/')
			base = path + 1;
		path++;
	}
	return base;
}

/* Lower is a better match: app label, command name, window title, then the
 * same three as substrings. */
static int run_score(const struct sm_app *a, const char *q, unsigned int n)
{
	const char *cmd = run_basename(a->path);

	if (!n)
		return 0;
	if (run_prefix(a->label, q, n))
		return 0;
	if (a->path[0] && run_prefix(cmd, q, n))
		return 1;
	if (a->win_title && run_prefix(a->win_title, q, n))
		return 2;
	if (run_contains(a->label, q, n))
		return 3;
	if (a->path[0] && run_contains(cmd, q, n))
		return 4;
	if (a->win_title && run_contains(a->win_title, q, n))
		return 5;
	return -1;
}

/* Rank the apps into run_matches.  Insertion sort keeps equal scores in
 * start-menu order, and the list is small enough to rebuild per keystroke. */
static void run_recompute(void)
{
	int i, n = 0;

	for (i = 0; i < SM_NAPP && i < RUN_MAX_APPS; i++) {
		int score = run_score(&sm_apps[i], run_query, run_len);
		int pos;

		if (score < 0)
			continue;
		pos = n;
		while (pos > 0 && score < run_scores[pos - 1]) {
			run_matches[pos] = run_matches[pos - 1];
			run_scores[pos] = run_scores[pos - 1];
			pos--;
		}
		run_matches[pos] = i;
		run_scores[pos] = score;
		n++;
	}
	run_nmatch = n;
	run_sel = 0;
	run_top = 0;
}

static int run_rows_max(void)
{
	int avail = (int)fbh - WM_BAR_H - 40;
	int rows = (avail - 2 * RUN_PAD - RUN_FIELD_H - 8 - RUN_HINT_H) /
		   RUN_ROW_H;

	if (rows > RUN_ROWS_MAX)
		rows = RUN_ROWS_MAX;
	if (rows < 1)
		rows = 1;
	return rows;
}

static void run_geom(void)
{
	int rows = run_nmatch < run_rows_max() ? run_nmatch : run_rows_max();

	if (rows < 1)
		rows = 1;
	run_w = RUN_W;
	if ((int)run_w > (int)fbw - 48)
		run_w = fbw - 48;
	run_h = 2 * RUN_PAD + RUN_FIELD_H + 8 +
		(unsigned int)rows * RUN_ROW_H + RUN_HINT_H;
	run_x = ((int)fbw - (int)run_w) / 2;
	run_y = WM_BAR_H + ((int)fbh - WM_BAR_H - (int)run_h) / 2;
	if (run_x < 8)
		run_x = 8;
	if (run_x + (int)run_w > (int)fbw - 8)
		run_x = (int)fbw - 8 - (int)run_w;
	if (run_y < WM_BAR_H + 8)
		run_y = WM_BAR_H + 8;
	if (run_y + (int)run_h > (int)fbh - 8)
		run_y = (int)fbh - 8 - (int)run_h;
}

static void run_sel_visible(void)
{
	int rows = run_rows_max();
	int max_top = run_nmatch - rows;

	if (run_sel < run_top)
		run_top = run_sel;
	if (run_sel >= run_top + rows)
		run_top = run_sel - rows + 1;
	if (run_top < 0)
		run_top = 0;
	if (max_top < 0)
		max_top = 0;
	if (run_top > max_top)
		run_top = max_top;
}

static void run_move(int delta)
{
	if (!run_nmatch)
		return;
	run_sel += delta;
	if (run_sel < 0)
		run_sel = 0;
	if (run_sel >= run_nmatch)
		run_sel = run_nmatch - 1;
	run_sel_visible();
}

/* The selected label's suffix after the typed prefix, for the inline ghost
 * completion.  NULL when the query is empty or the match came from another
 * field. */
static const char *run_completion(void)
{
	const struct sm_app *a;
	unsigned int i;

	if (!run_nmatch || !run_len || run_sel < 0 || run_sel >= run_nmatch)
		return (void *)0;
	a = &sm_apps[run_matches[run_sel]];
	for (i = 0; i < run_len; i++)
		if (!a->label[i] ||
		    run_lower(a->label[i]) != run_lower(run_query[i]))
			return (void *)0;
	return a->label;
}

static void run_complete(void)
{
	const char *completion = run_completion();
	unsigned int i;

	if (!completion)
		return;
	for (i = 0; completion[i] && i + 1 < RUN_QUERY_MAX; i++)
		run_query[i] = completion[i];
	run_query[i] = '\0';
	run_len = run_caret = i;
	run_recompute();
}

static void run_insert(char c)
{
	unsigned int i;

	if (run_len + 1 >= RUN_QUERY_MAX)
		return;
	for (i = run_len; i > run_caret; i--)
		run_query[i] = run_query[i - 1];
	run_query[run_caret] = c;
	run_len++;
	run_caret++;
	run_query[run_len] = '\0';
	run_recompute();
}

static void run_erase_before(void)
{
	unsigned int i;

	if (!run_caret)
		return;
	for (i = run_caret - 1; i + 1 <= run_len; i++)
		run_query[i] = run_query[i + 1];
	run_len--;
	run_caret--;
	run_query[run_len] = '\0';
	run_recompute();
}

static void run_erase_at(void)
{
	unsigned int i;

	if (run_caret >= run_len)
		return;
	for (i = run_caret; i + 1 <= run_len; i++)
		run_query[i] = run_query[i + 1];
	run_len--;
	run_query[run_len] = '\0';
	run_recompute();
}

static void run_open_ui(void)
{
	run_open = 1;
	run_prev_valid = 0;
	run_query[0] = '\0';
	run_len = 0;
	run_caret = 0;
	run_sel = 0;
	run_top = 0;
	run_recompute();
	sw_active = 0;
	sw_count = 0;
	sm_close();
	full_redraw = 1;
}

static void run_close_ui(void)
{
	if (!run_open)
		return;
	run_open = 0;
	run_nmatch = 0;
	run_len = 0;
	run_caret = 0;
	run_query[0] = '\0';
	run_prev_valid = 0;
	full_redraw = 1;
}

static void run_launch(void)
{
	int idx;

	if (run_sel < 0 || run_sel >= run_nmatch) {
		run_close_ui();
		return;
	}
	idx = run_matches[run_sel];
	run_close_ui();
	if (idx >= 0 && idx < SM_NAPP)
		sm_launch(idx);
}

static void run_key(unsigned int key)
{
	if (!run_open)
		return;
	if (key == 0x1B) {
		run_close_ui();
		return;
	}
	if (key == '\n' || key == '\r') {
		run_launch();
		return;
	}
	if (key == '\t') {
		run_complete();
		return;
	}
	if (key == WM_RUNNER_KEY_UP) {
		run_move(-1);
		return;
	}
	if (key == WM_RUNNER_KEY_DOWN) {
		run_move(1);
		return;
	}
	if (key == WM_RUNNER_KEY_PAGE_UP) {
		run_move(-run_rows_max());
		return;
	}
	if (key == WM_RUNNER_KEY_PAGE_DOWN) {
		run_move(run_rows_max());
		return;
	}
	if (key == WM_RUNNER_KEY_LEFT) {
		if (run_caret)
			run_caret--;
		return;
	}
	if (key == WM_RUNNER_KEY_RIGHT) {
		if (run_caret < run_len)
			run_caret++;
		return;
	}
	if (key == WM_RUNNER_KEY_HOME) {
		run_caret = 0;
		return;
	}
	if (key == WM_RUNNER_KEY_END) {
		run_caret = run_len;
		return;
	}
	if (key == 0x08) {
		run_erase_before();
		return;
	}
	if (key == WM_RUNNER_KEY_DELETE) {
		run_erase_at();
		return;
	}
	if (key >= 32 && key < 127) {
		run_insert((char)key);
		return;
	}
}

static void run_draw(void)
{
	const struct sm_app *a;
	const char *completion;
	char saved;
	unsigned int i, qw;
	int fx, fy, fw, ry, rows, shown, hint_y;

	if (!run_open)
		return;
	run_geom();
	usurf_fill_round_alpha(&screen, run_x, run_y, (int)run_w, (int)run_h,
			       10, 0x141824u, 242);

	fx = run_x + RUN_PAD;
	fy = run_y + RUN_PAD;
	fw = (int)run_w - 2 * RUN_PAD;
	sm_fill_round(fx, fy, fw, RUN_FIELD_H, 7, 0x0B0D14u);

	/* The query text, a dim placeholder, and the caret at the edit point.
	 * Temporarily terminating at the caret gives the measured prefix. */
	if (run_len)
		usurf_text(&screen, fx + 10, fy + (RUN_FIELD_H - 16) / 2,
			   run_query, SM_TEXT, fx, fy, (unsigned int)fw,
			   RUN_FIELD_H);
	else
		usurf_text(&screen, fx + 10, fy + (RUN_FIELD_H - 16) / 2,
			   "Search apps", SM_TEXT_DIM, fx, fy,
			   (unsigned int)fw, RUN_FIELD_H);
	saved = run_query[run_caret];
	run_query[run_caret] = '\0';
	qw = usurf_text_width(&screen, run_query);
	run_query[run_caret] = saved;
	usurf_fill(&screen, fx + 10 + (int)qw, fy + 9, 1, 16, 0xE8EAF6u);

	completion = run_completion();
	if (completion && run_caret == run_len)
		usurf_text(&screen, fx + 10 + (int)qw + 1,
			   fy + (RUN_FIELD_H - 16) / 2,
			   completion + run_len, SM_TEXT_DIM, fx, fy,
			   (unsigned int)fw, RUN_FIELD_H);

	rows = run_rows_max();
	ry = fy + RUN_FIELD_H + 8;
	shown = run_nmatch - run_top;
	if (shown > rows)
		shown = rows;
	if (!run_nmatch) {
		usurf_text(&screen, fx + 10, ry + 5, "No matching apps",
			   SM_TEXT_DIM, fx, ry, (unsigned int)fw,
			   RUN_ROW_H);
		shown = 0;
	}
	for (i = 0; i < (unsigned int)shown; i++) {
		int mi = run_top + (int)i;
		int row_y = ry + (int)i * RUN_ROW_H;
		const char *cmd;
		int tx = fx + 34;
		int tw;

		a = &sm_apps[run_matches[mi]];
		if (mi == run_sel)
			sm_fill_round(fx, row_y, fw, RUN_ROW_H - 2, 6,
				      0x365CA6);
		if (!usurf_app_icon(&screen, fx + 6,
				    row_y + (RUN_ROW_H - RUN_ICON) / 2,
				    RUN_ICON, (enum app_icon)a->icon))
			sm_tile(fx + 6, row_y + (RUN_ROW_H - RUN_ICON) / 2,
				RUN_ICON, a->tile, a->letter);
		usurf_text(&screen, tx, row_y + (RUN_ROW_H - 16) / 2,
			   a->label, mi == run_sel ? COL_WHITE : SM_TEXT,
			   fx, row_y, (unsigned int)fw, RUN_ROW_H);
		cmd = run_basename(a->path);
		if (a->path[0] && cmd[0]) {
			tw = (int)usurf_text_width(&screen, cmd);
			if (tx + tw + 10 < fx + fw)
				usurf_text(&screen, fx + fw - 10 - tw,
					   row_y + (RUN_ROW_H - 16) / 2,
					   cmd, SM_TEXT_DIM, fx, row_y,
					   (unsigned int)fw, RUN_ROW_H);
		}
	}

	hint_y = run_y + (int)run_h - RUN_PAD - RUN_HINT_H + 2;
	usurf_text(&screen, fx + 2, hint_y,
		   "Tab complete  Up/Down select  Enter run  Esc close",
		   SM_TEXT_DIM, run_x, run_y, run_w, run_h);

	run_prev_x = run_x;
	run_prev_y = run_y;
	run_prev_w = run_w;
	run_prev_h = run_h;
	run_prev_valid = 1;
}

static void run_add_present(struct wm_present_info *p)
{
	if (!run_open)
		return;
	run_geom();
	add_rect(p, run_x, run_y, run_w, run_h);
}

/* Consume the kernel's WM input ring: Alt+Tab chords, runner keys, and the
 * runner grab transition.  Returns a bitmask of overlays that need a
 * repaint (WM_INPUT_SW / WM_INPUT_RUN). */
#define WM_INPUT_SW  1
#define WM_INPUT_RUN 2
static int wm_input_process(struct wm_status *st)
{
	int changed = 0;
	unsigned int n;

	if (!sw_chord_seen_valid) {
		sw_chord_seen = st->chord_head;
		sw_chord_seen_valid = 1;
	}
	/* The Win key already toggled the kernel grab, so open the runner
	 * before applying keys typed in the same interval. */
	if (st->runner_active && !run_open) {
		run_open_ui();
		changed |= WM_INPUT_RUN;
	}
	while (sw_chord_seen != st->chord_head) {
		unsigned int event =
			st->chord_keys[sw_chord_seen % WM_CHORD_QUEUE];

		sw_chord_seen++;
		if (event & WM_CHORD_KEY) {
			if (run_open)
				run_key(event & 0xFFFFu);
			changed |= WM_INPUT_RUN;
		} else if (event == WM_CHORD_NEXT) {
			sw_step(1);
			changed |= WM_INPUT_SW;
		} else if (event == WM_CHORD_PREV) {
			sw_step(-1);
			changed |= WM_INPUT_SW;
		}
	}
	/* A runner launch or Esc/Enter already ended the local session; the
	 * kernel has released the grab for Enter/Esc and for a second Win. */
	if (!st->runner_active && run_open) {
		run_close_ui();
		changed |= WM_INPUT_RUN;
	}
	if (sw_active) {
		if (!st->alt_down) {
			sw_commit();
			changed |= WM_INPUT_SW;
		} else {
			/* A window may have closed while the session is open. */
			unsigned int keep = sw_sel < sw_count ?
					    sw_slots[sw_sel] : WM_MAX_WINDOWS;
			unsigned int i, sel = 0;

			n = 0;
			for (i = 0; i < sw_count; i++)
				if (sw_slot_usable(sw_slots[i])) {
					if (sw_slots[i] == keep)
						sel = n;
					sw_slots[n++] = sw_slots[i];
				}
			if (n != sw_count) {
				sw_count = n;
				sw_sel = sel;
				changed |= WM_INPUT_SW;
			}
			if (sw_count < 2) {
				sw_active = 0;
				sw_count = 0;
				full_redraw = 1;
			}
		}
	}
	return changed;
}

static const struct sm_app *sw_app_for_title(const char *title)
{
	int i;

	for (i = 0; i < SM_NAPP; i++) {
		const char *t = sm_apps[i].win_title;
		const char *a = title;

		if (!t)
			continue;
		while (*a && *a == *t) {
			a++;
			t++;
		}
		if (*a == *t)
			return &sm_apps[i];
	}
	return (void *)0;
}

static void sw_geom(void)
{
	unsigned int n = sw_count;

	if (!n)
		n = 1;
	sw_cell = SW_CELL_W;
	if ((int)(n * sw_cell + 2 * SW_PAD) > (int)fbw - 16 &&
	    (int)fbw > (int)(2 * SW_PAD + 16 + n * 34))
		sw_cell = (fbw - 16 - 2 * SW_PAD) / n;
	sw_icon = sw_cell > 20 ? sw_cell - 20 : 16;
	if (sw_icon > SW_ICON_MAX)
		sw_icon = SW_ICON_MAX;
	sw_w = n * sw_cell + 2 * SW_PAD;
	sw_h = SW_PAD + sw_icon + 10 + SW_LABEL_H + SW_PAD;
	sw_x = ((int)fbw - (int)sw_w) / 2;
	if (sw_x < 8)
		sw_x = 8;
	sw_y = WM_BAR_H + ((int)fbh - WM_BAR_H - (int)sw_h) / 2;
	if (sw_y < WM_BAR_H + 8)
		sw_y = WM_BAR_H + 8;
	if (sw_y + (int)sw_h > (int)fbh - 8)
		sw_y = (int)fbh - 8 - (int)sw_h;
}

static void sw_draw(void)
{
	const char *label;
	unsigned int i;
	int ty, tx, tw;

	if (!sw_active || !sw_count)
		return;
	sw_geom();
	usurf_fill_round_alpha(&screen, sw_x, sw_y, (int)sw_w, (int)sw_h, 10,
			       0x141824u, 242);

	for (i = 0; i < sw_count; i++) {
		const struct wm_window_info *w = &wins[sw_slots[i]].info;
		const struct sm_app *a = sw_app_for_title(w->title);
		int cell_x = sw_x + SW_PAD + (int)i * (int)sw_cell;
		int ix = cell_x + ((int)sw_cell - (int)sw_icon) / 2;
		int iy = sw_y + SW_PAD;

		if (i == sw_sel)
			usurf_fill_round_alpha(&screen, cell_x + 3, iy - 5,
					       (int)sw_cell - 6,
					       (int)sw_icon + 10, 8,
					       0x3C69B4u, 230);
		if (a) {
			if (!usurf_app_icon(&screen, ix, iy, (int)sw_icon,
					    (enum app_icon)a->icon))
				sm_tile(ix, iy, (int)sw_icon, a->tile,
					a->letter);
		} else {
			char letter = '?';

			if (w->title[0]) {
				letter = w->title[0];
				if (letter >= 'a' && letter <= 'z')
					letter = (char)(letter - 'a' + 'A');
			}
			sm_tile(ix, iy, (int)sw_icon, 0x4A4F62u, letter);
		}
	}

	{
		const struct wm_window_info *w =
			&wins[sw_slots[sw_sel]].info;
		const struct sm_app *a = sw_app_for_title(w->title);

		label = a ? a->label : w->title;
	}
	ty = sw_y + SW_PAD + (int)sw_icon + 10 +
	     (SW_LABEL_H - 16) / 2;
	tw = (int)usurf_text_width(&screen, label);
	tx = sw_x + ((int)sw_w - tw) / 2;
	usurf_text(&screen, tx, ty, label, SM_TEXT,
		   sw_x, sw_y, sw_w, sw_h);
}

static void sw_add_present(struct wm_present_info *p)
{
	if (!sw_active || !sw_count)
		return;
	sw_geom();
	add_rect(p, sw_x, sw_y, sw_w, sw_h);
}

static void sm_draw_app(int i, const struct sm_layout *l)
{
	const struct sm_app *a = &sm_apps[i];
	int ry = l->list_y + i * l->row_h;
	int ty = ry + (l->row_h - 16) / 2;
	int tile = l->row_h - 8;

	if (tile > SM_TILE)
		tile = SM_TILE;
	if (sm_hot == i)
		sm_fill_round(l->row_x, ry + 1, l->row_w,
			      l->row_h - 2, SM_RADIUS, SM_PANEL_ALT);
	if (!usurf_app_icon(&screen, l->row_x + 10,
			    ry + (l->row_h - tile) / 2, tile,
			    (enum app_icon)a->icon))
		sm_tile(l->row_x + 10, ry + (l->row_h - tile) / 2, tile,
			a->tile, a->letter);
	usurf_text(&screen, l->row_x + 36, ty, a->label, SM_TEXT,
		   l->x, l->y, (unsigned int)l->w, (unsigned int)l->h);
}

static void sm_draw(void)
{
	struct sm_layout l;
	int i;

	if (!sm_open)
		return;
	sm_layout_get(&l);

	/* Flat theme.bg panel with no rim, exactly like the netmenu popover.
	 * The Applications caption is the first item: there is no separate
	 * banner card. */
	usurf_fill(&screen, l.x, l.y, (unsigned int)l.w, (unsigned int)l.h,
		   SM_BG);
	usurf_text(&screen, l.x + SM_PAD, l.sect_y + 3, "Applications",
		   SM_TEXT_DIM, l.x, l.y, (unsigned int)l.w,
		   (unsigned int)l.h);

	for (i = 0; i < SM_NAPP; i++)
		sm_draw_app(i, &l);
}

static int sm_hit(unsigned int mx, unsigned int my)
{
	struct sm_layout l;
	int x = (int)mx, y = (int)my;

	if (bar_start_hit(mx, my))
		return SM_HIT_START;
	if (!sm_open)
		return SM_HIT_NONE;
	sm_layout_get(&l);
	if (x < l.x || x >= l.x + l.w || y < l.y || y >= l.y + l.h)
		return SM_HIT_NONE;
	if (y >= l.list_y && y < l.list_y + SM_NAPP * l.row_h)
		return (y - l.list_y) / l.row_h;
	return SM_HIT_MENU;
}

static int sm_update_hover(unsigned int mx, unsigned int my)
{
	int hot = -1, hit;

	if (sm_open) {
		hit = sm_hit(mx, my);
		if (hit >= 0)
			hot = hit;
	}
	if (hot == sm_hot)
		return 0;
	sm_hot = hot;
	return 1;
}

static void sm_add_present(struct wm_present_info *p)
{
	struct sm_layout l;

	if (!sm_open)
		return;
	sm_layout_get(&l);
	add_rect(p, l.x, l.y, (unsigned int)l.w, (unsigned int)l.h);
}

static void sm_close(void)
{
	if (!sm_open)
		return;
	sm_open = 0;
	sm_hot = -1;
	full_redraw = 1;
}

/* A client can self-resize between the pre-frame info/map refresh and
 * u_wm_begin(); that unmaps and remaps its content slot, leaving the map
 * cached above pointing at released pages.  Once the frame is active the
 * kernel refuses further self-resizes, so re-reading the generation and
 * remapping here makes the cached canvas safe for the draw calls.  The
 * window info itself is left for the next loop, which then sees the
 * generation change and does a full redraw. */
static void remap_window_contents(void)
{
	unsigned int i;

	for (i = 0; i < WM_MAX_WINDOWS; i++) {
		struct wm_window_info info;
		struct wm_map_info map;

		if (u_wm_info(i, &info) != 1 || !info.used) {
			wins[i].mapped = 0;
			continue;
		}
		if (wins[i].mapped &&
		    wins[i].map.generation == info.content_gen)
			continue;
		if (u_wm_map(i, &map) == 0) {
			wins[i].map = map;
			wins[i].mapped = 1;
		} else {
			wins[i].mapped = 0;
		}
	}
}

/* One startup chime per WM start, so init restarting the WM after a crash
 * replays it.  Only a real PCM device (the AC'97 codecs) gets it; the
 * PC-speaker tone fallback has SYS_AUDIO_CAP_TONE alone.  The caller waits
 * until the wallpaper has been loaded and the first full frame (with the
 * terminal) has been presented: reading a large wallpaper from disk and
 * painting it can hold the filesystem/BKL or starve the PCM pump long enough
 * to drain the 128 KiB ring and cut the chime off midway.  -q keeps its
 * progress lines out of a spawn with no tty.  A lite pack (no bin/play, no
 * sounds/) or a refused open just makes the spawn or the child fail
 * silently. */
static void boot_welcome_sound(void)
{
	struct sys_audio_info ai;

	if (boot_chime_started)
		return;
	boot_chime_started = 1;
	if (u_syscall2(SYS_AUDIO_CTL, SYS_AUDIO_INFO, (int)&ai) <= 0 ||
	    !(ai.caps & SYS_AUDIO_CAP_PCM16))
		return;
	u_spawn("/ramfs/bin/play", "-q /ramfs/sounds/welcome.wav", 0, "/");
}

static void do_update(struct wm_status *st)
{
	struct wm_present_info present;
	int need = 0;
	int bar_dirty = 0;
	unsigned int i;
	char dt[20];
	static char last_dt[20];
	int kexec_changed = (st->kexec_busy != bar_kexec_busy) ||
		(st->kexec_busy && st->kexec_progress != bar_kexec_progress);
	unsigned int msg_now = u_ticks_ms();
	int osd_hide = 0, osd_repaint = 0;
	int sm_dirty;
	int dock_redraw = 0, dock_overlap = 0;
	int input_repaint = 0;
	unsigned int dj;

	/* The kernel bumps backlight_seq on every brightness key/command.
	 * Pop the OSD on a change and keep it up for OSD_MS after the last
	 * one.  The first poll only records the current sequence, so a WM
	 * restart does not flash a stale bubble. */
	if (st->backlight_present) {
		if (!osd_seen_valid) {
			osd_seen_valid = 1;
			osd_seen_seq = st->backlight_seq;
		} else if (st->backlight_seq != osd_seen_seq) {
			osd_seen_seq = st->backlight_seq;
			osd_level = (int)st->backlight_level;
			osd_until = msg_now + OSD_MS;
			osd_show = 1;
		}
	} else if (osd_show) {
		osd_show = 0;
		osd_hide = 1;
	}
	if (osd_show && (int)(msg_now - osd_until) >= 0) {
		osd_show = 0;
		osd_hide = 1;
	}
	if (osd_hide && osd_visible)
		osd_repaint = 1;

	sm_dirty = sm_update_hover(st->mouse.x, st->mouse.y);
	dock_update(st->mouse.x, st->mouse.y);

	/* The boot-scan window is created before the terminal so the terminal
	 * stays the newest (last) window and keeps the keyboard focus.  Wait
	 * for the scan window to exist before starting the terminal; a failed
	 * or wedged helper is bounded so the shell is never held back. */
	if (st->boot_ready && !boot_term_spawned) {
		if (!boot_scan_spawned) {
			boot_scan_spawned = 1;
			if (free_window_slot()) {
				boot_scan_pid = u_spawn("/ramfs/bin/bootscan",
							"", 0, "/");
				if (boot_scan_pid > 0)
					boot_scan_deadline = msg_now + 2000u;
			}
			if (boot_scan_pid <= 0)
				boot_scan_placed = 1;
		}
		if (boot_scan_pid > 0 && !boot_scan_placed) {
			struct wm_window_info wi;
			int idx = window_index_pid(boot_scan_pid, &wi);

			if (idx >= 0) {
				int nx = (int)fbw - (int)wi.w - 16;
				int ny = WM_BAR_H + 8;

				if (nx < 8)
					nx = 8;
				u_wm_set_geom((unsigned int)idx, nx, ny);
				boot_scan_placed = 1;
			} else if (!u_alive((unsigned int)boot_scan_pid) ||
				   (int)(msg_now - boot_scan_deadline) >= 0) {
				if (u_alive((unsigned int)boot_scan_pid))
					u_kill((unsigned int)boot_scan_pid);
				boot_scan_placed = 1;
			}
		}
		if (boot_scan_placed) {
			boot_term_spawned = 1;
			boot_term_deadline = msg_now + 2500u;
			if (!free_window_slot()) {
				bar_notice("window limit");
				boot_term_ready = 1;
				full_redraw = 1;
			} else if (u_wm_create_term() < 0) {
				bar_notice("cannot start term");
				boot_term_ready = 1;
				full_redraw = 1;
			} else {
				full_redraw = 1;
			}
		}
	}

	if (bar_msg_dirty ||
	    (bar_msg_until && (int)(msg_now - bar_msg_until) >= 0)) {
		bar_dirty = 1;
		bar_msg_dirty = 0;
		if (bar_msg_until && (int)(msg_now - bar_msg_until) >= 0)
			bar_msg_until = 0;
	}

	bar_kexec_busy = st->kexec_busy;
	bar_kexec_progress = st->kexec_progress;
	bar_kexec_total = st->kexec_total;
	if (kexec_changed)
		bar_dirty = 1;

	{
		int hot = bar_start_hit(st->mouse.x, st->mouse.y);

		if (hot != sm_start_hot) {
			sm_start_hot = hot;
			bar_dirty = 1;
		}
	}
	{
		int hot = bar_status_hit(st->mouse.x, st->mouse.y);

		if (hot != bar_status_hot) {
			bar_status_hot = hot;
			bar_dirty = 1;
		}
	}

	/* Refresh cached window state and mappings before opening a frame:
	 * MAP may unmap/remap content. */
	for (i = 0; i < WM_MAX_WINDOWS; i++) {
		struct wm_window_info info;
		int r = u_wm_info(i, &info);

		if (r < 0) {
			u_exit(1);
		}
		if (r == 0 || !info.used) {
			if (wins[i].info.used)
				full_redraw = 1;
			wins[i].info.used = 0;
			wins[i].mapped = 0;
			continue;
		}
		{
			int pid_changed = wins[i].info.used &&
					  info.pid != wins[i].info.pid;

			if (!wins[i].info.used ||
			    info.content_gen != wins[i].info.content_gen ||
			    pid_changed)
				full_redraw = 1;
			wins[i].info = info;
			if (!wins[i].mapped || pid_changed ||
			    wins[i].map.generation != info.content_gen) {
				struct wm_map_info map;

				if (u_wm_map(i, &map) == 0) {
					wins[i].map = map;
					wins[i].mapped = 1;
				} else {
					wins[i].mapped = 0;
				}
			}
		}
	}
	/* Startup draw hold: once the wallpaper is loaded, wait for the
	 * first terminal to create its window and present a frame before
	 * drawing/presenting anything.  The boot console therefore stays on
	 * screen until the wallpaper, bootscan and terminal can all be shown
	 * together with the chime.  The deadline keeps a failed terminal
	 * from holding the desktop forever. */
	if (!boot_term_ready) {
		for (i = 0; i < WM_MAX_WINDOWS; i++) {
			const char *t = wins[i].info.title;

			if (!wins[i].info.used || !t)
				continue;
			if (t[0] == 't' && t[1] == 'e' && t[2] == 'r' &&
			    t[3] == 'm' && t[4] == '\0' &&
			    wins[i].info.dirty_seq > 1u) {
				boot_term_ready = 1;
				break;
			}
		}
		if (!boot_term_ready && boot_term_spawned &&
		    (int)(msg_now - boot_term_deadline) >= 0)
			boot_term_ready = 1;
		if (!boot_term_ready) {
			full_redraw = 1;
			return;
		}
		full_redraw = 1;
	}
	/* Alt+Tab runs after the info refresh: focus transitions are visible
	 * in wins[] and a window that closed mid-session is filtered out. */
	sw_track_focus();
	input_repaint = wm_input_process(st);
	/* Close-icon hover: only the topmost window under a free pointer
	 * reacts; an open menu, the dock and the top bar own the pointer when
	 * they are under it.  A change repaints just the two button rects. */
	{
		int hot = -1;

		if (resize_id < 0 && drag_id < 0 && !sm_open &&
		    !dock_pointer_inside(st->mouse.x, st->mouse.y) &&
		    st->mouse.y >= WM_BAR_H)
			hot = close_window_at((int)st->mouse.x,
					      (int)st->mouse.y);
		if (hot != close_hot) {
			close_hot_old = close_hot;
			close_hot = hot;
			close_dirty = 1;
		}
	}
	/* Popovers are WM-anchored overlays, flush against the bottom of the
	 * bar and the right screen edge.  The WM owns the geometry, so the app
	 * does not need a placement ABI. */
	{
		int control_found = 0;

		for (i = 0; i < WM_MAX_WINDOWS; i++) {
			struct wm_window_info ni;
			int nx, ny;

			if (!wins[i].info.used || !wins[i].info.popover)
				continue;
			if (control_pid > 0 &&
			    wins[i].info.pid == (unsigned int)control_pid)
				control_found = 1;
			nx = (int)fbw - (int)wins[i].info.w;
			ny = WM_BAR_H;
			if (nx != wins[i].info.x || ny != wins[i].info.y) {
				if (u_wm_set_geom(i, nx, ny) == 0 &&
				    u_wm_info(i, &ni) == 1) {
					wins[i].info = ni;
					full_redraw = 1;
				}
			}
		}
		if (!control_found && control_pid > 0 &&
		    !u_alive((unsigned int)control_pid)) {
			control_pid = 0;
			bar_dirty = 1;
		}
	}
	/* The RTC is slow (CMOS polling) and the temperature/battery state only
	 * changes once a second; query them at 1 Hz instead of every 10 ms. */
	{
		static unsigned int last_rtc_ms;
		unsigned int now_ms = u_ticks_ms();

		if (full_redraw || now_ms - last_rtc_ms >= 1000) {
			last_rtc_ms = now_ms;
			if (u_rtc_datetime(dt, sizeof(dt)) == 0) {
				for (i = 0; i < sizeof(dt); i++)
					if (dt[i] != last_dt[i]) {
						for (i = 0; i < sizeof(dt); i++)
							last_dt[i] = dt[i];
						bar_dirty = 1;
						break;
					}
			}
			{
				struct sys_cputemp ct;

				if (u_cpu_temp(&ct) == 0 &&
				    ct.temp_c != bar_temp_c) {
					bar_temp_c = ct.temp_c;
					bar_dirty = 1;
				}
			}
			{
				struct sys_powerinfo pi;
				int pct = -1, charging = 0, ac = -1;
				unsigned int bi;

				if (u_power_info(&pi, 0) == 0) {
					/* A laptop EC (ThinkPad or Chrome
					 * EC) marks a machine with AC/battery;
					 * desktops show neither. */
					if (pi.present) {
						ac = pi.ac_online;
						for (bi = 0; bi < SYS_POWER_BATT_MAX;
						     bi++) {
							struct sys_battery *b =
								&pi.battery[bi];

							if (!b->present ||
							    !b->percent_valid)
								continue;
							pct = (int)b->percent;
							charging = (int)b->charging;
							break;
						}
					}
					if (pct != bar_batt_pct ||
					    charging != bar_batt_charging ||
					    ac != bar_ac_online) {
						bar_batt_pct = pct;
						bar_batt_charging = charging;
						bar_ac_online = ac;
						bar_dirty = 1;
					}
				}
			}
			if (poll_net_status())
				bar_dirty = 1;
		}
	}
	if (full_redraw) {
		if (u_wm_begin() != 0) {
			full_redraw = 1;
			return;
		}
		full_redraw = 0;
		remap_window_contents();
		need = 1;
		{
			draw_rect(0, 0, fbw, fbh);
			draw_bar();
			dock_draw();
			dock_mark_drawn();
			if (osd_show)
				osd_draw();
			osd_visible = osd_show;
			sm_draw();
			sw_draw();
			sw_visible = sw_active;
			run_draw();
			run_visible = run_open;
			present.count = 0;
			add_rect(&present, 0, 0, fbw, fbh);
			present.immediate = 0;
			u_wm_present(&present);
			boot_frame_presented = 1;
			/* Ack every window that was clean at the time of the
			 * redraw.  If new damage arrived during it, its seq
			 * differs and the kernel leaves it dirty. */
			for (i = 0; i < WM_MAX_WINDOWS; i++)
				if (wins[i].info.used && wins[i].mapped)
					u_wm_ack(i, wins[i].info.dirty_seq);
		}
		return;
	}

	/* Partial cell/canvas updates and the bar clock. */
	present.count = 0;
	present.immediate = 0;
	if (close_dirty) {
		close_dirty = 0;
		close_add_damage(&present, close_hot);
		close_add_damage(&present, close_hot_old);
		close_hot_old = -1;
		need = 1;
	}
	if (osd_repaint) {
		add_rect(&present, osd_x, osd_y, osd_w, osd_h);
		need = 1;
	}
	if ((input_repaint & WM_INPUT_SW) && sw_active) {
		sw_geom();
		add_rect(&present, sw_x, sw_y, sw_w, sw_h);
		need = 1;
	}
	if ((input_repaint & WM_INPUT_RUN) && run_open) {
		run_geom();
		if (run_prev_valid)
			add_rect(&present, run_prev_x, run_prev_y,
				 run_prev_w, run_prev_h);
		add_rect(&present, run_x, run_y, run_w, run_h);
		need = 1;
	}
	if (osd_show)
		need = 1;
	if (bar_dirty) {
		need = 1;
		add_rect(&present, 0, 0, fbw, WM_BAR_H);
	}
	for (i = 0; i < WM_MAX_WINDOWS; i++) {
		struct uwin *u = &wins[i];
		struct wm_window_info *w = &u->info;
		int rx, ry;
		unsigned int rw, rh;

		if (!w->used || !w->dirty)
			continue;
		if (!w->dmg_w || !w->dmg_h)
			continue;
		rx = w->x + (w->popover ? 0 : WM_BORDER_W) + (int)w->dmg_x;
		ry = w->y + (w->popover ? 0 : WM_BORDER_W + WM_TITLE_H) +
		     (int)w->dmg_y;
		rw = w->dmg_w;
		rh = w->dmg_h;
		add_rect(&present, rx, ry, rw, rh);
		u->ack_seq = u->mapped ? w->dirty_seq : 0;
		need = 1;
	}

	if (sm_dirty && sm_open)
		need = 1;

	for (dj = 0; dj < present.count; dj++) {
		int rx = present.rect[dj].x;
		int ry = present.rect[dj].y;
		int rx1 = rx + (int)present.rect[dj].w;
		int ry1 = ry + (int)present.rect[dj].h;
		int dx1 = dock.visual.x + (int)dock.visual.w;
		int dy1 = dock.visual.y + (int)dock.visual.h;

		if (rx < dx1 && rx1 > dock.visual.x &&
		    ry < dy1 && ry1 > dock.visual.y) {
			dock_overlap = 1;
			break;
		}
	}
	/* A window damage rectangle under an overlay panel would overwrite
	 * its pixels; repaint the panel after the window draw. */
	if (sw_active && !(input_repaint & WM_INPUT_SW)) {
		sw_geom();
		for (dj = 0; dj < present.count; dj++) {
			int rx = present.rect[dj].x;
			int ry = present.rect[dj].y;

			if (rx < sw_x + (int)sw_w &&
			    rx + (int)present.rect[dj].w > sw_x &&
			    ry < sw_y + (int)sw_h &&
			    ry + (int)present.rect[dj].h > sw_y) {
				input_repaint |= WM_INPUT_SW;
				add_rect(&present, sw_x, sw_y, sw_w, sw_h);
				need = 1;
				break;
			}
		}
	}
	if (run_open && !(input_repaint & WM_INPUT_RUN)) {
		run_geom();
		for (dj = 0; dj < present.count; dj++) {
			int rx = present.rect[dj].x;
			int ry = present.rect[dj].y;

			if (rx < run_x + (int)run_w &&
			    rx + (int)present.rect[dj].w > run_x &&
			    ry < run_y + (int)run_h &&
			    ry + (int)present.rect[dj].h > run_y) {
				input_repaint |= WM_INPUT_RUN;
				add_rect(&present, run_x, run_y, run_w, run_h);
				need = 1;
				break;
			}
		}
	}
	if (dock_dirty || dock_overlap) {
		dock_damage(&present);
		dock_redraw = 1;
		need = 1;
	}

	if (!need) {
		/* Drag movement is handled below; a stationary mouse can be
		 * left to the kernel's cursor overlay. */
		return;
	}
	if (sm_open)
		sm_add_present(&present);
	if (u_wm_begin() != 0)
		return;
	remap_window_contents();

	for (i = 0; i < present.count; i++)
		draw_rect(present.rect[i].x, present.rect[i].y,
			  present.rect[i].w, present.rect[i].h);
	if (bar_dirty)
		draw_bar();
	if (dock_redraw) {
		dock_draw();
		dock_mark_drawn();
	}
	if (osd_show) {
		osd_draw();
		add_rect(&present, osd_x, osd_y, osd_w, osd_h);
	}
	osd_visible = osd_show;
	sm_draw();
	if (sw_active)
		sw_draw();
	sw_visible = sw_active;
	if (sw_active)
		sw_add_present(&present);
	if (run_open)
		run_draw();
	run_visible = run_open;
	if (run_open)
		run_add_present(&present);

	for (i = 0; i < WM_MAX_WINDOWS; i++) {
		struct uwin *u = &wins[i];

		if (!u->info.used || !u->info.dirty || !u->mapped ||
		    !u->ack_seq)
			continue;
		if (u->ack_seq == u->info.dirty_seq)
			u_wm_ack(i, u->info.dirty_seq);
	}
	u_wm_present(&present);
}

static void spawn_app_arg_checked(const char *path, const char *arg)
{
	if (!free_window_slot()) {
		bar_notice("window limit");
		full_redraw = 1;
		return;
	}
	if (u_spawn(path, arg, 0, "/") < 0) {
		bar_notice("spawn failed");
		full_redraw = 1;
	} else {
		full_redraw = 1;
	}
}

static const char *settings_section_name(unsigned int section)
{
	switch (section) {
	case WM_SETTINGS_NETWORK:    return "network";
	case WM_SETTINGS_POWER:      return "power";
	case WM_SETTINGS_DATETIME:   return "time";
	case WM_SETTINGS_APPEARANCE: return "appearance";
	case WM_SETTINGS_POINTER:    return "pointer";
	case WM_SETTINGS_WINDOWS:    return "windows";
	case WM_SETTINGS_ABOUT:      return "about";
	default:                     return "network";
	}
}

/* The running Settings window polls this file; a focus request for another
 * section therefore switches the pane without a restart. */
static void settings_write_request(unsigned int section)
{
	const char *name = settings_section_name(section);
	char buf[20];
	unsigned int n = 0;

	while (name[n] && n + 2 < sizeof(buf)) {
		buf[n] = name[n];
		n++;
	}
	buf[n++] = '\n';
	buf[n] = '\0';
	u_syscall3(SYS_WRITE_FILE, (int)WM_SETTINGS_REQUEST, (int)buf, (int)n);
}

static int window_title_is(const struct wm_window_info *w, const char *title)
{
	unsigned int i = 0;

	while (w->title[i] && title[i] && w->title[i] == title[i])
		i++;
	return w->title[i] == title[i];
}

/* Open the Settings app at one section.  The WM is the only process that
 * may focus another window, so every launcher (popover pills, start menu
 * and dock) goes through SYS_WM_OPEN_SETTINGS and lands here. */
static void open_settings(unsigned int section)
{
	unsigned int i;

	if (section >= WM_SETTINGS_COUNT)
		section = WM_SETTINGS_NETWORK;
	settings_write_request(section);
	for (i = 0; i < WM_MAX_WINDOWS; i++) {
		if (!wins[i].info.used || !window_title_is(&wins[i].info,
							   "Settings"))
			continue;
		if (u_wm_focus(i) == 0) {
			full_redraw = 1;
			return;
		}
	}
	if (settings_pid > 0 && u_alive((unsigned int)settings_pid))
		return;                 /* window is still being created */
	settings_pid = 0;
	if (!free_window_slot()) {
		bar_notice("window limit");
		full_redraw = 1;
		return;
	}
	settings_pid = u_spawn("/ramfs/bin/settings",
			       settings_section_name(section), 0, "/");
	if (settings_pid < 0) {
		settings_pid = 0;
		bar_notice("cannot start settings");
		full_redraw = 1;
	} else {
		full_redraw = 1;
	}
}

/* Any status target opens one control panel; a second click closes it. */
static void open_control_panel(void)
{
	unsigned int i;

	if (control_pid > 0 && u_alive((unsigned int)control_pid)) {
		for (i = 0; i < WM_MAX_WINDOWS; i++)
			if (wins[i].info.used &&
			    wins[i].info.pid == (unsigned int)control_pid) {
				if (u_wm_close(i) == 0) {
					control_pid = 0;
					full_redraw = 1;
				} else {
					u_wm_focus(i);
					full_redraw = 1;
				}
				return;
			}
		/* The process is alive but has not created its window yet. */
		return;
	}
	if (!free_window_slot()) {
		bar_notice("window limit");
		full_redraw = 1;
		return;
	}
	control_pid = u_spawn("/ramfs/bin/netmenu", "", 0, "/");
	if (control_pid < 0) {
		control_pid = 0;
		bar_notice("spawn failed");
		full_redraw = 1;
	} else {
		full_redraw = 1;
	}
}

/* Launch one start-menu entry.  The terminal and the control panel are WM
 * actions; every other entry spawns its ELF from the pack. */
static void sm_launch(int idx)
{
	const struct sm_app *a;

	if (idx < 0 || idx >= SM_NAPP) {
		sm_close();
		return;
	}
	a = &sm_apps[idx];
	sm_close();
	if (a->action == SM_ACT_TERM) {
		if (!free_window_slot()) {
			bar_notice("window limit");
			full_redraw = 1;
		} else if (u_wm_create_term() < 0) {
			bar_notice("cannot start term");
			full_redraw = 1;
		} else {
			full_redraw = 1;
		}
	} else if (a->action == SM_ACT_SETTINGS) {
		open_settings(WM_SETTINGS_NETWORK);
	} else if (a->action == SM_ACT_DATETIME) {
		open_settings(WM_SETTINGS_DATETIME);
	} else {
		spawn_app_arg_checked(a->path, a->arg);
	}
}

/* Index of a popover containing the point, or -1. */
static int popover_under(unsigned int mx, unsigned int my)
{
	unsigned int i;

	for (i = 0; i < WM_MAX_WINDOWS; i++) {
		struct wm_window_info *w = &wins[i].info;

		if (w->used && w->popover &&
		    mx >= (unsigned int)w->x && my >= (unsigned int)w->y &&
		    mx < (unsigned int)(w->x + (int)w->w) &&
		    my < (unsigned int)(w->y + (int)w->h))
			return (int)i;
	}
	return -1;
}

/* A press anywhere outside an open popover dismisses it; the click then
 * continues normally so the target under the pointer still reacts. */
static void dismiss_popover_outside(unsigned int mx, unsigned int my)
{
	unsigned int i;

	if (popover_under(mx, my) >= 0)
		return;
	for (i = 0; i < WM_MAX_WINDOWS; i++) {
		if (!wins[i].info.used || !wins[i].info.popover)
			continue;
		if (wins[i].info.pid == (unsigned int)control_pid)
			control_pid = 0;
		if (u_wm_close(i) == 0) {
			wins[i].info.used = 0;
			wins[i].mapped = 0;
			full_redraw = 1;
		}
		break;
	}
}

/* ---- Bottom dock -------------------------------------------------------
 * A macOS-like pinned icon bar.  The icons are full-colour GNOME app icons
 * from /ramfs/icons/apps96.icn; the panel is drawn into the WM shadow after
 * the windows and is therefore an overlay, not a work-area reservation.
 * The pointer's x distance to each base slot sets a smooth 1.0..1.75 scale;
 * the scaled icons are laid out again and the row is recentred, which makes
 * the magnified icons push their neighbours aside as the pointer moves. */
static int dock_streq(const char *a, const char *b)
{
	while (*a && *a == *b) {
		a++;
		b++;
	}
	return *a == *b;
}

static int dock_gap_size(void)
{
	if (fbw < 560)
		return 4;
	if (fbw < 760)
		return 6;
	return 10;
}

static int dock_base_total(int base, int gap)
{
	int i, total = DOCK_N * base;

	for (i = 0; i + 1 < DOCK_N; i++)
		total += gap + (i == DOCK_N - 2 ? DOCK_SEP_GAP : 0);
	return total;
}

static int dock_base_size(int gap)
{
	int base = DOCK_BASE_MAX;

	while (base > DOCK_BASE_MIN &&
	       dock_base_total(base, gap) + 2 * DOCK_PAD > (int)fbw)
		base--;
	return base;
}

static int dock_gap_after(int i)
{
	return dock.gap + (i == DOCK_N - 2 ? DOCK_SEP_GAP : 0);
}

/* Lay the dock out from the current scales: icon sizes, the panel rect and
 * every icon rectangle.  Called once before the activation test (the dock as
 * it is drawn right now) and again after easing for the frame that follows. */
static void dock_reflow(int base, int gap)
{
	int i, total, cursor;

	dock.base = base;
	dock.gap = gap;
	dock.pad = DOCK_PAD;
	dock.panel_h = base + DOCK_PANEL_EXTRA;
	dock.panel_bottom = (int)fbh - DOCK_BOTTOM;
	dock.panel_y = dock.panel_bottom - dock.panel_h;
	dock.icon_bottom = dock.panel_bottom - DOCK_ICON_BOTTOM;

	total = 2 * DOCK_PAD;
	for (i = 0; i < DOCK_N; i++) {
		int sz = (base * dock_scale[i] + DOCK_SCALE_ONE / 2) /
			 DOCK_SCALE_ONE;

		/* On uncached VRAM, quantizing magnified icon sizes to 4 px
		 * steps avoids rebuilding a scaled sprite (and repainting the
		 * whole dock) on every animation frame. */
		if (screen.slow_vram && sz > base) {
			int d = sz - base;

			sz = base + ((d + 2) & ~3);
		}
		dock.size[i] = sz;
		total += dock.size[i];
		if (i + 1 < DOCK_N)
			total += dock_gap_after(i);
	}
	dock.panel_w = total;
	dock.panel_x = (int)((fbw - (unsigned int)total) / 2);
	cursor = dock.panel_x + DOCK_PAD;
	for (i = 0; i < DOCK_N; i++) {
		dock.x[i] = cursor;
		dock.y[i] = dock.icon_bottom - dock.size[i];
		cursor += dock.size[i];
		if (i + 1 < DOCK_N)
			cursor += dock_gap_after(i);
	}
}

/* The canvas title of a running app, or -1.  The WM does not track an
 * executable id, and a window title is the stable app identity the canvas
 * ABI already carries. */
static int app_window_index(const struct sm_app *a)
{
	int order[WM_MAX_WINDOWS];
	unsigned int n = build_order(order), i;

	if (!a->win_title)
		return -1;
	for (i = 0; i < n; i++) {
		int idx = order[i];

		if (wins[idx].info.used &&
		    dock_streq(wins[idx].info.title, a->win_title))
			return idx;
	}
	return -1;
}

static int dock_layout_changed(const struct dock_layout *a,
			       const struct dock_layout *b)
{
	int i;

	if (a->panel_x != b->panel_x || a->panel_y != b->panel_y ||
	    a->panel_w != b->panel_w || a->panel_h != b->panel_h ||
	    a->panel_bottom != b->panel_bottom ||
	    a->label_idx != b->label_idx || a->label_x != b->label_x ||
	    a->label_y != b->label_y || a->label_w != b->label_w ||
	    a->label_h != b->label_h)
		return 1;
	for (i = 0; i < DOCK_N; i++)
		if (a->x[i] != b->x[i] || a->y[i] != b->y[i] ||
		    a->size[i] != b->size[i])
			return 1;
	return 0;
}

static void dock_update(unsigned int mx, unsigned int my)
{
	int base, gap, i, bx;
	int active, repaint = 0, moving = 0, still = 0;
	int old_hover = dock_hover;
	struct dock_layout old_layout;

	base = dock_base_size(dock_gap_size());
	gap = dock_gap_size();
	if (!dock_scale_ready) {
		for (i = 0; i < DOCK_N; i++)
			dock_scale[i] = DOCK_SCALE_ONE;
		dock_scale_ready = 1;
	}

	/* Base slots: fixed centres, so the pointer does not chase a layout
	 * that is itself moving with the magnification. */
	bx = (int)((fbw - (unsigned int)(dock_base_total(base, gap) +
					 2 * DOCK_PAD)) / 2) + DOCK_PAD;
	for (i = 0; i < DOCK_N; i++) {
		dock.base_center[i] = bx + base / 2;
		bx += base + (i + 1 < DOCK_N ? gap +
			      (i == DOCK_N - 2 ? DOCK_SEP_GAP : 0) : 0);
	}

	/* The wave engages only where the dock is actually drawn: inside the
	 * panel, plus - while it is already magnified - the strip above the
	 * panel up to the tallest a scaled icon can grow, so climbing onto a
	 * grown icon does not collapse it.  The first layout uses the scales
	 * of the last frame, which is exactly what is on screen. */
	old_layout = dock;
	dock_reflow(base, gap);
	active = (int)mx >= dock.panel_x &&
		 (int)mx < dock.panel_x + dock.panel_w &&
		 (int)my >= dock.panel_y && (int)my < dock.panel_bottom;
	if (drag_id >= 0 || resize_id >= 0)
		active = 0;
	if (!active && dock_active) {
		int icon_top = dock.panel_bottom - DOCK_ICON_BOTTOM -
			       base * DOCK_SCALE_MAX / DOCK_SCALE_ONE;

		active = (int)my >= icon_top && (int)my < dock.panel_bottom &&
			 (int)mx >= dock.panel_x &&
			 (int)mx < dock.panel_x + dock.panel_w;
	}
	if (active != dock_active) {
		dock_active = active;
		repaint = 1;
	}

	for (i = 0; i < DOCK_N; i++) {
		int target = DOCK_SCALE_ONE;

		if (active) {
			int d = (int)mx - dock.base_center[i];
			int reach = (base + gap) * 5 / 2;

			if (d < 0)
				d = -d;
			if (d < reach) {
				int w = (reach - d) * 256 / reach;

				w = w * w / 256;
				target = DOCK_SCALE_ONE +
					 ((DOCK_SCALE_MAX - DOCK_SCALE_ONE) *
					  w) / 256;
			}
		}
		if (dock_scale[i] != target) {
			int diff = target - (int)dock_scale[i];
			int step = diff / 4;

			if (!step)
				step = diff > 0 ? 1 : -1;
			dock_scale[i] = (unsigned short)((int)dock_scale[i] +
							 step);
			diff = target - (int)dock_scale[i];
			if (diff < 0)
				diff = -diff;
			if (diff <= 2)
				dock_scale[i] = (unsigned short)target;
			moving = 1;
		}
		if (dock_scale[i] != target)
			still = 1;
	}

	/* While a window is being dragged or resized, keep the dock at its
	 * compact base geometry: the drag path then only has to protect the
	 * dock panel rectangle (and repair its rounded corners), not a
	 * magnified icon/label halo. */
	if (drag_id >= 0 || resize_id >= 0) {
		for (i = 0; i < DOCK_N; i++) {
			if (dock_scale[i] != DOCK_SCALE_ONE) {
				dock_scale[i] = DOCK_SCALE_ONE;
				repaint = 1;
			}
		}
	}
	/* Rebuild from the eased scales for drawing, hover and damage. */
	dock_reflow(base, gap);

	dock_hover = -1;
	if (drag_id < 0 && resize_id < 0) {
		for (i = 0; i < DOCK_N; i++) {
			if ((int)mx >= dock.x[i] &&
			    (int)mx < dock.x[i] + dock.size[i] &&
			    (int)my >= dock.y[i] &&
			    (int)my < dock.y[i] + dock.size[i]) {
				dock_hover = i;
				break;
			}
		}
	}
	if (dock_hover != old_hover)
		repaint = 1;

	dock.label_w = 0;
	if (dock_hover >= 0) {
		const struct sm_app *a = &sm_apps[dock_apps[dock_hover]];
		int tw = (int)usurf_text_width(&screen, a->label);

		dock.label_idx = dock_hover;
		dock.label_w = tw + 20;
		dock.label_h = DOCK_LABEL_H;
		dock.label_x = dock.x[dock_hover] + dock.size[dock_hover] / 2 -
			       dock.label_w / 2;
		if (dock.label_x < 4)
			dock.label_x = 4;
		if (dock.label_x + dock.label_w > (int)fbw - 4)
			dock.label_x = (int)fbw - 4 - dock.label_w;
		dock.label_y = dock.y[dock_hover] - DOCK_LABEL_GAP;
		if (dock.label_y < WM_BAR_H + 2)
			dock.label_y = WM_BAR_H + 2;
	} else {
		dock.label_idx = -1;
	}

	{
		int x0 = dock.panel_x, y0 = dock.panel_y;
		int x1 = dock.panel_x + dock.panel_w;
		int y1 = dock.panel_bottom;

		for (i = 0; i < DOCK_N; i++) {
			if (dock.x[i] < x0)
				x0 = dock.x[i];
			if (dock.y[i] < y0)
				y0 = dock.y[i];
			if (dock.x[i] + dock.size[i] > x1)
				x1 = dock.x[i] + dock.size[i];
			if (dock.y[i] + dock.size[i] > y1)
				y1 = dock.y[i] + dock.size[i];
		}
		if (dock.label_w) {
			if (dock.label_x < x0)
				x0 = dock.label_x;
			if (dock.label_y < y0)
				y0 = dock.label_y;
			if (dock.label_x + dock.label_w > x1)
				x1 = dock.label_x + dock.label_w;
			if (dock.label_y + dock.label_h > y1)
				y1 = dock.label_y + dock.label_h;
		}
		dock.visual.x = x0;
		dock.visual.y = y0;
		dock.visual.w = (unsigned int)(x1 - x0);
		dock.visual.h = (unsigned int)(y1 - y0);
	}

	if (screen.slow_vram) {
		unsigned int now = u_ticks_ms();

		if (dock_layout_changed(&old_layout, &dock))
			dock_unpainted = 1;
		if (repaint)
			dock_unpainted = 0;
		else if (dock_unpainted) {
			if (!still || (int)(now - dock_last_paint_ms) >= 16) {
				repaint = 1;
				dock_unpainted = 0;
			}
		}
	} else if (moving) {
		unsigned int now = u_ticks_ms();

		/* The WM loop runs at 100 Hz; cap the magnification redraw at
		 * about 60 Hz, but always paint the frame that settles. */
		if ((int)(now - dock_last_paint_ms) >= 16 || !still)
			repaint = 1;
	}
	if (repaint)
		dock_dirty = 1;
}

static void dock_draw(void)
{
	unsigned int px0 = usurf_pixels;
	int i;

	if (!dock.panel_w) {
		dock_px = 0;
		return;
	}
	/* A 1 px rim and a translucent interior; the WM shadow below already
	 * contains the wallpaper and windows, so this is a real overlay.  On
	 * uncached VRAM the two constant source-over layers are folded into
	 * one colour/alpha and painted in a single pass. */
	if (screen.slow_vram) {
		static unsigned int comb_rgb;
		static unsigned int comb_a;
		static int comb_ready;

		if (!comb_ready) {
			unsigned int c1 = 0x46506Cu, a1 = 190;
			unsigned int c2 = 0x181C28u, a2 = 205;
			unsigned int r1 = (c1 >> 16) & 0xFF;
			unsigned int g1 = (c1 >> 8) & 0xFF;
			unsigned int b1 = c1 & 0xFF;
			unsigned int r2 = (c2 >> 16) & 0xFF;
			unsigned int g2 = (c2 >> 8) & 0xFF;
			unsigned int b2 = c2 & 0xFF;
			unsigned int pr1 = (r1 * a1 + 127) / 255;
			unsigned int pg1 = (g1 * a1 + 127) / 255;
			unsigned int pb1 = (b1 * a1 + 127) / 255;
			unsigned int oa = a2 + (a1 * (255 - a2) + 127) / 255;
			unsigned int pr = (r2 * a2 + 127) / 255 +
					  (pr1 * (255 - a2) + 127) / 255;
			unsigned int pg = (g2 * a2 + 127) / 255 +
					  (pg1 * (255 - a2) + 127) / 255;
			unsigned int pb = (b2 * a2 + 127) / 255 +
					  (pb1 * (255 - a2) + 127) / 255;
			unsigned int rr = oa ? (pr * 255 + oa / 2) / oa : 0;
			unsigned int rg = oa ? (pg * 255 + oa / 2) / oa : 0;
			unsigned int rb = oa ? (pb * 255 + oa / 2) / oa : 0;

			if (rr > 255) rr = 255;
			if (rg > 255) rg = 255;
			if (rb > 255) rb = 255;
			comb_rgb = (rr << 16) | (rg << 8) | rb;
			comb_a = oa;
			comb_ready = 1;
		}
		usurf_fill_round_alpha(&screen, dock.panel_x, dock.panel_y,
				       dock.panel_w, dock.panel_h, 16,
				       comb_rgb, comb_a);
	} else {
		usurf_fill_round_alpha(&screen, dock.panel_x, dock.panel_y,
				       dock.panel_w, dock.panel_h, 16,
				       0x46506Cu, 190);
		if (dock.panel_w > 2 && dock.panel_h > 2)
			usurf_fill_round_alpha(&screen, dock.panel_x + 1,
					       dock.panel_y + 1,
					       dock.panel_w - 2,
					       dock.panel_h - 2, 15,
					       0x181C28u, 205);
	}

	{
		int sx = dock.x[DOCK_N - 1] -
			 (dock.gap + DOCK_SEP_GAP) / 2;

		usurf_fill_round_alpha(&screen, sx, dock.panel_y + 12, 1,
				       dock.panel_h - 24, 0, 0x5A6480u,
				       120);
	}

	for (i = 0; i < DOCK_N; i++) {
		const struct sm_app *a = &sm_apps[dock_apps[i]];

		if (uwm_sprite_build(&dock_sprite[i],
				     (enum app_icon)a->icon, dock.size[i]))
			uwm_sprite_blit(&screen, &dock_sprite[i],
					dock.x[i], dock.y[i]);
		else if (!usurf_app_icon(&screen, dock.x[i], dock.y[i],
					 dock.size[i], (enum app_icon)a->icon))
			sm_tile(dock.x[i], dock.y[i], dock.size[i],
				a->tile, a->letter);
		if (app_window_index(a) >= 0)
			usurf_fill(&screen,
				   dock.x[i] + dock.size[i] / 2 - 2,
				   dock.panel_bottom - 6, 4, 4, 0xE8EAF6u);
	}

	if (dock.label_w) {
		const struct sm_app *a = &sm_apps[dock_apps[dock.label_idx]];

		usurf_fill_round_alpha(&screen, dock.label_x, dock.label_y,
				       dock.label_w, dock.label_h, 8,
				       0x10141Eu, 235);
		usurf_text(&screen, dock.label_x + 10, dock.label_y + 5,
			   a->label, SM_TEXT, dock.label_x, dock.label_y,
			   (unsigned int)dock.label_w,
			   (unsigned int)dock.label_h);
	}
	dock_px = usurf_pixels - px0;
}

static void dock_mark_drawn(void)
{
	dock_prev = dock.visual;
	dock_prev_valid = 1;
	dock_dirty = 0;
	dock_unpainted = 0;
	dock_last_paint_ms = u_ticks_ms();
}

static void dock_damage(struct wm_present_info *p)
{
	int x0, y0, x1, y1;

	if (!dock.visual.w || !dock.visual.h)
		return;
	x0 = dock.visual.x;
	y0 = dock.visual.y;
	x1 = x0 + (int)dock.visual.w;
	y1 = y0 + (int)dock.visual.h;
	if (dock_prev_valid) {
		if (dock_prev.x < x0)
			x0 = dock_prev.x;
		if (dock_prev.y < y0)
			y0 = dock_prev.y;
		if (dock_prev.x + (int)dock_prev.w > x1)
			x1 = dock_prev.x + (int)dock_prev.w;
		if (dock_prev.y + (int)dock_prev.h > y1)
			y1 = dock_prev.y + (int)dock_prev.h;
	}
	add_rect(p, x0, y0, (unsigned int)(x1 - x0),
		 (unsigned int)(y1 - y0));
}

static int dock_icon_at(unsigned int mx, unsigned int my)
{
	int i;

	for (i = 0; i < DOCK_N; i++) {
		if ((int)mx >= dock.x[i] - 1 &&
		    (int)mx < dock.x[i] + dock.size[i] + 1 &&
		    (int)my >= dock.y[i] - 1 &&
		    (int)my < dock.y[i] + dock.size[i] + 1)
			return i;
	}
	return -1;
}

static int dock_pointer_inside(unsigned int mx, unsigned int my)
{
	if (dock_icon_at(mx, my) >= 0)
		return 1;
	if ((int)mx >= dock.panel_x &&
	    (int)mx < dock.panel_x + dock.panel_w &&
	    (int)my >= dock.panel_y &&
	    (int)my < dock.panel_bottom)
		return 1;
	if (dock.label_w &&
	    (int)mx >= dock.label_x &&
	    (int)mx < dock.label_x + dock.label_w &&
	    (int)my >= dock.label_y &&
	    (int)my < dock.label_y + dock.label_h)
		return 1;
	return 0;
}

static void dock_activate(int idx)
{
	const struct sm_app *a = &sm_apps[dock_apps[idx]];
	int win = app_window_index(a);

	if (win >= 0 && u_wm_focus((unsigned int)win) == 0) {
		full_redraw = 1;
		return;
	}
	if (a->action == SM_ACT_SETTINGS) {
		open_settings(WM_SETTINGS_NETWORK);
		return;
	}
	sm_launch(dock_apps[idx]);
}

static int dock_click_at(unsigned int mx, unsigned int my)
{
	int i = dock_icon_at(mx, my);

	if (i >= 0) {
		const struct sm_app *a = &sm_apps[dock_apps[i]];

		if (!(a->action == SM_ACT_SETTINGS &&
		      app_window_index(a) >= 0))
			dismiss_popover_outside(mx, my);
		dock_activate(i);
		return 1;
	}
	if (dock_pointer_inside(mx, my)) {
		dismiss_popover_outside(mx, my);
		return 1;
	}
	return 0;
}

static void dock_capture_update(unsigned int mx, unsigned int my,
				unsigned int buttons)
{
	int inside;

	/* A window drag/resize owns the pointer itself; do not touch its
	 * capture. */
	if (resize_id >= 0 || drag_id >= 0) {
		dock_captured = 0;
		return;
	}
	inside = dock_pointer_inside(mx, my);
	if (inside && !dock_captured && buttons == 0) {
		if (u_wm_mouse_capture(1) == 0)
			dock_captured = 1;
	} else if (!inside && dock_captured && buttons == 0) {
		u_wm_mouse_capture(0);
		dock_captured = 0;
	}
}

/* Apply one edge-drag step.  The grabbed edges follow the pointer while the
 * opposite edges stay put; the work area clamps the active edges.  `force`
 * commits the geometry even when the throttle would still defer it (button
 * release). */
static void resize_window_drag(struct uwin *u, unsigned int idx,
			       unsigned int mx, unsigned int my, int force)
{
	int dx = (int)mx - (int)resize_mx;
	int dy = (int)my - (int)resize_my;
	int left = resize_ox;
	int right = resize_ox + (int)resize_ow;
	int top = resize_oy;
	int bottom = resize_oy + (int)resize_oh;
	int nx, ny, nw, nh;
	unsigned int now;

	if (resize_edges & WM_EDGE_LEFT) {
		left = resize_ox + dx;
		if (left < 0)
			left = 0;
	} else if (resize_edges & WM_EDGE_RIGHT) {
		right = resize_ox + (int)resize_ow + dx;
		if (right > (int)fbw)
			right = (int)fbw;
	}
	if (resize_edges & WM_EDGE_TOP) {
		top = resize_oy + dy;
		if (top < WM_BAR_H)
			top = WM_BAR_H;
	} else if (resize_edges & WM_EDGE_BOTTOM) {
		bottom = resize_oy + (int)resize_oh + dy;
		if (bottom > (int)fbh)
			bottom = (int)fbh;
	}
	if ((resize_edges & (WM_EDGE_LEFT | WM_EDGE_RIGHT)) &&
	    right - left < 200) {
		if (resize_edges & WM_EDGE_LEFT)
			left = right - 200;
		else
			right = left + 200;
	}
	if ((resize_edges & (WM_EDGE_TOP | WM_EDGE_BOTTOM)) &&
	    bottom - top < 140) {
		if (resize_edges & WM_EDGE_TOP)
			top = bottom - 140;
		else
			bottom = top + 140;
	}
	if (left < 0)
		left = 0;
	if (top < WM_BAR_H)
		top = WM_BAR_H;
	nx = left;
	ny = top;
	nw = right - left;
	nh = bottom - top;
	if (nw > (int)fbw)
		nw = (int)fbw;
	if (nh > (int)fbh - WM_BAR_H)
		nh = (int)fbh - WM_BAR_H;
	if (nx == u->info.x && ny == u->info.y &&
	    nw == (int)u->info.w && nh == (int)u->info.h)
		return;
	now = u_ticks_ms();
	if (!force &&
	    (unsigned int)(now - resize_last_ms) < WM_RESIZE_COMMIT_MS &&
	    iabs(nw - (int)u->info.w) < WM_RESIZE_MIN_STEP &&
	    iabs(nh - (int)u->info.h) < WM_RESIZE_MIN_STEP)
		return;
	resize_last_ms = now;
	if (set_window_geometry(u, idx, nx, ny, (unsigned int)nw,
				(unsigned int)nh) == 0)
		u->state = WIN_NORMAL;
}

/* Capture the pointer for an edge resize that started at (mx,my). */
static void begin_resize(unsigned int idx, int edges, unsigned int mx,
			 unsigned int my)
{
	struct uwin *u = &wins[idx];

	resize_id = (int)idx;
	resize_edges = edges;
	resize_mx = mx;
	resize_my = my;
	resize_ox = u->info.x;
	resize_oy = u->info.y;
	resize_ow = u->info.w;
	resize_oh = u->info.h;
	resize_last_ms = u_ticks_ms() - WM_RESIZE_COMMIT_MS;
	u_wm_mouse_capture(1);
}

/* The WM's cursor override (SYS_WM_SET_CURSOR): resize arrows on the
 * invisible resize border and while resizing, the move cross while a
 * title-bar drag is under way, a hand over the start button, the open start
 * menu, the status area, the dock or a window's close icon.  Everywhere else
 * the kernel picks the window's own content cursor (or the arrow). */
static void update_cursor(unsigned int mx, unsigned int my)
{
	static int current = CURSOR_NO_OVERRIDE;
	int want = CURSOR_NO_OVERRIDE;

	if (resize_id >= 0) {
		want = resize_cursor(resize_edges);
	} else if (drag_id >= 0) {
		if (drag_moved)
			want = CURSOR_MOVE;
	} else if (sm_open) {
		/* The menu is modal: a hand over its items, the arrow
		 * elsewhere, never a window's content cursor underneath. */
		int hit = sm_hit(mx, my);

		want = (hit == SM_HIT_NONE || hit == SM_HIT_MENU) ?
		       CURSOR_DEFAULT : CURSOR_POINTER;
	} else if (dock_pointer_inside(mx, my)) {
		want = dock_icon_at(mx, my) >= 0 ?
		       CURSOR_POINTER : CURSOR_DEFAULT;
	} else if (my < WM_BAR_H) {
		if (bar_start_hit(mx, my) || bar_status_hit(mx, my))
			want = CURSOR_POINTER;
	} else {
		int edges = 0;
		int idx = resize_hit((int)mx, (int)my, &edges);

		if (idx >= 0 && close_hit(&wins[idx].info, (int)mx, (int)my))
			want = CURSOR_POINTER;
		else if (idx >= 0 && edges)
			want = resize_cursor(edges);
	}
	if (want != current && u_wm_set_cursor(want) == 0)
		current = want;
}

static void handle_mouse(struct wm_status *st)
{
	unsigned int buttons = st->mouse.buttons;
	unsigned int mx = st->mouse.x, my = st->mouse.y;
	int down = (buttons & 1) != 0;
	int was = (prev_buttons & 1) != 0;

	/* The app runner is modal: clicks cannot reach the start menu, the
	 * dock or a window below the overlay.  Dismiss it with Win/Esc. */
	if (run_open) {
		prev_buttons = buttons;
		return;
	}

	if (down && !was) {
		int prev_title_id = last_title_id;
		unsigned int now = u_ticks_ms();
		int hit;

		/* The start menu is modal: a press on an entry launches it and
		 * any other press dismisses the menu without reaching the
		 * window below. */
		if (sm_open) {
			hit = sm_hit(mx, my);
			last_title_id = -1;
			if (hit == SM_HIT_START) {
				sm_close();
			} else if (hit >= 0) {
				sm_launch(hit);
			} else if (hit != SM_HIT_MENU) {
				sm_close();
			}
			goto mouse_done;
		}
		if (bar_start_hit(mx, my)) {
			/* Opening the menu also closes an open control
			 * panel, so only one floating panel is visible. */
			dismiss_popover_outside(mx, my);
			last_title_id = -1;
			sm_open = 1;
			sm_hot = -1;
			full_redraw = 1;
			goto mouse_done;
		}
		if (dock_click_at(mx, my)) {
			last_title_id = -1;
			goto mouse_done;
		}
		if (!bar_status_hit(mx, my))
			dismiss_popover_outside(mx, my);
		last_title_id = -1;
		if (bar_status_hit(mx, my)) {
			open_control_panel();
		} else {
			int edges = 0;
			int idx = resize_hit((int)mx, (int)my, &edges);

			if (idx >= 0) {
				struct uwin *u = &wins[idx];
				int pmx = (int)mx, pmy = (int)my;

				u_wm_focus((unsigned int)idx);
				if (u->info.popover) {
					/* A popover has no title bar, close
					 * button or resize border; the app owns
					 * its content. */
				} else if (close_hit(&u->info, pmx, pmy)) {
					u_wm_close((unsigned int)idx);
					full_redraw = 1;
				} else if (edges) {
					begin_resize((unsigned int)idx, edges,
						     mx, my);
				} else if (pmy < u->info.y + WM_BORDER_W +
						 WM_TITLE_H) {
					if (prev_title_id == idx &&
					    now - last_title_ms <= WM_DBLCLICK_MS &&
					    iabs(pmx - last_title_x) <= WM_DBLCLICK_SLOP &&
					    iabs(pmy - last_title_y) <= WM_DBLCLICK_SLOP) {
						last_title_ms = 0;
						if (toggle_maximize(u,
						    (unsigned int)idx) != 0)
							bar_notice("resize failed");
					} else {
						last_title_id = idx;
						last_title_ms = now;
						last_title_x = pmx;
						last_title_y = pmy;
						drag_id = idx;
						drag_mx = pmx;
						drag_my = pmy;
						drag_dx = pmx - u->info.x;
						drag_dy = pmy - u->info.y;
						drag_moved = 0;
						u_wm_mouse_capture(1);
					}
				}
			}
		}
	} else if (down && was && resize_id >= 0) {
		struct uwin *u = &wins[resize_id];

		if (u->info.used)
			resize_window_drag(u, (unsigned int)resize_id, mx, my, 0);
		else {
			resize_id = -1;
			u_wm_mouse_capture(0);
		}
	} else if (down && was && drag_id >= 0) {
		struct uwin *u = &wins[drag_id];

		if (u->info.used) {
			int ox, oy, nx, ny;
			if (iabs((int)mx - drag_mx) >= WM_DRAG_START ||
			    iabs((int)my - drag_my) >= WM_DRAG_START)
				drag_moved = 1;

			/* A maximized or snapped window is restored as soon as
			 * the drag starts.  Keep the grab point at the same
			 * fraction of the title bar, so the restored (narrower)
			 * window stays under the pointer.  A click that does
			 * not move must leave it in place. */
			if (u->state != WIN_NORMAL && drag_moved) {
				unsigned int ow = u->info.w;
				int gx = drag_mx - u->info.x;
				int gy = drag_my - u->info.y;

				if (restore_window(u,
				    (unsigned int)drag_id) == 0) {
					if (ow)
						gx = gx * (int)u->info.w /
						     (int)ow;
					drag_dx = gx;
					drag_dy = gy;
				}
			}
			if (u->state == WIN_NORMAL) {
				ox = u->info.x;
				oy = u->info.y;
				nx = (int)mx - drag_dx;
				ny = (int)my - drag_dy;

				if (prefs.resist)
					resist_geom(u, drag_id, &nx, &ny);
				clamp_geom(u, &nx, &ny);
				if (nx != ox || ny != oy) {
					struct wm_present_info present;
					unsigned int i;

					u_wm_set_geom((unsigned int)drag_id,
						      nx, ny);
					u->info.x = nx;
					u->info.y = ny;
					if (u->info.focused) {
						move_window_pixels(u, ox, oy,
								   nx, ny);
					} else {
						present.count = 0;
						present.immediate = 1;
						add_rect(&present, ox, oy,
							 u->info.w, u->info.h);
						add_rect(&present, nx, ny,
							 u->info.w, u->info.h);
						if (u_wm_begin() == 0) {
							remap_window_contents();
							for (i = 0;
							     i < present.count; i++)
								draw_rect(
								  present.rect[i].x,
								  present.rect[i].y,
								  present.rect[i].w,
								  present.rect[i].h);
							wm_overlays(&present, 1);
							u_wm_present(&present);
						}
					}
				}
			}
		} else {
			drag_id = -1;
			u_wm_mouse_capture(0);
		}
	} else if (!down && was) {
		/* A throttled resize may still be behind the last pointer
		 * position; commit the final geometry before dropping it. */
		if (resize_id >= 0 && wins[resize_id].info.used)
			resize_window_drag(&wins[resize_id],
					   (unsigned int)resize_id, mx, my, 1);
		/* Dropping a window with the pointer on the left/right screen
		 * edge snaps it to that half; on the top edge it maximizes.
		 * The Settings app can turn edge snapping off, leaving the
		 * double-click maximize gesture alone. */
		if (prefs.snap && drag_id >= 0 && drag_moved &&
		    wins[drag_id].info.used &&
		    !(wins[drag_id].info.flags & WIN_F_DIALOG) &&
		    wins[drag_id].state == WIN_NORMAL) {
			struct uwin *u = &wins[drag_id];
			int st = WIN_NORMAL;

			if ((int)mx < WM_SNAP_EDGE)
				st = WIN_SNAP_LEFT;
			else if ((int)mx >= (int)fbw - WM_SNAP_EDGE)
				st = WIN_SNAP_RIGHT;
			else if ((int)my < WM_SNAP_EDGE)
				st = WIN_MAXIMIZED;
			if (st != WIN_NORMAL &&
			    place_window(u, (unsigned int)drag_id, st) != 0)
				bar_notice("resize failed");
		}
		drag_id = -1;
		resize_id = -1;
		u_wm_mouse_capture(0);
	}
mouse_done:
	dock_capture_update(mx, my, buttons);
	prev_buttons = buttons;
	update_cursor(mx, my);
}

static char *put_str(char *p, const char *s)
{
	while (*s)
		*p++ = *s++;
	return p;
}

static char *put_dec(char *p, unsigned int v)
{
	char b[10];
	unsigned int n = 0;

	do {
		b[n++] = (char)('0' + v % 10);
		v /= 10;
	} while (v);
	while (n)
		*p++ = b[--n];
	return p;
}

/* Expose the last interval in /share so the target can be measured without
 * a serial console. */
static void write_stats(void)
{
	char b[128], *p = b;
	unsigned int now = u_ticks_ms();

	p = put_str(p, "t=");
	p = put_dec(p, now / 1000);
	p = put_str(p, "s frames=");
	p = put_dec(p, stat_frames);
	p = put_str(p, " ms=");
	p = put_dec(p, stat_ms);
	p = put_str(p, " max=");
	p = put_dec(p, stat_max);
	p = put_str(p, " px=");
	p = put_dec(p, stat_px);
	p = put_str(p, " dock=");
	p = put_dec(p, stat_dock_px);
	p = put_str(p, "\n");
	u_syscall3(SYS_WRITE_FILE, (int)"/share/wmstats", (int)b,
		   (int)(p - b));
}

void _start(const char *arg)
{
	struct wm_screen_info si;
	struct wm_status st;
	unsigned int i;

	(void)arg;
	if (u_wm_attach(&si) != 0)
		u_exit(1);
	usurf_init(&screen, si.fb, si.width, si.height, si.pitch, si.bpp);
	screen.gpu = si.gpu;
	/* Any direct 16 bpp VRAM screen benefits from row staging and the dock
	 * slow paths: even a WC-mapped LFB has uncached reads. */
	screen.slow_vram = (si.gpu && si.bpp == 16) ? 1 : 0;
	uwm_slow_vram = screen.slow_vram;
	usurf_font_attach(&screen, "/ramfs/fonts/sans.ttf", 14);
	fbw = si.width;
	fbh = si.height;
	/* No wall_load() here: /data is a disk path, and during boot the read
	 * would sleep until the storage scan ends.  The boot_ready branch
	 * below loads it as soon as the disks are free. */
	for (i = 0; i < WM_MAX_WINDOWS; i++) {
		wins[i].info.used = 0;
		wins[i].mapped = 0;
	}
	full_redraw = 1;

	for (;;) {
		unsigned int t0, t1;

		if (u_wm_poll(&st) != 0)
			u_exit(1);
		if (!prefs_seen_valid || st.prefs_seq != prefs_seq_seen) {
			unsigned int old_bg = desktop_rgb;

			prefs = st.prefs;
			prefs_seq_seen = st.prefs_seq;
			prefs_seen_valid = 1;
			apply_prefs();
			if (old_bg != desktop_rgb)
				full_redraw = 1;
		}
		if (!settings_req_seen_valid) {
			settings_req_seen = st.settings_req_seq;
			settings_req_seen_valid = 1;
		} else if (st.settings_req_seq != settings_req_seen) {
			settings_req_seen = st.settings_req_seq;
			open_settings(st.settings_req_section);
		}
		/* Nothing is drawn before the first wallpaper attempt: wait for
		 * boot_ready, then for the storage scan to clear so /data is
		 * mounted and the wallpaper read cannot sleep behind the scan.
		 * The kernel is told to skip its boot compose wait so the
		 * background scan (which mounts /data) can start right away;
		 * the boot console stays until the first complete frame. */
		if (!wall_boot_seen) {
			if (!st.boot_ready) {
				u_sleep_ms(10);
				continue;
			}
			if (st.storage_busy) {
				if (!boot_defer_sent) {
					u_wm_boot_defer(1);
					boot_defer_sent = 1;
				}
				u_sleep_ms(10);
				continue;
			}
			wall_boot_seen = 1;
			wall_retries = 0;
			wall_retry_ms = u_ticks_ms() + 1000;
			wall_seq_seen = st.wallpaper_seq;
			wall_load();
			if (wall_ready)
				full_redraw = 1;
		}
		if (st.wallpaper_seq != wall_seq_seen) {
			wall_seq_seen = st.wallpaper_seq;
			wall_load();
			full_redraw = 1;
		}
		/* Retry for ten seconds for the deferred USB /data volume. */
		if (wall_boot_seen && !wall_ready && wall_retries < 10 &&
		    !st.storage_busy &&
		    (int)(u_ticks_ms() - wall_retry_ms) >= 0) {
			wall_retries++;
			wall_retry_ms += 1000;
			wall_load();
			if (wall_ready)
				full_redraw = 1;
		}
		/* Preferences live on /data like the wallpaper, so the same
		 * boot-order retry applies.  A missing file keeps the kernel's
		 * defaults (and any values a previous WM set). */
		if (st.boot_ready && !st.storage_busy && !prefs_boot_seen) {
			prefs_boot_seen = 1;
			prefs_retries = 0;
			prefs_retry_ms = u_ticks_ms() + 1000;
			if (prefs_load() == 0)
				prefs_loaded = 1;
		} else if (prefs_boot_seen && !prefs_loaded &&
			   prefs_retries < 10 && !st.storage_busy &&
			   (int)(u_ticks_ms() - prefs_retry_ms) >= 0) {
			prefs_retries++;
			prefs_retry_ms += 1000;
			if (prefs_load() == 0)
				prefs_loaded = 1;
		}
		if (st.full_redraw)
			full_redraw = 1;
		usurf_pixels = 0;
		t0 = u_ticks_ms();
		handle_mouse(&st);
		do_update(&st);
		if (st.boot_ready && boot_frame_presented &&
		    boot_term_spawned && wall_boot_seen)
			boot_welcome_sound();
		t1 = u_ticks_ms();
		stat_dock_px += dock_px;
		dock_px = 0;
		if (usurf_pixels) {
			unsigned int dt = t1 - t0;

			stat_frames++;
			stat_ms += dt;
			stat_px += usurf_pixels;
			if (dt > stat_max)
				stat_max = dt;
		}
		if (t1 - stat_last >= 2000) {
			stat_last = t1;
			if (stat_frames) {
				write_stats();
				stat_frames = stat_ms = stat_px = stat_max = 0;
				stat_dock_px = 0;
			}
		}
		u_sleep_ms(10);
	}
}
