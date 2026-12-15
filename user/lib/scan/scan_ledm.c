/* HP LEDM scanner backend over the ff/cc/00 USB bulk channel.
 *
 * The protocol is HTTP/XML transported directly over the two bulk endpoints
 * (the same requests HPLIP's bb_ledm sends), with the scanner returning a
 * chunk-framed JPEG stream.  This is free of HP firmware/plugin downloads
 * for the LEDM models (HP ENVY 110 series / 03f0:a711 first target). */

#include <stdlib.h>

#include "scan_internal.h"
#include "scan_http.h"
#include "usbdev.h"
#include "ucmd_lib.h"

#define LEDM_CAPS_CAP     16384
#define LEDM_XML_CAP      4096
#define LEDM_REQ_CAP      2048
#define LEDM_JOB_CAP      2048

struct ledm_session {
	struct scan_session *front;
	int handle;
	struct sys_usb_iface iface;
	struct scan_caps caps;
	struct scan_io io;
	struct scan_http http;
	char job_url[160];
	char binary_url[160];
	int job_started;
	int ready;
	int binary_open;
	int finished;
	int canceled;
	unsigned int wait_start;
	unsigned int last_poll;
	unsigned int bytes;
	int total;
	char err[96];
};

static void set_err(struct ledm_session *l, const char *msg)
{
	unsigned int i = 0;

	while (msg && msg[i] && i + 1 < sizeof(l->err)) {
		l->err[i] = msg[i];
		i++;
	}
	l->err[i] = '\0';
}

static int ledm_match(const struct sys_usb_iface *in)
{
	/* HPLIP maps the LEDM scan channel to interface ff/cc/00. */
	return in && in->cls == 0xff && in->subcls == 0xcc &&
	       in->proto == 0 && in->ep_in && in->ep_out;
}

/* Small string builder for XML and request headers (no stdio dependency). */
struct sbuf {
	char *buf;
	unsigned int cap;
	unsigned int len;
};

static void sb_init(struct sbuf *b, char *buf, unsigned int cap)
{
	b->buf = buf;
	b->cap = cap;
	b->len = 0;
	if (cap)
		buf[0] = '\0';
}

static void sb_str(struct sbuf *b, const char *s)
{
	while (s && *s && b->len + 1 < b->cap)
		b->buf[b->len++] = *s++;
	if (b->cap)
		b->buf[b->len] = '\0';
}

static void sb_uint(struct sbuf *b, unsigned int v)
{
	char tmp[12];
	unsigned int n = 0;

	if (!v) {
		tmp[n++] = '0';
	} else {
		while (v) {
			tmp[n++] = (char)('0' + v % 10);
			v /= 10;
		}
	}
	while (n && b->len + 1 < b->cap)
		b->buf[b->len++] = tmp[--n];
	if (b->cap)
		b->buf[b->len] = '\0';
}

static void ledm_debug_int(const char *tag, int v);

static int io_write(void *ctx, const void *buf, unsigned int len)
{
	struct ledm_session *l = (struct ledm_session *)ctx;
	const unsigned char *p = (const unsigned char *)buf;
	unsigned int done = 0;

	while (done < len) {
		unsigned int n = len - done;
		int r;

		if (n > 2048)
			n = 2048;
		r = usbdev_bulk_out(l->handle, l->iface.ep_out,
				    l->iface.ep_out_mps, p + done, n,
				    (n % (l->iface.ep_out_mps ?
					  l->iface.ep_out_mps : 512)) == 0);
		if (r < 0) {
			ledm_debug_int("bulk out failed", r);
			return -1;
		}
		if (r == 0)
			r = (int)n;   /* older SYS_USB returned 0 on success */
		done += (unsigned int)r;
	}
	return (int)done;
}

static int io_read(void *ctx, void *buf, unsigned int max,
		   unsigned int timeout_ms)
{
	struct ledm_session *l = (struct ledm_session *)ctx;
	unsigned int n = max > 2048 ? 2048 : max;

	return usbdev_bulk_in(l->handle, l->iface.ep_in,
			      l->iface.ep_in_mps, buf, n, timeout_ms);
}

