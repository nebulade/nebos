/* Shared window-manager ABI: kernel <-> ring-3 WM.
 * Only plain types and syscall numbers live here; the kernel window state and
 * all font/pixel decisions stay elsewhere. */
#ifndef WM_ABI_H
#define WM_ABI_H

/* Windows on screen at once, dialogs included.  The kernel table is
 * page-allocated (not BSS) and the WM content slots below stay under
 * USER_HEAP_BASE. */
#define WM_MAX_WINDOWS 12
/* Canvas windows one process may own: its main window plus dialogs.  Each
 * gets its own back-buffer slot at USER_WIN_BASE + n * 4 MB. */
#define WM_PROC_WINDOWS 4

/* Shared chrome layout (the WM draws it, the kernel only stores geometry). */
#define WM_BAR_H   30
/* The WM's start button is the NebOS banner at the top left; it opens the
 * start menu.  The bar notice and the right-aligned status area (clock,
 * sensors, network, power) never draw left of this edge. */
#define WM_BAR_LEFT_END 160
#define WM_TITLE_H 22
#define WM_CLOSE_W 16
/* One-pixel raised frame: the title bar and content start this far inside the
 * window rectangle.  The WM paints the bevel (lit top/left, shaded
 * bottom/right, like an ngui button) in the border ring. */
#define WM_BORDER_W 1
/* Invisible resize band around a normal window: WM_RESIZE_IN px inside the
 * outer edge and WM_RESIZE_OUT px outside it.  Presses in the inside part
 * are not routed to the window content; the whole band starts a resize. */
#define WM_RESIZE_IN  1
#define WM_RESIZE_OUT 4
/* Corner grab squares reach this far inside the window along both edges, so
 * the diagonal resize is easier to hit than the thin edge band. */
#define WM_CORNER_IN  12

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

/* Settings sections.  The control-center popover's pills ask the WM to open
 * one of these in the Settings app, and the app's sidebar uses the same
 * order. */
#define WM_SETTINGS_NETWORK    0
#define WM_SETTINGS_POWER      1
#define WM_SETTINGS_DATETIME   2
#define WM_SETTINGS_APPEARANCE 3
#define WM_SETTINGS_WINDOWS    4
#define WM_SETTINGS_ABOUT      5
#define WM_SETTINGS_POINTER    6
#define WM_SETTINGS_COUNT      7

/* Persistent window-manager and pointer preferences.  The Settings app
 * writes this structure to a small file on /data (or /share before the data
 * volume is mounted) and pushes it through SYS_WM_PREFS, so a running WM and
 * the input layer apply the change immediately and a restarted WM can
 * restore it. */
#define WM_DEFAULT_BG_RGB 0x202030u

/* Pointer settings.  A zero speed means "use the default", so a prefs file
 * written before these fields existed still loads; acceleration has a valid
 * zero (off), so only the built-in defaults use PTR_ACCEL_DEF. */
#define PTR_SPEED_DEF		32u	/* 32 = 2x, 16 = 1:1 */
#define PTR_SPEED_MIN		4u
#define PTR_SPEED_MAX		48u
#define PTR_ACCEL_MAX		10u
#define PTR_ACCEL_DEF		3u
#define PTR_SCROLL_OFF		0u
#define PTR_SCROLL_TWOFINGER	2u
#define PTR_SCROLL_NATURAL	4u	/* ORed into ptr_scroll */

struct wm_prefs {
	unsigned int snap;         /* 1 = snap to screen edges on drop */
	unsigned int resist;       /* 1 = edge resistance while dragging */
	unsigned int bg_rgb;       /* desktop colour without a wallpaper */
	unsigned int ptr_speed;    /* 4..48, 16 = 1:1 */
	unsigned int ptr_accel;    /* 0..10, 0 = off */
	unsigned int ptr_scroll;   /* PTR_SCROLL_* */
};

#define WM_PREFS_MAGIC   "NBSET1\0\0"
#define WM_PREFS_VERSION 2u
#define WM_PREFS_DATA    "/data/SETTINGS.CFG"
#define WM_PREFS_SHARE   "/share/settings.cfg"
/* The WM writes the requested section here before focusing an already
 * running Settings window; the app polls it and switches panes. */
