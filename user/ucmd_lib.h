/* Tiny userland shim for ring-3 commands: syscall wrappers + string output.
 * Freestanding (no libc); include "syscall.h" for the syscall numbers. */
#ifndef UCMD_LIB_H
#define UCMD_LIB_H

#include "syscall.h"
#include "cursor_abi.h"
#include "wm_abi.h"

#ifdef UCMD_LINUX
/* The Linux harness implements the same little syscall ABI in
 * linux/syscall.c; no ring transition is involved. */
int u_syscall0(int num);
int u_syscall1(int num, int a1);
int u_syscall2(int num, int a1, int a2);
int u_syscall3(int num, int a1, int a2, int a3);
#else
static inline int u_syscall1(int num, int a1)
{
	int ret;
	__asm__ volatile ("int $0x80"
			  : "=a"(ret)
			  : "a"(num), "b"(a1)
			  : "memory");
	return ret;
}

static inline int u_syscall0(int num)
{
	int ret;
	__asm__ volatile ("int $0x80"
			  : "=a"(ret)
			  : "a"(num)
			  : "memory");
	return ret;
}

static inline int u_syscall2(int num, int a1, int a2)
{
	int ret;
	__asm__ volatile ("int $0x80"
			  : "=a"(ret)
			  : "a"(num), "b"(a1), "c"(a2)
			  : "memory");
	return ret;
}

static inline int u_syscall3(int num, int a1, int a2, int a3)
{
	int ret;
	__asm__ volatile ("int $0x80"
			  : "=a"(ret)
			  : "a"(num), "b"(a1), "c"(a2), "d"(a3)
			  : "memory");
	return ret;
}
#endif /* !UCMD_LINUX */

static inline void u_putc(char c)
{
	char b[2];

	b[0] = c;
	b[1] = '\0';
	u_syscall1(SYS_PUTSTR, (int)b);
}

static inline void u_puts(const char *s)
{
	u_syscall1(SYS_PUTSTR, (int)s);
}

static inline void u_putdec(unsigned int n)
{
	char buf[12];
	char *p = buf + sizeof(buf) - 1;

	*p = '\0';
	if (n == 0) {
		u_putc('0');
		return;
	}
	while (n) {
		*--p = (char)('0' + (n % 10));
		n /= 10;
	}
	u_puts(p);
}

static inline void u_puthex(unsigned int n)
{
	static const char hex[] = "0123456789ABCDEF";
	char buf[11];
	int i;

	for (i = 0; i < 8; i++)
		buf[i] = hex[(n >> (28 - i * 4)) & 0xF];
	buf[8] = '\0';
	u_puts(buf);
}

/* "a.b.c.d" (strict, 4 parts, 0-255) -> 0, else -1. */
static inline int u_parse_ip(const char *s, unsigned char ip[4])
{
	unsigned int i, val = 0, nparts = 0;
	int have_digit = 0;

	for (i = 0; ; i++) {
		char c = s[i];

		if (c >= '0' && c <= '9') {
			val = val * 10 + (unsigned int)(c - '0');
			if (val > 255)
				return -1;
			have_digit = 1;
		} else if (c == '.' || c == '\0') {
			if (!have_digit || nparts >= 4)
				return -1;
			ip[nparts++] = (unsigned char)val;
			val = 0;
			have_digit = 0;
			if (c == '\0')
				break;
		} else {
			return -1;
		}
	}
	return (nparts == 4) ? 0 : -1;
}

static inline void u_put_ip(const unsigned char ip[4])
{
	unsigned int i;

	for (i = 0; i < 4; i++) {
		if (i)
			u_putc('.');
		u_putdec(ip[i]);
	}
}

static inline void u_put_hex2(unsigned int v)
{
	static const char hex[] = "0123456789ABCDEF";

	u_putc(hex[(v >> 4) & 0xF]);
	u_putc(hex[v & 0xF]);
}

static inline void u_put_mac(const unsigned char mac[6])
{
	unsigned int i;

	for (i = 0; i < 6; i++) {
		if (i)
			u_putc(':');
		u_put_hex2(mac[i]);
	}
}

static inline int u_getcwd(char *buf, unsigned int max)
{
	return u_syscall2(SYS_GETCWD, (int)buf, (int)max);
}