static void ledm_debug(const char *tag, const char *buf, unsigned int len)
{
	if (!scan_debug_enabled())
		return;
	u_puts("[scan] ");
	u_puts(tag);
	u_puts(" (");
	u_putdec(len);
	u_puts("): ");
	for (unsigned int i = 0; i < len && i < 200; i++) {
		unsigned char c = (unsigned char)buf[i];

		if (c == '\r' || c == '\n')
			u_putc(' ');
		else if (c >= 32 && c < 127)
			u_putc((char)c);
		else
			u_putc('.');
	}
	u_putc('\n');
}

static void ledm_debug_int(const char *tag, int v)
{
	if (!scan_debug_enabled())
		return;
	u_puts("[scan] ");
	u_puts(tag);
	u_putc(' ');
	if (v < 0) {
		u_putc('-');
		v = -v;
	}
	u_putdec((unsigned int)v);
	u_putc('\n');
}

static int http_send_all(struct scan_http *h, const char *a, unsigned int an,
			 const char *b, unsigned int bn,
			 const char *c, unsigned int cn)
{
	if (scan_http_send(h, a, an) != 0)
		return -1;
	if (bn && scan_http_send(h, b, bn) != 0)
		return -1;
	if (cn && scan_http_send(h, c, cn) != 0)
		return -1;
	return 0;
}

static int read_body(struct ledm_session *l,
		     const struct scan_http_response *resp,
		     char *buf, unsigned int cap, unsigned int *out_len)
{
	unsigned int total = 0;

	*out_len = 0;
	if (!cap)
		return -1;
	for (;;) {
		unsigned int n = 0;
		unsigned int room = cap - 1 - total;
		int r;

		if (!room)
			return -1;
		r = scan_http_read_body(&l->http, resp, buf + total, room, &n);
		if (r < 0)
			return -1;
		if (r == 0)
			break;
		total += n;
	}
	buf[total] = '\0';
	*out_len = total;
	return 0;
}

static const char GET_CAPS_PRE[] =
	"GET /Scan/ScanCaps HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"User-Agent: hplip\r\n"
	"Accept: text/xml\r\n"
	"Accept-Language: en-us,en\r\n"
	"Accept-Charset:utf-8\r\n"
	"Keep-Alive: 20\r\n"
	"Proxy-Connection: keep-alive\r\n"
	"Cookie: AccessCounter=new\r\n"
	"0\r\n\r\n";
static const char GET_CAPS_XML_PRE[] =
	"GET /Scan/ScanCaps.xml HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"User-Agent: hplip\r\n"
	"Accept: text/xml\r\n"
	"Accept-Language: en-us,en\r\n"
	"Accept-Charset:utf-8\r\n"
	"Keep-Alive: 20\r\n"
	"Proxy-Connection: keep-alive\r\n"
	"Cookie: AccessCounter=new\r\n"
	"0\r\n\r\n";
static const char GET_STATUS_PRE[] =
	"GET /Scan/Status HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"User-Agent: hplip\r\n"
	"Accept: text/xml\r\n"
	"Accept-Language: en-us,en\r\n"
	"Accept-Charset:utf-8\r\n"
	"Keep-Alive: 20\r\n"
	"Proxy-Connection: keep-alive\r\n"
	"Cookie: AccessCounter=new\r\n"
	"0\r\n\r\n";

