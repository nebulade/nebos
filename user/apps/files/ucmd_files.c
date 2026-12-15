/* files: a graphical file manager built on the ngui toolkit.
 *
 * The window is a canvas window (SYS_WIN_CREATE), so it owns its pixels and
 * receives keys and pointer events.  It browses the VFS: "/" lists the mounted
 * filesystems, everything else lists a directory through SYS_LIST_DIR.
 *
 * The manager has a details list and an icon grid, a Places sidebar, drag and
 * drop (move inside a filesystem, copy + delete across mounts), a context
 * menu, copy/cut/paste, rename, recursive delete and the usual new-folder and
 * new-empty-file actions.  The toolbar is icon-only, with hover labels. */

#include <stdlib.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>

#include "ucmd_lib.h"
#include "ngui.h"
#include "img.h"

#define FM_PATH_MAX     256
#define FM_MAX_ENTRIES  256
#define FM_MAX_MOUNTS   8
#define FM_ROW_H        22
#define FM_CELL_W       108
#define FM_CELL_H       94
#define FM_GRID_PAD     10
#define FM_GRID_ICON    44
#define FM_TOOLBAR_H    36
#define FM_PATH_H       30
#define FM_STATUS_H     20
#define FM_SIDEBAR_W    154
#define FM_EDIT_MAX     262144
#define FM_COPY_MAX     (16u * 1024u * 1024u)
#define FM_STATUS_MS    3500
#define FM_CLIP_MAX     32
#define FM_MENU_MAX     10
#define FM_MENU_ROW     24
#define FM_MENU_W       170
#define FM_PREF_DATA    "/data/FILES.CFG"
#define FM_PREF_RAM     "/share/files.cfg"
#define FM_PREF_MAGIC   "NBFV1\n"

enum {
	ID_UP = 1,
	ID_HOME,
	ID_REFRESH,
	ID_NEWDIR,
	ID_NEWFILE,
	ID_VIEW,
	ID_DISKS,
	ID_RENAME,
	ID_DELETE,
	ID_GO,
	ID_PATH,
	ID_NAME_INPUT,
	ID_NAME_OK,
	ID_DEL_OK,
};

#define ACT_UP         (1u << 0)
#define ACT_HOME       (1u << 1)
#define ACT_REFRESH    (1u << 2)
#define ACT_NEWDIR     (1u << 3)
#define ACT_NEWFILE    (1u << 4)
#define ACT_VIEW       (1u << 5)
#define ACT_DISKS      (1u << 6)
#define ACT_RENAME     (1u << 7)
#define ACT_DELETE     (1u << 8)
#define ACT_NAV        (1u << 9)
#define ACT_OPEN       (1u << 10)
#define ACT_PARENT     (1u << 11)
#define ACT_NAME_OK    (1u << 12)
#define ACT_NAME_CANCEL (1u << 13)
#define ACT_DEL_OK     (1u << 14)
#define ACT_DEL_CANCEL (1u << 15)
#define ACT_CLOSE      (1u << 16)
#define ACT_DROP       (1u << 17)
#define ACT_COPY       (1u << 18)
#define ACT_CUT        (1u << 19)
#define ACT_PASTE      (1u << 20)
#define ACT_SELECT_ALL (1u << 21)
#define ACT_MENU       (1u << 22)
#define ACT_LOAD       (1u << 23)

/* Menu row choices, encoded above the action bits by MENU_CHOICE(). */
#define MENU_OPEN      1
#define MENU_RENAME    2
#define MENU_COPY      3
#define MENU_CUT       4
#define MENU_DELETE    5
#define MENU_NEWDIR    6
#define MENU_NEWFILE   7
#define MENU_PASTE     8
#define MENU_REFRESH   9
#define MENU_VIEW      10
/* The menu choice lives above the action bits: MENU_NEWFILE is 7, which
 * would otherwise also set ACT_UP/ACT_HOME/ACT_REFRESH. */
#define MENU_ACTION(a) (((a) >> 24) & 0xFFu)
#define MENU_CHOICE(m) (ACT_MENU | ((unsigned int)(m) << 24))

struct fm_entry {
	char name[256];
	char detail[8];
	unsigned int size;
	unsigned int is_dir;
	unsigned int is_mount;
	unsigned int sel;
};

static struct fm_entry entries[FM_MAX_ENTRIES];
static struct fm_entry load_entries[FM_MAX_ENTRIES];
static unsigned int entry_count;
static int truncated;
static int selected = -1;
static int sel_count;
static char cwd[FM_PATH_MAX];
static char action_path[FM_PATH_MAX];
static int view_grid = 1;
static int content_cols = 1;

static struct sys_mount mounts[FM_MAX_MOUNTS];
static unsigned int mount_count;

static struct ngui ui;
static struct ngui_input path_in;
static struct ngui_input name_in;
static struct ngui_scroll list_scroll;

enum { NAME_NEWDIR, NAME_NEWFILE, NAME_RENAME };
static struct ngui_dialog name_dlg;
static int name_mode;
static char name_old[FM_PATH_MAX];
static char name_error[80];

static struct ngui_dialog confirm_dlg;
static struct ngui_message confirm_msg;
static char confirm_heading[300];
static char confirm_text[96];
static const char *const confirm_buttons[2] = { "Cancel", "Delete" };

static char status_text[256];
static unsigned int status_until;
static int status_error;

/* Kept for the delete status message (the first failing path). */
static int delete_err;
static char delete_fail[FM_PATH_MAX];

/* Context menu. */
static int menu_open;
static int menu_x, menu_y;
static int menu_n;
static char menu_label[FM_MENU_MAX][24];
static unsigned int menu_action[FM_MENU_MAX];
static int menu_enabled[FM_MENU_MAX];
static int menu_hover;

/* Clipboard. */
static char clip_path[FM_CLIP_MAX][FM_PATH_MAX];
static char clip_name[FM_CLIP_MAX][256];
static int clip_n;
static int clip_cut;

/* Drag and drop, and the empty-area rubber band. */
static int drag_src = -1;
static int drag_possible;
static int drag_active;
static int drag_start_x, drag_start_y;
static char drop_path[FM_PATH_MAX];
static int band_active;
static int band_x0, band_y0, band_x1, band_y1;

/* Double-click detection. */
static int last_click_index = -1;
static unsigned int last_click_ms;

/* Icon-only toolbar tooltip. */
static char tip_label[32];
static struct ngui_rect tip_rect;
static int tip_valid;
/* Actual tooltip rectangle drawn last frame, for hover-only damage hints. */
static struct ngui_rect tip_shown_rect, tip_prev_rect;
static int tip_shown_valid, tip_prev_valid;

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

static void s_append(char *d, unsigned int *n, const char *s, unsigned int cap)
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

static int s_ci_cmp(const char *a, const char *b)
{
	for (;;) {
		unsigned char ca = (unsigned char)*a++;
		unsigned char cb = (unsigned char)*b++;

		if (ca >= 'a' && ca <= 'z')
			ca = (unsigned char)(ca - 32);
		if (cb >= 'a' && cb <= 'z')
			cb = (unsigned char)(cb - 32);
		if (ca != cb)
			return (int)ca - (int)cb;
		if (!ca)
			return 0;
	}
}

static int s_chr(const char *set, char c)
{
	while (*set)
		if (*set++ == c)
			return 1;
	return 0;
}

/* "." or "..", not every dotfile: the file manager shows and copies hidden
 * names on the name-string filesystems.  FAT hands us the raw 11-byte field,
 * so the parent entries are dot+spaces rather than a NUL-terminated ".". */
static int is_dot_entry(const char *name)
{
	if (!name || name[0] != '.')
		return 0;
	if (name[1] == '\0' || name[1] == ' ')
		return 1;
	return name[1] == '.' && (name[2] == '\0' || name[2] == ' ');
}

static int is_root(const char *p)
{
	return p && p[0] == '/' && p[1] == '\0';
}

static int ext_is(const char *name, const char *ext)
{
	unsigned int n = s_len(name), e = s_len(ext), i;

	if (n < e)
		return 0;
	for (i = 0; i < e; i++) {
		unsigned char a = (unsigned char)name[n - e + i];
		unsigned char b = (unsigned char)ext[i];

		if (a >= 'A' && a <= 'Z')
			a = (unsigned char)(a + 32);
		if (a != b)
			return 0;
	}
	return 1;
}

static int is_image_name(const char *name)
{
	return ext_is(name, ".png") || ext_is(name, ".jpg") ||
	       ext_is(name, ".jpeg") || ext_is(name, ".gif") ||
	       ext_is(name, ".bmp") || ext_is(name, ".tga") ||
	       ext_is(name, ".ppm") || ext_is(name, ".pgm") ||
	       ext_is(name, ".pbm") || ext_is(name, ".ico") ||
	       ext_is(name, ".cur") || ext_is(name, ".pam");
}

static int is_html_name(const char *name)
{
	return ext_is(name, ".htm") || ext_is(name, ".html") ||
	       ext_is(name, ".xhtml");
}

static int is_audio_name(const char *name)
{
	return ext_is(name, ".mp3") || ext_is(name, ".wav");
}

static void path_join(const char *dir, const char *name, char *out,
		      unsigned int cap)
{
	unsigned int n = 0;

	if (!dir || !dir[0])
		dir = "/";
	if (name && name[0] == '/') {
		s_copy(out, name, cap);
		return;
	}
	s_append(out, &n, dir, cap);
	if (!is_root(dir))
		s_append(out, &n, "/", cap);
	s_append(out, &n, name, cap);
}

static void path_parent(const char *in, char *out, unsigned int cap)
{
	unsigned int n, i, last = 0;

	s_copy(out, in, cap);
	if (!out[0] || is_root(out)) {
		s_copy(out, "/", cap);
		return;
	}
	n = s_len(out);
	if (n > 1 && out[n - 1] == '/')
		out[--n] = '\0';
	for (i = 0; i < n; i++)
		if (out[i] == '/')
			last = i;
	if (last == 0)
		out[1] = '\0';
	else
		out[last] = '\0';
	if (!out[0])
		s_copy(out, "/", cap);
}

static void make_abs(const char *p, char *out, unsigned int cap)
{
	if (!p || !p[0]) {
		s_copy(out, cwd, cap);
		return;
	}
	if (p[0] == '/')
		s_copy(out, p, cap);
	else
		path_join(cwd, p, out, cap);
}

static void format_name(const char *raw, unsigned int raw_83, char *out,
			unsigned int cap)
{
	/* Name-string filesystems (ramfs, share) already give a display name;
	 * FAT gives the raw 11-byte, space-padded 8.3 field. */
	if (!raw_83)
		s_copy(out, raw, cap);
	else
		u_fat_name(raw, out, cap);
}

static void format_size(unsigned int bytes, char *out, unsigned int cap)
{
	unsigned int n = 0;

	if (bytes < 1024) {
		s_append_uint(out, &n, bytes, cap);
		s_append(out, &n, " B", cap);
	} else if (bytes < 1024u * 1024u) {
		s_append_uint(out, &n, bytes / 1024, cap);
		s_append(out, &n, " KB", cap);
	} else {
		s_append_uint(out, &n, bytes / (1024u * 1024u), cap);
		s_append(out, &n, " MB", cap);
	}
}

static int path_under(const char *path, const char *base)
{
	unsigned int n = s_len(base), i;

	if (!path || !base)
		return 0;
	if (s_eq(path, base))
		return 1;
	if (s_len(path) <= n || path[n] != '/')
		return 0;
	for (i = 0; i < n; i++)
		if (path[i] != base[i])
			return 0;
	return 1;
}

