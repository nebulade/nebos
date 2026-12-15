/* Window manager: fixed-size draggable terminal windows + a system bar. */
#ifndef WM_H
#define WM_H

#include "gfx.h"
#include "vga.h"
#include "sched.h"
#include "wm_abi.h"

#define MAX_WINDOWS WM_MAX_WINDOWS

/* Hard sanity bound for a canvas window (stops size arithmetic wrapping);
 * the framebuffer check below it is the real limit.  The old 1024 px cap
 * left a 1280x800 panel unable to enlarge a window past 1024. */
#define WM_WIN_MAX_W 2048
#define WM_WIN_MAX_H 2048

struct window {
	int used;
	int popover;             /* WIN_F_POPOVER: no chrome, anchored by the WM */
	/* Dialogs (WIN_F_DIALOG): transient for `parent`, a window of the same
	 * process; a modal one blocks the parent's input. */
	int dialog;
	int modal;
	int parent;              /* window index, -1 for a top-level window */
	/* The owner closed it while the WM was mid-frame: hidden from the WM,
	 * hit tests and focus; wm_server_supervise() frees it at a safe point. */
	int closing;
	int selected;            /* SYS_WIN_SELECT target of its owner */
	unsigned int vslot;      /* back buffer at USER_WIN_BASE + vslot * 4 MB */
	int x, y;                /* title bar top-left; may be negative */
	unsigned int pw, ph;     /* pixel size */
	char title[16];
	int focused;
	unsigned int pid;        /* owning process pid (0 = none) */
	/* Every window is a ring-3 canvas client. */
	int canvas_window;
	struct gfx_canvas canvas;
	/* Front canvas storage: VRAM surface when the backend supports window
	 * surfaces, else the RAM allocation behind canvas.px. */
	struct surface front_vram;
	int front_is_vram;
	unsigned short *back;
	unsigned int back_pages;
	unsigned short *pending_back;   /* new canvas waiting for the app ACK */
	unsigned int pending_pages;
	int resize_pending;
	unsigned int owner_cr3;
	int keys[16];
	unsigned int key_head, key_tail;
	struct wait_queue key_wq;
	/* Pointer press/release edges for a generic canvas window. */
	struct win_event ptr_events[8];
	unsigned int ptr_head, ptr_tail;
	/* Scroll accumulated while the pointer is over the content. */
	int scroll_x, scroll_y;
	/* Cursor shape over the content (enum cursor_shape), set by the app
	 * with SYS_WIN_SET_CURSOR. */
	int cursor;
	/* Content-relative damage union since the WM last ACKed a present. */
	unsigned int canvas_dmg_x, canvas_dmg_y;
	unsigned int canvas_dmg_w, canvas_dmg_h;
	/* Ring-3 WM content mapping/bookkeeping. */
	unsigned int content_gen; /* bumped when the content kind/session changes */
	unsigned int mapped_kind;
	unsigned int mapped_gen;
	unsigned int mapped_pages;
	const void *mapped_src;
};

/* Idle-loop services: these stay in the kernel even while the WM process is
 * stopped, so keyboard routing and kexec recovery keep working. */
void wm_pump_keyboard(void);
void wm_handle_kexec(void);
int  wm_spawn_terminal(void);

/* Kernel window server / ring-3 WM ABI (see wm_abi.h). */
void wm_server_init(void);
void wm_server_supervise(void);
int  wm_server_is_wm(void);
int  wm_server_frame_active(void);
int  wm_server_display_held(void);
int  wm_server_composed(void);
void wm_server_boot_release(void);
int  wm_server_can_reap(void);
int  wm_server_attach(struct wm_screen_info *out);
int  wm_server_info(unsigned int index, struct wm_window_info *out);
int  wm_server_map(unsigned int index, struct wm_map_info *out);
int  wm_server_ack(unsigned int index, unsigned int seq);
int  wm_server_focus(unsigned int index);
int  wm_server_set_geom(unsigned int index, int x, int y);
int  wm_server_create_term(void);
int  wm_server_close(unsigned int index);
int  wm_server_poll(struct wm_status *out);
int  wm_server_begin(void);
int  wm_server_present(const struct wm_present_info *in);
int  wm_server_canvas_blit(const struct wm_gfx_canvas *in);
int  wm_server_sync(void);
int  wm_server_win_create(const struct win_create *in, struct win_info *out);
int  wm_server_win_present(const struct wm_win_present *in);
int  wm_server_win_close(void);
int  wm_server_win_info(struct win_info *out);
int  wm_server_win_ack_resize(void);
int  wm_server_resize(unsigned int index, unsigned int cw, unsigned int ch,
		      int dx, int dy);
int  wm_server_key_poll(void);
int  wm_server_key_wait(unsigned int timeout_ms);
int  wm_server_win_pointer(struct win_pointer *out);
int  wm_server_win_event(struct win_event *out);
int  wm_server_win_scroll(struct win_scroll *out);
int  wm_server_win_resize_self(unsigned int cw, unsigned int ch);
int  wm_server_win_set_cursor(int shape);
int  wm_server_win_select(int id);
void wm_tables_init(void);
int  wm_server_set_cursor(int shape);
int  wm_server_set_pointer_capture(int on);
void wm_server_wallpaper_changed(void);
int  wm_server_prefs_get(struct wm_prefs *out);
int  wm_server_prefs_set(const struct wm_prefs *in);
int  wm_server_open_settings(unsigned int section);
void wm_server_boot_ready(void);
/* Ring-3 WM: defer kernel_main's boot compose wait while it waits for the
 * background wallpaper before its first frame. */
int wm_server_boot_defer(int on);
int wm_server_boot_deferred(void);
struct window *wm_focused_window(void);
int  wm_is_focused(const struct window *w);
void wm_request_redraw(void);

#endif