static int try_caps(struct ledm_session *l, const char *req,
		    unsigned int req_len, struct scan_caps *caps)
{
	struct scan_http_response resp;
	char *buf;
	unsigned int n;

	buf = (char *)malloc(LEDM_CAPS_CAP);
	if (!buf) {
		set_err(l, "out of memory for capabilities");
		return -1;
	}
	ledm_debug("GET caps", req, req_len);
	scan_http_reset(&l->http);
	l->http.timeout_ms = 10000;
	if (scan_http_send(&l->http, req, req_len) != 0) {
		set_err(l, "cannot send scanner capabilities request");
		free(buf);
		return -1;
	}
	if (scan_http_read_header(&l->http, &resp) != 0) {
		set_err(l, "no HTTP response from scanner");
		free(buf);
		return -1;
	}
	ledm_debug_int("caps HTTP status", resp.status);
	ledm_debug_int("caps HTTP length", resp.content_length);
	if (resp.status < 200 || resp.status >= 300) {
		set_err(l, "scanner capabilities HTTP error");
		free(buf);
		return -1;
	}
	if (read_body(l, &resp, buf, LEDM_CAPS_CAP, &n) != 0) {
		set_err(l, "cannot read scanner capabilities body");
		free(buf);
		return -1;
	}
	ledm_debug("caps", buf, n);
	if (scan_parse_caps(buf, n, caps) != 0) {
		set_err(l, "cannot parse scanner capabilities");
		free(buf);
		return -1;
	}
	free(buf);
	return 0;
}

static int ledm_fetch_caps(struct ledm_session *l)
{
	if (try_caps(l, GET_CAPS_PRE, sizeof(GET_CAPS_PRE) - 1,
		     &l->caps) == 0)
		return 0;
	if (try_caps(l, GET_CAPS_XML_PRE, sizeof(GET_CAPS_XML_PRE) - 1,
		     &l->caps) == 0)
		return 0;
	if (!l->err[0])
		set_err(l, "cannot read scanner capabilities");
	return -1;
}

static int ledm_check_idle(struct ledm_session *l)
{
	struct scan_http_response resp;
	char buf[1024];
	unsigned int n;
	int st;

	scan_http_reset(&l->http);
	l->http.timeout_ms = 10000;
	if (scan_http_send(&l->http, GET_STATUS_PRE,
			   sizeof(GET_STATUS_PRE) - 1) != 0 ||
	    scan_http_read_header(&l->http, &resp) != 0 ||
	    resp.status < 200 || resp.status >= 300)
		goto bad;
	if (read_body(l, &resp, buf, sizeof(buf), &n) != 0)
		goto bad;
	ledm_debug("status", buf, n);
	st = scan_parse_status(buf, n);
	if (st == 0)
		return 0;
	if (st == 1) {
		set_err(l, "scanner is busy with another scan job");
		return -1;
	}
bad:
	set_err(l, "cannot read scanner status");
	return -1;
}