static int path_is_prefix(const char *p, const char *prefix)
{
	unsigned int n = s_len(prefix);

	if (!n || !path_under(p, prefix))
		return 0;
	return p[n] == '\0' || p[n] == '/';
}

/* ---- state / filesystem loading ---- */

static void set_status(const char *text, int error)
{
	s_copy(status_text, text, sizeof(status_text));
	status_until = u_ticks_ms() + FM_STATUS_MS;
	status_error = error;
	if (!status_until)
		status_until = 1;
	ngui_invalidate(&ui);
}

static void clear_status(void)
{
	status_text[0] = '\0';
	status_until = 0;
	status_error = 0;
}

/* The list/icon choice is the one persistent file-manager setting.  It lives
 * on the installed data volume when there is one (FILES.CFG) and in the
 * RAM-only /share otherwise. */
static int data_mount_present(void)
{
	unsigned int i;

	for (i = 0; i < mount_count; i++)
		if (s_eq(mounts[i].name, "data"))
			return 1;
	return 0;
}

static void load_mounts(void);

static void load_view_pref(void)
{
	char buf[64 + 512];     /* FAT may fill a whole last sector past max */
	const char *paths[2];
	unsigned int i, npaths = 0, m = s_len(FM_PREF_MAGIC);

	if (data_mount_present())
		paths[npaths++] = FM_PREF_DATA;
	paths[npaths++] = FM_PREF_RAM;
	for (i = 0; i < npaths; i++) {
		int n = u_read_file(paths[i], buf, 64);
		unsigned int j;

		if (n < (int)m)
			continue;
		for (j = 0; j < m; j++)
			if (buf[j] != FM_PREF_MAGIC[j])
				break;
		if (j != m)
			continue;
		while (j < (unsigned int)n &&
		       (buf[j] == ' ' || buf[j] == '\n' || buf[j] == '\r' ||
			buf[j] == '\t'))
			j++;
		if (j >= (unsigned int)n)
			continue;
		if (buf[j] == 'g' || buf[j] == 'G') {
			view_grid = 1;
			return;
		}
		if (buf[j] == 'l' || buf[j] == 'L') {
			view_grid = 0;
			return;
		}
	}
}

static void save_view_pref(void)
{
	static const char grid_text[] = "NBFV1\ngrid\n";
	static const char list_text[] = "NBFV1\nlist\n";
	const char *text = view_grid ? grid_text : list_text;
	unsigned int len = view_grid ? sizeof(grid_text) - 1 :
			   sizeof(list_text) - 1;
	int ok = 0;

	load_mounts();
	if (data_mount_present())
		ok = u_write_file(FM_PREF_DATA, text, len) == 0;
	if (!ok)
		ok = u_write_file(FM_PREF_RAM, text, len) == 0;
	if (!ok)
		set_status("View preference not saved", 1);
	else
		set_status(view_grid ? "Icon view" : "List view", 0);
}

static void toggle_view(void)
{
	view_grid = !view_grid;
	list_scroll.offset = 0;
	save_view_pref();
	ngui_invalidate(&ui);
}

static const char *error_text(int r)
{
	switch (r) {
	case SYS_ENOENT:
		return "No such file or directory";
	case SYS_ENODEV:
		return "No such device";
	case SYS_ENOFS:
		return "No filesystem on device";
	case SYS_EINVAL:
		return "Not valid for this operation";
	case SYS_EIO:
		return "Disk error";
	case SYS_EROFS:
		return "The filesystem is read-only";
	case SYS_ENOSPC:
		return "No space left";
	case SYS_EWRITE:
		return "Write refused";
	case SYS_EXDEV:
		return "Cannot move across filesystems";
	default:
		return "Operation failed";
	}
}

static void set_error(int r)
{
	set_status(error_text(r), 1);
}

static void load_mounts(void)
{
	struct sys_mount m;
	unsigned int i;

	mount_count = 0;
	for (i = 0; i < FM_MAX_MOUNTS; i++) {
		if (u_syscall2(SYS_LIST_MOUNTS, (int)i, (int)&m) != 1)
			break;
		mounts[mount_count++] = m;
	}
}

static int mount_index(const char *path)
{
	char first[16];
	unsigned int i, n = 0;

	if (!path || path[0] != '/')
		return -1;
	path++;
	while (path[n] && path[n] != '/' && n + 1 < sizeof(first)) {
		first[n] = path[n];
		n++;
	}
	first[n] = '\0';
	for (i = 0; i < mount_count; i++)
		if (s_eq(mounts[i].name, first))
			return (int)i;
	return -1;
}

static int cwd_fat(void)
{
	int mi = mount_index(cwd);

	if (mi < 0)
		return 0;
	return mounts[mi].type[0] == 'F';
}

static int entry_before(const struct fm_entry *a, const struct fm_entry *b)
{
	int adir = (int)(a->is_dir || a->is_mount);
	int bdir = (int)(b->is_dir || b->is_mount);

	if (adir != bdir)
		return adir > bdir;
	return s_ci_cmp(a->name, b->name) < 0;
}

static void sort_entries(struct fm_entry *list, unsigned int n)
{
	unsigned int i, j;

	for (i = 1; i < n; i++) {
		struct fm_entry key = list[i];

		j = i;
		while (j > 0 && entry_before(&key, &list[j - 1])) {
			list[j] = list[j - 1];
			j--;
		}
		list[j] = key;
	}
}

static void clear_selection(void)
{
	unsigned int i;

	for (i = 0; i < entry_count; i++)
		entries[i].sel = 0;
	sel_count = 0;
}

static int grid_cols_for(int w)
{
	int avail = w - 2 * FM_GRID_PAD;
	int c = avail / FM_CELL_W;

	return c < 1 ? 1 : c;
}

static int item_top(int idx)
{
	if (view_grid)
		return FM_GRID_PAD + (idx / content_cols) * FM_CELL_H;
	return idx * FM_ROW_H;
}

static int item_height(void)
{
	return view_grid ? FM_CELL_H : FM_ROW_H;
}

static void ensure_visible(int idx)
{
	if (idx < 0)
		return;
	ngui_scroll_ensure_visible(&list_scroll, item_top(idx),
				   item_height());
}

static void select_only(int idx)
{
	clear_selection();
	if (idx < 0 || idx >= (int)entry_count)
		return;
	entries[idx].sel = 1;
	selected = idx;
	sel_count = 1;
	ensure_visible(idx);
	ngui_invalidate(&ui);
}

static void select_all(void)
{
	unsigned int i;

	for (i = 0; i < entry_count; i++)
		entries[i].sel = 1;
	sel_count = (int)entry_count;
	ngui_invalidate(&ui);
}

static void commit_list(unsigned int n, const char *path)
{
	unsigned int i;

	for (i = 0; i < n; i++)
		entries[i] = load_entries[i];
	entry_count = n;
	s_copy(cwd, path, sizeof(cwd));
	clear_selection();
	selected = n ? 0 : -1;
	if (selected >= 0)
		entries[selected].sel = 1, sel_count = 1;
	list_scroll.offset = 0;
	list_scroll.content_h = (int)(n * (view_grid ? FM_CELL_H : FM_ROW_H)) +
				(view_grid ? 2 * FM_GRID_PAD : 0);
	ngui_input_set(&path_in, cwd);
	menu_open = 0;
	drag_active = 0;
	drag_possible = 0;
	band_active = 0;
	ngui_invalidate(&ui);
}

static int load_root(void)
{
	unsigned int i;

	load_mounts();
	for (i = 0; i < mount_count; i++) {
		s_copy(load_entries[i].name, mounts[i].name,
		       sizeof(load_entries[i].name));
		s_copy(load_entries[i].detail, mounts[i].type,
		       sizeof(load_entries[i].detail));
		load_entries[i].size = 0;
		load_entries[i].is_dir = 1;
		load_entries[i].is_mount = 1;
		load_entries[i].sel = 0;
	}
	sort_entries(load_entries, mount_count);
	truncated = 0;
	commit_list(mount_count, "/");
	clear_status();
	return 0;
}

static int load_path(const char *path)
{
	struct sys_dirent d;
	unsigned int n = 0, i;
	int r;

	if (!path || !path[0] || is_root(path))
		return load_root();

	/* A mount may have appeared after the boot scan (a deferred USB
	 * volume, or a scan that was still running when the app started):
	 * keep the Places column current on every directory load. */
	load_mounts();
	truncated = 0;
	for (i = 0; ; i++) {
		r = u_list_dir(path, i, &d);
		if (r != 1) {
			if (r < 0) {
				set_error(r);
				return -1;
			}
			break;
		}
		if (is_dot_entry(d.name))
			continue;
		if (n >= FM_MAX_ENTRIES) {
			truncated = 1;
			break;
		}
		format_name(d.name, d.raw_83, load_entries[n].name,
			    sizeof(load_entries[n].name));
		load_entries[n].detail[0] = '\0';
		load_entries[n].size = d.size;
		load_entries[n].is_dir = d.is_dir;
		load_entries[n].is_mount = 0;
		load_entries[n].sel = 0;
		n++;
	}
	sort_entries(load_entries, n);
	commit_list(n, path);
	clear_status();
	if (truncated)
		set_status("Showing the first 256 entries", 0);
	return 0;
}

static void path_normalize(const char *in, char *out, unsigned int cap)
{
	unsigned int n = 0;
	const char *p = in;

	if (!in || in[0] != '/') {
		s_copy(out, "/", cap);
		return;
	}
	out[0] = '/';
	out[1] = '\0';
	n = 1;
	while (*p) {
		const char *start;
		unsigned int len = 0;

		while (*p == '/')
			p++;
		if (!*p)
			break;
		start = p;
		while (*p && *p != '/') {
			p++;
			len++;
		}
		if (len == 1 && start[0] == '.')
			continue;
		if (len == 2 && start[0] == '.' && start[1] == '.') {
			while (n > 1 && out[n - 1] != '/')
				n--;
			if (n > 1)
				n--;
			out[n] = '\0';
			continue;
		}
		if (n > 1 && n + 1 < cap)
			out[n++] = '/';
		{
			unsigned int i;

			for (i = 0; i < len && n + 1 < cap; i++)
				out[n++] = start[i];
		}
		out[n] = '\0';
	}
	if (!n) {
		out[0] = '/';
		out[1] = '\0';
	}
}

static void navigate(const char *path)
{
	char abs[FM_PATH_MAX], norm[FM_PATH_MAX];

	if (!path || !path[0]) {
		set_status("Empty path", 1);
		return;
	}
	if (s_len(path) >= FM_PATH_MAX) {
		set_status("Path is too long", 1);
		return;
	}
	make_abs(path, abs, sizeof(abs));
	path_normalize(abs, norm, sizeof(norm));
	if (load_path(norm) == 0) {
		ngui_set_focus(&ui, 0);
	} else {
		char buf[160];
		unsigned int n = 0;

		s_append(buf, &n, "Path not found: ", sizeof(buf));
		s_append(buf, &n, norm, sizeof(buf));
		set_status(buf, 1);
	}
}

static void go_parent(void)
{
	char parent[FM_PATH_MAX];

	path_parent(cwd, parent, sizeof(parent));
	if (s_eq(parent, cwd)) {
		set_status("Already at the root", 0);
		return;
	}
	load_path(parent);
}

static void go_home(void)
{
	if (!is_root(cwd))
		load_path("/");
}