#ifdef UCMD_HOST_CLOCK
/* Host regression tests compile the drawing code without a kernel; the few
 * widgets that read the clock (scrollbar animation, caret blink, progress
 * shimmer) can drive it explicitly. */
extern unsigned int ucmd_host_clock;
static inline unsigned int u_ticks_ms(void)
{
	return ucmd_host_clock;
}
#else
static inline unsigned int u_ticks_ms(void)
{
	return (unsigned int)u_syscall0(SYS_GET_TICKS_MS);
}
#endif

/* Kernel boot logs (the `bootscan` window's tabs).  STAT fills the source's
 * counters; READ copies one SYS_BOOTLOG_CHUNK chunk at an absolute offset. */
static inline int u_bootlog_stat(int source, struct sys_bootlog *out)
{
	return u_syscall2(SYS_BOOTLOG,
			  SYS_BOOTLOG_OP(source, SYS_BOOTLOG_STAT),
			  (int)out);
}

static inline int u_bootlog_read(int source, unsigned int off, char *buf)
{
	return u_syscall3(SYS_BOOTLOG,
			  SYS_BOOTLOG_OP(source, SYS_BOOTLOG_READ),
			  (int)off, (int)buf);
}

/* Cursor position of this process's terminal screen (linear cell index);
 * used by `top` to repaint its frame in place. */
static inline void u_sleep_ms(unsigned int ms)
{
	u_syscall1(SYS_SLEEP_MS, (int)ms);
}

static inline void u_exit(int code)
{
	u_syscall1(SYS_EXIT, code);
	for (;;)
		;
}

static inline int u_rtc_hms(struct sys_time *t)
{
	return u_syscall1(SYS_RTC_HMS, (int)t);
}

static inline int u_rtc_datetime(char *buf, unsigned int max)
{
	return u_syscall2(SYS_RTC_DATETIME, (int)buf, (int)max);
}

/* Full RTC date/time (year 1970-2069) and its setter.  The setter validates
 * the fields and returns 0 on success. */
static inline int u_rtc_get(struct sys_datetime *t)
{
	return u_syscall1(SYS_RTC_GET, (int)t);
}

static inline int u_rtc_set(const struct sys_datetime *t)
{
	return u_syscall1(SYS_RTC_SET, (int)t);
}

/* Time zone (SYS_TZ, kernel/tzconf.c).  The RTC, time_t and NTP stay UTC;
 * these apply the civil zone on top.  u_tz_local reads the RTC through the
 * zone and returns the local fields plus the offset/abbreviation in effect.
 * u_rtc_set_local interprets the fields as local time and writes UTC. */
static inline int u_tz_get(struct sys_tz *tz)
{
	return u_syscall2(SYS_TZ, SYS_TZ_GET, (int)tz);
}

static inline int u_tz_set(const struct sys_tz *tz)
{
	return u_syscall2(SYS_TZ, SYS_TZ_SET, (int)tz);
}

static inline int u_tz_local(struct sys_local_time *lt)
{
	return u_syscall2(SYS_TZ, SYS_TZ_LOCAL, (int)lt);
}

static inline int u_rtc_set_local(const struct sys_datetime *t)
{
	return u_syscall1(SYS_RTC_SET_LOCAL, (int)t);
}

/* Fetch the UTC time from an SNTP server (empty name = pool.ntp.org) and
 * fill `dt`.  Returns SYS_NTP_*; the kernel owns the NIC for the duration. */
static inline int u_ntp_sync(const char *server, unsigned int timeout_ms,
			     struct sys_datetime *dt)
{
	return u_syscall3(SYS_NTP_SYNC, (int)server, (int)timeout_ms, (int)dt);
}

/* Window-manager service (only the kernel-spawned /ramfs/bin/wm may use it). */
static inline int u_wm_attach(struct wm_screen_info *out)
{
	return u_syscall1(SYS_WM_ATTACH, (int)out);
}

static inline int u_wm_info(unsigned int index, struct wm_window_info *out)
{
	return u_syscall2(SYS_WM_INFO, (int)index, (int)out);
}

static inline int u_wm_map(unsigned int index, struct wm_map_info *out)
{
	return u_syscall2(SYS_WM_MAP, (int)index, (int)out);
}

static inline int u_wm_ack(unsigned int index, unsigned int seq)
{
	return u_syscall2(SYS_WM_ACK, (int)index, (int)seq);
}