#define WM_SETTINGS_REQUEST "/share/settings.req"

struct wm_prefs_file {
	char magic[8];
	unsigned int version;
	struct wm_prefs prefs;
};

/* Canvas-window flags (struct win_create.flags).  A popover is chromeless,
 * always on top and anchored by the WM under the top-bar network icon; its
 * canvas fills the whole window rectangle.
 *
 * A dialog is a normal titled window of the same process that is transient
 * for `struct win_create.parent` (another window of the caller): the kernel
 * centres it on the parent, the WM always stacks it above the parent, does
 * not offer resize/maximize/snap for it and leaves it out of Alt+Tab, and
 * its title-bar close button queues WIN_EV_CLOSE instead of killing the
 * process.  A modal dialog (WIN_F_MODAL, implies WIN_F_DIALOG) also blocks
 * the parent: focus requests for the parent go to the dialog, and the
 * parent gets no pointer presses, hover, scroll or keys while it is open. */
#define WIN_F_POPOVER   0x1u
#define WIN_F_DIALOG    0x2u
#define WIN_F_MODAL     0x4u

struct wm_screen_info {
	unsigned int width;
	unsigned int height;
	unsigned int pitch;
	unsigned int bpp;
	unsigned int bytes;
	void *fb;
	unsigned int gpu;          /* screen is a VRAM surface with engine ops */
	unsigned int uncached;     /* direct screen LFB is uncached (slow CPU px) */
};

/* Accelerated screen-surface operations (WM only).  The kernel clips to the
 * screen and runs them on the 2D engine when the screen is a VRAM surface;
 * a nonzero return means the WM should use its CPU path instead. */
struct wm_gfx_fill {
	int x, y;
	unsigned int w, h;
	unsigned int rgb;
};
struct wm_gfx_copy {
	int dx, dy, sx, sy;
	unsigned int w, h;
};
struct wm_gfx_canvas {
	unsigned int index;
	int x0, y0;                /* window content origin */
	int cx, cy;                /* screen clip rectangle */
	unsigned int cw, ch;
};

struct wm_mouse_info {
	unsigned int x;
	unsigned int y;
	unsigned int buttons;      /* bit0 left, bit1 right, bit2 middle */
};

/* WM input events queued in struct wm_status.  Alt+Tab/Shift+Alt+Tab are
 * small event codes; a runner key is WM_CHORD_KEY | <key code>. */
#define WM_CHORD_QUEUE 16
#define WM_CHORD_NEXT 1   /* Alt+Tab: next window in MRU order */
#define WM_CHORD_PREV 2   /* Shift+Alt+Tab: previous window */
#define WM_CHORD_KEY  0x80000000u

/* Raw key codes forwarded to the app runner.  The values match the kernel's
 * IO_KEY_* codes (static assertions in kernel/wm.c keep them in sync). */
#define WM_RUNNER_KEY_LEFT      0x100
#define WM_RUNNER_KEY_RIGHT     0x101
#define WM_RUNNER_KEY_UP        0x102
#define WM_RUNNER_KEY_DOWN      0x103
#define WM_RUNNER_KEY_PAGE_UP   0x104
#define WM_RUNNER_KEY_PAGE_DOWN 0x105
#define WM_RUNNER_KEY_HOME      0x106
#define WM_RUNNER_KEY_END       0x107
#define WM_RUNNER_KEY_DELETE    0x108