static void select_by_name(const char *name)
{
	unsigned int i;

	for (i = 0; i < entry_count; i++)
		if (s_ci_cmp(entries[i].name, name) == 0) {
			select_only((int)i);
			return;
		}
}

static void refresh(void)
{
	char keep[256];
	int had = 0;

	if (entry_count && selected >= 0 && selected < (int)entry_count) {
		s_copy(keep, entries[selected].name, sizeof(keep));
		had = 1;
	}
	if (load_path(cwd) != 0)
		return;
	if (had)
		select_by_name(keep);
}

static int entry_path(int idx, char *out, unsigned int cap)
{
	if (idx < 0 || idx >= (int)entry_count)
		return -1;
	if (entries[idx].is_mount) {
		path_join("/", entries[idx].name, out, cap);
		return 0;
	}
	path_join(cwd, entries[idx].name, out, cap);
	return 0;
}

static void open_entry(int idx)
{
	struct fm_entry *e;
	char path[FM_PATH_MAX];
	int pid;

	if (idx < 0 || idx >= (int)entry_count)
		return;
	e = &entries[idx];
	entry_path(idx, path, sizeof(path));
	if (e->is_mount || e->is_dir) {
		load_path(path);
		return;
	}
	if (is_html_name(e->name)) {
		pid = u_spawn_detached("/ramfs/bin/browser", path, 0, cwd);
		if (pid <= 0)
			set_status("Cannot launch the browser", 1);
		else
			set_status("Opened in the browser", 0);
		return;
	}
	if (is_image_name(e->name)) {
		if (e->size > IMG_FILE_MAX) {
			set_status("Image is larger than 4 MB", 1);
			return;
		}
		pid = u_spawn_detached("/ramfs/bin/view", path, 0, cwd);
		if (pid <= 0)
			set_status("Cannot launch the viewer", 1);
		else
			set_status("Opened in the viewer", 0);
		return;
	}
	if (is_audio_name(e->name)) {
		pid = u_spawn_detached("/ramfs/bin/player", path, 0, cwd);
		if (pid <= 0)
			set_status("Cannot launch the player", 1);
		else
			set_status("Playing in the audio player", 0);
		return;
	}
	if (e->size > FM_EDIT_MAX) {
		set_status("File too large for Textedit", 1);
		return;
	}
	pid = u_spawn_detached("/ramfs/bin/textedit", path, 0, cwd);
	if (pid <= 0)
		set_status("Cannot launch Textedit", 1);
	else
		set_status("Opened in Textedit", 0);
}

static void open_selected(void)
{
	open_entry(selected);
}

/* ---- names / dialogs ---- */

static int fat_name_ok(const char *name)
{
	unsigned int i, n = s_len(name);

	if (!n || n > 255)
		return 0;
	if (name[n - 1] == ' ' || name[n - 1] == '.')
		return 0;
	for (i = 0; i < n; i++) {
		unsigned char c = (unsigned char)name[i];

		if (c <= 0x1F || c == 0x7F ||
		    s_chr("\"*/:<>?\\|", (char)c))
			return 0;
	}
	return 1;
}

/* NULL when the name is usable in the current directory, else a message. */
static const char *name_problem(const char *name)
{
	unsigned int i, n;

	if (!name || !name[0])
		return "Enter a name";
	if (s_eq(name, ".") || s_eq(name, "..") || name[0] == '.')
		return "Names may not start with a dot";
	if (s_len(name) >= 250)
		return "Name is too long";
	for (i = 0; name[i]; i++)
		if ((unsigned char)name[i] < 0x20)
			return "Invalid character in the name";
	if (cwd_fat()) {
		if (!fat_name_ok(name))
			return "Invalid FAT name";
	} else {
		n = s_len(name);
		(void)n;
	}
	return 0;
}

static void open_name_dialog(int mode)
{
	char title[24];

	if (is_root(cwd)) {
		set_status("Select a filesystem first", 1);
		return;
	}
	if (name_dlg.open || confirm_dlg.open)
		return;
	name_mode = mode;
	name_error[0] = '\0';
	if (mode == NAME_RENAME) {
		if (selected < 0 || selected >= (int)entry_count) {
			set_status("Select an item first", 1);
			return;
		}
		if (entries[selected].is_mount) {
			set_status("Cannot rename a volume", 1);
			return;
		}
		entry_path(selected, name_old, sizeof(name_old));
		ngui_input_set(&name_in, entries[selected].name);
		s_copy(title, "Rename", sizeof(title));
	} else {
		name_old[0] = '\0';
		ngui_input_set(&name_in, "");
		if (mode == NAME_NEWFILE) {
			s_copy(title, "New file", sizeof(title));
			name_in.placeholder = "NAME.TXT";
		} else {
			s_copy(title, "New folder", sizeof(title));
			name_in.placeholder = "NAME";
		}
	}
	if (ngui_dialog_open(&name_dlg, &ui, 380, 176, title,
			     NGUI_DIALOG_MODAL) != 0) {
		set_status("Cannot open the dialog window", 1);
		return;
	}
	ngui_set_focus(&name_dlg.ui, ID_NAME_INPUT);
	ngui_invalidate(&name_dlg.ui);
}

static void name_dialog_fail(const char *msg)
{
	s_copy(name_error, msg, sizeof(name_error));
	ngui_invalidate(&name_dlg.ui);
}

static int dest_exists(const char *path);

static void do_name_action(void)
{
	char path[FM_PATH_MAX];
	unsigned int len;
	int r;

	if (!name_dlg.open)
		return;
	{
		char value[NGUI_INPUT_MAX];

		ngui_input_value(&name_in, value, sizeof(value));
		len = s_len(value);
		if (!len) {
			name_dialog_fail("Enter a name");
			return;
		}
		if (name_problem(value)) {
			name_dialog_fail(name_problem(value));
			return;
		}
		if (name_mode == NAME_RENAME) {
			path_join(cwd, value, path, sizeof(path));
			if (!s_eq(name_old, path) &&
			    (selected < 0 || selected >= (int)entry_count ||
			     s_ci_cmp(entries[selected].name, value) != 0) &&
			    dest_exists(path)) {
				name_dialog_fail("A file with that name already exists");
				return;
			}
			r = u_rename(name_old, path);
			if (r != 0) {
				name_dialog_fail(error_text(r));
				return;
			}
			ngui_dialog_close(&name_dlg);
			ngui_set_focus(&ui, 0);
			clip_n = 0;
			refresh();
			select_by_name(value);
			set_status("Renamed", 0);
			return;
		}
		if (name_mode == NAME_NEWFILE) {
			static const char empty = 0;

			path_join(cwd, value, path, sizeof(path));
			if (dest_exists(path)) {
				name_dialog_fail("A file with that name already exists");
				return;
			}
			r = u_write_file(path, &empty, 0);
			if (r != 0) {
				name_dialog_fail(error_text(r));
				return;
			}
			ngui_dialog_close(&name_dlg);
			ngui_set_focus(&ui, 0);
			refresh();
			select_by_name(value);
			set_status("File created", 0);
			return;
		}
		path_join(cwd, value, path, sizeof(path));
		if (dest_exists(path)) {
			name_dialog_fail("A file with that name already exists");
			return;
		}
		r = u_mkdir(path);
		if (r != 0) {
			name_dialog_fail(error_text(r));
			return;
		}
		ngui_dialog_close(&name_dlg);
		ngui_set_focus(&ui, 0);
		refresh();
		select_by_name(value);
		set_status("Folder created", 0);
	}
}

/* ---- copy / move / delete ---- */

static int dest_exists(const char *path)
{
	struct sys_stat st;

	return u_stat(path, &st) == 0;
}

static int copy_errno(int e)
{
	switch (e) {
	case ENOENT:  return SYS_ENOENT;
	case ENODEV:  return SYS_ENODEV;
	case EROFS:   return SYS_EROFS;
	case ENOSPC:  return SYS_ENOSPC;
	case EISDIR:  return SYS_EISDIR;
	case EINVAL:  return SYS_EINVAL;
	case EFBIG:   return SYS_EFBIG;
	default:      return SYS_EIO;
	}
}

static int copy_file(const char *src, const char *dst, unsigned int size)
{
	unsigned char buf[16384];
	unsigned int left = size;
	int in, out, r = 0;

	if (size > FM_COPY_MAX)
		return SYS_ENOSPC;
	in = open(src, O_RDONLY);
	if (in < 0)
		return copy_errno(errno);
	out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (out < 0) {
		r = copy_errno(errno);
		close(in);
		return r;
	}
	while (left) {
		unsigned int want = left < sizeof(buf) ? left : (unsigned int)sizeof(buf);
		ssize_t got = read(in, buf, want);
		unsigned int done = 0;

		if (got < 0) {
			r = copy_errno(errno);
			break;
		}
		if (got == 0) {
			r = SYS_EIO;
			break;
		}
		while (done < (unsigned int)got) {
			ssize_t wr = write(out, buf + done, (unsigned int)got - done);

			if (wr < 0) {
				r = copy_errno(errno);
				break;
			}
			if (wr == 0) {
				r = SYS_EWRITE;
				break;
			}
			done += (unsigned int)wr;
		}
		if (r != 0)
			break;
		left -= (unsigned int)got;
	}
	close(in);
	if (close(out) < 0 && r == 0)
		r = SYS_EIO;
	return r;
}

static int copy_path(const char *src, const char *dst, int depth)
{
	struct sys_stat st;
	struct sys_dirent d;
	char name[256], sp[FM_PATH_MAX], dp[FM_PATH_MAX];
	unsigned int i;
	int r;

	if (depth > 12)
		return SYS_EINVAL;
	r = u_stat(src, &st);
	if (r != 0)
		return r;
	if (!st.is_dir)
		return copy_file(src, dst, st.size);

	r = u_mkdir(dst);
	if (r != 0)
		return r;
	for (i = 0; ; i++) {
		r = u_list_dir(src, i, &d);
		if (r == 0)
			break;
		if (r < 0)
			return r;
		if (is_dot_entry(d.name))
			continue;
		format_name(d.name, d.raw_83, name, sizeof(name));
		path_join(src, name, sp, sizeof(sp));
		path_join(dst, name, dp, sizeof(dp));
		r = copy_path(sp, dp, depth + 1);
		if (r != 0)
			return r;
	}
	return 0;
}

static int delete_path(const char *path, int depth)
{
	struct sys_stat st;
	struct sys_dirent d;
	char name[256], child[FM_PATH_MAX];
	unsigned int i;
	int r;

	if (depth > 12)
		return SYS_EINVAL;
	r = u_stat(path, &st);
	if (r != 0)
		goto fail;
	if (!st.is_dir) {
		r = u_unlink(path);
		if (r != 0)
			goto fail;
		return 0;
	}
	for (i = 0; ;) {
		r = u_list_dir(path, i, &d);
		if (r == 0)
			break;
		if (r < 0)
			goto fail;
		if (is_dot_entry(d.name)) {
			i++;
			continue;
		}
		format_name(d.name, d.raw_83, name, sizeof(name));
		path_join(path, name, child, sizeof(child));
		r = delete_path(child, depth + 1);
		if (r != 0)
			goto fail;
		/* Do not advance i: the live entries shifted down after the
		 * delete, so the next child is at the same index. */
	}
	r = u_rmdir(path);
	if (r != 0)
		goto fail;
	return 0;
fail:
	if (!delete_err) {
		delete_err = r;
		s_copy(delete_fail, path, sizeof(delete_fail));
	}
	return r;
}