static inline int u_wm_focus(unsigned int index)
{
	return u_syscall1(SYS_WM_FOCUS, (int)index);
}

static inline int u_wm_set_geom(unsigned int index, int x, int y)
{
	struct wm_geom g;

	g.x = x;
	g.y = y;
	return u_syscall2(SYS_WM_SET_GEOM, (int)index, (int)&g);
}

static inline int u_wm_create_term(void)
{
	return u_syscall0(SYS_WM_CREATE_TERM);
}

static inline int u_wm_close(unsigned int index)
{
	return u_syscall1(SYS_WM_CLOSE, (int)index);
}

static inline int u_wm_poll(struct wm_status *out)
{
	return u_syscall1(SYS_WM_POLL, (int)out);
}

static inline int u_wm_begin(void)
{
	return u_syscall0(SYS_WM_BEGIN);
}

static inline int u_wm_present(struct wm_present_info *in)
{
	return u_syscall1(SYS_WM_PRESENT, (int)in);
}

static inline int u_gfx_fill(const struct wm_gfx_fill *f)
{
	return u_syscall1(SYS_GFX_FILL, (int)f);
}

static inline int u_gfx_copy(const struct wm_gfx_copy *c)
{
	return u_syscall1(SYS_GFX_COPY, (int)c);
}

static inline int u_wm_gfx_canvas(const struct wm_gfx_canvas *c)
{
	return u_syscall1(SYS_GFX_CANVAS, (int)c);
}

static inline int u_wm_boot_defer(int on)
{
	return u_syscall1(SYS_WM_BOOT_DEFER, on);
}

static inline int u_wm_sync(void)
{
	return u_syscall0(SYS_WM_SYNC);
}

/* Generic canvas window (gfx commands own a window instead of replacing a
 * terminal's content). */
static inline int u_win_create_full(unsigned int w, unsigned int h,
				    const char *title, unsigned int flags,
				    unsigned int parent, struct win_info *out)
{
	struct win_create in;
	unsigned int i = 0;

	in.w = w;
	in.h = h;
	in.flags = flags;
	in.parent = parent;
	while (title && title[i] && i < sizeof(in.title) - 1) {
		in.title[i] = title[i];
		i++;
	}
	in.title[i] = '\0';
	return u_syscall2(SYS_WIN_CREATE, (int)&in, (int)out);
}

static inline int u_win_create_flags(unsigned int w, unsigned int h,
				     const char *title, unsigned int flags,
				     struct win_info *out)
{
	return u_win_create_full(w, h, title, flags, 0, out);
}

/* A dialog: another window of this process, transient for `parent` (a
 * struct win_info.id).  WIN_F_MODAL blocks the parent while it is open.
 * The implicit-window calls keep targeting the primary window until
 * u_win_select() picks the dialog. */
static inline int u_win_create_dialog(unsigned int w, unsigned int h,
				      const char *title, unsigned int flags,
				      unsigned int parent, struct win_info *out)
{
	return u_win_create_full(w, h, title, flags | WIN_F_DIALOG, parent,
				 out);
}

/* Pick the window the implicit-window calls act on: an id, or -1 for the
 * primary window. */
static inline int u_win_select(int id)
{
	return u_syscall1(SYS_WIN_SELECT, id);
}

static inline int u_win_create(unsigned int w, unsigned int h, const char *title,
			       struct win_info *out)
{
	return u_win_create_flags(w, h, title, 0, out);
}

/* A chromeless panel anchored by the WM under the top-bar status icons. */
static inline int u_win_create_popover(unsigned int w, unsigned int h,
				       const char *title,
				       struct win_info *out)
{
	return u_win_create_flags(w, h, title, WIN_F_POPOVER, out);
}

static inline int u_win_present(void)
{
	return u_syscall1(SYS_WIN_PRESENT, 0);
}

/* Publish only the content-relative rectangle that changed. */
static inline int u_win_present_rect(int x, int y, unsigned int w,
				     unsigned int h)
{
	struct wm_win_present in;

	in.x = (unsigned int)x;
	in.y = (unsigned int)y;
	in.w = w;
	in.h = h;
	return u_syscall1(SYS_WIN_PRESENT, (int)&in);
}

