/* Syscall wrappers for the ring-3 window manager.  User pointers are checked
 * against the caller's page tables and copied before the kernel touches them;
 * a buggy WM returns -1 instead of faulting in ring 0. */

#include "sys_wm.h"
#include "syscall.h"
#include "paging.h"
#include "process.h"
#include "wm.h"
#include "serial.h"
#include "timer.h"
#include "blit.h"

static int user_ok(const void *p, unsigned int size, int write)
{
	return paging_user_range_ok(current_proc()->cr3,
				    (unsigned int)p, size, write);
}

static void copy_to_user(void *dst, const void *src, unsigned int n)
{
	unsigned char *d = (unsigned char *)dst;
	const unsigned char *s = (const unsigned char *)src;
	while (n--)
		*d++ = *s++;
}

static void copy_from_user(void *dst, const void *src, unsigned int n)
{
	unsigned char *d = (unsigned char *)dst;
	const unsigned char *s = (const unsigned char *)src;
	while (n--)
		*d++ = *s++;
}

static void zero_struct(void *p, unsigned int n)
{
	unsigned char *d = (unsigned char *)p;
	while (n--)
		*d++ = 0;
}

int sys_wm_attach(struct wm_screen_info *out)
{
	struct wm_screen_info info;
	int r;

	if (!user_ok(out, sizeof(info), 1))
		return -1;
	zero_struct(&info, sizeof(info));
	r = wm_server_attach(&info);
	if (r == 0)
		copy_to_user(out, &info, sizeof(info));
	return r;
}

int sys_wm_info(unsigned int index, struct wm_window_info *out)
{
	struct wm_window_info info;
	int r;

	if (!user_ok(out, sizeof(info), 1))
		return -1;
	zero_struct(&info, sizeof(info));
	r = wm_server_info(index, &info);
	if (r >= 0)
		copy_to_user(out, &info, sizeof(info));
	return r;
}

int sys_wm_map(unsigned int index, struct wm_map_info *out)
{
	struct wm_map_info info;
	int r;

	if (!user_ok(out, sizeof(info), 1))
		return -1;
	zero_struct(&info, sizeof(info));
	r = wm_server_map(index, &info);
	if (r == 0)
		copy_to_user(out, &info, sizeof(info));
	return r;
}

int sys_wm_ack(unsigned int index, unsigned int seq)
{
	return wm_server_ack(index, seq);
}

int sys_wm_focus(unsigned int index)
{
	return wm_server_focus(index);
}

int sys_wm_set_geom(unsigned int index, const struct wm_geom *in)
{
	struct wm_geom g;

	if (!user_ok(in, sizeof(g), 0))
		return -1;
	copy_from_user(&g, in, sizeof(g));
	return wm_server_set_geom(index, g.x, g.y);
}

int sys_wm_create_term(void)
{
	return wm_server_create_term();
}

int sys_wm_close(unsigned int index)
{
	return wm_server_close(index);
}

int sys_wm_poll(struct wm_status *out)
{
	struct wm_status st;
	int r;

	if (!user_ok(out, sizeof(st), 1))
		return -1;
	zero_struct(&st, sizeof(st));
	r = wm_server_poll(&st);
	if (r == 0)
		copy_to_user(out, &st, sizeof(st));
	return r;
}

int sys_wm_begin(void)
{
	return wm_server_begin();
}

int sys_wm_present(const struct wm_present_info *in)
{
	struct wm_present_info p;

	if (!user_ok(in, sizeof(p), 0))
		return -1;
	copy_from_user(&p, in, sizeof(p));
	return wm_server_present(&p);
}

int sys_wm_gfx_fill(const struct wm_gfx_fill *in)
{
	struct wm_gfx_fill f;

	if (!wm_server_is_wm() || !user_ok(in, sizeof(f), 0))
		return -1;
	copy_from_user(&f, in, sizeof(f));
	return blit_screen_fill(f.x, f.y, f.w, f.h, f.rgb);
}

int sys_wm_gfx_copy(const struct wm_gfx_copy *in)
{
	struct wm_gfx_copy c;

	if (!wm_server_is_wm() || !user_ok(in, sizeof(c), 0))
		return -1;
	copy_from_user(&c, in, sizeof(c));
	return blit_screen_copy(c.dx, c.dy, c.sx, c.sy, c.w, c.h);
}

int sys_wm_gfx_canvas(const struct wm_gfx_canvas *in)
{
	struct wm_gfx_canvas c;

	if (!wm_server_is_wm() || !user_ok(in, sizeof(c), 0))
		return -1;
	copy_from_user(&c, in, sizeof(c));
	return wm_server_canvas_blit(&c);
}

int sys_wm_key_poll(void)
{
	return wm_server_key_poll();
}

int sys_wm_boot_defer(int on)
{
	return wm_server_boot_defer(on);
}

int sys_wm_sync(void)
{
	return wm_server_sync();
}