static int ledm_http_post_job(struct ledm_session *l,
			      const struct scan_settings *st,
			      const struct scan_caps *c)
{
	char xml[LEDM_XML_CAP];
	char hdr[LEDM_REQ_CAP];
	struct sbuf b;
	struct scan_http_response resp;
	const char *cs;
	unsigned int x = st->x, y = st->y, w = st->width, h = st->height;
	unsigned int xml_len;

	if (!w)
		w = c->max_w;
	if (!h)
		h = c->max_h;
	cs = (st->mode == SCAN_MODE_COLOR) ? "Color" : "Gray";

	sb_init(&b, xml, sizeof(xml));
	sb_str(&b, "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
		   "<ScanSettings xmlns=\"http://www.hp.com/schemas/imaging/con/cnx/scan/2008/08/19\">"
		   "<XResolution>");
	sb_uint(&b, st->resolution);
	sb_str(&b, "</XResolution><YResolution>");
	sb_uint(&b, st->resolution);
	sb_str(&b, "</YResolution><XStart>");
	sb_uint(&b, x);
	sb_str(&b, "</XStart><Width>");
	sb_uint(&b, w);
	sb_str(&b, "</Width><YStart>");
	sb_uint(&b, y);
	sb_str(&b, "</YStart><Height>");
	sb_uint(&b, h);
	sb_str(&b, "</Height><Format>Jpeg</Format><CompressionQFactor>15</CompressionQFactor><ColorSpace>");
	sb_str(&b, cs);
	sb_str(&b, "</ColorSpace><BitDepth>8</BitDepth><InputSource>Platen</InputSource><InputSourceType>Platen</InputSourceType><GrayRendering>NTSC</GrayRendering><ToneMap><Gamma>0</Gamma><Brightness>");
	sb_uint(&b, (unsigned int)(st->brightness < 0 ? 0 : st->brightness));
	sb_str(&b, "</Brightness><Contrast>");
	sb_uint(&b, (unsigned int)(st->contrast < 0 ? 0 : st->contrast));
	sb_str(&b, "</Contrast><Highlite>0</Highlite><Shadow>0</Shadow></ToneMap><ContentType>Photo</ContentType></ScanSettings>");
	xml_len = b.len;
	if (b.len + 1 >= sizeof(xml)) {
		set_err(l, "scan settings XML too long");
		return -1;
	}

	sb_init(&b, hdr, sizeof(hdr));
	sb_str(&b, "POST /Scan/Jobs HTTP/1.1\r\nHost: localhost\r\nUser-Agent: hplip\r\nAccept: text/plain, */*\r\nAccept-Language: en-us,en\r\nAccept-Charset: ISO-8859-1,utf-8\r\nKeep-Alive: 1000\r\nProxy-Connection: keep-alive\r\nContent-Type: */*; charset=UTF-8\r\nX-Requested-With: XMLHttpRequest\r\nContent-Length: ");
	sb_uint(&b, xml_len + 7);
	sb_str(&b, "\r\nCookie: AccessCounter=new\r\nPragma: no-cache\r\nCache-Control: no-cache\r\n\r\n");
	if (b.len + 1 >= sizeof(hdr)) {
		set_err(l, "scan request header too long");
		return -1;
	}
	scan_http_reset(&l->http);
	l->http.timeout_ms = 10000;
	if (http_send_all(&l->http, hdr, b.len, xml, xml_len,
			  "\r\n0\r\n\r\n", 7) != 0) {
		set_err(l, "cannot send scan job request");
		return -1;
	}
	ledm_debug("POST job", hdr, b.len);
	if (scan_http_read_header(&l->http, &resp) != 0 ||
	    resp.status < 200 || resp.status >= 300) {
		set_err(l, "scanner rejected the scan job");
		return -1;
	}
	if (!resp.location[0]) {
		set_err(l, "scanner did not return a job URL");
		return -1;
	}
	{
		unsigned int i = 0;
		const char *loc = resp.location;
		const char *p;

		if (loc[0] == 'h') {
			int slashes = 0;

			p = loc;
			while (*p) {
				if (*p == '/' && ++slashes == 3)
					break;
				p++;
			}
			if (slashes == 3)
				loc = p;
		}
		while (loc[i] && i + 1 < sizeof(l->job_url)) {
			l->job_url[i] = loc[i];
			i++;
		}
		l->job_url[i] = '\0';
	}
	if (!l->job_url[0]) {
		set_err(l, "bad scan job URL");
		return -1;
	}
	l->job_started = 1;
	return 0;
}

static int make_job_get(char *out, unsigned int cap, const char *url,
			unsigned int *out_len)
{
	struct sbuf b;

	sb_init(&b, out, cap);
	sb_str(&b, "GET ");
	sb_str(&b, url);
	sb_str(&b, " HTTP/1.1\r\nHost: localhost\r\nUser-Agent: hplip\r\nAccept: text/plain\r\nAccept-Language: en-us,en\r\nAccept-Charset:utf-8\r\nX-Requested-With: XMLHttpRequest\r\nKeep-Alive: 300\r\nProxy-Connection: keep-alive\r\nCookie: AccessCounter=new\r\n0\r\n\r\n");
	*out_len = b.len;
	return (b.len + 1 >= cap) ? -1 : 0;
}