static inline int u_win_close(void)
{
	return u_syscall0(SYS_WIN_CLOSE);
}

static inline int u_win_info(struct win_info *out)
{
	return u_syscall1(SYS_WIN_INFO, (int)out);
}

static inline int u_win_ack_resize(void)
{
	return u_syscall0(SYS_WIN_ACK_RESIZE);
}

/* Ask the kernel to grow/shrink this canvas window (a popover expanding a
 * section); ngui_begin() acknowledges the new canvas on the next frame. */
static inline int u_win_resize_self(unsigned int w, unsigned int h)
{
	return u_syscall2(SYS_WIN_RESIZE_SELF, (int)w, (int)h);
}

/* Cursor shown while the pointer is over this window's content
 * (enum cursor_shape in cursor_abi.h). */
static inline int u_win_set_cursor(int shape)
{
	return u_syscall1(SYS_WIN_SET_CURSOR, shape);
}

/* WM only: cursor for the WM's own chrome and drags; CURSOR_NO_OVERRIDE
 * hands the pointer back to the windows. */
static inline int u_wm_set_cursor(int shape)
{
	return u_syscall1(SYS_WM_SET_CURSOR, shape);
}

/* WM only: take the pointer while dragging/resizing, so canvas clients do
 * not see the held button; release it when the drag ends. */
static inline int u_wm_mouse_capture(int on)
{
	return u_syscall1(SYS_WM_MOUSE_CAPTURE, on);
}

/* Window-manager preferences (struct wm_prefs in wm_abi.h) and the request
 * that focuses/starts the Settings app at a section. */
static inline int u_wm_get_prefs(struct wm_prefs *out)
{
	return u_syscall2(SYS_WM_PREFS, SYS_WM_PREFS_GET, (int)out);
}

static inline int u_wm_set_prefs(const struct wm_prefs *in)
{
	return u_syscall2(SYS_WM_PREFS, SYS_WM_PREFS_SET, (int)in);
}

static inline int u_open_settings(int section)
{
	return u_syscall1(SYS_WM_OPEN_SETTINGS, section);
}

static inline int u_screen_size(unsigned int *w, unsigned int *h)
{
	struct sys_screen s;

	if (u_syscall1(SYS_SCREEN_INFO, (int)&s) != 0)
		return -1;
	*w = s.width;
	*h = s.height;
	return 0;
}

static inline int u_win_pointer(struct win_pointer *out)
{
	return u_syscall1(SYS_WIN_POINTER, (int)out);
}

static inline int u_win_event(struct win_event *out)
{
	return u_syscall1(SYS_WIN_EVENT, (int)out);
}

static inline int u_win_scroll(struct win_scroll *out)
{
	return u_syscall1(SYS_WIN_SCROLL, (int)out);
}

static inline int u_wm_resize(unsigned int index, unsigned int cw,
			      unsigned int ch, int dx, int dy)
{
	struct wm_size s;

	s.w = cw;
	s.h = ch;
	s.dx = dx;
	s.dy = dy;
	return u_syscall2(SYS_WM_RESIZE, (int)index, (int)&s);
}

static inline int u_win_key_wait(unsigned int timeout_ms)
{
	return u_syscall1(SYS_WIN_KEY_WAIT, (int)timeout_ms);
}

static inline int u_joystick(struct sys_joystick *out)
{
	return u_syscall1(SYS_JOYSTICK, (int)out);
}

static inline int u_tty_create(void)
{
	return u_syscall0(SYS_TTY_CREATE);
}

static inline int u_tty_alloc(void)
{
	return u_syscall0(SYS_TTY_ALLOC);
}

static inline int u_tty_read(int id, char *buf, unsigned int max)
{
	return u_syscall3(SYS_TTY_READ, id, (int)buf, (int)max);
}

static inline int u_tty_write(int id, const char *buf, unsigned int len)
{
	return u_syscall3(SYS_TTY_WRITE, id, (int)buf, (int)len);
}

static inline int u_tty_close(int id)
{
	return u_syscall1(SYS_TTY_CLOSE, id);
}

static inline int u_spawn(const char *path, const char *arg, int tty,
			  const char *cwd)
{
	struct sys_spawn s;

	s.path = path;
	s.arg = arg;
	s.cwd = cwd;
	s.tty = (unsigned int)tty;
	s.flags = 0;
	return u_syscall1(SYS_SPAWN, (int)&s);
}

