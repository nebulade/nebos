/* Kernel window server for the ring-3 WM: window bookkeeping, canvas
 * mapping/presentation and input routing.  There is no in-kernel WM. */

#include "wm.h"
#include "cpu.h"
#include "cursor_abi.h"
#include "backlight.h"
#include "bootcon.h"
#include "blit.h"
#include "init.h"
#include "io.h"
#include "kexec.h"
#include "mm.h"
#include "mouse.h"
#include "netkexec.h"
#include "netlog.h"
#include "paging.h"
#include "payload.h"
#include "process.h"
#include "serial.h"
#include "timer.h"
#include "vga.h"
#include "vfs.h"
#include "fatformat.h"

/* Page-allocated by wm_tables_init() right after paging (not BSS: the
 * kernel image has to stay below its 0x9C000 wall). */
static struct window *windows;
static int wm_full_redraw;

_Static_assert(USER_WIN_BASE + USER_WIN_RANGE <= WM_SHADOW_VA,
	       "per-process canvas slots overlap the WM shadow mapping");
_Static_assert(WM_CONTENT_VA_BASE + WM_CONTENT_SLOT * WM_MAX_WINDOWS <=
	       USER_HEAP_BASE, "WM content slots overlap the user heap");
static unsigned int wm_content_seq;

static unsigned int wm_next_content_gen(void)
{
	if (++wm_content_seq == 0)
		wm_content_seq++;
	return wm_content_seq;
}

/* Content pointer routing for canvas windows.  wm_server_poll() is
 * called by the ring-3 WM every loop, so it is the cheapest place to turn the
 * sampled mouse state into press/release edges. */
static unsigned int wm_ptr_buttons;
/* SYS_WM_SET_CURSOR: the WM's shape for its own chrome (resize border,
 * title-bar drag, launchers), or CURSOR_NO_OVERRIDE. */
static int wm_cursor_override = CURSOR_NO_OVERRIDE;
/* The WM owns the pointer while it drags or resizes a window: no pointer
 * events reach canvas clients and SYS_WIN_POINTER reports no buttons. */
static int wm_pointer_owned;
static int wm_ptr_capture = -1;

/* Ring-3 WM lifecycle.  Init is the only creator: the attach auth below
 * admits an init child named "wm"; the kernel never starts a WM itself. */
static unsigned int wm_pid;
static unsigned int wm_cr3;
static int wm_attached;
static int wm_frame_active;
static int wm_first_frame;
static int wm_boot_ready;
static int wm_boot_defer;
/* Boot-time display hold: from wm_server_init() until kernel_main calls
 * wm_server_boot_release(), WM presents only queue damage in the shadow and
 * the boot console stays on the LFB.  The release copies the composed
 * desktop (bar, bootscan window, first terminal) in one pass, so the screen
 * never shows a half-flushed first frame while kernel_main runs the
 * non-preemptible USB bring-up. */
static int wm_boot_hold;
/* The current WM's output has replaced the boot console on the LFB. */
static int wm_shown;
static unsigned int wm_wallpaper_seq;
/* Settings live here so they survive a WM restart; the Settings app and the
 * WM exchange them through SYS_WM_PREFS.  Defaults match the old hardcoded
 * ring-3 WM behaviour. */
static struct wm_prefs wm_prefs = {
	1, 1, WM_DEFAULT_BG_RGB, PTR_SPEED_DEF, PTR_ACCEL_DEF, PTR_SCROLL_OFF
};
static unsigned int wm_prefs_seq;
static unsigned int wm_settings_req_seq;
static unsigned int wm_settings_req_section;
static unsigned int wm_last_seen;

/* Alt+Tab chords and app-runner keys are routed to the WM through struct
 * wm_status: the WM is not a window, so it has no key queue of its own.
 * This ring decouples the 2 ms keyboard pump from the WM's 10 ms poll. */
static unsigned int wm_chord_head;
static unsigned int wm_chord_keys[WM_CHORD_QUEUE];
/* 1 while the Win/Super runner has grabbed the keyboard.  The WM mirrors
 * this through wm_status.runner_active. */
static int wm_runner_active;

_Static_assert(IO_KEY_LEFT == WM_RUNNER_KEY_LEFT, "runner key ABI");
_Static_assert(IO_KEY_RIGHT == WM_RUNNER_KEY_RIGHT, "runner key ABI");
_Static_assert(IO_KEY_UP == WM_RUNNER_KEY_UP, "runner key ABI");
_Static_assert(IO_KEY_DOWN == WM_RUNNER_KEY_DOWN, "runner key ABI");
_Static_assert(IO_KEY_PAGE_UP == WM_RUNNER_KEY_PAGE_UP, "runner key ABI");
_Static_assert(IO_KEY_PAGE_DOWN == WM_RUNNER_KEY_PAGE_DOWN, "runner key ABI");
_Static_assert(IO_KEY_HOME == WM_RUNNER_KEY_HOME, "runner key ABI");
_Static_assert(IO_KEY_END == WM_RUNNER_KEY_END, "runner key ABI");
_Static_assert(IO_KEY_DELETE == WM_RUNNER_KEY_DELETE, "runner key ABI");

static void wm_chord_push(unsigned int event)
{
	wm_chord_keys[wm_chord_head % WM_CHORD_QUEUE] = event;
	wm_chord_head++;
}

static inline unsigned int irq_save_disable(void)
{
	unsigned int flags;
	__asm__ volatile ("pushfl; popl %0; cli" : "=r"(flags));
	return flags;
}

static inline void irq_restore(unsigned int flags)
{
	__asm__ volatile ("pushl %0; popfl" :: "r"(flags));
}

static inline void invlpg_va(unsigned int va)
{
	__asm__ volatile ("invlpg (%0)" : : "r"(va) : "memory");
}

static void wm_server_wm_died(void);
static void wm_focus_index(unsigned int idx);
static void wm_focus_top(void);
static void wm_close_window(unsigned int idx);
static void wm_clamp_window(struct window *w, int nx, int ny);
static void wm_server_unmap_index(unsigned int idx);
static int wm_window_at(int px, int py);
static int wm_resize_target(int px, int py, int *edges);

/* Content origin: a normal window has a one-pixel raised frame, so its
 * content starts one frame pixel plus one title bar below the window origin;
 * a popover is a flat chromeless panel whose canvas fills the window. */
void wm_tables_init(void)
{
	unsigned int bytes = sizeof(struct window) * MAX_WINDOWS;
	unsigned int pages = (bytes + PAGE_SIZE - 1) / PAGE_SIZE, i;
	unsigned char *p;

	if (windows)
		return;
	p = (unsigned char *)mm_alloc_pages(pages);
	if (!p) {
		serial_puts(SERIAL_COM1, "wm: no memory for the window table\n");
		return;
	}
	for (i = 0; i < pages * PAGE_SIZE; i++)
		p[i] = 0;
	windows = (struct window *)p;
	for (i = 0; i < MAX_WINDOWS; i++)
		windows[i].parent = -1;
}

/* A window that is on screen: not a free slot and not waiting for its
 * deferred free. */
static int wm_live(unsigned int i)
{
	return windows[i].used && !windows[i].closing;
}

static unsigned int win_va(const struct window *w)
{
	return USER_WIN_BASE + w->vslot * USER_WIN_SLOT;
}

/* The caller's current window for the implicit-window syscalls: the one it
 * selected with SYS_WIN_SELECT, else its primary (first top-level) window,
 * else any of its windows. */
static int wm_cur_window(void)
{
	unsigned int pid, i;
	int prim = -1, any = -1;

	if (!windows || !current_proc())
		return -1;
	pid = current_proc()->pid;
	if (!pid)
		return -1;
	for (i = 0; i < MAX_WINDOWS; i++) {
		if (!wm_live(i) || windows[i].pid != pid)
			continue;
		if (windows[i].selected)
			return (int)i;
		if (!windows[i].dialog && prim < 0)
			prim = (int)i;
		if (any < 0)
			any = (int)i;
	}
	return prim >= 0 ? prim : any;
}

/* The modal dialog open on window idx, or -1. */
static int wm_modal_child(int idx)
{
	unsigned int i;

	for (i = 0; i < MAX_WINDOWS; i++)
		if (wm_live(i) && windows[i].modal && windows[i].parent == idx)
			return (int)i;
	return -1;
}

static int wm_blocked(int idx)
{
	return idx >= 0 && wm_modal_child(idx) >= 0;
}

/* Follow a chain of modal dialogs: the window that takes focus (and input)
 * in place of idx. */
static int wm_modal_top(int idx)
{
	unsigned int n;

	for (n = 0; n < MAX_WINDOWS; n++) {
		int m = wm_modal_child(idx);

		if (m < 0)
			break;
		idx = m;
	}
	return idx;
}

/* Wake every window of w's owner: an app with dialogs may be parked in
 * SYS_WIN_KEY_WAIT on another of its windows. */
static void wm_wake_owner(struct window *w)
{
	unsigned int i;

	for (i = 0; i < MAX_WINDOWS; i++)
		if (windows[i].used && windows[i].pid == w->pid)
			wait_wake_one(&windows[i].key_wq);
}

/* Front-to-back stacking, the same as the ring-3 WM's build_order():
 * popovers, then the top-level windows (the one whose dialog branch has the
 * focus first, the rest in descending slot order), every window preceded by
 * its own dialogs (again the focused branch first).  A dialog whose parent
 * is gone counts as top-level. */
static int wm_is_root(unsigned int i)
{
	int p = windows[i].parent;

	return !windows[i].dialog || p < 0 || p >= (int)MAX_WINDOWS ||
	       !wm_live((unsigned int)p);
}

static unsigned int wm_emit(int idx, int *order, unsigned int n,
			    const unsigned char *onpath, int depth)
{
	unsigned int i;

	if (depth < 4) {
		for (i = 0; i < MAX_WINDOWS; i++)
			if (wm_live(i) && windows[i].dialog &&
			    windows[i].parent == idx && onpath[i])
				n = wm_emit((int)i, order, n, onpath, depth + 1);
		for (i = MAX_WINDOWS; i-- > 0;)
			if (wm_live(i) && windows[i].dialog &&
			    windows[i].parent == idx && !onpath[i])
				n = wm_emit((int)i, order, n, onpath, depth + 1);
	}
	if (n < MAX_WINDOWS)
		order[n++] = idx;
	return n;
}

