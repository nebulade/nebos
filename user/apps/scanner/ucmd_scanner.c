/* scanner: ngui flatbed scanner app.
 *
 * Uses libscan (same backend as the `scan` CLI) and pumps the scan job from
 * the main loop so progress, redraws and Cancel stay responsive.  Completed
 * scans are decoded with the shared image library and shown in the preview
 * pane; Open launches the image viewer on the saved file. */

#include <stdlib.h>
#include <string.h>

#include "ucmd_lib.h"
#include "ngui.h"
#include "img.h"
#include "scan.h"

#define SCANNER_W 640
#define SCANNER_H 480
#define SCAN_CHUNK 2048
#define SCAN_SAVE_CHUNK 8192u
#define SCAN_IMG_MAX (64u * 1024u * 1024u)
#define PREVIEW_FILE_CAP (16u * 1024u * 1024u)
#define PREVIEW_ARENA_CAP (32u * 1024u * 1024u)

#define HEADER_H 86
#define STATUS_H 26

#define ID_SCAN     101
#define ID_CANCEL   102
#define ID_REFRESH  103
#define ID_OPEN     104
#define ID_RES      110
#define ID_MODE     111

static struct ngui ui;
static struct scan_session *sess;
static struct scan_caps caps;
static struct scan_device devs[8];
static int ndev;
static char dev_name[SCAN_NAME_MAX + 8];

static char res_items[SCAN_MAX_RESOLUTIONS][16];
static const char *res_list[SCAN_MAX_RESOLUTIONS];
static int n_res;
static int res_sel;
static char mode_items[3][12];
static const char *mode_list[3];
static int mode_map[3];
static int n_modes;
static int mode_sel;
static struct ngui_dropdown res_dd, mode_dd;

static int scanning;
static int scan_state;       /* 1 waiting for ready, 2 receiving */
static int saving;
static int scan_fd = -1;
static unsigned char *scan_buf;
static unsigned int scan_len, scan_cap, save_off;
static char tmp_path[300], out_path[260], saved_path[260];
static unsigned int bytes_received;
static int scan_total = -1;
static int progress_val;
static unsigned int last_progress_draw;

static char status[128];
static int status_err;

static unsigned char *prev_file;
static unsigned char *prev_arena;
static struct img_mem prev_mem;
static struct img_image prev_img;
static int have_preview;
/* The source JPEG is decoded at up to 1280 px, still far larger than the
 * preview pane.  Scale it to the pane once into this RGB565 cache; every
 * redraw (a hover frame, a button press) then only copies the small bitmap
 * instead of box-filtering millions of source pixels on the Pentium 1/C3. */
static unsigned short *prev_small;
static unsigned int prev_small_w, prev_small_h;
static unsigned int prev_small_area_w, prev_small_area_h;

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

static void s_append(char *d, const char *s, unsigned int cap)
{
	unsigned int n = (unsigned int)strlen(d), i = 0;

	while (s && s[i] && n + 1 < cap)
		d[n++] = s[i++];
	d[n] = '\0';
}

static void s_append_uint(char *d, unsigned int v, unsigned int cap)
{
	char tmp[12];
	unsigned int n = 0, l = (unsigned int)strlen(d);

	if (!v) {
		tmp[n++] = '0';
	} else {
		while (v) {
			tmp[n++] = (char)('0' + v % 10);
			v /= 10;
		}
	}
	while (n && l + 1 < cap)
		d[l++] = tmp[--n];
	d[l] = '\0';
}

static void set_status(const char *msg, int err)
{
	s_copy(status, msg, sizeof(status));
	status_err = err;
	ngui_invalidate(&ui);
}

static void clear_scan_buffer(void)
{
	if (scan_buf) {
		free(scan_buf);
		scan_buf = 0;
	}
	scan_len = scan_cap = 0;
}

static int scan_buf_append(const unsigned char *p, unsigned int n)
{
	if (n > SCAN_IMG_MAX - scan_len)
		return -1;
	if (scan_len + n > scan_cap) {
		unsigned int cap = scan_cap ? scan_cap : 262144u;
		unsigned char *nb;

		while (cap < scan_len + n) {
			if (cap >= SCAN_IMG_MAX / 2u) {
				cap = SCAN_IMG_MAX;
				break;
			}
			cap *= 2u;
		}
		nb = (unsigned char *)realloc(scan_buf, cap);
		if (!nb)
			return -1;
		scan_buf = nb;
		scan_cap = cap;
	}
	memcpy(scan_buf + scan_len, p, n);
	scan_len += n;
	return 0;
}