static int ledm_open(struct scan_session *front, const struct scan_device *dev)
{
	struct ledm_session *l;
	struct sys_usb_iface in;
	unsigned char cfg = 0xff;
	int r;

	if (usbdev_info(dev->index, &in) != 1 || !ledm_match(&in)) {
		scan_open_fail("scanner interface disappeared");
		return -1;
	}
	l = (struct ledm_session *)calloc(1, sizeof(*l));
	if (!l) {
		scan_open_fail("out of memory");
		return -1;
	}
	l->front = front;
	l->iface = in;
	l->handle = usbdev_open(dev->index);
	ledm_debug_int("usb open", l->handle);
	if (l->handle < 0) {
		scan_open_fail("cannot open USB interface");
		free(l);
		return -1;
	}
	l->io.ctx = l;
	l->io.write = io_write;
	l->io.read = io_read;
	scan_http_init(&l->http, &l->io);
	l->total = -1;
	/* Make sure the device is configured, but do not reset an existing
	 * multi-interface configuration (the printer also exposes mass
	 * storage on interface 2). */
	r = usbdev_ctrl_in(l->handle, 0x80, 0x08, 0, 0, &cfg, 1);
	ledm_debug_int("get configuration", r < 0 ? r : (int)cfg);
	if (r < 0)
		cfg = 0xff;
	if (cfg == 0) {
		r = usbdev_ctrl_out(l->handle, 0x00, 0x09,
				    in.config, 0, 0, 0);
		ledm_debug_int("set configuration", r);
		if (r < 0) {
			scan_open_fail("cannot configure USB scanner");
			usbdev_close(l->handle);
			free(l);
			return -1;
		}
	}
	/* HPLIP selects the alternate setting for every HTTP connection;
	 * doing it once here also resets the device-side endpoint toggles
	 * to DATA0, and the RESET ops put the host side at DATA0 too. */
	r = usbdev_ctrl_out(l->handle, 0x01, 0x0b, in.alt, in.iface,
			    0, 0);
	ledm_debug_int("set interface", r);
	if (r < 0) {
		scan_open_fail("cannot select scanner interface");
		usbdev_close(l->handle);
		free(l);
		return -1;
	}
	(void)usbdev_reset(l->handle, in.ep_in, 1);
	(void)usbdev_reset(l->handle, in.ep_out, 0);
	if (ledm_fetch_caps(l) != 0) {
		scan_open_fail(l->err[0] ? l->err : "cannot read scanner capabilities");
		usbdev_close(l->handle);
		free(l);
		return -1;
	}
	front->priv = l;
	return 0;
}

static void ledm_close(struct scan_session *front)
{
	struct ledm_session *l = (struct ledm_session *)front->priv;

	if (!l)
		return;
	if (l->job_started && !l->finished && !l->canceled)
		(void)scan_cancel(front);
	if (l->handle >= 0)
		usbdev_close(l->handle);
	free(l);
	front->priv = 0;
}

static int ledm_get_caps(struct scan_session *front, struct scan_caps *out)
{
	struct ledm_session *l = (struct ledm_session *)front->priv;

	if (!l || !out)
		return -1;
	for (unsigned int i = 0; i < sizeof(*out); i++)
		((unsigned char *)out)[i] = ((unsigned char *)&l->caps)[i];
	return 0;
}

static int ledm_start(struct scan_session *front,
		      const struct scan_settings *st)
{
	struct ledm_session *l = (struct ledm_session *)front->priv;
	struct scan_settings set;
	int res_ok = 0;

	if (!l || !st)
		return -1;
	set = *st;
	if (!set.resolution)
		set.resolution = 300;
	for (int i = 0; i < l->caps.n_resolutions; i++)
		if (l->caps.resolutions[i] == set.resolution) {
			res_ok = 1;
			break;
		}
	if (!res_ok) {
		set_err(l, "unsupported resolution");
		return -1;
	}
	if (set.mode == SCAN_MODE_COLOR && !l->caps.color) {
		set_err(l, "colour scanning is not supported");
		return -1;
	}
	if (set.mode == SCAN_MODE_GRAY && !l->caps.gray) {
		set_err(l, "grayscale scanning is not supported");
		return -1;
	}
	if (set.mode == SCAN_MODE_LINEART && !l->caps.lineart) {
		set_err(l, "lineart scanning is not supported");
		return -1;
	}
	if (!set.brightness)
		set.brightness = 1000;
	if (!set.contrast)
		set.contrast = 1000;
	if (ledm_check_idle(l) != 0)
		return -1;
	if (ledm_http_post_job(l, &set, &l->caps) != 0)
		return -1;
	l->ready = 0;
	l->binary_open = 0;
	l->finished = 0;
	l->canceled = 0;
	l->bytes = 0;
	l->total = -1;
	l->wait_start = u_ticks_ms();
	l->last_poll = l->wait_start;
	return 0;
}