static unsigned int wm_order(int *order)
{
	unsigned char onpath[MAX_WINDOWS];
	unsigned int i, n = 0, d;
	int f = -1;

	for (i = 0; i < MAX_WINDOWS; i++) {
		onpath[i] = 0;
		if (wm_live(i) && windows[i].focused && !windows[i].popover)
			f = (int)i;
	}
	/* Mark the focused window and its ancestors. */
	for (d = 0; f >= 0 && d < MAX_WINDOWS && !onpath[f]; d++) {
		onpath[f] = 1;
		if (wm_is_root((unsigned int)f))
			break;
		f = windows[f].parent;
	}
	for (i = 0; i < MAX_WINDOWS; i++)
		if (wm_live(i) && windows[i].popover && n < MAX_WINDOWS)
			order[n++] = (int)i;
	for (i = 0; i < MAX_WINDOWS; i++)
		if (wm_live(i) && !windows[i].popover && wm_is_root(i) &&
		    onpath[i])
			n = wm_emit((int)i, order, n, onpath, 0);
	for (i = MAX_WINDOWS; i-- > 0;)
		if (wm_live(i) && !windows[i].popover && wm_is_root(i) &&
		    !onpath[i])
			n = wm_emit((int)i, order, n, onpath, 0);
	return n;
}

static int win_content_x(const struct window *w)
{
	return w->x + (w->popover ? 0 : WM_BORDER_W);
}

static int win_content_y(const struct window *w)
{
	return w->y + (w->popover ? 0 : WM_BORDER_W + WM_TITLE_H);
}

void wm_request_redraw(void)
{
	wm_full_redraw = 1;
}

struct window *wm_focused_window(void)
{
	unsigned int i;

	if (!windows)
		return (void *)0;
	for (i = 0; i < MAX_WINDOWS; i++)
		if (windows[i].used && windows[i].focused)
			return &windows[i];
	return (void *)0;
}

int wm_is_focused(const struct window *w)
{
	return w->focused;
}

/* ---- Ring-3 WM ABI ---------------------------------------------------- */

int wm_server_is_wm(void)
{
	return wm_attached && current_proc()->pid == wm_pid;
}

int wm_server_frame_active(void)
{
	return wm_frame_active;
}

int wm_server_display_held(void)
{
	return wm_boot_hold;
}

/* The WM has composited every window's latest frame into the shadow and
 * queued it: no frame is open and no canvas has unacknowledged content (the
 * WM acks a window inside the frame that draws it, or right after the
 * present of a full redraw). */
int wm_server_composed(void)
{
	unsigned int i;

	if (!windows || !wm_attached || !wm_first_frame || wm_frame_active)
		return 0;
	for (i = 0; i < MAX_WINDOWS; i++)
		if (wm_live(i) && windows[i].canvas_window &&
		    windows[i].canvas.seq != windows[i].canvas.drawn)
			return 0;
	return 1;
}

/* Copy the whole shadow at once and retire the boot console: the first
 * picture of a WM is complete, never the top part of a budgeted flush. */
static void wm_show_display(void)
{
	wm_shown = 1;
	bootcon_set_enabled(0);
	if (vga_screen_direct()) {
		blit_present_rect(0, 0, vga_fb_width(), vga_fb_height());
		return;
	}
	vga_fb_mark_dirty_rect(0, vga_fb_height());
	vga_fb_flush();
}

void wm_server_boot_release(void)
{
	if (!wm_boot_hold)
		return;
	wm_boot_hold = 0;
	/* A WM that has not drawn yet keeps the console until its first
	 * present (see wm_server_present). */
	if (wm_attached && wm_first_frame)
		wm_show_display();
}

/* Safe point for freeing another window's canvas: the WM is not between
 * SYS_WM_INFO/MAP and PRESENT.  A ring-3 WM sleeps at the end of every loop;
 * the kernel fallback has no cached mappings. */
int wm_server_can_reap(void)
{
	if (wm_frame_active)
		return 0;
	return !wm_attached || process_is_sleeping(wm_pid);
}

static void wm_server_unmap_index(unsigned int idx)
{
	struct window *w = &windows[idx];
	unsigned int va, i;

	if (!wm_cr3 || idx >= MAX_WINDOWS || !w->mapped_pages)
		return;
	va = WM_CONTENT_VA_BASE + idx * WM_CONTENT_SLOT;
	paging_release_user_range(wm_cr3, va, WM_CONTENT_SLOT, 0);
	for (i = 0; i < w->mapped_pages; i++)
		invlpg_va(va + i * PAGE_SIZE);
	w->mapped_kind = WM_KIND_NONE;
	w->mapped_gen = 0;
	w->mapped_pages = 0;
	w->mapped_src = 0;
}


/* Window front canvas: prefer a VRAM surface on a direct-mode 16 bpp screen
 * so the WM composites it with a 2D-engine copy; otherwise a RAM gfx_canvas.
 * Each VRAM surface has its backend-aligned row pitch, which may be padded
 * past w * 2; the WM mappings and copies use that pitch, while all logical
 * dimensions and clipped rectangles stay in pixels. */
static int wm_front_alloc(struct gfx_canvas *c, struct surface *front,
			  int *is_vram, unsigned int w, unsigned int h)
{
	*is_vram = 0;
	front->px = 0;
	front->vram = 0;
	if (vga_screen_direct() && vga_fb_bpp() == 16 &&
	    (blit->caps & BLIT_CAP_VRAM_WINDOWS) &&
	    blit_vram_surface(front, w, h, 16) == 0) {
		if (front->pitch >= w * 2u &&
		    (unsigned long)front->pitch * h <= WM_CONTENT_SLOT) {
			c->px = (unsigned short *)front->px;
			c->w = w;
			c->h = h;
			c->seq = 1;
			c->drawn = 0;
			if (blit_vram_fill(front, 0) != 0) {
				unsigned int i, n = front->pitch * h / 2u;

				for (i = 0; i < n; i++)
					c->px[i] = 0;
			}
			*is_vram = 1;
			return 0;
		}
		blit_vram_release(front);
	}
	return gfx_alloc(c, w, h);
}

static void wm_front_free(struct gfx_canvas *c, struct surface *front,
			  int is_vram)
{
	if (is_vram) {
		blit_vram_release(front);
		c->px = 0;
		c->w = c->h = 0;
		c->seq = c->drawn = 0;
		return;
	}
	gfx_free(c);
}

static void wm_copy_canvas_rect(unsigned char *dst, unsigned int dst_pitch,
				const unsigned char *src, unsigned int src_pitch,
				unsigned int x, unsigned int y,
				unsigned int rw, unsigned int rh)
{
	unsigned int row;

	for (row = 0; row < rh; row++) {
		unsigned short *d = (unsigned short *)(dst +
			(unsigned long)(y + row) * dst_pitch) + x;
		const unsigned short *s = (const unsigned short *)(src +
			(unsigned long)(y + row) * src_pitch) + x;

		if ((((unsigned long)d | (unsigned long)s) & 3) == 0 && rw >= 2) {
			unsigned int n = rw >> 1;

			if (rw & 1)
				d[rw - 1] = s[rw - 1];
			__asm__ volatile ("cld; rep movsl"
					  : "+D"(d), "+c"(n), "+S"(s)
					  :
					  : "memory");
		} else {
			unsigned int n = rw;

			__asm__ volatile ("cld; rep movsw"
					  : "+D"(d), "+c"(n), "+S"(s)
					  :
					  : "memory");
		}
	}
}

/* A dead gfx session can coexist with a newer session on the same screen (the
 * old canvas is freed later).  Only drop the WM mapping when it still points
 * at *this* canvas, so collecting the old session cannot unmap the new one. */

static void wm_unmap_back(struct window *w, unsigned int pages)
{
	unsigned int i;

	if (w->owner_cr3 && pages) {
		paging_release_user_range(w->owner_cr3, win_va(w),
					  pages * PAGE_SIZE, 0);
		for (i = 0; i < pages; i++)
			invlpg_va(win_va(w) + i * PAGE_SIZE);
	}
	w->owner_cr3 = 0;
}

static void wm_free_canvas_window(unsigned int idx)
{
	struct window *w = &windows[idx];
	unsigned int i;

	if (!w->canvas_window)
		return;
	wm_unmap_back(w, w->back_pages);
	if (w->back) {
		for (i = 0; i < w->back_pages; i++)
			mm_free_page((unsigned int)w->back + i * PAGE_SIZE);
		w->back = 0;
	}
	w->back_pages = 0;
	if (w->pending_back) {
		for (i = 0; i < w->pending_pages; i++)
			mm_free_page((unsigned int)w->pending_back + i * PAGE_SIZE);
		w->pending_back = 0;
	}
	w->pending_pages = 0;
	w->resize_pending = 0;
	w->canvas_dmg_w = w->canvas_dmg_h = 0;
	wm_front_free(&w->canvas, &w->front_vram, w->front_is_vram);
	w->front_is_vram = 0;
	w->canvas_window = 0;
}