static void clear_preview(void)
{
	if (prev_file) {
		free(prev_file);
		prev_file = 0;
	}
	if (prev_arena) {
		free(prev_arena);
		prev_arena = 0;
	}
	if (prev_small) {
		free(prev_small);
		prev_small = 0;
	}
	prev_small_w = prev_small_h = 0;
	prev_small_area_w = prev_small_area_h = 0;
	have_preview = 0;
}

static int build_preview_small(unsigned int area_w, unsigned int area_h)
{
	unsigned int inner_w = area_w > 8 ? area_w - 8 : 1;
	unsigned int inner_h = area_h > 8 ? area_h - 8 : 1;
	unsigned int scale, dw, dh;
	unsigned short *buf;
	struct img_blit b;

	if (!have_preview || !prev_img.px)
		return -1;
	if (prev_small && prev_small_area_w == area_w &&
	    prev_small_area_h == area_h)
		return 0;
	scale = img_fit_scale(prev_img.w, prev_img.h, inner_w, inner_h);
	if (scale > 65536)
		scale = 65536;
	if (!scale)
		scale = 256;
	dw = (unsigned int)(((unsigned long long)prev_img.w * scale) >> 16);
	dh = (unsigned int)(((unsigned long long)prev_img.h * scale) >> 16);
	if (!dw)
		dw = 1;
	if (!dh)
		dh = 1;
	if (dw > inner_w) {
		dh = dh * inner_w / dw;
		dw = inner_w;
	}
	if (dh > inner_h) {
		dw = dw * inner_h / dh;
		dh = inner_h;
	}
	if (!dw || !dh) {
		dw = dh = 1;
	}
	buf = (unsigned short *)malloc(dw * dh * 2u);
	if (!buf)
		return -1;
	memset(&b, 0, sizeof(b));
	b.dst = buf;
	b.dst_w = (int)dw;
	b.dst_h = (int)dh;
	b.clip_w = (int)dw;
	b.clip_h = (int)dh;
	b.scale = scale;
	b.bg = NGUI_RGB(46, 48, 54);
	b.bg2 = NGUI_RGB(58, 60, 67);
	/* Nearest-neighbour is plenty for a thumbnail and avoids the box
	 * filter's per-source-pixel pass, which took seconds on the C3 every
	 * time a resize invalidated this cache. */
	b.flags = (prev_img.alpha ? IMG_BLIT_CHECKER : 0) | IMG_BLIT_FAST;
	img_draw(&prev_img, &b);
	if (prev_small)
		free(prev_small);
	prev_small = buf;
	prev_small_w = dw;
	prev_small_h = dh;
	prev_small_area_w = area_w;
	prev_small_area_h = area_h;
	return 0;
}

static int default_path(char *out, unsigned int cap)
{
	const char *dir = "/share";
	struct sys_stat st;

	if (u_stat("/data", &st) == 0 && st.is_dir)
		dir = "/data";
	for (unsigned int i = 1; i < 1000; i++) {
		char p[64];

		s_copy(p, dir, sizeof(p));
		s_append(p, "/SCAN_", sizeof(p));
		s_append_uint(p, i, sizeof(p));
		s_append(p, ".JPG", sizeof(p));
		if (u_stat(p, &st) != 0) {
			s_copy(out, p, cap);
			return 0;
		}
	}
	return -1;
}

