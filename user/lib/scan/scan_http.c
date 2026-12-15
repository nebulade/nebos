/* Buffered HTTP/1.1 parser for the scanner stack. */

#include "scan_http.h"

static unsigned int slen(const char *s)
{
	unsigned int n = 0;

	while (s && s[n])
		n++;
	return n;
}

static int lower(int c)
{
	if (c >= 'A' && c <= 'Z')
		return c - 'A' + 'a';
	return c;
}

static int starts_ci(const char *s, const char *word)
{
	while (*word) {
		if (lower((unsigned char)*s) != lower((unsigned char)*word))
			return 0;
		s++;
		word++;
	}
	return 1;
}

static int parse_int(const char *s, int *out)
{
	int v = 0, any = 0;

	while (*s == ' ' || *s == '\t')
		s++;
	while (*s >= '0' && *s <= '9') {
		v = v * 10 + (*s - '0');
		any = 1;
		s++;
	}
	if (!any)
		return -1;
	*out = v;
	return 0;
}

void scan_http_init(struct scan_http *h, struct scan_io *io)
{
	unsigned int i;

	for (i = 0; i < sizeof(*h); i++)
		((unsigned char *)h)[i] = 0;
	h->io = io;
	h->timeout_ms = 5000;
}

void scan_http_reset(struct scan_http *h)
{
	h->pos = h->len = 0;
	scan_http_reset_chunks(h);
	h->body_remaining = 0;
}

void scan_http_reset_chunks(struct scan_http *h)
{
	h->chunk_state = 0;
	h->chunk_left = 0;
	h->chunk_eof = 0;
}

static int fill(struct scan_http *h)
{
	int n;

	if (!h->io || !h->io->read)
		return -1;
	n = h->io->read(h->io->ctx, h->rx, sizeof(h->rx), h->timeout_ms);
	if (n <= 0)
		return -1;
	h->pos = 0;
	h->len = (unsigned int)n;
	return 0;
}

int scan_http_send(struct scan_http *h, const void *data, unsigned int len)
{
	const unsigned char *p = (const unsigned char *)data;

	if (!h->io || !h->io->write)
		return -1;
	while (len) {
		unsigned int n = len > 2048 ? 2048 : len;
		int r = h->io->write(h->io->ctx, p, n);

		if (r <= 0)
			return -1;
		p += (unsigned int)r;
		len -= (unsigned int)r;
	}
	return 0;
}

int scan_http_read_line(struct scan_http *h, char *line, unsigned int cap)
{
	unsigned int n = 0;

	if (!cap)
		return -1;
	for (;;) {
		int c;

		if (h->pos >= h->len && fill(h) != 0)
			return -1;
		c = h->rx[h->pos++];
		if (c == '\n')
			break;
		if (n + 1 < cap)
			line[n++] = (char)c;
		else
			return -1;
	}
	while (n && line[n - 1] == '\r')
		n--;
	line[n] = '\0';
	return (int)n;
}

int scan_http_read_bytes(struct scan_http *h, void *buf, unsigned int len)
{
	unsigned char *p = (unsigned char *)buf;

	while (len) {
		unsigned int avail, n;

		if (h->pos >= h->len && fill(h) != 0)
			return -1;
		avail = h->len - h->pos;
		n = len < avail ? len : avail;
		for (unsigned int i = 0; i < n; i++)
			p[i] = h->rx[h->pos + i];
		h->pos += n;
		p += n;
		len -= n;
	}
	return 0;
}