static int ledm_poll(struct scan_session *front, struct scan_progress *p)
{
	struct ledm_session *l = (struct ledm_session *)front->priv;
	char req[LEDM_REQ_CAP];
	char body[LEDM_JOB_CAP];
	struct scan_http_response resp;
	unsigned int req_len, n;
	int state;

	if (!l || !l->job_started)
		return -1;
	if (l->ready)
		return 1;
	if (u_ticks_ms() - l->last_poll < 200u) {
		if (p) {
			p->phase = SCAN_PHASE_WAITING;
			p->bytes = 0;
			p->total = -1;
		}
		return 0;
	}
	l->last_poll = u_ticks_ms();
	if (make_job_get(req, sizeof(req), l->job_url, &req_len) != 0) {
		set_err(l, "scan job URL too long");
		return -1;
	}
	scan_http_reset(&l->http);
	l->http.timeout_ms = 5000;
	if (scan_http_send(&l->http, req, req_len) != 0 ||
	    scan_http_read_header(&l->http, &resp) != 0 ||
	    resp.status < 200 || resp.status >= 300) {
		set_err(l, "cannot read scan job state");
		return -1;
	}
	if (read_body(l, &resp, body, sizeof(body), &n) != 0) {
		set_err(l, "cannot read scan job state");
		return -1;
	}
	ledm_debug("job", body, n);
	state = scan_parse_job(body, n, l->binary_url, sizeof(l->binary_url));
	if (state == 1) {
		l->ready = 1;
		if (p) {
			p->phase = SCAN_PHASE_RECEIVING;
			p->bytes = 0;
			p->total = -1;
		}
		return 1;
	}
	if (state == 2) {
		set_err(l, "scan job canceled by scanner");
		l->canceled = 1;
		return -1;
	}
	if (state == 3) {
		set_err(l, "scanner completed without an image");
		l->finished = 1;
		return -1;
	}
	if (u_ticks_ms() - l->wait_start >= 60000u) {
		set_err(l, "timed out waiting for scanner");
		return -1;
	}
	if (p) {
		p->phase = SCAN_PHASE_WAITING;
		p->bytes = 0;
		p->total = -1;
	}
	return 0;
}

static int ledm_open_binary(struct ledm_session *l)
{
	char req[LEDM_REQ_CAP];
	struct scan_http_response resp;
	unsigned int req_len;

	if (make_job_get(req, sizeof(req), l->binary_url, &req_len) != 0) {
		set_err(l, "image URL too long");
		return -1;
	}
	scan_http_reset(&l->http);
	l->http.timeout_ms = 60000;
	if (scan_http_send(&l->http, req, req_len) != 0 ||
	    scan_http_read_header(&l->http, &resp) != 0) {
		set_err(l, "cannot start image transfer");
		return -1;
	}
	if (resp.status == 400) {
		/* Some firmware emits an interim 400 before the real header;
		 * mirror HPLIP and read the next response header. */
		if (scan_http_read_header(&l->http, &resp) != 0) {
			set_err(l, "cannot start image transfer");
			return -1;
		}
	}
	if (resp.status < 200 || resp.status >= 300) {
		set_err(l, "scanner refused image transfer");
		return -1;
	}
	if (resp.content_length >= 0)
		l->total = resp.content_length;
	/* The image uses the device's hex chunk-size stream framing even if
	 * the response header did not say Transfer-Encoding: chunked. */
	scan_http_reset_chunks(&l->http);
	l->http.chunk_state = 1;
	l->http.timeout_ms = 60000;
	l->binary_open = 1;
	return 0;
}