static int move_path(const char *src, const char *dst)
{
	int r = u_rename(src, dst);

	if (r == 0)
		return 0;
	if (r != SYS_EXDEV)
		return r;
	/* Across filesystems: copy, then remove the source. */
	r = copy_path(src, dst, 0);
	if (r != 0) {
		delete_path(dst, 0);
		return r;
	}
	r = delete_path(src, 0);
	return r;
}

/* A collision-free destination beside an existing name: FOO.TXT becomes
 * FOO~1.TXT (FAT-safe), and the same scheme works for /share. */
static int unique_dest(const char *dst, char *out, unsigned int cap)
{
	char dir[FM_PATH_MAX], name[256], base[256], ext[32];
	unsigned int i, dot = 0, n;
	int fat = cwd_fat();

	for (i = 0; dst[i]; i++)
		if (dst[i] == '/')
			dot = i;
	if (dot)
		s_copy(dir, dst, dot + 2 < sizeof(dir) ? dot + 2 :
		       sizeof(dir));
	else
		s_copy(dir, "", sizeof(dir));
	if (dot)
		s_copy(name, dst + dot + 1, sizeof(name));
	else
		s_copy(name, dst, sizeof(name));
	base[0] = ext[0] = '\0';
	dot = 0;
	for (i = 0; name[i]; i++)
		if (name[i] == '.') {
			s_copy(base, name, i + 1 < sizeof(base) ? i + 1 :
			       sizeof(base));
			s_copy(ext, name + i + 1, sizeof(ext));
			dot = 1;
			break;
		}
	if (!dot)
		s_copy(base, name, sizeof(base));
	for (n = 1; n < 100; n++) {
		char suffix[8], nb[256];
		unsigned int sn = 0, bn, keep;

		s_append(suffix, &sn, "~", sizeof(suffix));
		s_append_uint(suffix, &sn, n, sizeof(suffix));
		bn = s_len(base);
		keep = bn;
		if (fat && keep + sn > 8)
			keep = 8 - sn;
		if (!keep && bn)
			keep = 1;
		s_copy(nb, base, keep + 1);
		{
			unsigned int off = s_len(nb);

			s_append(nb, &off, suffix, sizeof(nb));
			if (ext[0]) {
				s_append(nb, &off, ".", sizeof(nb));
				s_append(nb, &off, ext, sizeof(nb));
			}
		}
		out[0] = '\0';
		{
			unsigned int off = 0;

			if (dir[0])
				s_append(out, &off, dir, cap);
			s_append(out, &off, nb, cap);
		}
		if (!dest_exists(out))
			return 0;
	}
	return -1;
}

static void clipboard_set(int cut)
{
	unsigned int i;

	if (is_root(cwd)) {
		set_status("Select a filesystem first", 1);
		return;
	}
	clip_n = 0;
	for (i = 0; i < entry_count && clip_n < FM_CLIP_MAX; i++) {
		if (!entries[i].sel || entries[i].is_mount)
			continue;
		entry_path((int)i, clip_path[clip_n], sizeof(clip_path[0]));
		s_copy(clip_name[clip_n], entries[i].name,
		       sizeof(clip_name[0]));
		clip_n++;
	}
	if (!clip_n) {
		set_status("Select an item first", 1);
		return;
	}
	clip_cut = cut;
	if (cut)
		set_status(clip_n == 1 ? "Cut 1 item" : "Cut items", 0);
	else
		set_status(clip_n == 1 ? "Copied 1 item" : "Copied items", 0);
}

static void clipboard_paste(void)
{
	char srcdir[FM_PATH_MAX], dst[FM_PATH_MAX], uniq[FM_PATH_MAX];
	int i, done = 0, failed = 0, conflict = 0, first_err = 0;
	int cut = clip_cut;

	if (is_root(cwd)) {
		set_status("Select a filesystem first", 1);
		return;
	}
	if (!clip_n) {
		set_status("The clipboard is empty", 1);
		return;
	}
	for (i = 0; i < clip_n; i++) {
		int r;

		path_parent(clip_path[i], srcdir, sizeof(srcdir));
		path_join(cwd, clip_name[i], dst, sizeof(dst));
		if (cut && s_eq(srcdir, cwd))
			continue;
		if (path_is_prefix(cwd, clip_path[i])) {
			conflict++;
			failed++;
			continue;
		}
		if (dest_exists(dst)) {
			if (cut) {
				conflict++;
				failed++;
				continue;
			}
			if (unique_dest(dst, uniq, sizeof(uniq)) != 0) {
				if (!first_err)
					first_err = SYS_ENOSPC;
				failed++;
				continue;
			}
			s_copy(dst, uniq, sizeof(dst));
		}
		r = cut ? move_path(clip_path[i], dst) : copy_path(clip_path[i],
								   dst, 0);
		if (r != 0) {
			if (!cut)
				delete_path(dst, 0);
			if (!first_err)
				first_err = r;
			failed++;
		} else {
			done++;
		}
	}
	if (cut)
		clip_n = 0;
	refresh();
	if (failed) {
		char buf[128];
		unsigned int n = 0;

		if (done) {
			s_append_uint(buf, &n, (unsigned int)done, sizeof(buf));
			s_append(buf, &n, " done, ", sizeof(buf));
			s_append_uint(buf, &n, (unsigned int)failed, sizeof(buf));
			s_append(buf, &n, " failed", sizeof(buf));
			set_status(buf, 1);
		} else if (first_err) {
			set_status(error_text(first_err), 1);
		} else if (conflict) {
			set_status("A file with that name already exists", 1);
		} else {
			set_status("Cannot paste here", 1);
		}
	} else if (!done) {
		set_status("Already in this folder", 0);
	} else if (cut) {
		set_status(done == 1 ? "Moved 1 item" : "Moved items", 0);
	} else {
		set_status(done == 1 ? "Copied 1 item" : "Copied items", 0);
	}
}

static void request_delete(void)
{
	char first[256];
	unsigned int i, n = 0;

	for (i = 0; i < entry_count; i++)
		if (entries[i].sel)
			n++;
	if (!n) {
		set_status("Select an item first", 1);
		return;
	}
	if (confirm_dlg.open || name_dlg.open)
		return;
	if (n == 1) {
		for (i = 0; i < entry_count; i++)
			if (entries[i].sel)
				break;
		s_copy(first, entries[i].name, sizeof(first));
		{
			unsigned int k = 0;

			s_append(confirm_heading, &k, "Delete \"", sizeof(confirm_heading));
			s_append(confirm_heading, &k, first, sizeof(confirm_heading));
			s_append(confirm_heading, &k, "\"?", sizeof(confirm_heading));
		}
	} else {
		unsigned int k = 0;

		s_append(confirm_heading, &k, "Delete ", sizeof(confirm_heading));
		s_append_uint(confirm_heading, &k, n, sizeof(confirm_heading));
		s_append(confirm_heading, &k, " items?", sizeof(confirm_heading));
	}
	s_copy(confirm_text, "This cannot be undone.", sizeof(confirm_text));
	confirm_msg.heading = confirm_heading;
	confirm_msg.text = confirm_text;
	confirm_msg.buttons = confirm_buttons;
	confirm_msg.nbuttons = 2;
	confirm_msg.def = 1;
	confirm_msg.destructive = 1;
	if (ngui_dialog_open_message(&confirm_dlg, &ui, "Delete", &confirm_msg,
				     NGUI_DIALOG_MODAL) != 0) {
		set_status("Cannot open the dialog window", 1);
		return;
	}
}

static void do_delete(void)
{
	unsigned int i;
	int removed = 0, failed = 0;

	delete_err = 0;
	delete_fail[0] = '\0';
	for (i = 0; i < entry_count; i++) {
		char path[FM_PATH_MAX];
		int r;

		if (!entries[i].sel)
			continue;
		if (entries[i].is_mount) {
			failed++;
			continue;
		}
		entry_path((int)i, path, sizeof(path));
		r = delete_path(path, 0);
		if (r != 0)
			failed++;
		else
			removed++;
	}
	if (confirm_dlg.open)
		ngui_dialog_close(&confirm_dlg);
	ngui_set_focus(&ui, 0);
	/* A deleted path cannot stay on the clipboard. */
	clip_n = 0;
	refresh();
	if (failed) {
		char buf[160];
		unsigned int n = 0;

		s_append(buf, &n, "Cannot delete ", sizeof(buf));
		if (delete_fail[0])
			s_append(buf, &n, delete_fail, sizeof(buf));
		else
			s_append(buf, &n, "the selection", sizeof(buf));
		if (delete_err) {
			s_append(buf, &n, ": ", sizeof(buf));
			s_append(buf, &n, error_text(delete_err), sizeof(buf));
		}
		set_status(buf, 1);
	} else {
		char buf[64];
		unsigned int n = 0;

		s_append_uint(buf, &n, (unsigned int)removed, sizeof(buf));
		s_append(buf, &n, removed == 1 ? " item deleted" :
			 " items deleted", sizeof(buf));
		set_status(buf, 0);
	}
}

/* ---- drag and drop / context menu actions ---- */

static void drop_move(void)
{
	char srcdir[FM_PATH_MAX], dst[FM_PATH_MAX];
	unsigned int i;
	int done = 0, failed = 0, conflict = 0, first_err = 0;

	if (!drop_path[0]) {
		set_status("Drop on a folder to move", 1);
		return;
	}
	if (is_root(drop_path)) {
		set_status("Drop on a volume, not the root", 1);
		return;
	}
	for (i = 0; i < entry_count; i++) {
		int r;

		if (!entries[i].sel || entries[i].is_mount)
			continue;
		entry_path((int)i, srcdir, sizeof(srcdir));
		if (path_is_prefix(drop_path, srcdir)) {
			conflict++;
			failed++;
			continue;
		}
		path_join(drop_path, entries[i].name, dst, sizeof(dst));
		if (dest_exists(dst)) {
			conflict++;
			failed++;
			continue;
		}
		r = move_path(srcdir, dst);
		if (r != 0) {
			if (!first_err)
				first_err = r;
			failed++;
		} else {
			done++;
		}
	}
	if (done)
		clip_n = 0;
	refresh();
	if (failed) {
		char buf[96];
		unsigned int n = 0;

		if (done) {
			s_append_uint(buf, &n, (unsigned int)done, sizeof(buf));
			s_append(buf, &n, " moved, ", sizeof(buf));
			s_append_uint(buf, &n, (unsigned int)failed, sizeof(buf));
			s_append(buf, &n, " failed", sizeof(buf));
			set_status(buf, 1);
		} else if (first_err) {
			set_status(error_text(first_err), 1);
		} else if (conflict) {
			set_status("A file with that name already exists", 1);
		} else {
			set_status("Cannot move here", 1);
		}
	} else if (done) {
		set_status(done == 1 ? "Moved 1 item" : "Moved items", 0);
	} else {
		set_status("Already in this folder", 0);
	}
}

static void menu_close(void)
{
	menu_open = 0;
	menu_n = 0;
	menu_hover = -1;
	ngui_invalidate(&ui);
}

static void menu_add(const char *label, unsigned int action, int enabled)
{
	if (menu_n >= FM_MENU_MAX)
		return;
	s_copy(menu_label[menu_n], label, sizeof(menu_label[0]));
	menu_action[menu_n] = action;
	menu_enabled[menu_n] = enabled;
	menu_n++;
}