static void build_lists(void)
{
	n_res = 0;
	for (int i = 0; i < caps.n_resolutions; i++) {
		char b[16];

		b[0] = '\0';
		s_append_uint(b, caps.resolutions[i], sizeof(b));
		s_append(b, " dpi", sizeof(b));
		s_copy(res_items[n_res], b, sizeof(res_items[n_res]));
		res_list[n_res] = res_items[n_res];
		n_res++;
	}
	res_sel = 0;
	for (int i = 0; i < n_res; i++)
		if (caps.resolutions[i] == 300)
			res_sel = i;
	n_modes = 0;
	if (caps.color) {
		s_copy(mode_items[n_modes], "Color", sizeof(mode_items[n_modes]));
		mode_list[n_modes] = mode_items[n_modes];
		mode_map[n_modes++] = SCAN_MODE_COLOR;
	}
	if (caps.gray) {
		s_copy(mode_items[n_modes], "Grayscale", sizeof(mode_items[n_modes]));
		mode_list[n_modes] = mode_items[n_modes];
		mode_map[n_modes++] = SCAN_MODE_GRAY;
	}
	if (caps.lineart) {
		s_copy(mode_items[n_modes], "Lineart", sizeof(mode_items[n_modes]));
		mode_list[n_modes] = mode_items[n_modes];
		mode_map[n_modes++] = SCAN_MODE_LINEART;
	}
	mode_sel = 0;
}

static void open_scanner(void)
{
	if (sess) {
		scan_close(sess);
		sess = 0;
	}
	ndev = scan_discover(devs, 8);
	if (ndev <= 0) {
		dev_name[0] = '\0';
		n_res = n_modes = 0;
		set_status("No supported scanner detected", 1);
		return;
	}
	s_copy(dev_name, devs[0].name, sizeof(dev_name));
	if (scan_open(&devs[0], &sess) != 0) {
		sess = 0;
		set_status("Cannot open scanner", 1);
		return;
	}
	if (scan_get_caps(sess, &caps) != 0 || !caps.flatbed) {
		scan_close(sess);
		sess = 0;
		set_status("Scanner has no usable flatbed", 1);
		return;
	}
	build_lists();
	set_status("Ready", 0);
}

static void fail_scan(const char *msg)
{
	if (scan_fd >= 0) {
		u_close(scan_fd);
		scan_fd = -1;
	}
	if (tmp_path[0]) {
		u_unlink(tmp_path);
		tmp_path[0] = '\0';
	}
	if (sess)
		(void)scan_cancel(sess);
	clear_scan_buffer();
	scanning = 0;
	saving = 0;
	scan_state = 0;
	set_status(msg, 1);
}

static int load_preview(const char *path)
{
	struct img_info info;
	struct img_options opt;
	unsigned int est, size;
	int r;

	clear_preview();
	{
		struct sys_stat st;

		if (u_stat(path, &st) != 0 || st.is_dir || !st.size ||
		    st.size > PREVIEW_FILE_CAP)
			return -1;
		size = st.size;
	}
	prev_file = (unsigned char *)malloc(size);
	if (!prev_file)
		return -1;
	r = u_read_file(path, prev_file, size);
	if (r < 0 || (unsigned int)r != size)
		goto bad;
	r = img_sniff(prev_file, size, &info);
	if (r != 0)
		goto bad;
	est = img_estimate(&info);
	(void)est;
	prev_arena = (unsigned char *)malloc(PREVIEW_ARENA_CAP);
	if (!prev_arena)
		goto bad;
	img_mem_init(&prev_mem, prev_arena, PREVIEW_ARENA_CAP);
	opt.max_pixels = 0;
	/* Prefer a 1/4 IDCT (the decoder needs both bounds below w/4 and h/4
	 * to pick it); 420 px still yields up to ~640x880 for a 300 dpi page,
	 * plenty for the pane even when resized. */
	opt.max_w = 420;
	opt.max_h = 420;
	r = img_decode(prev_file, size, &opt, &prev_mem, &prev_img);
	if (r != 0)
		goto bad;
	have_preview = 1;
	return 0;
bad:
	clear_preview();
	return -1;
}

static void finish_scan(void)
{
	scanning = 0;
	scan_state = 0;
	scan_fd = u_open(tmp_path, SYS_O_WRONLY | SYS_O_CREAT | SYS_O_TRUNC);
	if (scan_fd < 0) {
		u_unlink(tmp_path);
		tmp_path[0] = '\0';
		clear_scan_buffer();
		set_status("Cannot create output file", 1);
		return;
	}
	saving = 1;
	save_off = 0;
	progress_val = 96;
	last_progress_draw = u_ticks_ms();
	set_status("Saving image...", 0);
}

