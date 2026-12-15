/* Buffered HTTP/1.1 request/response reader over a byte-stream transport.
 * Shared by scanner backends (currently the HP LEDM USB channel; future
 * network transports can plug in their own read/write callbacks). */
#ifndef SCAN_HTTP_H
#define SCAN_HTTP_H

#define SCAN_HTTP_BUF 4096

struct scan_io {
	void *ctx;
	int (*write)(void *ctx, const void *buf, unsigned int len);
	int (*read)(void *ctx, void *buf, unsigned int max,
		    unsigned int timeout_ms);
};

struct scan_http {
	struct scan_io *io;
	unsigned char rx[SCAN_HTTP_BUF];
	unsigned int pos, len;
	unsigned int timeout_ms;
	int chunk_state;
	unsigned int chunk_left;
	int chunk_eof;
	int body_remaining;
};

struct scan_http_response {
	int status;
	int content_length;     /* -1 when absent */
	int chunked;
	char location[160];
};

void scan_http_init(struct scan_http *h, struct scan_io *io);
void scan_http_reset(struct scan_http *h);
void scan_http_reset_chunks(struct scan_http *h);
int scan_http_send(struct scan_http *h, const void *data, unsigned int len);
int scan_http_read_header(struct scan_http *h, struct scan_http_response *r);
int scan_http_read_body(struct scan_http *h,
			const struct scan_http_response *r,
			void *buf, unsigned int max, unsigned int *out_len);
int scan_http_read_chunked(struct scan_http *h, void *buf, unsigned int max,
			   unsigned int *out_len);
int scan_http_read_bytes(struct scan_http *h, void *buf, unsigned int len);
int scan_http_read_line(struct scan_http *h, char *line, unsigned int cap);

#endif