/* Give the child to the caller's parent (the terminal/WM session) instead of
 * the caller, so it survives a launcher/file-manager exit but not the
 * session. */
static inline int u_spawn_detached(const char *path, const char *arg, int tty,
				   const char *cwd)
{
	struct sys_spawn s;

	s.path = path;
	s.arg = arg;
	s.cwd = cwd;
	s.tty = (unsigned int)tty;
	s.flags = SYS_SPAWN_DETACH;
	return u_syscall1(SYS_SPAWN, (int)&s);
}

static inline int u_is_init(void)
{
	return u_syscall0(SYS_IS_INIT);
}

static inline int u_spawn_kcmd(const char *name, const char *arg, int tty)
{
	return u_syscall3(SYS_SPAWN_KCMD, (int)name, (int)arg, tty);
}

static inline int u_getpid(void)
{
	return u_syscall0(SYS_GETPID);
}

static inline int u_alive(unsigned int pid)
{
	return u_syscall1(SYS_ALIVE, (int)pid);
}

static inline int u_kill(unsigned int pid)
{
	return u_syscall1(SYS_KILL, (int)pid);
}

static inline int u_chdir(const char *path)
{
	return u_syscall1(SYS_CHDIR, (int)path);
}

static inline int u_key_poll(void)
{
	return u_syscall0(SYS_KEY_POLL);
}

static inline int u_schedinfo(struct sys_schedinfo *out)
{
	return u_syscall1(SYS_SCHEDINFO, (int)out);
}

static inline int u_procinfo(unsigned int index, struct sys_procinfo *out)
{
	return u_syscall2(SYS_PROCINFO, (int)index, (int)out);
}

static inline int u_cpu_temp(struct sys_cputemp *out)
{
	return u_syscall1(SYS_CPU_TEMP, (int)out);
}

static inline int u_sensors(struct sys_sensors *out)
{
	return u_syscall1(SYS_SENSORS, (int)out);
}

static inline int u_tpec_sensors(struct sys_tpec_sensors *out)
{
	return u_syscall1(SYS_TPEC_SENSORS, (int)out);
}

static inline int u_cros_sensors(struct sys_cros_sensors *out)
{
	return u_syscall1(SYS_CROS_EC_SENSORS, (int)out);
}

static inline int u_power_info(struct sys_powerinfo *out, unsigned int flags)
{
	return u_syscall2(SYS_POWER_INFO, (int)out, (int)flags);
}

/* Panel brightness in percent (-1 when the machine has no PWM backlight). */
static inline int u_backlight_get(void)
{
	return u_syscall2(SYS_BACKLIGHT, SYS_BACKLIGHT_GET, 0);
}

static inline int u_backlight_set(int percent)
{
	return u_syscall2(SYS_BACKLIGHT, SYS_BACKLIGHT_SET, percent);
}

/* CPU power mode: -1 when the CPU has no P-state control. */
static inline int u_cpufreq_get(void)
{
	return u_syscall1(SYS_CPUFREQ, SYS_CPUFREQ_GET);
}

static inline int u_cpufreq_set(int mode)
{
	return u_syscall1(SYS_CPUFREQ, mode);
}

/* Path metadata (size, directory flag, read-only mount). */
static inline int u_stat(const char *path, struct sys_stat *out)
{
	return u_syscall2(SYS_FS_STAT, (int)path, (int)out);
}

/* ---- open file handles (POSIX-style fd API) ---- */
static inline int u_open(const char *path, unsigned int flags)
{
	return u_syscall2(SYS_OPEN, (int)path, (int)flags);
}

static inline int u_read(int fd, void *buf, unsigned int len)
{
	return u_syscall3(SYS_READ, fd, (int)buf, (int)len);
}

static inline int u_write(int fd, const void *buf, unsigned int len)
{
	return u_syscall3(SYS_WRITE, fd, (int)buf, (int)len);
}

static inline int u_seek(int fd, int off, int whence)
{
	return u_syscall3(SYS_SEEK, fd, off, whence);
}

static inline int u_close(int fd)
{
	return u_syscall1(SYS_CLOSE, fd);
}

static inline int u_fstat(int fd, struct sys_stat *out)
{
	return u_syscall2(SYS_FSTAT, fd, (int)out);
}