static void menu_open_at(int x, int y, int target)
{
	int h;

	menu_open = 0;
	menu_n = 0;
	if (target >= 0) {
		menu_add("Open", MENU_OPEN, 1);
		menu_add("Rename...", MENU_RENAME,
			 !entries[target].is_mount);
		menu_add("Copy", MENU_COPY, !entries[target].is_mount);
		menu_add("Cut", MENU_CUT, !entries[target].is_mount);
		menu_add("Delete", MENU_DELETE, !entries[target].is_mount);
	} else {
		menu_add("New folder", MENU_NEWDIR, !is_root(cwd));
		menu_add("New file", MENU_NEWFILE, !is_root(cwd));
		menu_add("Paste", MENU_PASTE, clip_n > 0 && !is_root(cwd));
		menu_add("Refresh", MENU_REFRESH, 1);
		menu_add(view_grid ? "List view" : "Icon view", MENU_VIEW, 1);
	}
	h = menu_n * FM_MENU_ROW + 8;
	menu_x = x;
	menu_y = y;
	if (menu_x + FM_MENU_W > ui.w - 4)
		menu_x = ui.w - 4 - FM_MENU_W;
	if (menu_y + h > ui.h - 4)
		menu_y = ui.h - 4 - h;
	if (menu_x < 4)
		menu_x = 4;
	if (menu_y < 4)
		menu_y = 4;
	menu_open = 1;
	ngui_invalidate(&ui);
}

/* Called at the top of draw(): a click while the menu is up is consumed. */
static unsigned int menu_handle(void)
{
	struct ngui_rect r = { menu_x, menu_y, FM_MENU_W,
		menu_n * FM_MENU_ROW + 8 };
	unsigned int action = 0;
	int row;

	if (!menu_open)
		return 0;
	if (ui.right_pressed) {
		menu_close();
		return 0;
	}
	if (!ui.pressed)
		return 0;
	if (ngui_rect_contains(&r, ui.press_x, ui.press_y)) {
		row = (ui.press_y - menu_y - 4) / FM_MENU_ROW;
		if (row >= 0 && row < menu_n && menu_enabled[row])
			action = MENU_CHOICE(menu_action[row]);
	}
	menu_close();
	ui.pressed = ui.released = 0;
	ui.clicked = 0;
	return action;
}

/* ---- drawing ---- */

static void draw_tooltip(void)
{
	int tw, x, y;
	struct ngui_rect r;

	if (!tip_valid || !tip_label[0] || menu_open || !ui.inside ||
	    !ngui_rect_contains(&tip_rect, ui.mouse_x, ui.mouse_y))
		return;
	tw = (int)ngui_text_width_ui(&ui, tip_label);
	x = tip_rect.x + tip_rect.w / 2 - (tw + 14) / 2;
	y = tip_rect.y + tip_rect.h + 3;
	r = (struct ngui_rect){ x, y, tw + 14, 22 };
	if (r.x + r.w > ui.w - 4)
		r.x = ui.w - 4 - r.w;
	if (r.x < 4)
		r.x = 4;
	ngui_fill_round_rect(&ui, r, 4, 4, 4, 4, ui.theme.panel);
	ngui_frame_round(&ui, r, 4, 4, 4, 4, 1, ui.theme.border);
	ngui_text(&ui, r.x + 7, r.y + 3, tip_label, ui.theme.text);
	tip_shown_rect = r;
	tip_shown_valid = 1;
}

static int tb_button(struct ngui *g, unsigned int id, struct ngui_rect r,
		     enum ngui_icon icon, const char *label, int enabled)
{
	int hot = g->inside && ngui_rect_contains(&r, g->mouse_x, g->mouse_y);

	if (hot) {
		s_copy(tip_label, label, sizeof(tip_label));
		tip_rect = r;
		tip_valid = 1;
	}
	if (!enabled) {
		ngui_icon(g, r, icon, g->theme.text_dim);
		return 0;
	}
	return ngui_icon_button(g, id, r, icon);
}

static void tb_sep(struct ngui *g, int x, int y, int h)
{
	ngui_fill_rect(g, (struct ngui_rect){ x, y + 2, 1, h - 4 },
		       g->theme.border);
}

static void draw_toolbar(struct ngui *g, struct ngui_rect r,
			 unsigned int *action)
{
	int compact = g->w < 620;
	int y = r.y + 5;
	int h = 26;
	int x = r.x + 8;
	int has_sel = sel_count > 0;

	ngui_fill_rect(g, r, g->theme.panel);
	ngui_fill_rect(g, (struct ngui_rect){ r.x, r.y + r.h - 1, r.w, 1 },
		       g->theme.border);

	if (tb_button(g, ID_UP, (struct ngui_rect){ x, y, 28, h },
		      NGUI_ICON_UP, "Parent folder", 1))
		*action |= ACT_UP;
	x += 32;
	if (!compact) {
		if (tb_button(g, ID_HOME, (struct ngui_rect){ x, y, 28, h },
			      NGUI_ICON_HOME, "Places root", 1))
			*action |= ACT_HOME;
		x += 32;
	}
	if (tb_button(g, ID_REFRESH, (struct ngui_rect){ x, y, 28, h },
		      NGUI_ICON_REFRESH, "Refresh", 1))
		*action |= ACT_REFRESH;
	x += 32;
	tb_sep(g, x + 3, y, h);
	x += 10;
	if (tb_button(g, ID_NEWDIR, (struct ngui_rect){ x, y, 28, h },
		      NGUI_ICON_NEW_FOLDER, "New folder", !is_root(cwd)))
		*action |= ACT_NEWDIR;
	x += 32;
	if (tb_button(g, ID_NEWFILE, (struct ngui_rect){ x, y, 28, h },
		      NGUI_ICON_NEW_FILE, "New file", !is_root(cwd)))
		*action |= ACT_NEWFILE;
	x += 32;
	tb_sep(g, x + 3, y, h);
	x += 10;
	if (tb_button(g, ID_VIEW, (struct ngui_rect){ x, y, 28, h },
		      view_grid ? NGUI_ICON_VIEW_LIST : NGUI_ICON_VIEW_GRID,
		      view_grid ? "List view" : "Icon view", 1))
		*action |= ACT_VIEW;
	x += 32;
	if (!compact) {
		if (tb_button(g, ID_RENAME, (struct ngui_rect){ x, y, 28, h },
			      NGUI_ICON_RENAME, "Rename", has_sel))
			*action |= ACT_RENAME;
		x += 32;
		if (tb_button(g, ID_DELETE, (struct ngui_rect){ x, y, 28, h },
			      NGUI_ICON_TRASH, "Delete", has_sel))
			*action |= ACT_DELETE;
		x += 32;
	}
	if (tb_button(g, ID_DISKS, (struct ngui_rect){ r.x + r.w - 36, y, 28,
						      h },
		      NGUI_ICON_DISK, "Storage manager", 1))
		*action |= ACT_DISKS;
}

static void draw_path(struct ngui *g, struct ngui_rect r, unsigned int *action)
{
	int go_w = 28;
	struct ngui_rect in = { r.x + 6, r.y + 4, r.w - 12 - go_w - 6, 22 };
	struct ngui_rect go = { r.x + r.w - 6 - go_w, r.y + 4, go_w, 22 };
	int res;

	ngui_fill_rect(g, r, g->theme.panel);
	if (in.w < 40)
		in.w = 40;
	res = ngui_text_input(g, ID_PATH, in, &path_in);
	if (res & NGUI_INPUT_SUBMIT)
		*action |= ACT_NAV;
	if (res & NGUI_INPUT_CANCEL)
		ngui_set_focus(g, 0);
	if (tb_button(g, ID_GO, go, NGUI_ICON_CHEVRON_RIGHT, "Go to path", 1))
		*action |= ACT_NAV;
	ngui_fill_rect(g, (struct ngui_rect){ r.x, r.y + r.h - 1, r.w, 1 },
		       g->theme.border);
}

static void draw_sidebar(struct ngui *g, struct ngui_rect r,
			 unsigned int *action)
{
	int y = r.y + 6;
	int row_y = r.y + 26;
	unsigned int i;

	ngui_fill_rect(g, r, g->theme.panel);
	ngui_text(g, r.x + 10, y, "Places", g->theme.text_dim);

	{
		int hot = g->inside && g->mouse_x >= r.x &&
			g->mouse_x < r.x + r.w &&
			g->mouse_y >= row_y && g->mouse_y < row_y + FM_ROW_H;
		int pressed = g->pressed && g->press_x >= r.x &&
			g->press_x < r.x + r.w &&
			g->press_y >= row_y && g->press_y < row_y + FM_ROW_H;

		if (is_root(cwd) || (drag_active && g->mouse_y >= row_y &&
				     g->mouse_y < row_y + FM_ROW_H &&
				     g->mouse_x >= r.x && g->mouse_x < r.x + r.w))
			ngui_fill_rect(g, (struct ngui_rect){ r.x + 1, row_y,
						       r.w - 2, FM_ROW_H - 1 },
				       is_root(cwd) ? g->theme.selection :
				       g->theme.panel_alt);
		else if (hot)
			ngui_fill_rect(g, (struct ngui_rect){ r.x + 1, row_y,
						       r.w - 2, FM_ROW_H - 1 },
				       g->theme.panel_alt);
		if (hot)
			ngui_hot_rect(g, (struct ngui_rect){ r.x, row_y,
						    r.w, FM_ROW_H - 1 });
		ngui_icon(g, (struct ngui_rect){ r.x + 8, row_y + 3, 16, 16 },
			  NGUI_ICON_HOME, g->theme.icon_folder);
		ngui_text(g, r.x + 32, row_y + 3, "Volumes", g->theme.text);
		if (pressed && !drag_active) {
			s_copy(action_path, "/", sizeof(action_path));
			*action |= ACT_LOAD;
		}
	}
	row_y += FM_ROW_H;

	for (i = 0; i < mount_count && row_y + FM_ROW_H <= r.y + r.h; i++) {
		char mpath[FM_PATH_MAX];
		int hot, pressed, active, drop;

		path_join("/", mounts[i].name, mpath, sizeof(mpath));
		hot = g->inside && g->mouse_x >= r.x &&
			g->mouse_x < r.x + r.w &&
			g->mouse_y >= row_y && g->mouse_y < row_y + FM_ROW_H;
		pressed = g->pressed && g->press_x >= r.x &&
			g->press_x < r.x + r.w &&
			g->press_y >= row_y && g->press_y < row_y + FM_ROW_H;
		active = path_under(cwd, mpath);
		drop = drag_active && hot;
		if (drop)
			s_copy(drop_path, mpath, sizeof(drop_path));
		if (active || drop)
			ngui_fill_rect(g, (struct ngui_rect){ r.x + 1, row_y,
						       r.w - 2, FM_ROW_H - 1 },
				       drop ? g->theme.button_down :
				       g->theme.selection);
		else if (hot)
			ngui_fill_rect(g, (struct ngui_rect){ r.x + 1, row_y,
						       r.w - 2, FM_ROW_H - 1 },
				       g->theme.panel_alt);
		if (hot)
			ngui_hot_rect(g, (struct ngui_rect){ r.x, row_y,
						    r.w, FM_ROW_H - 1 });
		ngui_icon(g, (struct ngui_rect){ r.x + 8, row_y + 3, 16, 16 },
			  NGUI_ICON_DISK, g->theme.icon_disk);
		{
			int tw = (int)ngui_text_width_ui(g, mounts[i].type);
			int tx = r.x + r.w - 8 - tw;
			int name_w = tx - 6 - (r.x + 32);

			if (name_w < 20) {
				name_w = r.w - 42;
				tx = r.x + r.w;
			}
			ngui_text_ellipsis(g, (struct ngui_rect){ r.x + 32,
					 row_y, name_w, FM_ROW_H },
					   r.x + 32, row_y + 3, mounts[i].name,
					   g->theme.text);
			if (tx < r.x + r.w)
				ngui_text(g, tx, row_y + 3, mounts[i].type,
					  g->theme.text_dim);
		}
		if (pressed && !drag_active) {
			s_copy(action_path, mpath, sizeof(action_path));
			*action |= ACT_LOAD;
		}
		row_y += FM_ROW_H;
	}
	if (!mount_count)
		ngui_text(g, r.x + 10, r.y + 54, "No volumes", g->theme.text_dim);
	ngui_fill_rect(g, (struct ngui_rect){ r.x + r.w - 1, r.y, 1, r.h },
		       g->theme.border);
}

