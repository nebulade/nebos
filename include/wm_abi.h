/* Shared window-manager ABI: kernel <-> ring-3 WM.
 * Only plain types and syscall numbers live here; the kernel window state and
 * all font/pixel decisions stay elsewhere. */
#ifndef WM_ABI_H
#define WM_ABI_H

#define WM_MAX_WINDOWS 8

/* Shared chrome layout (the WM draws it, the kernel only stores geometry). */
#define WM_BAR_H   30
#define WM_BTN_X   132
#define WM_BTN_Y   5
#define WM_BTN_W   56
#define WM_BTN_H   20
/* The other top-bar buttons follow the terminal button. */
#define WM_BTN_GAP     6
#define WM_BTN_CLOCK_X (WM_BTN_X + WM_BTN_W + WM_BTN_GAP)
#define WM_BTN_CLOCK_Y WM_BTN_Y
#define WM_BTN_CLOCK_W 64
#define WM_BTN_CLOCK_H WM_BTN_H
#define WM_BTN_COLORS_X (WM_BTN_CLOCK_X + WM_BTN_CLOCK_W + WM_BTN_GAP)
#define WM_BTN_COLORS_Y WM_BTN_Y
#define WM_BTN_COLORS_W 72
#define WM_BTN_COLORS_H WM_BTN_H
#define WM_BTN_FILES_X (WM_BTN_COLORS_X + WM_BTN_COLORS_W + WM_BTN_GAP)
#define WM_BTN_FILES_Y WM_BTN_Y
#define WM_BTN_FILES_W 64
#define WM_BTN_FILES_H WM_BTN_H
#define WM_BTN_MINES_X (WM_BTN_FILES_X + WM_BTN_FILES_W + WM_BTN_GAP)
#define WM_BTN_MINES_Y WM_BTN_Y
#define WM_BTN_MINES_W 56
#define WM_BTN_MINES_H WM_BTN_H
#define WM_BTN_WEB_X (WM_BTN_MINES_X + WM_BTN_MINES_W + WM_BTN_GAP)
#define WM_BTN_WEB_Y WM_BTN_Y
#define WM_BTN_WEB_W 56
#define WM_BTN_WEB_H WM_BTN_H
#define WM_BTN_CARDS_X (WM_BTN_WEB_X + WM_BTN_WEB_W + WM_BTN_GAP)
#define WM_BTN_CARDS_Y WM_BTN_Y
#define WM_BTN_CARDS_W 56
#define WM_BTN_CARDS_H WM_BTN_H
#define WM_BTN_GALLERY_X (WM_BTN_CARDS_X + WM_BTN_CARDS_W + WM_BTN_GAP)
#define WM_BTN_GALLERY_Y WM_BTN_Y
#define WM_BTN_GALLERY_W 72
#define WM_BTN_GALLERY_H WM_BTN_H
#define WM_BTN_CHAT_X (WM_BTN_GALLERY_X + WM_BTN_GALLERY_W + WM_BTN_GAP)
#define WM_BTN_CHAT_Y WM_BTN_Y
#define WM_BTN_CHAT_W 56
#define WM_BTN_CHAT_H WM_BTN_H
#define WM_BTN_DISKS_X (WM_BTN_CHAT_X + WM_BTN_CHAT_W + WM_BTN_GAP)
#define WM_BTN_DISKS_Y WM_BTN_Y
#define WM_BTN_DISKS_W 64
#define WM_BTN_DISKS_H WM_BTN_H
#define WM_BTN_PROCESS_X (WM_BTN_DISKS_X + WM_BTN_DISKS_W + WM_BTN_GAP)
#define WM_BTN_PROCESS_Y WM_BTN_Y
#define WM_BTN_PROCESS_W 56
#define WM_BTN_PROCESS_H WM_BTN_H
/* Right edge of the launcher buttons: the notice text and the right-aligned
 * status (clock, sensors, power) never draw left of it. */
#define WM_BTN_END_X (WM_BTN_PROCESS_X + WM_BTN_PROCESS_W)
#define WM_TITLE_H 22
#define WM_CLOSE_W 16
/* No visible frame: the title bar and content start at the window origin. */
#define WM_BORDER_W 0
/* Invisible resize band around a normal window: WM_RESIZE_IN px inside the
 * outer edge and WM_RESIZE_OUT px outside it.  Presses in the inside part
 * are not routed to the window content; the whole band starts a resize. */