static inline int u_ftruncate(int fd, unsigned int size)
{
	return u_syscall2(SYS_FTRUNCATE, fd, (int)size);
}

/* Positional read/write: does not move the handle position. */
static inline int u_pread(int fd, unsigned int off, void *buf,
			  unsigned int len)
{
	struct sys_rw rq;

	rq.fd = fd;
	rq.buf = buf;
	rq.len = len;
	rq.off = off;
	return u_syscall1(SYS_PREAD, (int)&rq);
}

static inline int u_pwrite(int fd, unsigned int off, const void *buf,
			   unsigned int len)
{
	struct sys_rw rq;

	rq.fd = fd;
	rq.buf = (void *)buf;
	rq.len = len;
	rq.off = off;
	return u_syscall1(SYS_PWRITE, (int)&rq);
}

/* Write the whole buffer unless a short write or error interrupts it. */
static inline int u_write_all(int fd, const void *buf, unsigned int len)
{
	unsigned int done = 0;

	while (done < len) {
		int r = u_write(fd, (const char *)buf + done, len - done);

		if (r < 0)
			return r;
		if (!r)
			return SYS_EWRITE;
		done += (unsigned int)r;
	}
	return 0;
}

/* Whole file in bounded chunks: each SYS_READ is one short filesystem
 * operation, so a multi-megabyte file on a slow disk no longer holds the
 * kernel lock for its whole length.  The chunk size bounds the longest
 * stall (16 KB is about 16 ms on a 1 MB/s USB stick and a millisecond or
 * two on a real disk; an emulator's polled PIO path is slower). */
#define U_READ_CHUNK 16384u

static inline int u_read_file(const char *path, void *buf, unsigned int max)
{
	int fd, done = 0;

	fd = u_open(path, SYS_O_RDONLY);
	if (fd < 0)
		return fd;
	while ((unsigned int)done < max) {
		unsigned int n = max - (unsigned int)done;
		int r;

		if (n > U_READ_CHUNK)
			n = U_READ_CHUNK;
		r = u_read(fd, (char *)buf + done, n);
		if (r < 0) {
			u_close(fd);
			return r;
		}
		if (!r)
			break;
		done += r;
	}
	u_close(fd);
	return done;
}

static inline int u_write_file(const char *path, const void *buf,
			       unsigned int len)
{
	int fd, r;

	fd = u_open(path, SYS_O_WRONLY | SYS_O_CREAT | SYS_O_TRUNC);
	if (fd < 0)
		return fd;
	r = u_write_all(fd, buf, len);
	if (u_close(fd) < 0 && r >= 0)
		r = SYS_EIO;
	return r;
}

/* Persist the time zone the way Settings and `tz` do: /data/TZ.CFG when the
 * data volume is mounted, else the RAM-only /share/tz.cfg. */
static inline int u_tz_save(const struct sys_tz *tz)
{
	struct sys_tz_file f;
	const char *magic = SYS_TZ_CFG_MAGIC;
	unsigned int i;

	for (i = 0; i < sizeof(f.magic); i++)
		f.magic[i] = '\0';
	for (i = 0; i < sizeof(f.magic) - 1 && magic[i]; i++)
		f.magic[i] = magic[i];
	for (i = 0; i + 1 < sizeof(f.name) && tz->name[i]; i++)
		f.name[i] = tz->name[i];
	f.name[i] = '\0';
	for (i = 0; i + 1 < sizeof(f.posix) && tz->posix[i]; i++)
		f.posix[i] = tz->posix[i];
	f.posix[i] = '\0';
	if (u_write_file(SYS_TZ_CFG_DATA, &f, sizeof(f)) == 0)
		return 0;
	return u_write_file(SYS_TZ_CFG_SHARE, &f, sizeof(f));
}

/* Apply a zone (name + POSIX TZ string) and persist it.  Returns 0 on
 * success. */