int wm_server_win_create(const struct win_create *in, struct win_info *out)
{
	struct window *w;
	struct gfx_canvas *c;
	unsigned short *back;
	unsigned int i, j, pages, cw, ch, base;
	unsigned int flags, pid, slots = 0, owned = 0, vslot;
	int popover = (in && (in->flags & WIN_F_POPOVER)) ? 1 : 0;
	int modal = (in && (in->flags & WIN_F_MODAL)) ? 1 : 0;
	int dialog = (in && (in->flags & (WIN_F_DIALOG | WIN_F_MODAL))) ? 1 : 0;
	int parent = -1;
	unsigned int pad = popover ? 0 : WM_BORDER_W;
	unsigned int top = popover ? 0 : WM_TITLE_H + WM_BORDER_W;

	if (!in || !out || !windows)
		return -1;
	pid = current_proc()->pid;
	if (pid == 0 || (popover && dialog))
		return -1;
	/* A process owns up to WM_PROC_WINDOWS windows, each with its own
	 * back-buffer slot; only dialogs may be added to an existing one. */
	for (i = 0; i < MAX_WINDOWS; i++)
		if (windows[i].used && windows[i].pid == pid) {
			if (!windows[i].closing)
				owned++;
			slots |= 1u << windows[i].vslot;
		}
	if (owned && !dialog)
		return -1;
	for (vslot = 0; vslot < WM_PROC_WINDOWS; vslot++)
		if (!(slots & (1u << vslot)))
			break;
	if (vslot == WM_PROC_WINDOWS)
		return -1;
	if (dialog) {
		parent = (int)in->parent;
		if (in->parent >= MAX_WINDOWS || !wm_live(in->parent) ||
		    windows[parent].pid != pid || windows[parent].popover)
			return -1;
	}
	cw = in->w;
	ch = in->h;
	if (cw == 0 || ch == 0 || cw > WM_WIN_MAX_W || ch > WM_WIN_MAX_H)
		return -1;
	if (cw * ch * 2 > WM_CONTENT_SLOT || cw * ch * 2 > USER_WIN_SLOT)
		return -1;
	if (cw + pad * 2 > vga_fb_width() ||
	    ch + top + pad > vga_fb_height())
		return -1;
	for (i = 0; i < MAX_WINDOWS; i++)
		if (!windows[i].used)
			break;
	if (i == MAX_WINDOWS) {
		serial_puts(SERIAL_COM1, "wm: win_create no window slot\n");
		return -1;
	}
	w = &windows[i];
	c = &w->canvas;
	w->front_is_vram = 0;
	if (wm_front_alloc(c, &w->front_vram, &w->front_is_vram,
			   cw, ch) != 0)
		return -1;
	pages = (cw * ch * 2 + PAGE_SIZE - 1) / PAGE_SIZE;
	back = (unsigned short *)mm_alloc_pages(pages);
	if (!back) {
		wm_front_free(c, &w->front_vram, w->front_is_vram);
		w->front_is_vram = 0;
		return -1;
	}
	for (j = 0; j < cw * ch; j++)
		back[j] = 0;

	flags = irq_save_disable();
	base = current_proc()->cr3;
	for (j = 0; j < pages; j++) {
		unsigned int va = USER_WIN_BASE + vslot * USER_WIN_SLOT;

		if (!paging_map_page(base, va + j * PAGE_SIZE,
				     (unsigned int)back + j * PAGE_SIZE,
				     PTE_USER | PTE_WRITABLE | PTE_PRESENT)) {
			irq_restore(flags);
			paging_release_user_range(base, va,
						  (j ? j : 1) * PAGE_SIZE, 0);
			for (i = 0; i < pages; i++)
				mm_free_page((unsigned int)back + i * PAGE_SIZE);
			wm_front_free(c, &w->front_vram, w->front_is_vram);
			w->front_is_vram = 0;
			return -1;
		}
		invlpg_va(va + j * PAGE_SIZE);
	}
	irq_restore(flags);

	w->used = 1;
	w->popover = popover;
	w->dialog = dialog;
	w->modal = modal;
	w->parent = parent;
	w->closing = 0;
	w->selected = 0;
	w->vslot = vslot;
	w->canvas_window = 1;
	w->pid = current_proc()->pid;
	w->owner_cr3 = base;
	w->back = back;
	w->back_pages = pages;
	w->canvas.seq = 1;
	w->canvas.drawn = 0;
	w->pending_back = 0;
	w->pending_pages = 0;
	w->resize_pending = 0;
	w->scroll_x = w->scroll_y = 0;
	w->cursor = CURSOR_DEFAULT;
	w->canvas_dmg_x = w->canvas_dmg_y = 0;
	w->canvas_dmg_w = w->canvas_dmg_h = 0;
	w->pw = cw + pad * 2;
	w->ph = ch + top + pad;
	if (popover) {
		w->x = (int)vga_fb_width() - (int)w->pw;
		w->y = WM_BAR_H;
	} else if (dialog) {
		/* Centred on the parent window, a little above the middle. */
		const struct window *pw = &windows[parent];

		w->x = pw->x + ((int)pw->pw - (int)w->pw) / 2;
		w->y = pw->y + WM_TITLE_H +
		       ((int)pw->ph - WM_TITLE_H - (int)w->ph) / 3;
		if (w->y + (int)w->ph > (int)vga_fb_height())
			w->y = (int)vga_fb_height() - (int)w->ph;
		if (w->x + (int)w->pw > (int)vga_fb_width())
			w->x = (int)vga_fb_width() - (int)w->pw;
		if (w->x < 0)
			w->x = 0;
	} else {
		w->x = 24 + (int)i * 32;
		w->y = WM_BAR_H + 12 + (int)i * 28;
		if (w->x + (int)w->pw > (int)vga_fb_width())
			w->x = ((int)vga_fb_width() > (int)w->pw) ?
			       (int)vga_fb_width() - (int)w->pw : 0;
		if (w->y + (int)w->ph > (int)vga_fb_height())
			w->y = WM_BAR_H + 4;
	}
	wm_clamp_window(w, w->x, w->y);
	w->focused = 0;
	w->content_gen = wm_next_content_gen();
	w->mapped_kind = WM_KIND_NONE;
	w->mapped_gen = 0;
	w->mapped_pages = 0;
	w->mapped_src = 0;
	w->key_head = w->key_tail = 0;
	wait_queue_init(&w->key_wq);
	w->ptr_head = w->ptr_tail = 0;
	for (j = 0; j < sizeof(w->title) - 1 && in->title[j]; j++)
		w->title[j] = in->title[j];
	w->title[j] = '\0';

	wm_focus_index(i);

	out->fb = (void *)win_va(w);
	out->width = cw;
	out->height = ch;
	out->id = i;
	return 0;
}

int wm_server_win_present(const struct wm_win_present *in)
{
	int idx = wm_cur_window();
	struct window *w;
	const unsigned short *src;
	unsigned int x = 0, y = 0, rw, rh;

	if (idx < 0)
		return -1;
	w = &windows[idx];
	if (!w->canvas_window || !w->back || !w->canvas.px ||
	    w->resize_pending)
		return -1;
	rw = w->canvas.w;
	rh = w->canvas.h;
	if (in && in->w && in->h) {
		x = in->x;
		y = in->y;
		rw = in->w;
		rh = in->h;
		if (x >= w->canvas.w || y >= w->canvas.h)
			return -1;
		if (rw > w->canvas.w - x)
			rw = w->canvas.w - x;
		if (rh > w->canvas.h - y)
			rh = w->canvas.h - y;
	}

	src = (const unsigned short *)win_va(w);
	{
		unsigned int dst_pitch = w->front_is_vram ? w->front_vram.pitch :
					 w->canvas.w * 2u;

		wm_copy_canvas_rect((unsigned char *)w->canvas.px, dst_pitch,
				    (const unsigned char *)src, w->canvas.w * 2u,
				    x, y, rw, rh);
	}
	if (w->front_is_vram && cpu_has_sse2())
		__asm__ volatile ("sfence" ::: "memory");

	if (!w->canvas_dmg_w || !w->canvas_dmg_h) {
		w->canvas_dmg_x = x;
		w->canvas_dmg_y = y;
		w->canvas_dmg_w = rw;
		w->canvas_dmg_h = rh;
	} else {
		unsigned int x1 = w->canvas_dmg_x + w->canvas_dmg_w;
		unsigned int y1 = w->canvas_dmg_y + w->canvas_dmg_h;

		if (x < w->canvas_dmg_x)
			w->canvas_dmg_x = x;
		if (y < w->canvas_dmg_y)
			w->canvas_dmg_y = y;
		if (x + rw > x1)
			x1 = x + rw;
		if (y + rh > y1)
			y1 = y + rh;
		w->canvas_dmg_w = x1 - w->canvas_dmg_x;
		w->canvas_dmg_h = y1 - w->canvas_dmg_y;
	}
	w->canvas.seq++;
	return 0;
}

/* Free a window slot's canvas and bookkeeping.  Only at a safe point: the
 * WM must not be between SYS_WM_INFO/MAP and PRESENT. */
static void wm_release_slot(unsigned int idx)
{
	struct window *w = &windows[idx];

	if (wm_ptr_capture == (int)idx)
		wm_ptr_capture = -1;
	wait_wake_all(&w->key_wq);
	wm_server_unmap_index(idx);
	wm_free_canvas_window(idx);
	w->used = 0;
	w->pid = 0;
	w->focused = 0;
	w->closing = 0;
	w->selected = 0;
	w->dialog = w->modal = 0;
	w->parent = -1;
	w->content_gen++;
	w->mapped_kind = WM_KIND_NONE;
	w->mapped_gen = 0;
	w->mapped_pages = 0;
	w->mapped_src = 0;
}

/* The owner closes one of its windows (and the dialogs that belong to it).
 * The owner's back-buffer mapping goes away at once, so the process can
 * reuse the slot; the canvas itself is freed now if the WM is at a safe
 * point, otherwise the window is hidden and wm_server_supervise() frees
 * it.  Focus moves to the dialog's parent, else to the topmost window. */
static void wm_owner_close(unsigned int idx, int depth)
{
	struct window *w = &windows[idx];
	unsigned int i;

	if (depth < 4)
		for (i = 0; i < MAX_WINDOWS; i++)
			if (wm_live(i) && windows[i].dialog &&
			    windows[i].parent == (int)idx)
				wm_owner_close(i, depth + 1);
	if (wm_server_can_reap()) {
		wm_release_slot(idx);
		return;
	}
	wm_unmap_back(w, w->back_pages);
	w->closing = 1;
	w->focused = 0;
	w->selected = 0;
	if (wm_ptr_capture == (int)idx)
		wm_ptr_capture = -1;
	wait_wake_all(&w->key_wq);
}

int wm_server_win_close(void)
{
	int idx = wm_cur_window();
	int was_focused, parent, dialog;

	if (idx < 0)
		return -1;
	was_focused = windows[idx].focused;
	parent = windows[idx].parent;
	dialog = windows[idx].dialog;
	wm_owner_close((unsigned int)idx, 0);
	if (was_focused || !wm_focused_window()) {
		if (dialog && parent >= 0 && wm_live((unsigned int)parent))
			wm_focus_index((unsigned int)parent);
		else
			wm_focus_top();
	}
	wm_request_redraw();
	return 0;
}

int wm_server_win_select(int id)
{
	unsigned int pid, i;

	if (!windows || !current_proc() || !current_proc()->pid)
		return -1;
	pid = current_proc()->pid;
	if (id >= 0 && (id >= (int)MAX_WINDOWS || !wm_live((unsigned int)id) ||
			windows[id].pid != pid))
		return -1;
	for (i = 0; i < MAX_WINDOWS; i++)
		if (windows[i].used && windows[i].pid == pid)
			windows[i].selected = ((int)i == id);
	return 0;
}