static int ledm_read(struct scan_session *front, void *buf,
		     unsigned int max, unsigned int *out_len,
		     struct scan_progress *p)
{
	struct ledm_session *l = (struct ledm_session *)front->priv;
	unsigned int n = 0;
	int r;

	if (out_len)
		*out_len = 0;
	if (!l || !l->ready)
		return -1;
	if (!l->binary_open) {
		if (ledm_open_binary(l) != 0)
			return -1;
	}
	if (!max)
		return 1;
	l->http.timeout_ms = 60000;
	r = scan_http_read_chunked(&l->http, buf, max, &n);
	if (r < 0) {
		set_err(l, "image transfer interrupted");
		return -1;
	}
	if (r == 0) {
		l->finished = 1;
		if (p) {
			p->phase = SCAN_PHASE_DONE;
			p->bytes = l->bytes;
			p->total = l->total;
		}
		return 0;
	}
	l->bytes += n;
	if (out_len)
		*out_len = n;
	if (p) {
		p->phase = SCAN_PHASE_RECEIVING;
		p->bytes = l->bytes;
		p->total = l->total;
	}
	return 1;
}

static int ledm_cancel(struct scan_session *front)
{
	struct ledm_session *l = (struct ledm_session *)front->priv;
	static const char CANCEL_XML[] =
		"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
		"<j:Job xmlns:j=\"http://www.hp.com/schemas/imaging/con/ledm/jobs/2009/04/30\" "
		"xmlns:dd=\"http://www.hp.com/schemas/imaging/con/dictionaries/1.0/\" "
		"xmlns:fax=\"http://www.hp.com/schemas/imaging/con/fax/2008/06/13\" "
		"xmlns:xsi=\"http://www.w3.org/2001/XMLSchema-instance\" "
		"xsi:schemaLocation=\"http://www.hp.com/schemas/imaging/con/ledm/jobs/2009/04/30 ../schemas/Jobs.xsd\">"
		"<j:JobState>Canceled</j:JobState></j:Job>";
	char hdr[LEDM_REQ_CAP];
	struct sbuf b;

	if (!l)
		return -1;
	if (!l->job_started || l->finished || l->canceled) {
		l->canceled = 1;
		return 0;
	}
	sb_init(&b, hdr, sizeof(hdr));
	sb_str(&b, "PUT ");
	sb_str(&b, l->job_url);
	sb_str(&b, " HTTP/1.1\r\nHost: localhost\r\nUser-Agent: hplip\r\nAccept: text/plain\r\nAccept-Language: en-us,en\r\nAccept-Charset:utf-8\r\nKeep-Alive: 10\r\nContent-Type: text/xml\r\nProxy-Connection: Keep-alive\r\nX-Requested-With: XMLHttpRequest\r\nReferer: localhost\r\nContent-Length: ");
	sb_uint(&b, sizeof(CANCEL_XML) - 1);
	sb_str(&b, "\r\nCookie: AccessCounter=new\r\n\r\n");
	scan_http_reset(&l->http);
	l->http.timeout_ms = 5000;
	if (http_send_all(&l->http, hdr, b.len, CANCEL_XML,
			  sizeof(CANCEL_XML) - 1, 0, 0) == 0) {
		struct scan_http_response resp;
		char tmp[256];
		unsigned int n;

		if (scan_http_read_header(&l->http, &resp) == 0)
			(void)read_body(l, &resp, tmp, sizeof(tmp), &n);
	}
	usbdev_reset(l->handle, l->iface.ep_in, 1);
	usbdev_reset(l->handle, l->iface.ep_out, 0);
	l->canceled = 1;
	l->job_started = 0;
	return 0;
}

static const char *ledm_error(const struct scan_session *front)
{
	const struct ledm_session *l = (const struct ledm_session *)front->priv;

	return l && l->err[0] ? l->err : "scanner error";
}

const struct scan_backend scan_backend_ledm = {
	"HP LEDM",
	ledm_match,
	ledm_open,
	ledm_close,
	ledm_get_caps,
	ledm_start,
	ledm_poll,
	ledm_read,
	ledm_cancel,
	ledm_error,
};