static int list_index_at(struct ngui *g, struct ngui_rect r)
{
	int i;

	if (!g->inside || g->mouse_x < r.x || g->mouse_x >= r.x + r.w ||
	    g->mouse_y < r.y || g->mouse_y >= r.y + r.h)
		return -1;
	i = (g->mouse_y - r.y + list_scroll.offset) / FM_ROW_H;
	return (i >= 0 && i < (int)entry_count) ? i : -1;
}

static int grid_index_xy(struct ngui_rect r, int cols, int x, int y)
{
	int gx = r.x + FM_GRID_PAD;
	int cx, cy, idx;

	if (x < gx || x >= r.x + r.w - FM_GRID_PAD ||
	    y < r.y || y >= r.y + r.h)
		return -1;
	cy = y - r.y + list_scroll.offset - FM_GRID_PAD;
	if (cy < 0)
		return -1;
	cx = (x - gx) / FM_CELL_W;
	cy /= FM_CELL_H;
	if (cx < 0 || cx >= cols)
		return -1;
	idx = cy * cols + cx;
	return (idx >= 0 && idx < (int)entry_count) ? idx : -1;
}

static int grid_index_at(struct ngui *g, struct ngui_rect r, int cols)
{
	if (!g->inside)
		return -1;
	return grid_index_xy(r, cols, g->mouse_x, g->mouse_y);
}

static void press_select(int idx, unsigned int *action)
{
	unsigned int now = u_ticks_ms();

	if (idx < 0) {
		clear_selection();
		selected = -1;
		band_active = 1;
		band_x0 = band_x1 = ui.press_x;
		band_y0 = band_y1 = ui.press_y;
		ngui_invalidate(&ui);
		return;
	}
	if (!entries[idx].sel) {
		select_only(idx);
	} else {
		selected = idx;
	}
	if (idx == last_click_index && now - last_click_ms < 500) {
		*action |= ACT_OPEN;
		last_click_index = -1;
		drag_possible = 0;
	} else {
		last_click_index = idx;
		last_click_ms = now;
		drag_src = idx;
		drag_possible = 1;
		drag_start_x = ui.press_x;
		drag_start_y = ui.press_y;
	}
}

static void drag_update(void)
{
	if (drag_possible && !drag_active && (ui.buttons & 1)) {
		int dx = ui.mouse_x - drag_start_x;
		int dy = ui.mouse_y - drag_start_y;

		if (dx > 6 || dx < -6 || dy > 6 || dy < -6)
			drag_active = 1;
	}
}

static void band_update(struct ngui *g, struct ngui_rect r)
{
	int x0, y0, x1, y1;
	unsigned int i;

	if (!band_active)
		return;
	if (ui.buttons & 1) {
		band_x1 = g->mouse_x;
		band_y1 = g->mouse_y;
		return;
	}
	x0 = band_x0 < band_x1 ? band_x0 : band_x1;
	x1 = band_x0 < band_x1 ? band_x1 : band_x0;
	y0 = band_y0 < band_y1 ? band_y0 : band_y1;
	y1 = band_y0 < band_y1 ? band_y1 : band_y0;
	if (x1 - x0 < 3 && y1 - y0 < 3) {
		band_active = 0;
		return;
	}
	for (i = 0; i < entry_count; i++) {
		struct ngui_rect ir;

		if (view_grid) {
			int col = (int)i % content_cols;
			int row = (int)i / content_cols;
			int top = r.y + FM_GRID_PAD + row * FM_CELL_H -
				  list_scroll.offset;

			ir = (struct ngui_rect){ r.x + FM_GRID_PAD +
				col * FM_CELL_W + 2,
				top + 2, FM_CELL_W - 4, FM_CELL_H - 4 };
		} else {
			int top = r.y + (int)i * FM_ROW_H - list_scroll.offset;

			ir = (struct ngui_rect){ r.x, top, r.w - 2,
				FM_ROW_H - 1 };
		}
		if (ir.x + ir.w < x0 || ir.x > x1 ||
		    ir.y + ir.h < y0 || ir.y > y1)
			continue;
		entries[i].sel = 1;
		sel_count++;
	}
	band_active = 0;
	ngui_invalidate(&ui);
}

static void draw_band(struct ngui *g)
{
	int x0, y0, x1, y1;

	if (!band_active || !(g->buttons & 1))
		return;
	x0 = band_x0 < band_x1 ? band_x0 : band_x1;
	x1 = band_x0 < band_x1 ? band_x1 : band_x0;
	y0 = band_y0 < band_y1 ? band_y0 : band_y1;
	y1 = band_y0 < band_y1 ? band_y1 : band_y0;
	ngui_frame(g, (struct ngui_rect){ x0, y0, x1 - x0, y1 - y0 },
		   g->theme.accent);
}

static void draw_details(struct ngui *g, struct ngui_rect r,
			 unsigned int *action)
{
	unsigned int i;
	int row_w;
	int hover_idx = list_index_at(g, r);
	int press_idx = -1;
	int press_here = 0;
	int drop_idx = -1;

	ngui_fill_rect(g, r, g->theme.bg);
	list_scroll.content_h = (int)(entry_count * FM_ROW_H);
	ngui_scroll_begin(g, r, &list_scroll);
	ngui_scroll_wheel(g, r, &list_scroll);
	/* The empty area has no hover feedback; a row under the pointer
	 * records its own rect below and takes over. */
	ngui_hot_rect(g, r);
	row_w = r.w;

	if (g->pressed && g->press_x >= r.x && g->press_x < r.x + row_w &&
	    g->press_y >= r.y && g->press_y < r.y + r.h) {
		press_here = 1;
		press_idx = (g->press_y - r.y + list_scroll.offset) / FM_ROW_H;
		if (press_idx < 0 || press_idx >= (int)entry_count)
			press_idx = -1;
	}
	if (drag_active && g->mouse_x >= r.x && g->mouse_x < r.x + row_w &&
	    g->mouse_y >= r.y && g->mouse_y < r.y + r.h) {
		drop_idx = (g->mouse_y - r.y + list_scroll.offset) / FM_ROW_H;
		if (drop_idx < 0 || drop_idx >= (int)entry_count)
			drop_idx = -1;
	}

	for (i = 0; i < entry_count; i++) {
		struct fm_entry *e = &entries[i];
		int y = r.y + (int)i * FM_ROW_H - list_scroll.offset;
		int detail_x;
		char detail[20];
		unsigned int dn = 0;

		if (y + FM_ROW_H <= r.y || y >= r.y + r.h)
			continue;
		if ((int)i == selected)
			ngui_fill_rect(g, (struct ngui_rect){ r.x, y, row_w,
						       FM_ROW_H - 1 },
				       g->theme.selection);
		else if ((int)i == hover_idx)
			ngui_fill_rect(g, (struct ngui_rect){ r.x, y, row_w,
						       FM_ROW_H - 1 },
				       g->theme.panel_alt);
		if ((int)i == hover_idx)
			ngui_hot_rect(g, (struct ngui_rect){ r.x, y, row_w,
						   FM_ROW_H - 1 });
		if (drag_active && (int)i == drop_idx && e->is_dir &&
		    !e->is_mount && !e->sel) {
			ngui_fill_rect(g, (struct ngui_rect){ r.x, y, row_w,
						       FM_ROW_H - 1 },
				       g->theme.button_down);
			path_join(cwd, e->name, drop_path, sizeof(drop_path));
		}
		ngui_icon(g, (struct ngui_rect){ r.x + 5, y + 3, 16, 16 },
			  e->is_mount ? NGUI_ICON_DISK :
			  e->is_dir ? NGUI_ICON_FOLDER : NGUI_ICON_FILE,
			  e->is_mount ? g->theme.icon_disk :
			  e->is_dir ? g->theme.icon_folder : g->theme.icon_file);

		if (e->is_mount) {
			s_append(detail, &dn, e->detail, sizeof(detail));
		} else if (e->is_dir) {
			s_append(detail, &dn, "<DIR>", sizeof(detail));
		} else {
			format_size(e->size, detail, sizeof(detail));
		}
		detail_x = r.x + row_w - 10 - (int)ngui_text_width_ui(g, detail);
		if (detail_x < r.x + 30) {
			detail[0] = '\0';
			detail_x = r.x + row_w;
		}
		ngui_text_ellipsis(g, (struct ngui_rect){ r.x + 30, y,
					 detail_x - r.x - 32, FM_ROW_H },
				   r.x + 30, y + 3, e->name,
				   g->theme.text);
		if (detail[0])
			ngui_text(g, detail_x, y + 3, detail,
				  g->theme.text_dim);
	}
	if (!entry_count) {
		char msg[80];
		unsigned int n = 0;

		ngui_app_icon(g, (struct ngui_rect){ r.x + r.w / 2 - 32,
						    r.y + 20, 64, 64 },
			      APP_ICON_FOLDER);
		if (!is_root(cwd)) {
			s_append(msg, &n, "This folder is empty", sizeof(msg));
			ngui_text(g, r.x + (r.w -
				   (int)ngui_text_width_ui(g, msg)) / 2,
				  r.y + 96, msg, g->theme.text_dim);
		}
	}
	ngui_scroll_end(g, r, &list_scroll);

	if (press_here)
		press_select(press_idx, action);
	if (g->right_pressed && g->right_press_x >= r.x &&
	    g->right_press_x < r.x + row_w && g->right_press_y >= r.y &&
	    g->right_press_y < r.y + r.h) {
		int idx = (g->right_press_y - r.y + list_scroll.offset) /
			  FM_ROW_H;

		if (idx < 0 || idx >= (int)entry_count)
			idx = -1;
		if (idx >= 0) {
			if (!entries[idx].sel)
				select_only(idx);
			else
				selected = idx;
		}
		menu_open_at(g->right_press_x, g->right_press_y, idx);
	}
	band_update(g, r);
	draw_band(g);
}

static void fit_text(struct ngui *g, const char *src, int maxw, char *out,
		     unsigned int cap)
{
	char tmp[96];
	unsigned int i, n = s_len(src);

	s_copy(out, src, cap);
	if ((int)ngui_text_width_ui(g, out) <= maxw)
		return;
	for (i = n; i > 1; i--) {
		s_copy(tmp, src, i + 1 < sizeof(tmp) ? i + 1 : sizeof(tmp));
		if ((int)ngui_text_width_ui(g, tmp) + 12 <= maxw) {
			s_copy(out, tmp, cap);
			{
				unsigned int k = s_len(out);

				s_append(out, &k, "...", cap);
			}
			return;
		}
	}
	s_copy(out, "", cap);
}