static void save_step(void)
{
	char msg[160];

	if (!saving)
		return;
	if (save_off >= scan_len) {
		if (u_close(scan_fd) < 0) {
			scan_fd = -1;
			u_unlink(tmp_path);
			tmp_path[0] = '\0';
			clear_scan_buffer();
			saving = 0;
			set_status("Cannot finish writing the scan", 1);
			return;
		}
		scan_fd = -1;
		if (u_rename(tmp_path, out_path) != 0) {
			u_unlink(tmp_path);
			tmp_path[0] = '\0';
			clear_scan_buffer();
			saving = 0;
			set_status("Cannot save the scan file", 1);
			return;
		}
		s_copy(saved_path, out_path, sizeof(saved_path));
		tmp_path[0] = '\0';
		clear_scan_buffer();
		saving = 0;
		progress_val = 100;
		(void)load_preview(out_path);
		s_copy(msg, "Saved ", sizeof(msg));
		s_append(msg, out_path, sizeof(msg));
		if (!have_preview)
			s_append(msg, " (preview unavailable)", sizeof(msg));
		set_status(msg, 0);
		return;
	}
	{
		unsigned int n = scan_len - save_off;

		if (n > SCAN_SAVE_CHUNK)
			n = SCAN_SAVE_CHUNK;
		if (u_write_all(scan_fd, scan_buf + save_off, n) < 0) {
			u_close(scan_fd);
			scan_fd = -1;
			u_unlink(tmp_path);
			tmp_path[0] = '\0';
			clear_scan_buffer();
			saving = 0;
			set_status("Write failed", 1);
			return;
		}
		save_off += n;
		if (scan_len)
			progress_val = 96 + (int)((unsigned long long)save_off *
						  3u / scan_len);
		if (progress_val > 99)
			progress_val = 99;
		if (u_ticks_ms() - last_progress_draw >= 200u) {
			last_progress_draw = u_ticks_ms();
			set_status("Saving image...", 0);
		}
	}
}

static void start_scan(void)
{
	struct scan_settings set;

	if (!sess || scanning || saving || !n_res || !n_modes)
		return;
	for (unsigned int i = 0; i < sizeof(set); i++)
		((unsigned char *)&set)[i] = 0;
	set.resolution = caps.resolutions[res_sel];
	set.mode = mode_map[mode_sel];
	set.source = SCAN_SOURCE_PLATEN;
	set.brightness = 1000;
	set.contrast = 1000;
	if (default_path(out_path, sizeof(out_path)) != 0) {
		set_status("No free filename for the scan", 1);
		return;
	}
	if (strlen(out_path) + 6 > sizeof(tmp_path)) {
		set_status("Output path is too long", 1);
		return;
	}
	s_copy(tmp_path, out_path, sizeof(tmp_path));
	s_append(tmp_path, ".part", sizeof(tmp_path));
	clear_scan_buffer();
	if (scan_start(sess, &set) != 0) {
		tmp_path[0] = '\0';
		set_status(scan_error(sess), 1);
		return;
	}
	scanning = 1;
	scan_state = 1;
	bytes_received = 0;
	scan_total = -1;
	progress_val = 20;
	last_progress_draw = u_ticks_ms();
	set_status("Preparing scanner...", 0);
}

static void cancel_scan(void)
{
	if (!scanning && !saving)
		return;
	if (scanning && sess)
		(void)scan_cancel(sess);
	if (scan_fd >= 0) {
		u_close(scan_fd);
		scan_fd = -1;
	}
	if (tmp_path[0]) {
		u_unlink(tmp_path);
		tmp_path[0] = '\0';
	}
	clear_scan_buffer();
	scanning = 0;
	saving = 0;
	scan_state = 0;
	progress_val = 0;
	set_status("Canceled", 0);
}