#define WM_RESIZE_IN  1
#define WM_RESIZE_OUT 3

/* Keep at least this much of the title bar on-screen when a window is dragged
 * past an edge, so it can always be grabbed and brought back. */
#define WM_DRAG_VISIBLE 48

/* Fixed user virtual addresses for the WM's mappings.  The shadow is one
 * mapping; each window gets a private content slot large enough for a
 * full-screen RGB565 canvas (1280x1024 minus the chrome is ~2.5 MB). */
#define WM_SHADOW_VA        0x58000000u
#define WM_CONTENT_VA_BASE  0x59000000u
#define WM_CONTENT_SLOT     0x00400000u   /* 4 MB per window */

/* Window content kind. */
#define WM_KIND_NONE 0
#define WM_KIND_GFX  1

/* Canvas-window flags (struct win_create.flags).  A popover is chromeless,
 * always on top and anchored by the WM under the top-bar network icon; its
 * canvas fills the whole window rectangle. */
#define WIN_F_POPOVER   0x1u

struct wm_screen_info {
	unsigned int width;
	unsigned int height;
	unsigned int pitch;
	unsigned int bpp;
	unsigned int bytes;
	void *fb;
};

struct wm_mouse_info {
	unsigned int x;
	unsigned int y;
	unsigned int buttons;      /* bit0 left, bit1 right, bit2 middle */
};

struct wm_status {
	struct wm_mouse_info mouse;
	unsigned int full_redraw;
	unsigned int boot_ready;   /* storage is mounted; spawn the first terminal */
	unsigned int kexec_busy;
	unsigned int kexec_progress;
	unsigned int kexec_total;
	/* Panel backlight, for the WM's brightness OSD.  seq changes on every
	 * key/command adjustment; level is 0 when no PWM was found. */
	unsigned int backlight_present;
	unsigned int backlight_level;
	unsigned int backlight_seq;
};

struct wm_window_info {
	unsigned int used;
	unsigned int focused;
	unsigned int pid;
	unsigned int popover;      /* WIN_F_POPOVER: no title bar, drawn on top */
	int x, y;
	unsigned int w, h;         /* outer window rectangle */
	unsigned int content_w, content_h;
	unsigned int dirty;
	unsigned int dirty_seq;
	unsigned int dmg_x, dmg_y, dmg_w, dmg_h; /* content-relative pixels */
	unsigned int content_gen;
	char title[16];
};

/* SYS_WIN_PRESENT argument: the content-relative part of the canvas that
 * changed since the last present.  w == 0 or h == 0 means the whole canvas,
 * so a caller that does not track damage keeps the old behaviour. */
struct wm_win_present {
	unsigned int x, y, w, h;
};

struct wm_map_info {
	void *va;
	unsigned int kind;
	unsigned int w, h;
	unsigned int stride;       /* bytes per row for gfx, cells*2 for text */
	unsigned int generation;
};

struct wm_rect {
	int x, y;
	unsigned int w, h;
};

struct wm_present_info {
	unsigned int count;        /* 0..4 */
	unsigned int immediate;    /* 1: flush now (drag); 0: budgeted */
	struct wm_rect rect[4];
};

struct wm_geom {
	int x, y;
};

struct wm_size {
	unsigned int w, h;
};

/* Generic canvas-window client API (gfx commands own their own window). */
struct win_create {
	unsigned int w, h;
	unsigned int flags;        /* WIN_F_* */
	char title[16];
};

struct win_info {
	void *fb;                  /* mapped RGB565 back buffer */
	unsigned int width, height;
	unsigned int id;
};

/* Pointer input for generic canvas windows.  The ring-3 WM queues press and
 * release edges; the command polls the current position for hover and drags. */
struct win_pointer {
	int x, y;                  /* relative to the canvas, may be outside */
	unsigned int buttons;      /* bit0 left, bit1 right, bit2 middle */
	unsigned int inside;       /* pointer is over this window's content */
	unsigned int focused;
};

/* Scroll accumulated for this window since the previous call, in pixels.
 * Positive dy means later content (wheel down under natural scrolling). */
struct win_scroll {
	int dx, dy;
};

#define WIN_EV_POINTER_DOWN 1
#define WIN_EV_POINTER_UP   2

struct win_event {
	unsigned int type;         /* WIN_EV_POINTER_* */
	int x, y;                  /* content-relative */
	unsigned int buttons;      /* buttons after the event */
};

#endif