static void draw_grid_label(struct ngui *g, struct ngui_rect cell,
			    const char *name)
{
	char line[64], tmp[96];
	int maxw = cell.w - 10, split, i, n = (int)s_len(name);
	int w, x, y;

	if (maxw < 8)
		return;
	/* Two lines: break at the space closest to half the name, else at
	 * the last character that fits. */
	split = -1;
	if ((int)ngui_text_width_ui(g, name) > maxw) {
		for (i = 1; i < n; i++) {
			s_copy(tmp, name, (unsigned int)(i + 1) < sizeof(tmp) ?
			       (unsigned int)(i + 1) : (unsigned int)sizeof(tmp));
			if ((int)ngui_text_width_ui(g, tmp) > maxw)
				break;
			if (name[i] == ' ')
				split = i;
			if (split < 0 && i > n / 2)
				split = i;
		}
		if (split < 0)
			split = n;
	}
	if (split > 0) {
		const char *rest = name + split;

		s_copy(tmp, name, (unsigned int)(split + 1) < sizeof(tmp) ?
		       (unsigned int)(split + 1) : (unsigned int)sizeof(tmp));
		fit_text(g, tmp, maxw, line, sizeof(line));
		w = (int)ngui_text_width_ui(g, line);
		x = cell.x + (cell.w - w) / 2;
		y = cell.y;
		ngui_text(g, x, y, line, g->theme.text);
		while (*rest == ' ')
			rest++;
		fit_text(g, rest, maxw, line, sizeof(line));
		w = (int)ngui_text_width_ui(g, line);
		x = cell.x + (cell.w - w) / 2;
		ngui_text(g, x, y + 16, line, g->theme.text);
	} else {
		fit_text(g, name, maxw, line, sizeof(line));
		w = (int)ngui_text_width_ui(g, line);
		x = cell.x + (cell.w - w) / 2;
		y = cell.y;
		ngui_text(g, x, y, line, g->theme.text);
	}
}

static void draw_grid(struct ngui *g, struct ngui_rect r,
		      unsigned int *action)
{
	unsigned int i;
	int cols = grid_cols_for(r.w);
	int hover_idx = grid_index_at(g, r, cols);
	int press_idx = -1;
	int press_here = 0;
	int drop_idx = -1;
	unsigned int rows;

	content_cols = cols;
	ngui_fill_rect(g, r, g->theme.bg);
	rows = (entry_count + (unsigned int)cols - 1) / (unsigned int)cols;
	list_scroll.content_h = (int)rows * FM_CELL_H + 2 * FM_GRID_PAD;
	ngui_scroll_begin(g, r, &list_scroll);
	ngui_scroll_wheel(g, r, &list_scroll);
	/* Empty grid space: no hover feedback; a hovered cell records its
	 * own rect below. */
	ngui_hot_rect(g, r);

	if (g->pressed && g->press_x >= r.x && g->press_x < r.x + r.w &&
	    g->press_y >= r.y && g->press_y < r.y + r.h) {
		press_here = 1;
		press_idx = grid_index_xy(r, cols, g->press_x, g->press_y);
	}
	if (drag_active && g->inside && g->mouse_x >= r.x &&
	    g->mouse_x < r.x + r.w && g->mouse_y >= r.y &&
	    g->mouse_y < r.y + r.h)
		drop_idx = grid_index_at(g, r, cols);

	for (i = 0; i < entry_count; i++) {
		struct fm_entry *e = &entries[i];
		int col = (int)i % cols;
		int row = (int)i / cols;
		int cx = r.x + FM_GRID_PAD + col * FM_CELL_W;
		int cy = r.y + FM_GRID_PAD + row * FM_CELL_H -
			 list_scroll.offset;
		struct ngui_rect cell = { cx + 2, cy + 2, FM_CELL_W - 4,
			FM_CELL_H - 4 };
		struct ngui_rect iconr = { cx + (FM_CELL_W - FM_GRID_ICON) / 2,
			cy + 9, FM_GRID_ICON, FM_GRID_ICON };
		struct ngui_rect labelr = { cx + 5, cy + 58,
			FM_CELL_W - 10, 32 };
		int drop = drag_active && (int)i == drop_idx && e->is_dir &&
			   !e->is_mount && !e->sel;

		if (cy + FM_CELL_H <= r.y || cy >= r.y + r.h)
			continue;
		if (drop) {
			path_join(cwd, e->name, drop_path, sizeof(drop_path));
		}
		if ((int)i == selected || e->sel)
			ngui_fill_round_rect(g, cell, 8, 8, 8, 8,
					     drop ? g->theme.button_down :
					     g->theme.selection);
		else if ((int)i == hover_idx || drop)
			ngui_fill_round_rect(g, cell, 8, 8, 8, 8,
					     drop ? g->theme.button_down :
					     g->theme.panel_alt);
		if ((int)i == hover_idx)
			ngui_hot_rect(g, cell);
		if (e->is_dir || e->is_mount)
			ngui_app_icon(g, iconr, APP_ICON_FOLDER);
		else
			ngui_app_icon(g, iconr, APP_ICON_FILE);
		if (e->is_mount)
			ngui_icon(g, (struct ngui_rect){ iconr.x + iconr.w - 16,
						 iconr.y + iconr.h - 16,
						 16, 16 },
				  NGUI_ICON_DISK, g->theme.icon_disk);
		draw_grid_label(g, labelr, e->name);
	}
	if (!entry_count) {
		char msg[80];
		unsigned int n = 0;

		ngui_app_icon(g, (struct ngui_rect){ r.x + r.w / 2 - 36,
						    r.y + 28, 72, 72 },
			      APP_ICON_FOLDER);
		if (!is_root(cwd)) {
			s_append(msg, &n, "This folder is empty", sizeof(msg));
			ngui_text(g, r.x + (r.w -
				   (int)ngui_text_width_ui(g, msg)) / 2,
				  r.y + 110, msg, g->theme.text_dim);
		}
	}
	ngui_scroll_end(g, r, &list_scroll);

	if (press_here)
		press_select(press_idx, action);
	if (g->right_pressed && g->right_press_x >= r.x &&
	    g->right_press_x < r.x + r.w && g->right_press_y >= r.y &&
	    g->right_press_y < r.y + r.h) {
		int idx = grid_index_xy(r, cols, g->right_press_x,
					g->right_press_y);

		if (idx >= 0) {
			if (!entries[idx].sel)
				select_only(idx);
			else
				selected = idx;
		}
		menu_open_at(g->right_press_x, g->right_press_y, idx);
	}
	band_update(g, r);
	draw_band(g);
}

static void draw_drag_ghost(struct ngui *g)
{
	char label[64];
	unsigned int n = 0;
	int x, y, w, h = 34;
	struct ngui_rect r;

	if (!drag_active)
		return;
	if (sel_count > 1) {
		s_append_uint(label, &n, (unsigned int)sel_count, sizeof(label));
		s_append(label, &n, " items", sizeof(label));
	} else if (drag_src >= 0 && drag_src < (int)entry_count) {
		s_append(label, &n, entries[drag_src].name, sizeof(label));
	} else {
		s_append(label, &n, "Move", sizeof(label));
	}
	w = (int)ngui_text_width_ui(g, label) + 30;
	x = g->mouse_x + 12;
	y = g->mouse_y + 10;
	if (x + w > g->w - 4)
		x = g->w - 4 - w;
	if (y + h > g->h - 4)
		y = g->h - 4 - h;
	r = (struct ngui_rect){ x, y, w, h };
	ngui_fill_round_rect(g, r, 6, 6, 6, 6, g->theme.panel);
	ngui_frame_round(g, r, 6, 6, 6, 6, 1,
			 drop_path[0] ? g->theme.accent : g->theme.border);
	ngui_icon(g, (struct ngui_rect){ x + 6, y + 9, 16, 16 },
		  drag_src >= 0 && entries[drag_src].is_dir ?
		  NGUI_ICON_FOLDER : NGUI_ICON_FILE, g->theme.text);
	ngui_text_ellipsis(g, (struct ngui_rect){ x + 26, y + 8, w - 30, 20 },
			   x + 26, y + 8, label, g->theme.text);
}

static void draw_menu(struct ngui *g)
{
	struct ngui_rect r = { menu_x, menu_y, FM_MENU_W,
		menu_n * FM_MENU_ROW + 8 };
	int i;

	if (!menu_open)
		return;
	menu_hover = -1;
	if (g->inside && ngui_rect_contains(&r, g->mouse_x, g->mouse_y)) {
		int row = (g->mouse_y - menu_y - 4) / FM_MENU_ROW;

		if (row >= 0 && row < menu_n)
			menu_hover = row;
		ngui_set_cursor(g, CURSOR_DEFAULT);
	}
	ngui_fill_round_rect(g, r, 6, 6, 6, 6, g->theme.panel);
	ngui_frame_round(g, r, 6, 6, 6, 6, 1, g->theme.border);
	for (i = 0; i < menu_n; i++) {
		struct ngui_rect rr = { menu_x + 4,
			menu_y + 4 + i * FM_MENU_ROW, FM_MENU_W - 8,
			FM_MENU_ROW };
		unsigned short color = menu_enabled[i] ? g->theme.text :
				       g->theme.text_dim;

		if (i == menu_hover && menu_enabled[i])
			ngui_fill_round_rect(g, rr, 4, 4, 4, 4,
					     g->theme.selection);
		if (i == menu_hover)
			ngui_hot_rect(g, rr);
		ngui_text(g, rr.x + 8,
			  rr.y + (rr.h - ngui_text_line_height(g, g->font_px,
							      0)) / 2,
			  menu_label[i], color);
	}
}

static void draw_status(struct ngui *g, struct ngui_rect r)
{
	char buf[512];
	unsigned int n = 0;
	unsigned short color = g->theme.text;

	ngui_fill_rect(g, r, g->theme.panel);
	ngui_fill_rect(g, (struct ngui_rect){ r.x, r.y, r.w, 1 },
		       g->theme.border);

	if (status_text[0]) {
		s_append(buf, &n, status_text, sizeof(buf));
		if (status_error)
			color = g->theme.error;
	} else if (drag_active) {
		s_append(buf, &n, "Drop on a folder to move", sizeof(buf));
		color = g->theme.text_dim;
	} else {
		s_append_uint(buf, &n, entry_count, sizeof(buf));
		s_append(buf, &n, entry_count == 1 ? " item" : " items", sizeof(buf));
		if (truncated)
			s_append(buf, &n, " (first 256)", sizeof(buf));
		if (sel_count > 1) {
			s_append(buf, &n, "   ", sizeof(buf));
			s_append_uint(buf, &n, (unsigned int)sel_count,
				      sizeof(buf));
			s_append(buf, &n, " selected", sizeof(buf));
		} else if (selected >= 0 && selected < (int)entry_count) {
			s_append(buf, &n, "   ", sizeof(buf));
			s_append(buf, &n, entries[selected].name, sizeof(buf));
			if (entries[selected].is_mount) {
				s_append(buf, &n, "  ", sizeof(buf));
				s_append(buf, &n, entries[selected].detail,
					 sizeof(buf));
			} else if (!entries[selected].is_dir) {
				char sz[20];

				format_size(entries[selected].size, sz,
					    sizeof(sz));
				s_append(buf, &n, "  ", sizeof(buf));
				s_append(buf, &n, sz, sizeof(buf));
			}
		}
		if (clip_n) {
			s_append(buf, &n, "   ", sizeof(buf));
			s_append_uint(buf, &n, (unsigned int)clip_n, sizeof(buf));
			s_append(buf, &n, clip_cut ? " cut" : " copied",
				 sizeof(buf));
		}
	}
	ngui_text_ellipsis(g, r, r.x + 8, r.y + (r.h - 16) / 2, buf, color);
}