int sys_win_create(const struct win_create *in, struct win_info *out)
{
	struct win_create create;
	struct win_info info;
	int r;

	if (!user_ok(in, sizeof(create), 0) ||
	    !user_ok(out, sizeof(info), 1))
		return -1;
	copy_from_user(&create, in, sizeof(create));
	zero_struct(&info, sizeof(info));
	r = wm_server_win_create(&create, &info);
	if (r == 0)
		copy_to_user(out, &info, sizeof(info));
	return r;
}

/* One serial line when the first terminal presents a frame: the end point of
 * the boot-time measurement ("[boot] ..." lines are relative to the PIT
 * start, this is uptime).  The bootscan log window presents before it and is
 * deliberately not counted here. */
volatile int wm_first_window_presented;

static int is_term_proc(void)
{
	const char *n = current_proc() ? current_proc()->name : "";

	return n[0] == 't' && n[1] == 'e' && n[2] == 'r' && n[3] == 'm' &&
	       n[4] == '\0';
}

static void boot_first_present(void)
{
	static int done;

	if (done || !is_term_proc())
		return;
	done = 1;
	wm_first_window_presented = 1;
	serial_puts(SERIAL_COM1, "wm: first window frame (");
	serial_puts(SERIAL_COM1, current_proc()->name);
	serial_puts(SERIAL_COM1, ") at ");
	serial_putdec(SERIAL_COM1, get_ticks_ms());
	serial_puts(SERIAL_COM1, " ms\n");
}

int sys_win_present(const struct wm_win_present *in)
{
	struct wm_win_present p;

	boot_first_present();

	if (!in)
		return wm_server_win_present(0);
	if (!user_ok(in, sizeof(p), 0))
		return -1;
	copy_from_user(&p, in, sizeof(p));
	return wm_server_win_present(&p);
}

int sys_win_close(void)
{
	return wm_server_win_close();
}

int sys_win_info(struct win_info *out)
{
	struct win_info info;
	int r;

	if (!user_ok(out, sizeof(info), 1))
		return -1;
	zero_struct(&info, sizeof(info));
	r = wm_server_win_info(&info);
	if (r == 0)
		copy_to_user(out, &info, sizeof(info));
	return r;
}

int sys_win_ack_resize(void)
{
	return wm_server_win_ack_resize();
}

int sys_win_pointer(struct win_pointer *out)
{
	struct win_pointer p;
	int r;

	if (!user_ok(out, sizeof(p), 1))
		return -1;
	zero_struct(&p, sizeof(p));
	r = wm_server_win_pointer(&p);
	if (r == 0)
		copy_to_user(out, &p, sizeof(p));
	return r;
}

int sys_win_event(struct win_event *out)
{
	struct win_event e;
	int r;

	if (!user_ok(out, sizeof(e), 1))
		return -1;
	zero_struct(&e, sizeof(e));
	r = wm_server_win_event(&e);
	if (r == 1)
		copy_to_user(out, &e, sizeof(e));
	return r;
}

int sys_win_scroll(struct win_scroll *out)
{
	struct win_scroll s;
	int r;

	if (!user_ok(out, sizeof(s), 1))
		return -1;
	zero_struct(&s, sizeof(s));
	r = wm_server_win_scroll(&s);
	if (r >= 0)
		copy_to_user(out, &s, sizeof(s));
	return r;
}

int sys_wm_resize(unsigned int index, const struct wm_size *in)
{
	struct wm_size s;

	if (!user_ok(in, sizeof(s), 0))
		return -1;
	copy_from_user(&s, in, sizeof(s));
	return wm_server_resize(index, s.w, s.h, s.dx, s.dy);
}

int sys_win_key_wait(unsigned int timeout_ms)
{
	return wm_server_key_wait(timeout_ms);
}

int sys_win_resize_self(unsigned int w, unsigned int h)
{
	return wm_server_win_resize_self(w, h);
}

int sys_win_set_cursor(int shape)
{
	return wm_server_win_set_cursor(shape);
}

int sys_win_select(int id)
{
	return wm_server_win_select(id);
}

int sys_wm_set_cursor(int shape)
{
	return wm_server_set_cursor(shape);
}

int sys_wm_mouse_capture(int on)
{
	return wm_server_set_pointer_capture(on);
}

int sys_wm_wallpaper(int op)
{
	if (op != 1)
		return -1;
	wm_server_wallpaper_changed();
	return 0;
}

int sys_wm_prefs(int op, void *arg)
{
	struct wm_prefs p;

	if (op == SYS_WM_PREFS_GET) {
		if (!user_ok(arg, sizeof(p), 1))
			return -1;
		if (wm_server_prefs_get(&p) != 0)
			return -1;
		copy_to_user(arg, &p, sizeof(p));
		return 0;
	}
	if (op == SYS_WM_PREFS_SET) {
		if (!user_ok(arg, sizeof(p), 0))
			return -1;
		copy_from_user(&p, arg, sizeof(p));
		return wm_server_prefs_set(&p);
	}
	return -1;
}

int sys_wm_open_settings(int section)
{
	if (section < 0 || section >= WM_SETTINGS_COUNT)
		return -1;
	return wm_server_open_settings((unsigned int)section);
}
