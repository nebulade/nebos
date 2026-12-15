/* scan: command-line flatbed scanner frontend.
 *
 *   scan info
 *   scan [-r dpi] [-m color|gray|lineart] [out.jpg]
 *   scan --debug [-r dpi] ... out.jpg
 *
 * Uses libscan (HP LEDM backend first); the scanner protocol and USB
 * transport stay in the library. */

#include <stdlib.h>
#include <string.h>

#include "ucmd_lib.h"
#include "scan.h"

#define SCAN_CHUNK 2048
#define SCAN_SAVE_CHUNK 16384u
#define SCAN_IMG_MAX (64u * 1024u * 1024u)

/* Buffer the whole scan in RAM first: writing 2 KB chunks straight to FAT
 * rewrites the directory entry and FAT metadata for every chunk, turning a
 * scan into a continuous stream of disk writes that stalls the rest of the
 * system.  The final file is written in 16 KB pieces with a yield between
 * them so audio and the UI keep getting the kernel lock. */
static unsigned char *image_buf;
static unsigned int image_len, image_cap;

static int image_append(const unsigned char *p, unsigned int n)
{
	if (n > SCAN_IMG_MAX - image_len)
		return -1;
	if (image_len + n > image_cap) {
		unsigned int cap = image_cap ? image_cap : 262144u;
		unsigned char *nb;

		while (cap < image_len + n) {
			if (cap >= SCAN_IMG_MAX / 2u) {
				cap = SCAN_IMG_MAX;
				break;
			}
			cap *= 2u;
		}
		nb = (unsigned char *)realloc(image_buf, cap);
		if (!nb)
			return -1;
		image_buf = nb;
		image_cap = cap;
	}
	memcpy(image_buf + image_len, p, n);
	image_len += n;
	return 0;
}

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

static void s_append(char *d, const char *s, unsigned int cap)
{
	unsigned int n = s_len(d), i = 0;

	while (s && s[i] && n + 1 < cap)
		d[n++] = s[i++];
	d[n] = '\0';
}