int wm_server_win_info(struct win_info *out)
{
	int idx = wm_cur_window();
	struct window *w;

	if (!out || idx < 0)
		return -1;
	w = &windows[idx];
	if (!w->canvas_window)
		return -1;
	out->fb = (void *)win_va(w);
	out->width = w->canvas.w;
	out->height = w->canvas.h;
	out->id = (unsigned int)idx;
	return 0;
}

int wm_server_win_ack_resize(void)
{
	int idx = wm_cur_window();
	struct window *w;
	unsigned int i, old_pages, va;

	if (idx < 0)
		return -1;
	w = &windows[idx];
	if (!w->canvas_window || !w->resize_pending || !w->pending_back)
		return -1;

	old_pages = w->back_pages;
	va = win_va(w);
	if (w->owner_cr3)
		paging_release_user_range(w->owner_cr3, va,
					  old_pages * PAGE_SIZE, 0);
	for (i = 0; i < w->pending_pages; i++) {
		if (!paging_map_page(current_proc()->cr3,
				     va + i * PAGE_SIZE,
				     (unsigned int)w->pending_back + i * PAGE_SIZE,
				     PTE_USER | PTE_WRITABLE | PTE_PRESENT)) {
			/* Put the old mapping back; this is a last-resort path. */
			paging_release_user_range(current_proc()->cr3,
						  va, i * PAGE_SIZE, 0);
			for (i = 0; i < old_pages; i++)
				paging_map_page(current_proc()->cr3,
					va + i * PAGE_SIZE,
					(unsigned int)w->back + i * PAGE_SIZE,
					PTE_USER | PTE_WRITABLE | PTE_PRESENT);
			for (i = 0; i < w->pending_pages; i++)
				mm_free_page((unsigned int)w->pending_back +
					     i * PAGE_SIZE);
			w->pending_back = 0;
			w->pending_pages = 0;
			w->resize_pending = 0;
			return -1;
		}
		invlpg_va(va + i * PAGE_SIZE);
	}
	for (i = 0; i < old_pages; i++)
		mm_free_page((unsigned int)w->back + i * PAGE_SIZE);
	w->back = w->pending_back;
	w->back_pages = w->pending_pages;
	w->pending_back = 0;
	w->pending_pages = 0;
	w->resize_pending = 0;
	w->canvas_dmg_w = w->canvas_dmg_h = 0;
	return 0;
}

int wm_server_win_pointer(struct win_pointer *out)
{
	int idx = wm_cur_window();
	struct window *w;
	unsigned int mx, my;
	int cx, cy;

	if (!out || idx < 0 || !windows[idx].canvas_window)
		return -1;
	w = &windows[idx];
	mx = mouse_get_x();
	my = mouse_get_y();
	cx = (int)mx - win_content_x(w);
	cy = (int)my - win_content_y(w);
	out->x = cx;
	out->y = cy;
	if (wm_pointer_owned || wm_blocked(idx)) {
		/* A modal dialog owns the input of its parent. */
		out->buttons = 0;
		out->inside = 0;
	} else {
		out->buttons = mouse_buttons_state();
		out->inside = (cx >= 0 && cy >= 0 &&
			       cx < (int)w->canvas.w && cy < (int)w->canvas.h &&
			       (w->focused ||
				wm_window_at((int)mx, (int)my) == idx)) ?
			       1 : 0;
	}
	out->focused = w->focused ? 1 : 0;
	return 0;
}

int wm_server_win_event(struct win_event *out)
{
	int idx = wm_cur_window();
	struct window *w;

	if (!out || idx < 0 || !windows[idx].canvas_window)
		return -1;
	w = &windows[idx];
	if (w->ptr_tail == w->ptr_head)
		return 0;
	*out = w->ptr_events[w->ptr_tail];
	w->ptr_tail = (w->ptr_tail + 1) % 8;
	return 1;
}

int wm_server_win_scroll(struct win_scroll *out)
{
	int idx = wm_cur_window();
	struct window *w;

	if (!out || idx < 0 || !windows[idx].canvas_window)
		return -1;
	w = &windows[idx];
	out->dx = w->scroll_x;
	out->dy = w->scroll_y;
	w->scroll_x = w->scroll_y = 0;
	return (out->dx || out->dy) ? 1 : 0;
}

/* Keep the previous frame visible across a resize: copy the overlap of the old
 * front canvas into the new one, shifted by the window's origin delta
 * (dx,dy = new origin - old origin), so the pixels stay put on screen.  The
 * newly exposed area starts black, and the client's back buffer stays blank on
 * purpose: it presents a full frame right after SYS_WIN_ACK_RESIZE.  Without
 * this the WM composited a zeroed canvas and the content blinked black on
 * every resize step until the owner repainted. */
static void wm_carry_canvas(const struct gfx_canvas *old,
			    const struct gfx_canvas *fresh,
			    const struct surface *old_front,
			    const struct surface *fresh_front,
			    int old_vram, int fresh_vram,
			    int dx, int dy)
{
	int x0 = 0, y0 = 0, x1, y1, y;

	if (!old->px || !fresh->px)
		return;
	/* New pixel (x,y) shows old pixel (x+dx, y+dy). */
	x1 = (int)fresh->w;
	if (x0 < -dx)
		x0 = -dx;
	if (x1 > (int)old->w - dx)
		x1 = (int)old->w - dx;
	y1 = (int)fresh->h;
	if (y0 < -dy)
		y0 = -dy;
	if (y1 > (int)old->h - dy)
		y1 = (int)old->h - dy;
	if (x0 >= x1 || y0 >= y1)
		return;
	if (old_vram && fresh_vram && old_front && fresh_front &&
	    old_front->vram && fresh_front->vram &&
	    old_front->bpp == 16 && fresh_front->bpp == 16 &&
	    blit_vram_copy(fresh_front, (unsigned int)x0, (unsigned int)y0,
			   old_front, (unsigned int)(x0 + dx),
			   (unsigned int)(y0 + dy),
			   (unsigned int)(x1 - x0),
			   (unsigned int)(y1 - y0)) == 0) {
		if (cpu_has_sse2())
			__asm__ volatile ("sfence" ::: "memory");
		return;
	}
	{
		unsigned int old_pitch = (old_vram && old_front) ?
			old_front->pitch : old->w * 2u;
		unsigned int fresh_pitch = (fresh_vram && fresh_front) ?
			fresh_front->pitch : fresh->w * 2u;

		for (y = y0; y < y1; y++) {
			const unsigned short *s = (const unsigned short *)
				((const unsigned char *)old->px +
				 (unsigned long)(y + dy) * old_pitch) +
				(x0 + dx);
			unsigned short *d = (unsigned short *)
				((unsigned char *)fresh->px +
				 (unsigned long)y * fresh_pitch) + x0;
			unsigned int n = (unsigned int)(x1 - x0);

			__asm__ volatile ("cld; rep movsw"
					  : "+D"(d), "+c"(n), "+S"(s)
					  :
					  : "memory");
		}
	}
	if (fresh_vram && cpu_has_sse2())
		__asm__ volatile ("sfence" ::: "memory");
}

static int wm_resize_window(unsigned int index, unsigned int cw,
			    unsigned int ch, int dx, int dy)
{
	struct window *w;
	struct gfx_canvas nf;
	struct surface nfront;
	int nvram;
	unsigned short *nb;
	unsigned int i, pages, pad, top;

	if (index >= MAX_WINDOWS || !wm_live(index))
		return -1;
	w = &windows[index];
	if (!w->canvas_window || !process_is_alive(w->pid))
		return -1;
	pad = w->popover ? 0 : WM_BORDER_W;
	top = w->popover ? 0 : WM_TITLE_H + WM_BORDER_W;
	if (cw < 160 || ch < 80 || cw > WM_WIN_MAX_W || ch > WM_WIN_MAX_H)
		return -1;
	if (cw * ch * 2 > WM_CONTENT_SLOT || cw * ch * 2 > USER_WIN_SLOT)
		return -1;
	if (cw + pad * 2 > vga_fb_width() || ch + top + pad > vga_fb_height())
		return -1;
	if (wm_front_alloc(&nf, &nfront, &nvram, cw, ch) != 0)
		return -1;
	pages = (cw * ch * 2 + PAGE_SIZE - 1) / PAGE_SIZE;
	nb = (unsigned short *)mm_alloc_pages(pages);
	if (!nb) {
		wm_front_free(&nf, &nfront, nvram);
		return -1;
	}
	for (i = 0; i < cw * ch; i++)
		nb[i] = 0;

	wm_carry_canvas(&w->canvas, &nf, &w->front_vram, &nfront,
			w->front_is_vram, nvram, dx, dy);
	wm_server_unmap_index(index);
	wm_front_free(&w->canvas, &w->front_vram, w->front_is_vram);
	if (w->pending_back) {
		for (i = 0; i < w->pending_pages; i++)
			mm_free_page((unsigned int)w->pending_back + i * PAGE_SIZE);
	}
	w->canvas = nf;
	w->front_vram = nfront;
	w->front_is_vram = nvram;
	w->canvas.seq = 1;
	w->canvas.drawn = 0;
	w->canvas_dmg_x = w->canvas_dmg_y = 0;
	w->canvas_dmg_w = w->canvas_dmg_h = 0;
	w->pending_back = nb;
	w->pending_pages = pages;
	w->resize_pending = 1;
	w->pw = cw + pad * 2;
	w->ph = ch + top + pad;
	w->content_gen = wm_next_content_gen();
	/* The owner is probably parked in SYS_WIN_KEY_WAIT; wake it so it
	 * acknowledges the resize (and reflows its content) immediately. */
	wm_wake_owner(w);
	return 0;
}

int wm_server_resize(unsigned int index, unsigned int cw, unsigned int ch,
		     int dx, int dy)
{
	if (!wm_server_is_wm())
		return -1;
	return wm_resize_window(index, cw, ch, dx, dy);
}

/* A canvas app resizes its own popover when it expands or collapses a
 * section.  Refuse while the WM owns a frame: it may still be reading the
 * old front canvas.  The app retries on its next loop. */
int wm_server_win_resize_self(unsigned int cw, unsigned int ch)
{
	int idx = wm_cur_window();

	if (idx < 0 || wm_frame_active)
		return -1;
	return wm_resize_window((unsigned int)idx, cw, ch, 0, 0);
}