static void scan_step(void)
{
	if (!scanning)
		return;
	if (scan_state == 1) {
		struct scan_progress prog;
		int r;

		for (unsigned int i = 0; i < sizeof(prog); i++)
			((unsigned char *)&prog)[i] = 0;
		r = scan_poll(sess, &prog);
		if (r < 0) {
			fail_scan(scan_error(sess));
			return;
		}
		if (r == 1) {
			scan_state = 2;
			progress_val = 45;
			set_status("Scanning and receiving image...", 0);
		} else if (u_ticks_ms() - last_progress_draw >= 200u) {
			last_progress_draw = u_ticks_ms();
			set_status("Waiting for scanner...", 0);
		}
		return;
	}
	{
		unsigned char buf[SCAN_CHUNK];
		struct scan_progress prog;
		unsigned int got = 0;
		int rd = scan_read(sess, buf, sizeof(buf), &got, &prog);

		if (rd < 0) {
			fail_scan(scan_error(sess));
			return;
		}
		if (rd == 0) {
			finish_scan();
			return;
		}
		if (got) {
			if (scan_buf_append(buf, got) != 0) {
				fail_scan("Image too large (64 MB limit) or out of memory");
				return;
			}
			bytes_received += got;
			scan_total = prog.total;
			if (scan_total > 0) {
				int p = (int)((unsigned long long)bytes_received *
					      80u / (unsigned int)scan_total) + 45;

				if (p > 95)
					p = 95;
				progress_val = p;
			} else {
				progress_val = 60;
			}
		}
		if (u_ticks_ms() - last_progress_draw >= 150u) {
			char msg[96];
			unsigned int n = 0;

			last_progress_draw = u_ticks_ms();
			msg[0] = '\0';
			s_append(msg, "Receiving image: ", sizeof(msg));
			n = (unsigned int)strlen(msg);
			{
				char nb[32];

				nb[0] = '\0';
				if (bytes_received >= 1024u * 1024u) {
					s_append_uint(nb, bytes_received /
						      (1024u * 1024u),
						      sizeof(nb));
					s_append(nb, ".", sizeof(nb));
					s_append_uint(nb,
						(bytes_received / (1024u * 100u)) % 10,
						sizeof(nb));
					s_append(nb, " MB", sizeof(nb));
				} else {
					s_append_uint(nb, (bytes_received + 1023u) / 1024u,
						      sizeof(nb));
					s_append(nb, " KB", sizeof(nb));
				}
				s_append(msg, nb, sizeof(msg));
			}
			(void)n;
			set_status(msg, 0);
		}
	}
}

static void draw_preview(struct ngui *ui, struct ngui_rect area)
{
	ngui_fill_rect(ui, area, NGUI_RGB(16, 17, 21));
	if (!have_preview) {
		const char *msg = scanning ? "Scanning..." :
			saving ? "Saving..." :
			sess ? "Ready to scan" : "No scanner";
		int tw = (int)ngui_text_width_ui(ui, msg);

		ngui_text(ui, area.x + (area.w - tw) / 2,
			  area.y + area.h / 2 - 8, msg, ui->theme.text_dim);
		return;
	}
	{
		struct ngui_rect inner = { area.x + 4, area.y + 4,
					   area.w - 8, area.h - 8 };
		int dx, dy;
		unsigned int row, col;
		unsigned short *dst;
		const unsigned short *src;

		if (inner.w <= 0 || inner.h <= 0)
			return;
		if (build_preview_small((unsigned int)area.w,
					(unsigned int)area.h) != 0)
			return;
		dx = inner.x + ((int)inner.w - (int)prev_small_w) / 2;
		dy = inner.y + ((int)inner.h - (int)prev_small_h) / 2;
		if (dx < inner.x) {
			col = (unsigned int)(inner.x - dx);
			dx = inner.x;
		} else {
			col = 0;
		}
		if (dy < inner.y) {
			row = (unsigned int)(inner.y - dy);
			dy = inner.y;
		} else {
			row = 0;
		}
		for (; row < prev_small_h && dy < inner.y + inner.h;
		     row++, dy++) {
			unsigned int src_col = col;
			unsigned int n = prev_small_w - src_col;
			int x = dx;

			if (x < inner.x) {
				unsigned int skip = (unsigned int)(inner.x - x);

				if (skip >= n)
					continue;
				x = inner.x;
				n -= skip;
				src_col += skip;
			}
			if (x + (int)n > inner.x + inner.w)
				n = (unsigned int)(inner.x + inner.w - x);
			if (!n)
				continue;
			src = prev_small + row * prev_small_w + src_col;
			dst = ui->px + dy * ui->w + x;
			memcpy(dst, src, n * 2u);
		}
	}
}