static void draw_name_dialog(unsigned int *action)
{
	static const char *const create_btns[2] = { "Cancel", "Create" };
	static const char *const rename_btns[2] = { "Cancel", "Rename" };
	struct ngui *g = &name_dlg.ui;
	struct ngui_rect r = ngui_dialog_body(&name_dlg);
	const char *const *btns = name_mode == NAME_RENAME ? rename_btns :
				  create_btns;
	int res;

	ngui_text(g, r.x, r.y, name_mode == NAME_RENAME ? "New name" : "Name",
		  g->theme.text_dim);
	res = ngui_text_input(g, ID_NAME_INPUT,
			      (struct ngui_rect){ r.x, r.y + 22, r.w, 26 },
			      &name_in);
	if (res & NGUI_INPUT_SUBMIT)
		*action |= ACT_NAME_OK;
	if ((res & NGUI_INPUT_CANCEL) && !(res & NGUI_INPUT_NEXT))
		*action |= ACT_NAME_CANCEL;
	if (name_error[0])
		ngui_text_ellipsis(g, (struct ngui_rect){ r.x, r.y + 54,
					   r.w, 20 }, r.x, r.y + 56,
				   name_error, g->theme.error);
	res = ngui_dialog_buttons(&name_dlg, ID_NAME_OK, btns, 2, 1);
	if (res == 1)
		*action |= ACT_NAME_OK;
	else if (res != NGUI_DIALOG_NONE)
		*action |= ACT_NAME_CANCEL;
}

static void draw(struct ngui *g, unsigned int *action)
{
	struct ngui_rect r = { 0, 0, g->w, g->h };
	struct ngui_rect toolbar, path, status, body;
	int side_w;

	tip_valid = 0;
	tip_shown_valid = 0;
	tip_label[0] = '\0';
	drop_path[0] = '\0';

	*action |= menu_handle();
	drag_update();

	toolbar = ngui_cut_top(&r, FM_TOOLBAR_H);
	path = ngui_cut_top(&r, FM_PATH_H);
	status = ngui_cut_bottom(&r, FM_STATUS_H);
	body = r;

	draw_toolbar(g, toolbar, action);
	draw_path(g, path, action);
	if (body.w > 0 && body.h > 0) {
		side_w = g->w >= 560 ? FM_SIDEBAR_W : 0;
		if (side_w) {
			struct ngui_rect side = ngui_cut_left(&body, side_w);

			draw_sidebar(g, side, action);
		}
		if (view_grid)
			draw_grid(g, body, action);
		else
			draw_details(g, body, action);
	}
	draw_status(g, status);

	if (drag_active)
		draw_drag_ghost(g);
	if (menu_open)
		draw_menu(g);
	draw_tooltip();

	if (g->released) {
		if (drag_active) {
			*action |= ACT_DROP;
			drag_active = 0;
			drag_possible = 0;
			drag_src = -1;
		} else if (drag_possible && !g->pressed) {
			/* A release that arrives in the same frame as a new
			 * press belongs to the previous click; the new press
			 * starts a fresh drag candidate. */
			drag_possible = 0;
			drag_src = -1;
		}
	}
}

static void focus_path(struct ngui *g)
{
	ngui_set_focus(g, ID_PATH);
	/* Ctrl+L/Tab means "type a new path": select the current one so the
	 * first character replaces it instead of appending to "/". */
	path_in.anchor = 0;
	path_in.cursor = path_in.len;
	path_in.scroll = 0;
	path_in.dragging = 0;
	path_in.last_click_ms = 0;
}

static void handle_keys(struct ngui *g, unsigned int *action)
{
	int k;

	if (ngui_focus(g))
		return;
	if (ngui_scroll_keys(g, &list_scroll))
		ngui_invalidate(g);
	while ((k = ngui_key(g)) != 0) {
		switch (k) {
		case NGUI_KEY_UP:
			if (view_grid) {
				if (selected - content_cols >= 0)
					select_only(selected - content_cols);
			} else if (entry_count && selected > 0) {
				select_only(selected - 1);
			}
			break;
		case NGUI_KEY_DOWN:
			if (view_grid) {
				if (selected + content_cols < (int)entry_count)
					select_only(selected + content_cols);
			} else if (entry_count &&
				   selected + 1 < (int)entry_count) {
				select_only(selected + 1);
			}
			break;
		case NGUI_KEY_LEFT:
			if (view_grid && selected > 0)
				select_only(selected - 1);
			break;
		case NGUI_KEY_RIGHT:
			if (view_grid && selected + 1 < (int)entry_count)
				select_only(selected + 1);
			break;
		case NGUI_KEY_HOME:
			if (entry_count)
				select_only(0);
			break;
		case NGUI_KEY_END:
			if (entry_count)
				select_only((int)entry_count - 1);
			break;
		case '\n':
		case '\r':
			*action |= ACT_OPEN;
			break;
		case NGUI_KEY_BACKSPACE:
			*action |= ACT_PARENT;
			break;
		case NGUI_KEY_DELETE:
			*action |= ACT_DELETE;
			break;
		case NGUI_KEY_TAB:
		case 0x0C:              /* Ctrl+L */
			focus_path(g);
			break;
		case 0x0E:              /* Ctrl+N */
			*action |= ACT_NEWDIR;
			break;
		case 0x06:              /* Ctrl+F */
			*action |= ACT_NEWFILE;
			break;
		case 0x01:              /* Ctrl+A */
			*action |= ACT_SELECT_ALL;
			break;
		case 0x03:              /* Ctrl+C */
			*action |= ACT_COPY;
			break;
		case 0x18:              /* Ctrl+X */
			*action |= ACT_CUT;
			break;
		case 0x16:              /* Ctrl+V */
			*action |= ACT_PASTE;
			break;
		case 0x12:              /* Ctrl+R */
			*action |= ACT_REFRESH;
			break;
		case 'r':
		case 'R':
			*action |= ACT_RENAME;
			break;
		case NGUI_KEY_ESC:
			if (menu_open) {
				menu_close();
			} else if (drag_active || drag_possible) {
				drag_active = 0;
				drag_possible = 0;
				drag_src = -1;
				ngui_invalidate(g);
			} else {
				*action |= ACT_CLOSE;
			}
			break;
		default:
			break;
		}
	}
}

static void do_action(unsigned int action)
{
	if (action & ACT_MENU) {
		switch (MENU_ACTION(action)) {
		case MENU_OPEN:
			open_selected();
			break;
		case MENU_RENAME:
			open_name_dialog(NAME_RENAME);
			break;
		case MENU_COPY:
			clipboard_set(0);
			break;
		case MENU_CUT:
			clipboard_set(1);
			break;
		case MENU_DELETE:
			request_delete();
			break;
		case MENU_NEWDIR:
			open_name_dialog(NAME_NEWDIR);
			break;
		case MENU_NEWFILE:
			open_name_dialog(NAME_NEWFILE);
			break;
		case MENU_PASTE:
			clipboard_paste();
			break;
		case MENU_REFRESH:
			refresh();
			break;
		case MENU_VIEW:
			toggle_view();
			break;
		default:
			break;
		}
	}
	if (action & ACT_NAV) {
		navigate(path_in.text);
		ngui_set_focus(&ui, 0);
	}
	if (action & ACT_LOAD)
		load_path(action_path);
	if (action & ACT_UP)
		go_parent();
	if (action & ACT_PARENT)
		go_parent();
	if (action & ACT_HOME)
		go_home();
	if (action & ACT_REFRESH)
		refresh();
	if (action & ACT_NEWDIR)
		open_name_dialog(NAME_NEWDIR);
	if (action & ACT_NEWFILE)
		open_name_dialog(NAME_NEWFILE);
	if (action & ACT_RENAME)
		open_name_dialog(NAME_RENAME);
	if (action & ACT_DELETE)
		request_delete();
	if (action & ACT_OPEN)
		open_selected();
	if (action & ACT_VIEW)
		toggle_view();
	if (action & ACT_DISKS) {
		if (u_spawn_detached("/ramfs/bin/disks", "", 0, "/") < 0)
			set_status("Cannot start disks", 1);
	}
	if (action & ACT_DROP)
		drop_move();
	if (action & ACT_COPY)
		clipboard_set(0);
	if (action & ACT_CUT)
		clipboard_set(1);
	if (action & ACT_PASTE)
		clipboard_paste();
	if (action & ACT_SELECT_ALL)
		select_all();
	if (action & ACT_NAME_OK)
		do_name_action();
	if (action & ACT_NAME_CANCEL) {
		ngui_dialog_close(&name_dlg);
		ngui_set_focus(&ui, 0);
		name_error[0] = '\0';
		ngui_invalidate(&ui);
	}
	if (action & ACT_DEL_OK)
		do_delete();
	if (action & ACT_DEL_CANCEL) {
		ngui_dialog_close(&confirm_dlg);
		ngui_set_focus(&ui, 0);
		ngui_invalidate(&ui);
	}
}

void _start(const char *arg)
{
	struct win_info wi;
	char start[FM_PATH_MAX];
	int quit = 0;

	(void)arg;
	if (u_win_create(820, 520, "Files", &wi) != 0) {
		u_puts("files: no graphics window\n");
		u_exit(1);
	}
	ngui_init(&ui, (unsigned short *)wi.fb, (int)wi.width, (int)wi.height);
	ngui_font_attach(&ui);
	path_in.placeholder = "/path";
	name_in.placeholder = "NAME";
	list_scroll.offset = 0;
	load_mounts();
	load_view_pref();

	if (u_getcwd(start, sizeof(start)) != 0 || !start[0])
		s_copy(start, "/", sizeof(start));
	if (load_path(start) != 0)
		load_path("/");

	for (;;) {
		unsigned int action = 0;
		unsigned int now;

		now = u_ticks_ms();
		if (status_until && (int)(now - status_until) >= 0) {
			status_text[0] = '\0';
			status_until = 0;
			status_error = 0;
			ngui_invalidate(&ui);
		}
		if (ngui_begin(&ui)) {
			draw(&ui, &action);
			handle_keys(&ui, &action);
			if (ui.frame_motion_only) {
				if (ui.hot_painted_valid)
					ngui_damage_rect(&ui, ui.hot_painted);
				if (ui.hot_region_valid)
					ngui_damage_rect(&ui, ui.hot_region);
				if (tip_prev_valid)
					ngui_damage_rect(&ui, tip_prev_rect);
				if (tip_shown_valid)
					ngui_damage_rect(&ui,
							 tip_shown_rect);
			}
			tip_prev_rect = tip_shown_rect;
			tip_prev_valid = tip_shown_valid;
			ngui_end(&ui);
		} else {
			ngui_end_ex(&ui, 0);
		}
		if (name_dlg.open) {
			if (ngui_dialog_begin(&name_dlg))
				draw_name_dialog(&action);
			ngui_dialog_end(&name_dlg);
		}
		if (confirm_dlg.open) {
			int res = ngui_dialog_message(&confirm_dlg,
						      &confirm_msg);

			if (res == 1)
				action |= ACT_DEL_OK;
			else if (res != NGUI_DIALOG_NONE)
				action |= ACT_DEL_CANCEL;
		}
		if (action)
			do_action(action);
		if (action & ACT_CLOSE)
			quit = 1;
		if (quit)
			break;
		u_sleep_ms(10);
	}
	u_win_close();
	u_exit(0);
}