int wm_server_win_set_cursor(int shape)
{
	int idx = wm_cur_window();

	if (idx < 0 || shape < 0 || shape >= CURSOR_COUNT)
		return -1;
	windows[idx].cursor = shape;
	return 0;
}

int wm_server_set_cursor(int shape)
{
	if (!wm_server_is_wm())
		return -1;
	if (shape != CURSOR_NO_OVERRIDE && (shape < 0 || shape >= CURSOR_COUNT))
		return -1;
	wm_cursor_override = shape;
	return 0;
}

/* Take/release the pointer for a WM drag or resize.  While owned, a held
 * button is invisible to the canvas clients, so a press that started on a
 * window edge cannot also drag a scrollbar inside the window. */
int wm_server_set_pointer_capture(int on)
{
	if (!wm_server_is_wm())
		return -1;
	wm_pointer_owned = on ? 1 : 0;
	if (on) {
		wm_ptr_capture = -1;
		wm_ptr_buttons = mouse_buttons_state();
	}
	return 0;
}

/* Invisible resize border inside a normal window's outer edge.  Presses here
 * belong to the ring-3 WM's resize path, not to the content client.  Only the
 * WM_RESIZE_IN part of the band lies inside the window; the rest is outside
 * the rectangle and never reaches the content anyway. */
static int win_in_resize_border(const struct window *w, unsigned int mx,
				unsigned int my)
{
	if (w->popover)
		return 0;
	return (int)mx < w->x + WM_RESIZE_IN ||
	       (int)mx >= w->x + (int)w->pw - WM_RESIZE_IN ||
	       (int)my < w->y + WM_RESIZE_IN ||
	       (int)my >= w->y + (int)w->ph - WM_RESIZE_IN;
}

/* The shape for the pointer at (mx,my): the WM's override, else the
 * content cursor of the window that holds the pointer capture (a drag that
 * started in the content keeps its cursor), else of the window whose
 * content is under the pointer (not on a normal window's resize border),
 * else the default arrow (title bars, the desktop, the top bar). */
static int wm_cursor_at(unsigned int mx, unsigned int my)
{
	int idx;
	struct window *w;
	int cx, cy;
	int edges = 0;

	if (wm_cursor_override != CURSOR_NO_OVERRIDE)
		return wm_cursor_override;
	if (wm_ptr_capture >= 0 && wm_live((unsigned int)wm_ptr_capture) &&
	    windows[wm_ptr_capture].canvas_window)
		return windows[wm_ptr_capture].cursor;
	idx = wm_resize_target((int)mx, (int)my, &edges);
	if (idx < 0 || edges || wm_blocked(idx))
		return CURSOR_DEFAULT;
	w = &windows[idx];
	if (!w->canvas_window)
		return CURSOR_DEFAULT;
	cx = (int)mx - win_content_x(w);
	cy = (int)my - win_content_y(w);
	if (cx < 0 || cy < 0 || cx >= (int)w->canvas.w ||
	    cy >= (int)w->canvas.h)
		return CURSOR_DEFAULT;
	if (win_in_resize_border(w, mx, my))
		return CURSOR_DEFAULT;
	return w->cursor;
}

int wm_server_key_poll(void)
{
	int idx = wm_cur_window();
	struct window *w;
	int k;

	if (idx < 0)
		return 0;
	w = &windows[idx];
	if (w->key_tail == w->key_head)
		return 0;
	k = w->keys[w->key_tail];
	w->key_tail = (w->key_tail + 1) % 16;
	return k;
}

/* Block until a key arrives for the caller's window, or `timeout_ms` passes
 * (0 = wait forever).  Returns the key, 0 on timeout/no key, -1 if the caller
 * has no window. */
int wm_server_key_wait(unsigned int timeout_ms)
{
	int idx = wm_cur_window();
	struct window *w;
	int k;

	if (idx < 0)
		return -1;
	w = &windows[idx];

	k = wm_server_key_poll();
	if (k)
		return k;
	if (timeout_ms)
		sched_block_timeout(&w->key_wq, timeout_ms);
	else
		sched_block_on(&w->key_wq);
	return wm_server_key_poll();
}


int wm_server_attach(struct wm_screen_info *out)
{
	struct process *cur = current_proc();
	struct surface *s;
	unsigned int pages, i, bytes;

	if (!out || !cur)
		return -1;
	/* A WM that died but was not reaped yet must not block its replacement. */
	if (wm_pid && !process_is_alive(wm_pid)) {
		wm_server_wm_died();
		wm_pid = 0;
	}
	if (wm_attached ||
	    !init_server_pid() ||
	    cur->parent_pid != init_server_pid() ||
	    cur->name[0] != 'w' || cur->name[1] != 'm' ||
	    cur->name[2] != '\0') {
		serial_puts(SERIAL_COM1, "wm: attach rejected (pid ");
		serial_puthex(SERIAL_COM1, cur->pid);
		serial_puts(SERIAL_COM1, " parent ");
		serial_puthex(SERIAL_COM1, cur->parent_pid);
		serial_puts(SERIAL_COM1, " init ");
		serial_puthex(SERIAL_COM1, init_server_pid());
		serial_puts(SERIAL_COM1, ")\n");
		return -1;
	}
	s = vga_wm_surface();
	if (!s || !s->px) {
		serial_puts(SERIAL_COM1, "wm: attach: no screen surface\n");
		return -1;
	}
	if (vga_screen_direct())
		bootcon_set_enabled(0);

	bytes = s->pitch * s->h;
	pages = (bytes + PAGE_SIZE - 1) / PAGE_SIZE;
	wm_cr3 = current_proc()->cr3;
	for (i = 0; i < pages; i++) {
		unsigned int va = WM_SHADOW_VA + i * PAGE_SIZE;
		unsigned int phys;

		if (s->vram)
			phys = (unsigned int)vga_fb_lfb_phys() +
			       (s->vram_off - vga_screen_vram_offset()) +
			       i * PAGE_SIZE;
		else
			phys = (unsigned int)s->px + i * PAGE_SIZE;
		if (!(s->vram ? paging_map_vram_page(wm_cr3, va, phys) :
				 paging_map_page(wm_cr3, va, phys,
					PTE_USER | PTE_WRITABLE | PTE_PRESENT))) {
			paging_release_user_range(wm_cr3, WM_SHADOW_VA,
						  i * PAGE_SIZE, 0);
			wm_cr3 = 0;
			return -1;
		}
		invlpg_va(va);
	}

	for (i = 0; i < MAX_WINDOWS; i++) {
		windows[i].mapped_kind = WM_KIND_NONE;
		windows[i].mapped_gen = 0;
		windows[i].mapped_pages = 0;
		windows[i].mapped_src = 0;
	}

	wm_pid = current_proc()->pid;
	wm_attached = 1;
	wm_frame_active = 0;
	wm_last_seen = get_ticks_ms();
	mouse_set_auto_draw(1);
	wm_full_redraw = 1;
	/* The boot console stays until the WM's first frame reaches the LFB
	 * (wm_server_present / wm_server_boot_release turn it off then). */
	wm_shown = 0;

	out->width = s->w;
	out->height = s->h;
	out->pitch = s->pitch;
	out->bpp = s->bpp;
	out->bytes = bytes;
	out->fb = (void *)WM_SHADOW_VA;
	out->gpu = s->vram ? 1 : 0;
	out->uncached = vga_fb_lfb_wc() ? 0u : 1u;
	serial_puts(SERIAL_COM1, "wm: ring-3 WM attached\n");
	return 0;
}

int wm_server_info(unsigned int index, struct wm_window_info *out)
{
	struct window *w;
	struct gfx_canvas *g;
	unsigned int i;

	if (!wm_server_is_wm() || !out || index >= MAX_WINDOWS)
		return -1;
	w = &windows[index];
	if (!w->used || w->closing)
		return 0;

	out->used = 1;
	out->flags = (w->dialog ? WIN_F_DIALOG : 0) |
		     (w->modal ? WIN_F_MODAL : 0);
	out->parent = w->dialog ? w->parent : -1;
	out->blocked = wm_blocked((int)index) ? 1 : 0;
	out->focused = w->focused ? 1 : 0;
	out->pid = w->pid;
	out->popover = w->popover ? 1 : 0;
	out->x = (int)w->x;
	out->y = (int)w->y;
	out->w = w->pw;
	out->h = w->ph;
	out->dirty = 0;
	out->dirty_seq = 0;
	out->dmg_x = out->dmg_y = out->dmg_w = out->dmg_h = 0;
	out->content_gen = w->content_gen;
	for (i = 0; i < sizeof(out->title) - 1 && w->title[i]; i++)
		out->title[i] = w->title[i];
	out->title[i] = '\0';

	if (!w->canvas_window)
		return 1;
	g = &w->canvas;
	out->content_w = g->w;
	out->content_h = g->h;
	out->dirty = (g->seq != g->drawn);
	out->dirty_seq = g->seq;
	if (out->dirty && w->canvas_dmg_w && w->canvas_dmg_h) {
		out->dmg_x = w->canvas_dmg_x;
		out->dmg_y = w->canvas_dmg_y;
		out->dmg_w = w->canvas_dmg_w;
		out->dmg_h = w->canvas_dmg_h;
	} else if (out->dirty) {
		out->dmg_w = g->w;
		out->dmg_h = g->h;
	}
	return 1;
}