static inline int u_tz_apply(const char *name, const char *spec)
{
	struct sys_tz tz;
	unsigned int i;

	for (i = 0; i < sizeof(tz.name); i++)
		tz.name[i] = '\0';
	for (i = 0; i < sizeof(tz.posix); i++)
		tz.posix[i] = '\0';
	for (i = 0; i + 1 < sizeof(tz.name) && name[i]; i++)
		tz.name[i] = name[i];
	for (i = 0; i + 1 < sizeof(tz.posix) && spec[i]; i++)
		tz.posix[i] = spec[i];
	tz.offset_min = 0;
	tz.isdst = 0;
	for (i = 0; i < sizeof(tz.abbrev); i++)
		tz.abbrev[i] = '\0';
	tz.seq = 0;
	if (u_tz_set(&tz) != 0)
		return -1;
	/* Persistence is best effort: the zone already applies to this boot. */
	(void)u_tz_save(&tz);
	return 0;
}

static inline int u_unlink(const char *path)
{
	return u_syscall1(SYS_UNLINK, (int)path);
}

static inline int u_mkdir(const char *path)
{
	return u_syscall1(SYS_MKDIR, (int)path);
}

static inline int u_rmdir(const char *path)
{
	return u_syscall1(SYS_RMDIR, (int)path);
}

static inline int u_rename(const char *from, const char *to)
{
	return u_syscall2(SYS_RENAME, (int)from, (int)to);
}

static inline int u_list_dir(const char *path, unsigned int index,
			     struct sys_dirent *out)
{
	return u_syscall3(SYS_LIST_DIR, (int)path, (int)index, (int)out);
}

/* TCP server: shared listeners (run off the kernel receive pump; several
 * processes may listen on different ports at the same time). */
static inline int u_tcp_listen(unsigned int port)
{
	return u_syscall1(SYS_TCP_LISTEN, (int)port);
}

static inline int u_tcp_listen_close(unsigned int port)
{
	return u_syscall1(SYS_TCP_LISTEN_CLOSE, (int)port);
}

/* One pending connection on `port`: a handle (> 0) or 0 when none is
 * waiting.  The accepted connection also becomes the target of the implicit
 * send/recv/close/peer calls. */
static inline int u_tcp_accept(unsigned int port)
{
	return u_syscall1(SYS_TCP_ACCEPT, (int)port);
}

static inline int u_tcp_select(int conn)
{
	return u_syscall1(SYS_TCP_SELECT, conn);
}

static inline int u_tcp_srv_recv(void *buf, unsigned int max,
				 unsigned int timeout_ms)
{
	return u_syscall3(SYS_TCP_SRV_RECV, (int)buf, (int)max,
			  (int)timeout_ms);
}

static inline int u_tcp_srv_send(const void *buf, unsigned int len)
{
	return u_syscall2(SYS_TCP_SRV_SEND, (int)buf, (int)len);
}

static inline void u_tcp_srv_close(void)
{
	u_syscall0(SYS_TCP_SRV_CLOSE);
}

static inline int u_tcp_peer(unsigned char ip[4], unsigned int *port)
{
	return u_syscall2(SYS_TCP_PEER, (int)ip, (int)port);
}

/* Raw FAT 8.3 field -> display name ("FOO     TXT" -> "FOO.TXT"). */
static inline void u_fat_name(const char *raw, char *out, unsigned int cap)
{
	unsigned int n = 0, i, ext = 8;

	while (ext < 11 && raw[ext] == ' ')
		ext++;
	for (i = 0; i < 8 && raw[i] && raw[i] != ' ' && n + 1 < cap; i++)
		out[n++] = raw[i];
	if (ext < 11 && raw[ext]) {
		if (n + 1 < cap)
			out[n++] = '.';
		for (i = ext; i < 11 && raw[i] && raw[i] != ' ' &&
		     n + 1 < cap; i++)
			out[n++] = raw[i];
	}
	out[n] = '\0';
}

/* Network state and device selection (the kernel owns the stack/NIC). */
static inline int u_net_info(struct sys_netinfo *out)
{
	return u_syscall1(SYS_NET_INFO, (int)out);
}

static inline int u_net_devlist(struct sys_netdev *out, unsigned int max)
{
	return u_syscall2(SYS_NET_DEVLIST, (int)out, (int)max);
}

static inline int u_net_select(const char *name)
{
	return u_syscall1(SYS_NET_SELECT, (int)name);
}

static inline int u_dhcp_run(unsigned int timeout_ms)
{
	return u_syscall1(SYS_DHCP_RUN, (int)timeout_ms);
}

static inline int u_wifi(int op, int a2, int a3)
{
	return u_syscall3(SYS_WIFI, op, a2, a3);
}

#endif