struct wm_status {
	struct wm_mouse_info mouse;
	unsigned int full_redraw;
	unsigned int boot_ready;   /* userland may start; spawn the first terminal */
	unsigned int kexec_busy;
	unsigned int kexec_progress;
	unsigned int kexec_total;
	/* Panel backlight, for the WM's brightness OSD.  seq changes on every
	 * key/command adjustment; level is 0 when no PWM was found. */
	unsigned int backlight_present;
	unsigned int backlight_level;
	unsigned int backlight_seq;
	/* Bumped when a client installs a new wallpaper (SYS_WM_WALLPAPER);
	 * the WM reloads its copy when this changes. */
	unsigned int wallpaper_seq;
	/* Current preferences and a change counter (SYS_WM_PREFS). */
	unsigned int prefs_seq;
	struct wm_prefs prefs;
	/* A client asked the WM to open Settings at a section
	 * (SYS_WM_OPEN_SETTINGS); the sequence makes every request visible. */
	unsigned int settings_req_seq;
	unsigned int settings_req_section;
	/* WM input events (Alt+Tab chords and app-runner keys).  The WM has no
	 * window key queue of its own, so the kernel consumes them and
	 * publishes the events here.  chord_head is a monotonic write
	 * counter: the event at position n lives in
	 * chord_keys[n % WM_CHORD_QUEUE].  alt_down lets the WM commit the
	 * Alt+Tab selection when Alt is released. */
	unsigned int alt_down;
	unsigned int chord_head;
	unsigned int chord_keys[WM_CHORD_QUEUE];
	/* 1 while the kernel is grabbing keys for the WM's app runner.  The
	 * Win/Super key toggles it; the WM mirrors this flag and draws the
	 * centered input panel.  Enter/Esc also release the grab. */
	unsigned int runner_active;
	/* 1 while a storage scan (boot, deferred USB, `storage`) or a format
	 * owns the disks: a disk-path file call would sleep until it ends.
	 * The WM defers its /data wallpaper and settings reads until 0, so
	 * its loop never blocks behind the boot scan. */
	unsigned int storage_busy;
};

/* Wallpaper file: one header followed by tightly packed RGB565 pixels,
 * width * height * 2 bytes.  The viewer pre-scales to at most 1440x810 and
 * the WM stretches the stored image to the framebuffer, so no image decoder
 * is linked into the WM.  The installed data volume wins over the RAM copy. */
#define WM_WALLPAPER_MAGIC "NBWAL1\0"
#define WM_WALLPAPER_DATA  "/data/WALLPAPR.BIN"
#define WM_WALLPAPER_SHARE "/share/wallpaper"
#define WM_WALLPAPER_MAX_W 1440
#define WM_WALLPAPER_MAX_H 810

struct wm_wallpaper_hdr {
	char magic[8];
	unsigned int width;
	unsigned int height;
	unsigned int reserved;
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
	unsigned int flags;        /* WIN_F_DIALOG / WIN_F_MODAL */
	int parent;                /* dialog's parent window index, -1 */
	unsigned int blocked;      /* a modal dialog is open on this window */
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
	unsigned int vram;         /* 1: canvas lives in a VRAM surface */
};

struct wm_rect {
	int x, y;
	unsigned int w, h;
};

#define WM_PRESENT_RECT_MAX 16
struct wm_present_info {
	unsigned int count;        /* 0..WM_PRESENT_RECT_MAX */
	unsigned int immediate;    /* 1: flush now (drag); 0: budgeted */
	struct wm_rect rect[WM_PRESENT_RECT_MAX];
};

struct wm_geom {
	int x, y;
};

struct wm_size {
	unsigned int w, h;
	/* New window origin minus the old one, in screen pixels.  The kernel
	 * carries the previous front canvas over anchored by this delta, so a
	 * left/top edge drag keeps the content in place instead of sliding it
	 * or blanking it until the client repaints. */
	int dx, dy;
};

/* Generic canvas-window client API (gfx commands own their own window). */
struct win_create {
	unsigned int w, h;
	unsigned int flags;        /* WIN_F_* */
	char title[16];
	unsigned int parent;       /* WIN_F_DIALOG: parent window id */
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
/* The title-bar close button of a dialog was pressed: the app decides
 * (usually the same as Cancel) and closes the window itself. */
#define WIN_EV_CLOSE        3

struct win_event {
	unsigned int type;         /* WIN_EV_POINTER_* */
	int x, y;                  /* content-relative */
	unsigned int buttons;      /* buttons after the event */
	unsigned int button;       /* button that changed: bit0 left, bit1 right */
};

#endif