int wm_server_map(unsigned int index, struct wm_map_info *out)
{
	struct window *w;
	struct gfx_canvas *g = 0;
	const void *src;
	unsigned int pages, i, va, stride;

	if (!wm_server_is_wm() || !out || index >= MAX_WINDOWS || !wm_cr3)
		return -1;
	w = &windows[index];
	if (!wm_live(index) || !w->canvas_window)
		return -1;
	g = &w->canvas;
	src = (const void *)g->px;
	if (!src)
		return -1;
	stride = w->front_is_vram ? w->front_vram.pitch : g->w * 2u;

	if (w->mapped_kind == WM_KIND_GFX && w->mapped_gen == w->content_gen &&
	    w->mapped_src == src) {
		out->va = (void *)(WM_CONTENT_VA_BASE + index * WM_CONTENT_SLOT);
		out->kind = WM_KIND_GFX;
		out->generation = w->content_gen;
		out->w = g->w;
		out->h = g->h;
		out->stride = stride;
		out->vram = w->front_is_vram ? 1u : 0u;
		return 0;
	}

	wm_server_unmap_index(index);
	pages = (stride * g->h + PAGE_SIZE - 1) / PAGE_SIZE;
	if (pages * PAGE_SIZE > WM_CONTENT_SLOT)
		return -1;
	va = WM_CONTENT_VA_BASE + index * WM_CONTENT_SLOT;
	for (i = 0; i < pages; i++) {
		int ok;

		if (w->front_is_vram) {
			unsigned int phys = vga_fb_lfb_phys() +
				(w->front_vram.vram_off - vga_screen_vram_offset()) +
				i * PAGE_SIZE;

			ok = paging_map_vram_page(wm_cr3, va + i * PAGE_SIZE,
						  phys);
		} else {
			ok = paging_map_page(wm_cr3, va + i * PAGE_SIZE,
					     (unsigned int)src + i * PAGE_SIZE,
					     PTE_USER | PTE_PRESENT);
		}
		if (!ok) {
			paging_release_user_range(wm_cr3, va,
						  (i ? i : 1) * PAGE_SIZE, 0);
			return -1;
		}
		invlpg_va(va + i * PAGE_SIZE);
	}
	w->mapped_kind = WM_KIND_GFX;
	w->mapped_gen = w->content_gen;
	w->mapped_pages = pages;
	w->mapped_src = src;

	out->va = (void *)va;
	out->kind = WM_KIND_GFX;
	out->w = g->w;
	out->h = g->h;
	out->stride = stride;
	out->generation = w->content_gen;
	out->vram = w->front_is_vram ? 1u : 0u;
	return 0;
}

/* Engine-composite a window's VRAM front canvas into the WM draw surface.
 * The userland WM calls this with screen coordinates; -1 means use the CPU
 * mapped-canvas path instead. */
int wm_server_canvas_blit(const struct wm_gfx_canvas *in)
{
	struct window *w;
	struct surface *dst;
	unsigned int idx;
	int x0, y0, sx0 = 0, sy0 = 0, sx1, sy1;

	if (!wm_server_is_wm() || !in)
		return -1;
	idx = in->index;
	if (idx >= MAX_WINDOWS)
		return -1;
	w = &windows[idx];
	if (!w->used || !w->canvas_window || !w->front_is_vram)
		return -1;
	dst = vga_wm_surface();
	if (!dst || !dst->px || !dst->vram || dst->bpp != 16)
		return -1;
	x0 = in->x0;
	y0 = in->y0;
	sx1 = (int)w->canvas.w;
	sy1 = (int)w->canvas.h;
	if (in->cx > x0)
		sx0 = in->cx - x0;
	if (in->cy > y0)
		sy0 = in->cy - y0;
	if (in->cx + (int)in->cw < x0 + sx1)
		sx1 = in->cx + (int)in->cw - x0;
	if (in->cy + (int)in->ch < y0 + sy1)
		sy1 = in->cy + (int)in->ch - y0;
	if (sx1 <= sx0 || sy1 <= sy0)
		return 0;
	return blit_vram_copy(dst, (unsigned int)(x0 + sx0),
			      (unsigned int)(y0 + sy0), &w->front_vram,
			      (unsigned int)sx0, (unsigned int)sy0,
			      (unsigned int)(sx1 - sx0),
			      (unsigned int)(sy1 - sy0));
}

int wm_server_ack(unsigned int index, unsigned int seq)
{
	struct window *w;

	if (!wm_server_is_wm() || index >= MAX_WINDOWS)
		return -1;
	w = &windows[index];
	if (!w->used || !w->canvas_window)
		return -1;
	if (seq == w->canvas.seq) {
		w->canvas.drawn = seq;
		w->canvas_dmg_w = w->canvas_dmg_h = 0;
	}
	return 0;
}

int wm_server_focus(unsigned int index)
{
	if (!wm_server_is_wm() || index >= MAX_WINDOWS || !wm_live(index))
		return -1;
	wm_focus_index(index);
	return 0;
}

int wm_server_set_geom(unsigned int index, int x, int y)
{
	if (!wm_server_is_wm() || index >= MAX_WINDOWS || !wm_live(index))
		return -1;
	wm_clamp_window(&windows[index], x, y);
	return 0;
}

int wm_spawn_terminal(void)
{
	struct vfs_file f;
	struct vfs_mount *m = 0;
	unsigned int flags;
	int pid;

	if (vfs_load_file("/ramfs/bin/term", &f, &m) != 0) {
		serial_puts(SERIAL_COM1, "wm: /ramfs/bin/term not found\n");
		return -1;
	}
	flags = irq_save_disable();
	pid = process_create_user_tty("term", f.data, f.size, "", "/", 0);
	irq_restore(flags);
	vfs_release_file(m, &f);
	if (pid <= 0) {
		serial_puts(SERIAL_COM1, "wm: cannot start ring-3 term\n");
		return -1;
	}
	process_set_weight((unsigned int)pid, 12);
	wm_request_redraw();
	return 0;
}

int wm_server_create_term(void)
{
	if (!wm_server_is_wm())
		return -1;
	return wm_spawn_terminal();
}

static void wm_queue_ptr_event(struct window *w, unsigned int type,
			       int x, int y, unsigned int buttons,
			       unsigned int button);

/* The WM's close button.  A dialog only gets a WIN_EV_CLOSE event (its app
 * decides, like for Cancel); any other window kills its owner. */
int wm_server_close(unsigned int index)
{
	if (!wm_server_is_wm() || wm_frame_active ||
	    index >= MAX_WINDOWS || !wm_live(index))
		return -1;
	if (windows[index].dialog && windows[index].canvas_window &&
	    process_is_alive(windows[index].pid)) {
		wm_queue_ptr_event(&windows[index], WIN_EV_CLOSE, 0, 0,
				   mouse_buttons_state(), 0);
		return 0;
	}
	wm_close_window(index);
	return 0;
}

static void wm_queue_ptr_event(struct window *w, unsigned int type,
			       int x, int y, unsigned int buttons,
			       unsigned int button)
{
	unsigned int next = (w->ptr_head + 1) % 8;

	if (next == w->ptr_tail)
		return;                 /* full: drop the event, not the app */
	w->ptr_events[w->ptr_head].type = type;
	w->ptr_events[w->ptr_head].x = x;
	w->ptr_events[w->ptr_head].y = y;
	w->ptr_events[w->ptr_head].buttons = buttons;
	w->ptr_events[w->ptr_head].button = button;
	w->ptr_head = next;
	/* Wake a window blocked in SYS_WIN_KEY_WAIT so a click (e.g. on the
	 * terminal's scrollbar) is handled now, not on the next poll timeout. */
	wm_wake_owner(w);
}

/* Turn the sampled button state into content-relative press/release events for
 * the topmost canvas window.  The kernel WM still owns focus, drag and resize;
 * only clicks that land in the content area are forwarded. */
static void wm_route_pointer(unsigned int mx, unsigned int my,
			     unsigned int buttons)
{
	unsigned int press = buttons & ~wm_ptr_buttons;
	unsigned int release = wm_ptr_buttons & ~buttons;

	if (wm_pointer_owned) {
		wm_ptr_buttons = buttons;
		return;
	}

	if (press & 3) {
		int idx = wm_ptr_capture;

		if (idx < 0) {
			int edges = 0;

			idx = wm_resize_target((int)mx, (int)my, &edges);
			if (edges || wm_blocked(idx))
				idx = -1;   /* a modal dialog owns the parent */
		}
		if (idx >= 0 && idx < (int)MAX_WINDOWS) {
			struct window *w = &windows[idx];
			int cx = (int)mx - win_content_x(w);
			int cy = (int)my - win_content_y(w);

			/* A second button pressed after a capture may leave the
			 * content, but still belongs to the window that owns the
			 * pointer. */
			if (wm_live((unsigned int)idx) && w->canvas_window &&
			    (wm_ptr_capture == idx ||
			     (cx >= 0 && cy >= 0 && cx < (int)w->canvas.w &&
			      cy < (int)w->canvas.h &&
			      (w->popover || !win_in_resize_border(w, mx, my))))) {
				wm_queue_ptr_event(w, WIN_EV_POINTER_DOWN,
						   cx, cy, buttons, press & 3);
				wm_ptr_capture = idx;
			}
		}
	}
	if ((release & 3) && wm_ptr_capture >= 0) {
		struct window *w = &windows[wm_ptr_capture];

		if (w->used && w->canvas_window) {
			int cx = (int)mx - win_content_x(w);
			int cy = (int)my - win_content_y(w);

			wm_queue_ptr_event(w, WIN_EV_POINTER_UP,
					   cx, cy, buttons, release & 3);
		}
		if (!(buttons & 3))
			wm_ptr_capture = -1;
	}
	wm_ptr_buttons = buttons;
}

/* Route wheel/touchpad scroll to the canvas window under the pointer.  The
 * accumulator is drained by SYS_WIN_SCROLL, so a slow client can catch up. */
static void wm_route_scroll(unsigned int mx, unsigned int my)
{
	int sdx, sdy;
	int edges = 0;
	int idx = wm_resize_target((int)mx, (int)my, &edges);
	struct window *w;
	int cx, cy;

	mouse_scroll_take(&sdx, &sdy);
	if (wm_pointer_owned)
		return;
	if (edges || (!sdx && !sdy) || idx < 0 || wm_blocked(idx))
		return;
	w = &windows[idx];
	if (!w->canvas_window)
		return;
	cx = (int)mx - win_content_x(w);
	cy = (int)my - win_content_y(w);
	if (cx < 0 || cy < 0 || cx >= (int)w->canvas.w ||
	    cy >= (int)w->canvas.h)
		return;
	w->scroll_x += sdx;
	w->scroll_y += sdy;
	if (w->scroll_x > 100000)
		w->scroll_x = 100000;
	else if (w->scroll_x < -100000)
		w->scroll_x = -100000;
	if (w->scroll_y > 100000)
		w->scroll_y = 100000;
	else if (w->scroll_y < -100000)
		w->scroll_y = -100000;
	/* Wake clients blocked in SYS_WIN_KEY_WAIT so they drain the scroll. */
	wm_wake_owner(w);
}

