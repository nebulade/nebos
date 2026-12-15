/* Host tests for the scanner HTTP framing and LEDM XML parsers (make test-scan). */

#include <stdio.h>
#include <string.h>

#include "scan_http.h"
#include "scan_internal.h"

static int failures;

#define CHECK(cond) do { \
	if (!(cond)) { \
		printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
		failures++; \
	} \
} while (0)

struct fake_io {
	const unsigned char *rx;
	unsigned int rx_len, rx_pos;
	unsigned char tx[4096];
	unsigned int tx_len;
	unsigned int chunk;
};

static int fake_write(void *ctx, const void *buf, unsigned int len)
{
	struct fake_io *f = (struct fake_io *)ctx;

	if (f->tx_len + len > sizeof(f->tx))
		return -1;
	memcpy(f->tx + f->tx_len, buf, len);
	f->tx_len += len;
	return (int)len;
}

static int fake_read(void *ctx, void *buf, unsigned int max,
		     unsigned int timeout_ms)
{
	struct fake_io *f = (struct fake_io *)ctx;
	unsigned int n;

	(void)timeout_ms;
	if (f->rx_pos >= f->rx_len)
		return -1;
	n = f->rx_len - f->rx_pos;
	if (n > max)
		n = max;
	if (f->chunk && n > f->chunk)
		n = f->chunk;
	memcpy(buf, f->rx + f->rx_pos, n);
	f->rx_pos += n;
	return (int)n;
}

static void test_caps(void)
{
	static const char xml[] =
		"<?xml version=\"1.0\"?><ScanCaps>"
		"<DeviceCaps><ModelName>e710n</ModelName></DeviceCaps>"
		"<ColorEntries>"
		"<ColorEntry><ColorType>K1</ColorType></ColorEntry>"
		"<ColorEntry><ColorType>Gray8</ColorType></ColorEntry>"
		"<ColorEntry><ColorType>Color8</ColorType></ColorEntry>"
		"</ColorEntries>"
		"<Platen><InputSourceCaps>"
		"<MinWidth>8</MinWidth><MinHeight>8</MinHeight>"
		"<MaxWidth>2550</MaxWidth><MaxHeight>3508</MaxHeight>"
		"<SupportedResolutions>"
		"<Resolution><XResolution>300</XResolution></Resolution>"
		"<Resolution><XResolution>75</XResolution></Resolution>"
		"<Resolution><XResolution>600</XResolution></Resolution>"
		"<Resolution><XResolution>300</XResolution></Resolution>"
		"</SupportedResolutions>"
		"</InputSourceCaps></Platen>"
		"</ScanCaps>";
	struct scan_caps c;

	CHECK(scan_parse_caps(xml, (unsigned int)strlen(xml), &c) == 0);
	CHECK(c.flatbed == 1 && c.adf == 0);
	CHECK(c.color && c.gray && c.lineart);
	CHECK(c.min_w == 8 && c.min_h == 8);
	CHECK(c.max_w == 2550 && c.max_h == 3508);
	CHECK(strcmp(c.model, "e710n") == 0);
	CHECK(c.n_resolutions == 3);
	CHECK(c.resolutions[0] == 75);
	CHECK(c.resolutions[1] == 300);
	CHECK(c.resolutions[2] == 600);
}

static void test_xml_misc(void)
{
	const char idle[] = "<Status><ScannerState>Idle</ScannerState></Status>";
	const char busy[] = "<Status><ScannerState>BusyWithScanJob</ScannerState></Status>";
	const char wait[] = "<Job><PreScanPage><PageState>Processing</PageState></PreScanPage></Job>";
	const char ready[] = "<Job><PreScanPage><PageState>ReadyToUpload</PageState>"
			     "<BinaryURL>/Scan/Jobs/JobList/7/1</BinaryURL>"
			     "</PreScanPage></Job>";
	const char canceled[] = "<Job><j:JobState>Canceled</j:JobState></Job>";
	const char completed[] = "<Job><j:JobState>Completed</j:JobState></Job>";
	char url[80];

	CHECK(scan_parse_status(idle, (unsigned int)strlen(idle)) == 0);
	CHECK(scan_parse_status(busy, (unsigned int)strlen(busy)) == 1);
	CHECK(scan_parse_job(wait, (unsigned int)strlen(wait), url,
			     sizeof(url)) == 0);
	CHECK(scan_parse_job(ready, (unsigned int)strlen(ready), url,
			     sizeof(url)) == 1);
	CHECK(strcmp(url, "/Scan/Jobs/JobList/7/1") == 0);
	CHECK(scan_parse_job(canceled, (unsigned int)strlen(canceled), url,
			     sizeof(url)) == 2);
	CHECK(scan_parse_job(completed, (unsigned int)strlen(completed), url,
			     sizeof(url)) == 3);
}