int scan_http_read_header(struct scan_http *h, struct scan_http_response *r)
{
	char line[256];
	char *p;
	int n;

	for (unsigned int i = 0; i < sizeof(*r); i++)
		((unsigned char *)r)[i] = 0;
	r->content_length = -1;
	scan_http_reset_chunks(h);
	h->body_remaining = 0;

	/* Skip optional blank lines left over from a previous chunked body's
	 * trailing CRLF before the status line. */
	do {
		n = scan_http_read_line(h, line, sizeof(line));
		if (n < 0)
			return -1;
	} while (n == 0);
	if (!starts_ci(line, "HTTP/"))
		return -1;
	p = line;
	while (*p && *p != ' ')
		p++;
	while (*p == ' ')
		p++;
	if (parse_int(p, &r->status) != 0)
		return -1;
	for (;;) {
		n = scan_http_read_line(h, line, sizeof(line));
		if (n < 0)
			return -1;
		if (n == 0)
			break;
		if (starts_ci(line, "Content-Length:")) {
			int v;
			if (parse_int(line + 15, &v) == 0)
				r->content_length = v;
		} else if (starts_ci(line, "Transfer-Encoding:") &&
			   slen(line) > 18) {
			char *q = line + 18;
			while (*q == ' ' || *q == '\t')
				q++;
			if (starts_ci(q, "chunked"))
				r->chunked = 1;
		} else if (starts_ci(line, "Location:")) {
			char *q = line + 9;
			unsigned int i = 0;
			while (*q == ' ' || *q == '\t')
				q++;
			while (q[i] && i + 1 < sizeof(r->location))
				i++;
			if (i >= sizeof(r->location))
				i = sizeof(r->location) - 1;
			for (unsigned int k = 0; k < i; k++)
				r->location[k] = q[k];
			r->location[i] = '\0';
		}
	}
	/* HPLIP treats an unspecified-length XML response as chunk-framed;
	 * LEDM firmware consistently uses the chunk footer there. */
	if (!r->chunked && r->content_length < 0 &&
	    !(r->status == 204 || r->status == 304 ||
	      (r->status >= 100 && r->status < 200)))
		r->chunked = 1;
	if (r->chunked) {
		scan_http_reset_chunks(h);
		h->chunk_state = 1;
	} else if (r->content_length > 0) {
		h->body_remaining = r->content_length;
	}
	return 0;
}

int scan_http_read_chunked(struct scan_http *h, void *buf, unsigned int max,
			   unsigned int *out_len)
{
	char line[64];
	unsigned int n;

	*out_len = 0;
	if (h->chunk_eof)
		return 0;
	if (!max)
		return 0;
	for (;;) {
		if (h->chunk_left)
			break;
		if (scan_http_read_line(h, line, sizeof(line)) < 0)
			return -1;
		{
			char *p = line;
			unsigned int v = 0;
			int any = 0;

			while (*p == ' ' || *p == '\t')
				p++;
			while (1) {
				int c = (unsigned char)*p;
				unsigned int d;

				if (c >= '0' && c <= '9')
					d = (unsigned int)(c - '0');
				else if (c >= 'a' && c <= 'f')
					d = (unsigned int)(c - 'a' + 10);
				else if (c >= 'A' && c <= 'F')
					d = (unsigned int)(c - 'A' + 10);
				else
					break;
				v = (v << 4) | d;
				any = 1;
				p++;
			}
			if (!any)
				return -1;
			if (v == 0) {
				/* Do not wait for an optional trailer/blank line:
				 * some firmware ends the stream right here.  The
				 * next HTTP transaction calls scan_http_reset(),
				 * which drops any buffered trailer bytes. */
				h->chunk_eof = 1;
				return 0;
			}
			h->chunk_left = v;
		}
	}
	n = max < h->chunk_left ? max : h->chunk_left;
	if (scan_http_read_bytes(h, buf, n) != 0)
		return -1;
	h->chunk_left -= n;
	if (!h->chunk_left) {
		/* The CRLF after the chunk data. */
		if (scan_http_read_line(h, line, sizeof(line)) < 0)
			return -1;
	}
	*out_len = n;
	return 1;
}

int scan_http_read_body(struct scan_http *h,
			const struct scan_http_response *r,
			void *buf, unsigned int max, unsigned int *out_len)
{
	*out_len = 0;
	if (r->chunked)
		return scan_http_read_chunked(h, buf, max, out_len);
	if (r->status == 204 || r->status == 304 ||
	    (r->status >= 100 && r->status < 200))
		return 0;
	if (h->body_remaining <= 0)
		return 0;
	{
		unsigned int n = max < (unsigned int)h->body_remaining ?
			max : (unsigned int)h->body_remaining;

		if (scan_http_read_bytes(h, buf, n) != 0)
			return -1;
		h->body_remaining -= (int)n;
		*out_len = n;
		return 1;
	}
}