int wm_server_poll(struct wm_status *out)
{
	unsigned int i;

	if (!wm_server_is_wm() || !out)
		return -1;
	wm_last_seen = get_ticks_ms();
	out->mouse.x = mouse_get_x();
	out->mouse.y = mouse_get_y();
	out->mouse.buttons = mouse_buttons_state();
	wm_route_pointer(out->mouse.x, out->mouse.y, out->mouse.buttons);
	wm_route_scroll(out->mouse.x, out->mouse.y);
	mouse_set_shape(wm_cursor_at(out->mouse.x, out->mouse.y));
	out->full_redraw = wm_full_redraw ? 1 : 0;
	out->boot_ready = wm_boot_ready ? 1 : 0;
	out->kexec_busy = kexec_busy ? 1 : 0;
	out->kexec_progress = kexec_progress;
	out->kexec_total = kexec_total;
	{
		int level = backlight_percent();

		out->backlight_present = level >= 0 ? 1 : 0;
		out->backlight_level = level > 0 ? (unsigned int)level : 0;
		out->backlight_seq = backlight_seq();
	}
	out->wallpaper_seq = wm_wallpaper_seq;
	out->prefs_seq = wm_prefs_seq;
	out->prefs = wm_prefs;
	out->settings_req_seq = wm_settings_req_seq;
	out->settings_req_section = wm_settings_req_section;
	out->alt_down = io_alt_down() ? 1 : 0;
	out->chord_head = wm_chord_head;
	for (i = 0; i < WM_CHORD_QUEUE; i++)
		out->chord_keys[i] = wm_chord_keys[i];
	out->runner_active = wm_runner_active ? 1 : 0;
	out->storage_busy = (vfs_scan_busy || format_busy) ? 1 : 0;
	wm_full_redraw = 0;
	return 0;
}

void wm_server_boot_ready(void)
{
	wm_boot_ready = 1;
}

int wm_server_boot_defer(int on)
{
	if (!wm_server_is_wm())
		return -1;
	wm_boot_defer = on ? 1 : 0;
	return 0;
}

int wm_server_boot_deferred(void)
{
	return wm_boot_defer;
}

/* SYS_WM_WALLPAPER: a client (the image viewer) wrote a new wallpaper file.
 * Bumping the sequence makes the WM reload it and repaint the desktop. */
void wm_server_wallpaper_changed(void)
{
	wm_wallpaper_seq++;
}

static void wm_prefs_sanitize(struct wm_prefs *p)
{
	p->snap = p->snap ? 1u : 0u;
	p->resist = p->resist ? 1u : 0u;
	p->bg_rgb &= 0x00FFFFFFu;
	p->ptr_speed = p->ptr_speed ? p->ptr_speed : PTR_SPEED_DEF;
	if (p->ptr_speed < PTR_SPEED_MIN)
		p->ptr_speed = PTR_SPEED_MIN;
	else if (p->ptr_speed > PTR_SPEED_MAX)
		p->ptr_speed = PTR_SPEED_MAX;
	if (p->ptr_accel > PTR_ACCEL_MAX)
		p->ptr_accel = PTR_ACCEL_MAX;
	/* Edge scrolling is gone; a file that still has mode 1 keeps the
	 * natural flag and otherwise falls back to off. */
	p->ptr_scroll &= PTR_SCROLL_TWOFINGER | PTR_SCROLL_NATURAL;
}

int wm_server_prefs_get(struct wm_prefs *out)
{
	if (!out)
		return -1;
	*out = wm_prefs;
	return 0;
}

int wm_server_prefs_set(const struct wm_prefs *in)
{
	struct wm_prefs p;

	if (!in)
		return -1;
	p = *in;
	wm_prefs_sanitize(&p);
	wm_prefs = p;
	wm_prefs_seq++;
	return 0;
}

int wm_server_open_settings(unsigned int section)
{
	if (section >= WM_SETTINGS_COUNT)
		return -1;
	wm_settings_req_section = section;
	wm_settings_req_seq++;
	return 0;
}

int wm_server_begin(void)
{
	if (!wm_server_is_wm() || wm_frame_active)
		return -1;
	mouse_cursor_erase();
	mouse_set_auto_draw(0);
	wm_frame_active = 1;
	return 0;
}

int wm_server_present(const struct wm_present_info *in)
{
	unsigned int i, flags;

	if (!wm_server_is_wm() || !wm_frame_active || !in)
		return -1;
	for (i = 0; i < in->count && i < WM_PRESENT_RECT_MAX; i++) {
		int x0 = in->rect[i].x;
		int y0 = in->rect[i].y;
		int x1 = x0 + (int)in->rect[i].w;
		int y1 = y0 + (int)in->rect[i].h;

		if (x0 < 0) x0 = 0;
		if (y0 < 0) y0 = 0;
		if (x1 < 0) x1 = 0;
		if (y1 < 0) y1 = 0;
		if (x1 > (int)vga_fb_width()) x1 = (int)vga_fb_width();
		if (y1 > (int)vga_fb_height()) y1 = (int)vga_fb_height();
		if (x1 > x0 && y1 > y0) {
			vga_fb_mark_dirty_rect_xy((unsigned int)y0,
				(unsigned int)(y1 - y0),
				(unsigned int)x0, (unsigned int)x1);
			if (vga_screen_direct())
				blit_present_rect(x0, y0,
					(unsigned int)(x1 - x0),
					(unsigned int)(y1 - y0));
		}
	}
	mouse_redraw_cursor();
	mouse_set_auto_draw(1);
	wm_frame_active = 0;
	/* The copy can be long; let IRQs run.  vga_present_shadow() keeps the
	 * scheduler from switching away while it owns the damage list.  Put
	 * the caller's interrupt flag back afterwards: this is a syscall, the
	 * stub entered with IF clear, and returning with IRQs on let a timer
	 * tick land between the stub's user-selector reload and its IRET (the
	 * nested handler restored the ring-0 selectors, the IRET then nulled
	 * the user's DS, and the next user data access was a #GP on hardware).
	 */
	__asm__ volatile ("pushfl; popl %0" : "=r"(flags));
	__asm__ volatile ("sti" ::: "memory");
	if (wm_boot_hold)
		;	/* queued; wm_server_boot_release() shows it */
	else if (!wm_shown)
		wm_show_display();
	else if (in->immediate)
		vga_fb_flush();
	else
		vga_fb_flush_budget(VGA_FLUSH_BUDGET_BYTES);
	if (!(flags & 0x200u))
		__asm__ volatile ("cli" ::: "memory");
	if (!wm_first_frame) {
		wm_first_frame = 1;
		serial_puts(SERIAL_COM1, "wm: first frame\n");
	}
	return 0;
}

int wm_server_sync(void)
{
	if (wm_frame_active)
		return -1;
	return 0;
}

static void wm_server_wm_died(void)
{
	unsigned int i;

	if (wm_frame_active) {
		mouse_set_auto_draw(1);
		mouse_redraw_cursor();
	}
	wm_frame_active = 0;
	wm_attached = 0;
	wm_pid = 0;
	wm_cr3 = 0;
	wm_ptr_buttons = 0;
	wm_ptr_capture = -1;
	wm_cursor_override = CURSOR_NO_OVERRIDE;
	wm_pointer_owned = 0;
	wm_runner_active = 0;
	mouse_set_shape(CURSOR_DEFAULT);
	for (i = 0; i < MAX_WINDOWS; i++) {
		windows[i].mapped_kind = WM_KIND_NONE;
		windows[i].mapped_gen = 0;
		windows[i].mapped_pages = 0;
		windows[i].mapped_src = 0;
	}
	wm_full_redraw = 1;
	serial_puts(SERIAL_COM1, "wm: ring-3 WM stopped\n");
}

void wm_server_supervise(void)
{
	unsigned int i, now = get_ticks_ms();

	/* Watchdog: a WM that stops polling for several seconds is treated
	 * like a crash so init can replace it.  Sleeping is not a hang: it is
	 * usually the BKL or the normal 10 ms poll sleep. */
	if (wm_pid && process_is_alive(wm_pid) &&
	    !process_is_sleeping(wm_pid) && wm_attached &&
	    now - wm_last_seen > 15000) {
		serial_puts(SERIAL_COM1, "wm: watchdog, killing WM\n");
		process_kill(wm_pid);
	}

	if (wm_pid && !process_is_alive(wm_pid))
		wm_server_wm_died();

	/* Owner processes that exited close their windows.  Only at a safe
	 * point: the WM may still be between INFO/MAP and PRESENT. */
	if (!windows)
		return;
	if (wm_server_can_reap()) {
		for (i = 0; i < MAX_WINDOWS; i++) {
			struct window *w = &windows[i];

			/* Deferred owner closes: the back mapping is already
			 * gone, free the canvas now. */
			if (w->used && w->closing) {
				w->owner_cr3 = 0;
				wm_release_slot(i);
				wm_request_redraw();
				continue;
			}
			if (!w->used || !w->pid || process_is_alive(w->pid))
				continue;
			if (w->canvas_window)
				w->owner_cr3 = 0;  /* cr3 is gone/reaped */
			wm_close_window(i);
		}
	}
}

void wm_server_init(void)
{
	unsigned int i;

	if (!windows)
		wm_tables_init();
	for (i = 0; windows && i < MAX_WINDOWS; i++) {
		windows[i].used = 0;
		windows[i].closing = 0;
		windows[i].parent = -1;
		windows[i].mapped_kind = WM_KIND_NONE;
		windows[i].mapped_gen = 0;
		windows[i].mapped_pages = 0;
		windows[i].mapped_src = 0;
	}
	wm_full_redraw = 1;
	wm_boot_ready = 0;
	wm_boot_defer = 0;
	wm_ptr_buttons = 0;
	wm_ptr_capture = -1;
	wm_pid = 0;
	wm_cr3 = 0;
	wm_attached = 0;
	wm_frame_active = 0;
	wm_first_frame = 0;
	wm_runner_active = 0;
	wm_boot_hold = 1;
	wm_shown = 0;
	/* The ring-3 WM spawns the first terminal once wm_server_boot_ready()
	 * says the storage scan is done. */
}

static int wm_point_in_rect(int px, int py,
	int rx, int ry, unsigned int rw, unsigned int rh)
{
	return px >= rx && px < rx + (int)rw &&
	       py >= ry && py < ry + (int)rh;
}

/* Focus idx; a window with a modal dialog hands the focus to the dialog
 * (the end of the modal chain), so clicks, Alt+Tab and the dock can never
 * leave the keyboard on a blocked window. */