static void test_chunked_http(void)
{
	struct fake_io f;
	struct scan_http h;
	struct scan_io io;
	struct scan_http_response resp;
	static const char response[] =
		"HTTP/1.1 200 OK\r\n"
		"Content-Type: text/xml\r\n"
		"Transfer-Encoding: chunked\r\n"
		"\r\n"
		"5\r\n<hell\r\n"
		"3\r\no/>\r\n"
		"0\r\n\r\n";
	unsigned char body[64], part[7];
	unsigned int n, total = 0;
	int r;

	memset(&f, 0, sizeof(f));
	f.rx = (const unsigned char *)response;
	f.rx_len = (unsigned int)strlen(response);
	f.chunk = 3;   /* force split lines and chunk data across reads */
	io.ctx = &f;
	io.write = fake_write;
	io.read = fake_read;
	scan_http_init(&h, &io);
	CHECK(scan_http_send(&h, "GET / HTTP/1.1\r\n\r\n", 18) == 0);
	CHECK(f.tx_len == 18);
	CHECK(scan_http_read_header(&h, &resp) == 0);
	CHECK(resp.status == 200);
	CHECK(resp.chunked == 1);
	CHECK(resp.content_length == -1);
	for (;;) {
		r = scan_http_read_body(&h, &resp, part, 5, &n);
		CHECK(r >= 0);
		if (r == 0)
			break;
		CHECK(total + n <= sizeof(body));
		memcpy(body + total, part, n);
		total += n;
		if (total > sizeof(body))
			break;
	}
	CHECK(total == 8);
	CHECK(memcmp(body, "<hello/>", 8) == 0);
}

static void test_fixed_body(void)
{
	struct fake_io f;
	struct scan_http h;
	struct scan_io io;
	struct scan_http_response resp;
	static const char response[] =
		"HTTP/1.1 200 OK\r\nContent-Length: 11\r\n\r\nhello world";
	unsigned char body[32];
	unsigned int n = 0, total = 0;
	int r;

	memset(&f, 0, sizeof(f));
	f.rx = (const unsigned char *)response;
	f.rx_len = (unsigned int)strlen(response);
	io.ctx = &f;
	io.write = fake_write;
	io.read = fake_read;
	scan_http_init(&h, &io);
	CHECK(scan_http_read_header(&h, &resp) == 0);
	CHECK(resp.status == 200);
	CHECK(resp.chunked == 0);
	CHECK(resp.content_length == 11);
	for (;;) {
		r = scan_http_read_body(&h, &resp, body + total, 4, &n);
		CHECK(r >= 0);
		if (r == 0)
			break;
		total += n;
	}
	CHECK(total == 11);
	CHECK(memcmp(body, "hello world", 11) == 0);
}

static void test_image_stream(void)
{
	struct fake_io f;
	struct scan_http h;
	struct scan_io io;
	struct scan_http_response resp;
	static const char response[] =
		"HTTP/1.1 200 OK\r\nContent-Type: image/jpeg\r\n\r\n"
		"4\r\n\xff\xd8\xff\xe0\r\n"
		"3\r\nabc\r\n"
		"0\r\n\r\n";
	static const unsigned char expect[] = { 0xff, 0xd8, 0xff, 0xe0, 'a', 'b', 'c' };
	unsigned char buf[16], got[16];
	unsigned int n, total = 0;
	int r;

	memset(&f, 0, sizeof(f));
	f.rx = (const unsigned char *)response;
	f.rx_len = (unsigned int)strlen(response);
	f.chunk = 2;
	io.ctx = &f;
	io.write = fake_write;
	io.read = fake_read;
	scan_http_init(&h, &io);
	CHECK(scan_http_read_header(&h, &resp) == 0);
	CHECK(resp.status == 200);
	scan_http_reset_chunks(&h);
	h.chunk_state = 1;
	for (;;) {
		r = scan_http_read_chunked(&h, buf, 2, &n);
		CHECK(r >= 0);
		if (r == 0)
			break;
		if (total + n <= sizeof(got))
			memcpy(got + total, buf, n);
		total += n;
		if (total > sizeof(got))
			break;
	}
	CHECK(total == sizeof(expect));
	CHECK(memcmp(got, expect, sizeof(expect)) == 0);
}

int main(void)
{
	test_caps();
	test_xml_misc();
	test_chunked_http();
	test_fixed_body();
	test_image_stream();
	if (failures) {
		printf("scan_test: %d failure(s)\n", failures);
		return 1;
	}
	printf("scan_test: OK\n");
	return 0;
}