static void s_append_uint(char *d, unsigned int v, unsigned int cap)
{
	char tmp[12];
	unsigned int n = 0, l = s_len(d);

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

static int parse_uint(const char *s, unsigned int *out)
{
	unsigned int v = 0;
	int any = 0;

	while (*s >= '0' && *s <= '9') {
		v = v * 10 + (unsigned int)(*s - '0');
		any = 1;
		s++;
	}
	if (!any || *s)
		return -1;
	*out = v;
	return 0;
}

static int pick_resolution(const struct scan_caps *c, unsigned int want)
{
	for (int i = 0; i < c->n_resolutions; i++)
		if (c->resolutions[i] == want)
			return 1;
	return 0;
}

static unsigned int default_resolution(const struct scan_caps *c)
{
	for (int i = 0; i < c->n_resolutions; i++)
		if (c->resolutions[i] == 300)
			return 300;
	for (int i = 0; i < c->n_resolutions; i++)
		if (c->resolutions[i] >= 150)
			return c->resolutions[i];
	return c->n_resolutions ? c->resolutions[0] : 300;
}

static void print_caps(const struct scan_device *d, const struct scan_caps *c)
{
	u_puts(d->name);
	u_puts("\n");
	u_puts("  model: ");
	u_puts(c->model[0] ? c->model : "unknown");
	u_puts("\n  source: ");
	u_puts(c->flatbed ? "flatbed" : "none");
	if (c->adf)
		u_puts(", ADF");
	u_puts("\n  modes: ");
	{
		int first = 1;

		if (c->color) {
			u_puts("color");
			first = 0;
		}
		if (c->gray) {
			if (!first)
				u_puts(", ");
			u_puts("gray");
			first = 0;
		}
		if (c->lineart) {
			if (!first)
				u_puts(", ");
			u_puts("lineart");
		}
	}
	u_puts("\n  resolutions:");
	for (int i = 0; i < c->n_resolutions; i++) {
		u_putc(' ');
		u_putdec(c->resolutions[i]);
	}
	u_puts("\n  flatbed area: ");
	u_putdec(c->min_w);
	u_puts("x");
	u_putdec(c->min_h);
	u_puts(" .. ");
	u_putdec(c->max_w);
	u_puts("x");
	u_putdec(c->max_h);
	u_puts(" (1/300 inch)\n");
}

static int cmd_info(void)
{
	struct scan_device devs[8];
	int n = scan_discover(devs, 8);

	if (n <= 0) {
		u_puts("scan: no supported scanner found\n");
		return 1;
	}
	for (int i = 0; i < n; i++) {
		struct scan_session *s = 0;
		struct scan_caps caps;

		if (scan_open(&devs[i], &s) != 0) {
			u_puts(devs[i].name);
			u_puts(": ");
			u_puts(scan_open_error());
			u_puts("\n");
			continue;
		}
		if (scan_get_caps(s, &caps) == 0)
			print_caps(&devs[i], &caps);
		scan_close(s);
	}
	return 0;
}

static int default_path(char *out, unsigned int cap)
{
	const char *dir = "/share";

	{
		struct sys_stat st;

		if (u_stat("/data", &st) == 0 && st.is_dir)
			dir = "/data";
	}
	for (unsigned int i = 1; i < 1000; i++) {
		char p[64];
		struct sys_stat st;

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

static void print_bytes(unsigned int n)
{
	if (n >= 1024 * 1024) {
		u_putdec(n / (1024 * 1024));
		u_puts(".");
		u_putdec((n / (1024 * 1024 / 10)) % 10);
		u_puts(" MB");
	} else {
		u_putdec((n + 1023) / 1024);
		u_puts(" KB");
	}
}

static int parse_args(const char *arg, int *info, int *debug,
		      unsigned int *dpi, int *mode, int *have_mode,
		      char *out, unsigned int out_cap)
{
	char buf[256];
	unsigned int n = 0;
	const char *p = arg;

	while (*p && n + 1 < sizeof(buf)) {
		buf[n++] = *p++;
	}
	buf[n] = '\0';
	p = buf;
	*info = 0;
	*debug = 0;
	*dpi = 0;
	*mode = SCAN_MODE_COLOR;
	*have_mode = 0;
	out[0] = '\0';

	while (*p) {
		char tok[64];
		unsigned int tn = 0;

		while (*p == ' ' || *p == '\t')
			p++;
		if (!*p)
			break;
		while (*p && *p != ' ' && *p != '\t' && tn + 1 < sizeof(tok))
			tok[tn++] = *p++;
		tok[tn] = '\0';
		if (!strcmp(tok, "info")) {
			*info = 1;
		} else if (!strcmp(tok, "--debug")) {
			*debug = 1;
		} else if (!strcmp(tok, "-r") || !strcmp(tok, "--resolution")) {
			while (*p == ' ' || *p == '\t')
				p++;
			tn = 0;
			while (*p && *p != ' ' && *p != '\t' &&
			       tn + 1 < sizeof(tok))
				tok[tn++] = *p++;
			tok[tn] = '\0';
			if (parse_uint(tok, dpi) != 0) {
				u_puts("scan: invalid resolution\n");
				return -1;
			}
		} else if (!strcmp(tok, "-m") || !strcmp(tok, "--mode")) {
			while (*p == ' ' || *p == '\t')
				p++;
			tn = 0;
			while (*p && *p != ' ' && *p != '\t' &&
			       tn + 1 < sizeof(tok))
				tok[tn++] = *p++;
			tok[tn] = '\0';
			if (!strcmp(tok, "color") || !strcmp(tok, "colour"))
				*mode = SCAN_MODE_COLOR;
			else if (!strcmp(tok, "gray") || !strcmp(tok, "grey"))
				*mode = SCAN_MODE_GRAY;
			else if (!strcmp(tok, "lineart"))
				*mode = SCAN_MODE_LINEART;
			else {
				u_puts("scan: mode must be color, gray or lineart\n");
				return -1;
			}
			*have_mode = 1;
		} else if (!strcmp(tok, "-h") || !strcmp(tok, "--help")) {
			u_puts("usage: scan info\n"
			       "       scan [-r dpi] [-m color|gray|lineart] [-o path] [path]\n");
			return 1;
		} else if (!strcmp(tok, "-o") || !strcmp(tok, "--output")) {
			while (*p == ' ' || *p == '\t')
				p++;
			tn = 0;
			while (*p && *p != ' ' && *p != '\t' &&
			       tn + 1 < out_cap)
				out[tn++] = *p++;
			out[tn] = '\0';
		} else if (tok[0] == '-') {
			u_puts("scan: unknown option ");
			u_puts(tok);
			u_puts("\n");
			return -1;
		} else if (!out[0]) {
			s_copy(out, tok, out_cap);
		} else {
			u_puts("scan: unexpected argument ");
			u_puts(tok);
			u_puts("\n");
			return -1;
		}
	}
	return 0;
}

void _start(const char *arg)
{
	char out[256];
	char tmp[260];
	struct scan_device devs[8];
	struct scan_session *s = 0;
	struct scan_caps caps;
	struct scan_settings set;
	int info = 0, debug = 0, have_mode = 0;
	int n, r;
	unsigned int dpi = 0;
	int mode = SCAN_MODE_COLOR;
	int fd = -1;
	unsigned int bytes = 0;
	unsigned int last_report = 0;

	r = parse_args(arg ? arg : "", &info, &debug, &dpi, &mode,
		       &have_mode, out, sizeof(out));
	if (r != 0)
		u_exit(r < 0 ? 1 : 0);
	if (debug)
		scan_set_debug(1);
	if (info)
		u_exit(cmd_info());

	n = scan_discover(devs, 8);
	if (n <= 0) {
		u_puts("scan: no supported scanner found\n");
		u_exit(1);
	}
	if (scan_open(&devs[0], &s) != 0) {
		u_puts("scan: cannot open ");
		u_puts(devs[0].name);
		u_puts(": ");
		u_puts(scan_open_error());
		u_puts("\n");
		u_exit(1);
	}
	if (scan_get_caps(s, &caps) != 0) {
		u_puts("scan: cannot read scanner capabilities\n");
		scan_close(s);
		u_exit(1);
	}
	if (!caps.flatbed) {
		u_puts("scan: scanner has no flatbed\n");
		scan_close(s);
		u_exit(1);
	}
	for (unsigned int i = 0; i < sizeof(set); i++)
		((unsigned char *)&set)[i] = 0;
	set.resolution = dpi ? dpi : default_resolution(&caps);
	if (!pick_resolution(&caps, set.resolution)) {
		u_puts("scan: unsupported resolution ");
		u_putdec(set.resolution);
		u_puts("\n");
		scan_close(s);
		u_exit(1);
	}
	if (!have_mode) {
		mode = caps.color ? SCAN_MODE_COLOR :
		       caps.gray ? SCAN_MODE_GRAY : SCAN_MODE_LINEART;
	}
	if ((mode == SCAN_MODE_COLOR && !caps.color) ||
	    (mode == SCAN_MODE_GRAY && !caps.gray) ||
	    (mode == SCAN_MODE_LINEART && !caps.lineart)) {
		u_puts("scan: requested mode is not supported by this scanner\n");
		scan_close(s);
		u_exit(1);
	}
	set.mode = mode;
	set.source = SCAN_SOURCE_PLATEN;
	set.brightness = 1000;
	set.contrast = 1000;
	if (!out[0] && default_path(out, sizeof(out)) != 0) {
		u_puts("scan: cannot choose an output path; pass a file\n");
		scan_close(s);
		u_exit(1);
	}
	if (s_len(out) + 6 > sizeof(tmp)) {
		u_puts("scan: output path is too long\n");
		scan_close(s);
		u_exit(1);
	}
	s_copy(tmp, out, sizeof(tmp));
	s_append(tmp, ".part", sizeof(tmp));
	u_puts("scan: ");
	u_puts(devs[0].name);
	u_puts(" -> ");
	u_puts(out);
	u_puts(" (");
	u_putdec(set.resolution);
	u_puts(" dpi, ");
	u_puts(mode == SCAN_MODE_COLOR ? "color" :
	       mode == SCAN_MODE_GRAY ? "gray" : "lineart");
	u_puts(")\n");
	if (scan_start(s, &set) != 0) {
		u_puts("scan: ");
		u_puts(scan_error(s));
		u_puts("\n");
		scan_close(s);
		u_exit(1);
	}
	u_puts("scan: preparing scanner...\n");
	{
		struct scan_progress prog;
		int ready;

		for (;;) {
			for (unsigned int i = 0; i < sizeof(prog); i++)
				((unsigned char *)&prog)[i] = 0;
			ready = scan_poll(s, &prog);
			if (ready < 0) {
				u_puts("scan: ");
				u_puts(scan_error(s));
				u_puts("\n");
				scan_cancel(s);
				scan_close(s);
				u_exit(1);
			}
			if (ready == 1)
				break;
			u_sleep_ms(150);
		}
	}
	u_puts("scan: receiving image...\n");
	last_report = u_ticks_ms();
	for (;;) {
		unsigned char buf[SCAN_CHUNK];
		struct scan_progress prog;
		unsigned int got = 0;
		int rd = scan_read(s, buf, sizeof(buf), &got, &prog);

		if (rd < 0) {
			u_puts("scan: ");
			u_puts(scan_error(s));
			u_puts("\n");
			free(image_buf);
			scan_cancel(s);
			scan_close(s);
			u_exit(1);
		}
		if (rd == 0)
			break;
		if (got) {
			if (image_append(buf, got) != 0) {
				u_puts("scan: image too large (64 MB limit) or out of memory\n");
				free(image_buf);
				scan_cancel(s);
				scan_close(s);
				u_exit(1);
			}
			bytes += got;
			if (u_ticks_ms() - last_report >= 1000u) {
				last_report = u_ticks_ms();
				u_puts("scan: received ");
				print_bytes(bytes);
				u_puts("\n");
			}
		}
	}
	u_puts("scan: saving image...\n");
	fd = u_open(tmp, SYS_O_WRONLY | SYS_O_CREAT | SYS_O_TRUNC);
	if (fd < 0) {
		u_puts("scan: cannot create output file\n");
		free(image_buf);
		scan_close(s);
		u_exit(1);
	}
	{
		unsigned int off = 0;

		while (off < image_len) {
			unsigned int n = image_len - off;

			if (n > SCAN_SAVE_CHUNK)
				n = SCAN_SAVE_CHUNK;
			if (u_write_all(fd, image_buf + off, n) < 0) {
				u_puts("scan: write failed\n");
				u_close(fd);
				u_unlink(tmp);
				free(image_buf);
				scan_close(s);
				u_exit(1);
			}
			off += n;
			if (off < image_len)
				u_sleep_ms(1);
		}
	}
	free(image_buf);
	image_buf = 0;
	if (u_close(fd) < 0) {
		u_puts("scan: close failed\n");
		u_unlink(tmp);
		scan_close(s);
		u_exit(1);
	}
	if (u_rename(tmp, out) != 0) {
		u_puts("scan: cannot save output file\n");
		u_unlink(tmp);
		scan_close(s);
		u_exit(1);
	}
	u_puts("scan: saved ");
	u_puts(out);
	u_puts(" (");
	print_bytes(bytes);
	u_puts(")\n");
	scan_close(s);
	u_exit(0);
}