static void wm_focus_index(unsigned int idx)
{
	unsigned int i;

	if (idx < MAX_WINDOWS && wm_live(idx))
		idx = (unsigned int)wm_modal_top((int)idx);
	if (idx < MAX_WINDOWS && wm_live(idx) && windows[idx].focused)
		return;
	for (i = 0; i < MAX_WINDOWS; i++) {
		int now = wm_live(i) && (i == idx);

		if (!windows[i].used || windows[i].focused == now)
			continue;
		windows[i].focused = now;
	}
	wm_request_redraw();
}

static void wm_focus_top(void)
{
	int order[MAX_WINDOWS];
	unsigned int n = wm_order(order), i;

	/* The first normal window in stacking order (popovers never take the
	 * focus back from a closed window). */
	for (i = 0; i < n; i++)
		if (!windows[order[i]].popover) {
			wm_focus_index((unsigned int)order[i]);
			return;
		}
}

/* Close a window by killing its owner (the WM's close button, or an owner
 * that died).  The owner's other windows (its dialogs) go with it, while
 * their page tables are still valid. */
static void wm_close_window(unsigned int idx)
{
	struct window *w = &windows[idx];
	unsigned int pid = w->pid, i;
	int was_focused = w->focused;
	/* wm_server_supervise() clears owner_cr3 for a reaped owner. */
	int owner_gone = w->canvas_window && !w->owner_cr3;

	if (pid)
		process_kill(pid);
	for (i = 0; i < MAX_WINDOWS; i++)
		if (windows[i].used && (i == idx || (pid && windows[i].pid == pid))) {
			if (windows[i].focused)
				was_focused = 1;
			if (owner_gone)
				windows[i].owner_cr3 = 0;
			wm_release_slot(i);
		}
	if (was_focused || !wm_focused_window())
		wm_focus_top();
	wm_request_redraw();
}

/* Topmost window containing (px,py), or -1.  A popover overrides the normal
 * focus/slot order: it is an overlay panel and always receives the click. */
static int wm_window_at(int px, int py)
{
	int order[MAX_WINDOWS];
	unsigned int n = wm_order(order), i;

	for (i = 0; i < n; i++) {
		const struct window *w = &windows[order[i]];

		if (wm_point_in_rect(px, py, w->x, w->y, w->pw, w->ph))
			return order[i];
	}
	return -1;
}

/* Resize band of a normal window: WM_RESIZE_IN px inside and WM_RESIZE_OUT
 * px outside every edge, with WM_CORNER_IN px corner squares.  Mirrors the
 * ring-3 WM's resize_edges_at(). */
static int wm_in_resize_band(const struct window *w, int mx, int my)
{
	int l = w->x, t = w->y;
	int r = l + (int)w->pw, b = t + (int)w->ph;
	unsigned int xl, xr, yt, yb;
	int near_x, near_y;

	if (w->popover || w->dialog || my < WM_BAR_H)
		return 0;
	/* Corner squares as unsigned range tests: [edge-OUT, edge+CORNER_IN)
	 * on one axis, intersected across the two axes. */
	xl = (unsigned int)(mx - (l - WM_RESIZE_OUT)) <
	     WM_RESIZE_OUT + WM_CORNER_IN;
	xr = (unsigned int)(mx - (r - WM_CORNER_IN)) <
	     WM_RESIZE_OUT + WM_CORNER_IN;
	yt = (unsigned int)(my - (t - WM_RESIZE_OUT)) <
	     WM_RESIZE_OUT + WM_CORNER_IN;
	yb = (unsigned int)(my - (b - WM_CORNER_IN)) <
	     WM_RESIZE_OUT + WM_CORNER_IN;
	if ((xl | xr) & (yt | yb))
		return 1;
	near_x = mx >= l - WM_RESIZE_OUT && mx < r + WM_RESIZE_OUT;
	near_y = my >= t - WM_RESIZE_OUT && my < b + WM_RESIZE_OUT;
	return (near_y && mx >= l - WM_RESIZE_OUT && mx < l + WM_RESIZE_IN) ||
	       (near_y && mx >= r - WM_RESIZE_IN && mx < r + WM_RESIZE_OUT) ||
	       (near_x && my >= t - WM_RESIZE_OUT && my < t + WM_RESIZE_IN) ||
	       (near_x && my >= b - WM_RESIZE_IN && my < b + WM_RESIZE_OUT);
}

static int wm_hit_one(struct window *w, int mx, int my, int *edges)
{
	*edges = 0;
	if (!w->used || w->closing)
		return 0;
	if (wm_in_resize_band(w, mx, my)) {
		*edges = 1;
		return 1;
	}
	return wm_point_in_rect(mx, my, w->x, w->y, w->pw, w->ph);
}

/* Topmost window for a pointer position, in the WM's painting order.  A
 * resize band wins over a plain rectangle hit, so a front window's outside
 * band is not stolen by a window behind it.  *edges is 1 for a band hit. */
static int wm_resize_target(int px, int py, int *edges)
{
	int order[MAX_WINDOWS];
	unsigned int n, i;

	*edges = 0;
	if (!windows)
		return -1;
	n = wm_order(order);
	for (i = 0; i < n; i++)
		if (wm_hit_one(&windows[order[i]], px, py, edges))
			return order[i];
	return -1;
}

static void wm_clamp_window(struct window *w, int nx, int ny)
{
	int fbw = (int)vga_fb_width();
	int fbh = (int)vga_fb_height();
	/* Allow a window to hang off the left, right and bottom edges, but
	 * keep a strip of the title bar reachable and never let it overlap the
	 * system bar at the top. */
	int minx = WM_DRAG_VISIBLE - (int)w->pw;
	int maxx = fbw - WM_DRAG_VISIBLE;
	int miny = WM_BAR_H;
	int maxy = fbh - WM_BORDER_W - WM_TITLE_H;

	if (w->popover) {
		/* A popover is an overlay panel: keep all of it on screen,
		 * flush under the bar and against the right edge. */
		minx = 0;
		maxx = fbw - (int)w->pw;
		miny = WM_BAR_H;
		maxy = fbh - (int)w->ph;
		if (minx > maxx)
			minx = maxx = 0;
		if (miny > maxy)
			miny = maxy = WM_BAR_H + 2;
		if (nx < minx)
			nx = minx;
		else if (nx > maxx)
			nx = maxx;
		if (ny < miny)
			ny = miny;
		else if (ny > maxy)
			ny = maxy;
		w->x = nx;
		w->y = ny;
		return;
	}

	if (minx > maxx)
		minx = maxx = 0;
	if (miny > maxy)
		miny = maxy = WM_BAR_H;
	if (nx < minx)
		nx = minx;
	else if (nx > maxx)
		nx = maxx;
	if (ny < miny)
		ny = miny;
	else if (ny > maxy)
		ny = maxy;
	w->x = nx;
	w->y = ny;
}

/* Fill the intersection of rect (rx,ry,rw,rh) with clip rect (cx,cy,cw,ch). */

/* Repaint the desktop rectangle (x, y, w, h): background, then every
   intersecting window back-to-front (focused last), then mark it dirty.  The
   caller handles the mouse cursor.  The rect must lie below the system bar
   (windows are clamped to y >= WM_BAR_H, so the bar is never overlapped and
   needs no clip variant). */

/* Move a window in the shadow buffer: copy its rect, redraw the exposed
   sliver, keep the cursor on top, and flush the swept band immediately so a
   drag step is always one consistent frame (a budgeted flush would copy only
   the top rows of the band per iteration and the window would appear to
   stretch while the mouse keeps moving). */


void wm_pump_keyboard(void)
{
	struct window *fw = wm_focused_window();
	static unsigned int last_hw_poll;
	unsigned int now = get_ticks_ms();
	int n;

	if (!windows || io_keyboard_raw())
		return;   /* an inline command is polling for keys itself */
	if (!fw && !wm_runner_active)
		return;

	for (n = 0; n < 8; n++) {
		int k = io_poll_key();
		if (!k && (now - last_hw_poll) >= (io_keyboard_irq_masked() ? 5 : 50)) {
			/* Fallback paths: IRQ1 was storm-masked, or no IRQ is
			 * delivering; sample the controller directly (faster
			 * when masked, so fast typing isn't dropped). */
			k = io_poll_key_with_hw();
			last_hw_poll = now;
		}
		if (!k)
			break;
		/* Win/Super toggles the WM's app runner.  Only claim it while
		 * a WM is attached; otherwise it is not ours to consume. */
		if (k == IO_KEY_META) {
			if (wm_attached)
				wm_runner_active = !wm_runner_active;
			continue;
		}
		/* While the runner owns the keyboard, keys go to its input
		 * ring instead of the focused window.  Enter and Esc also
		 * release the grab so a lost WM cannot leave it stuck. */
		if (wm_runner_active) {
			wm_chord_push(WM_CHORD_KEY | (unsigned int)k);
			if (k == 0x1B || k == '\n')
				wm_runner_active = 0;
			continue;
		}
		/* Alt+Tab and Shift+Alt+Tab are global window-switcher chords:
		 * they must not reach the focused window (or a popover).  A
		 * typematic repeat after Alt was released is ignored. */
		if (k == IO_KEY_ALT_TAB || k == IO_KEY_ALT_SHIFT_TAB) {
			if (io_alt_down())
				wm_chord_push(k == IO_KEY_ALT_TAB ?
					      WM_CHORD_NEXT : WM_CHORD_PREV);
			continue;
		}
		if (fw && fw->canvas_window) {
			unsigned int next = (fw->key_head + 1) % 16;

			if (next != fw->key_tail) {
				fw->keys[fw->key_head] = k;
				fw->key_head = next;
			}
			wm_wake_owner(fw);
		}
	}
}





void wm_handle_kexec(void)
{
	if (kexec_busy)
		return;
	/* A command pack for /ramfs (checked before kexec: both start with
	 * 'K', and the kexec detector drops anything that is not KXE2). */
	if (payload_pending()) {
		kexec_busy = 1;
		if (process_create("payload", program_payload_main) < 0)
			kexec_busy = 0;
		return;
	}
	if (kexec_pending()) {
		kexec_busy = 1;
		if (process_create("kexec", program_kexec_main) < 0)
			kexec_busy = 0;
		return;
	}
	/* Same over UDP: the host's `make net-dev` is picked up from here. */
	if (netkexec_pending()) {
		kexec_busy = 1;
		if (process_create("netkexec", program_netkexec_main) < 0)
			kexec_busy = 0;
	}
}