static void draw(void)
{
	struct ngui_rect all = { 0, 0, ui.w, ui.h };
	struct ngui_rect header = { 0, 0, ui.w, HEADER_H };
	struct ngui_rect statusbar = { 0, ui.h - STATUS_H, ui.w, STATUS_H };
	struct ngui_rect preview = { 0, HEADER_H, ui.w,
				     ui.h - HEADER_H - STATUS_H };
	int y = 30;

	ngui_fill_rect(&ui, all, ui.theme.bg);
	ngui_fill_rect(&ui, header, ui.theme.panel);
	ngui_fill_rect(&ui, (struct ngui_rect){ 0, HEADER_H - 1, ui.w, 1 },
		       ui.theme.border);

	if (dev_name[0])
		ngui_text_ellipsis_utf8(&ui,
			(struct ngui_rect){ 16, 8, ui.w - 32, 18 },
			16, 8, dev_name, ui.theme.text_dim);
	else
		ngui_text(&ui, 16, 8, "No scanner", ui.theme.text_dim);

	if (n_res > 0)
		(void)ngui_dropdown(&ui, ID_RES, &res_dd,
				    (struct ngui_rect){ 16, y, 120, 28 },
				    res_list, n_res, &res_sel);
	else
		(void)ngui_button(&ui, ID_RES, (struct ngui_rect){ 16, y, 120, 28 },
				  "Resolution");
	if (n_modes > 0)
		(void)ngui_dropdown(&ui, ID_MODE, &mode_dd,
				    (struct ngui_rect){ 144, y, 110, 28 },
				    mode_list, n_modes, &mode_sel);
	else
		(void)ngui_button(&ui, ID_MODE, (struct ngui_rect){ 144, y, 110, 28 },
				  "Mode");
	if (ngui_button(&ui, ID_SCAN, (struct ngui_rect){ 264, y, 82, 28 },
			"Scan"))
		start_scan();
	if (ngui_button(&ui, ID_CANCEL, (struct ngui_rect){ 354, y, 84, 28 },
			"Cancel"))
		cancel_scan();
	if (ngui_button(&ui, ID_REFRESH, (struct ngui_rect){ 446, y, 84, 28 },
			"Refresh")) {
		if (!scanning && !saving)
			open_scanner();
	}
	if (ngui_button(&ui, ID_OPEN, (struct ngui_rect){ 538, y, 86, 28 },
			"Open"))
		if (have_preview && saved_path[0]) {
			char cwd[64];

			cwd[0] = '/';
			cwd[1] = '\0';
			(void)u_spawn("/ramfs/bin/view", saved_path, 0, cwd);
		}

	if (scanning || saving)
		ngui_progress_bar(&ui,
			(struct ngui_rect){ 16, 67, ui.w - 32, 8 },
			progress_val, 100);

	draw_preview(&ui, preview);
	ngui_fill_rect(&ui, statusbar, ui.theme.panel);
	ngui_text_ellipsis_utf8(&ui,
		(struct ngui_rect){ statusbar.x + 8,
				   statusbar.y + (statusbar.h - 16) / 2,
				   statusbar.w - 16, 16 },
		statusbar.x + 8, statusbar.y + (statusbar.h - 16) / 2,
		status[0] ? status : "Ready",
		status_err ? ui.theme.error : ui.theme.text_dim);
}

void _start(const char *arg)
{
	struct win_info wi;
	int quit = 0;

	(void)arg;
	if (u_win_create(SCANNER_W, SCANNER_H, "Scan", &wi) != 0) {
		u_puts("scanner: no graphics window\n");
		u_exit(1);
	}
	ngui_init(&ui, (unsigned short *)wi.fb, (int)wi.width, (int)wi.height);
	ngui_font_attach(&ui);
	status[0] = '\0';
	open_scanner();
	ngui_invalidate(&ui);

	for (;;) {
		int want = ngui_begin(&ui);
		int k;

		while ((k = ngui_key(&ui)) != 0) {
			if (k == NGUI_KEY_ESC) {
				quit = 1;
				break;
			}
			if (k == 0x03)
				quit = 1;
		}
		if (quit)
			break;
		if (want)
			draw();
		if (saving)
			save_step();
		else
			scan_step();
		ngui_end_ex(&ui, want);
		u_sleep_ms(10);
	}
	if (scanning || saving)
		cancel_scan();
	if (sess)
		scan_close(sess);
	clear_preview();
	ngui_font_detach(&ui);
	u_win_close();
	u_exit(0);
}
