/* Host-side regression and speed test for the ngui drawing primitives.
 *
 * It renders a fixed scene into an RGB565 memory canvas with the bundled
 * TrueType face and checks a CRC, so a drawing optimization that changes a
 * single pixel fails loudly.  The second half reports cycles for the hot
 * primitives (relative numbers only; a host is not the target).
 *
 * Build/run with `make test-ngui`.
 */
#include "ngui.h"
#include "ngui_blit.h"
#include "ufont.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define W 360
#define H 260

/* Regenerate only for an intentional rendering change. */
#define SCENE_CRC 0x5ad11f9fu

static unsigned short fb[W * H];

/* The host clock hook from ucmd_lib.h (UCMD_HOST_CLOCK). */
unsigned int ucmd_host_clock;

static struct ngui_rect rect(int x, int y, int w, int h);

/* The progress shimmer must actually paint inside the filled part; the old
 * column walk and the row-span rewrite both have to agree on the band
 * coordinates.  Compare a paused frame with a mid-sweep frame. */
static int test_progress(struct ngui *proto)
{
	struct ngui ui = *proto;
	static unsigned short a[240 * 40], b[240 * 40];
	int i, diff = 0;

	ui.px = a;
	ui.w = 240;
	ui.h = 40;
	ui.nclip = 0;
	memset(a, 0x11, sizeof(a));
	ucmd_host_clock = 0;
	ngui_progress_bar(&ui, rect(20, 10, 200, 20), 50, 100);
	memcpy(b, a, sizeof(a));
	memset(a, 0x11, sizeof(a));
	ucmd_host_clock = 650;
	ngui_progress_bar(&ui, rect(20, 10, 200, 20), 50, 100);
	for (i = 0; i < 240 * 40; i++) {
		if (a[i] == b[i])
			continue;
		diff++;
		if (i % 240 < 20 || i % 240 >= 120 ||
		    i / 240 < 10 || i / 240 >= 30) {
			fprintf(stderr, "progress pixel %d,%d old %04x new %04x\n",
				i % 240, i / 240, b[i], a[i]);
			return 1;
		}
	}
	ucmd_host_clock = 0;
	if (diff < 100) {
		fprintf(stderr, "progress diff %d\n", diff);
		return 1;
	}
	return 0;
}

static unsigned int crc32_of(const unsigned char *p, unsigned int n)
{
	unsigned int c = 0xFFFFFFFFu;
	unsigned int i;

	for (i = 0; i < n; i++) {
		int k;

		c ^= p[i];
		for (k = 0; k < 8; k++)
			c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
	}
	return ~c;
}

static struct ngui_rect rect(int x, int y, int w, int h);

/* Exercise the app-icon sprite cache without a bundle: a synthetic
 * premultiplied RGBA source must survive every resample branch (4-tap
 * downscale, bilinear magnification and the 1:1 copy) and the cache hit. */
static int test_sprite(void)
{
	static unsigned char icon[APP_ICON_PX * APP_ICON_PX * 3];
	static unsigned short canvas[200 * 200];
	int sizes[] = { 20, 44, 72, 96 };
	unsigned int s;
	int i;

	for (i = 0; i < APP_ICON_PX * APP_ICON_PX; i++) {
		int x = i % APP_ICON_PX;
		int y = i / APP_ICON_PX;
		unsigned int r5 = (unsigned int)(x * 31 / (APP_ICON_PX - 1));
		unsigned int g6 = (unsigned int)(y * 63 / (APP_ICON_PX - 1));
		unsigned int b5 = (unsigned int)((x + y) * 31 /
						 (2 * (APP_ICON_PX - 1)));
		unsigned int a = (x < 4 || y < 4) ? 0 : 255;
		unsigned int v = (r5 << 11) | (g6 << 5) | b5;

		icon[i * 3 + 0] = (unsigned char)(v & 0xFF);
		icon[i * 3 + 1] = (unsigned char)((v >> 8) & 0xFF);
		icon[i * 3 + 2] = (unsigned char)a;
	}
	for (s = 0; s < sizeof(sizes) / sizeof(sizes[0]); s++) {
		const unsigned char *sp = ngui_sprite_get(APP_ICON_FOLDER,
							  sizes[s], icon);
		const unsigned char *again;

		if (!sp)
			return 1;
		memset(canvas, 0x33, sizeof(canvas));
		ngui_blit_sprite(canvas, 200, 200, 10, 10, sp, sizes[s],
				 0, 0, 200, 200);
		if (canvas[(10 + sizes[s] / 2) * 200 + 10 + sizes[s] / 2] ==
		    0x3333)
			return 1;
		/* A clipped blit must draw inside the clip and leave the rest. */
		memset(canvas, 0x33, sizeof(canvas));
		ngui_blit_sprite(canvas, 200, 200, -5, -5, sp, sizes[s],
				 0, 0, 8, 8);
		if (canvas[0] == 0x3333)
			return 1;
		if (canvas[10 * 200 + 10] != 0x3333)
			return 1;
		again = ngui_sprite_get(APP_ICON_FOLDER, sizes[s], icon);
		if (again != sp)
			return 1;
	}
	ngui_sprite_reset();
	return 0;
}

static int test_diff(void)
{
	unsigned short a[33 * 24], b[33 * 24];
	struct ngui_rect r;

	memset(a, 0x11, sizeof(a));
	memcpy(b, a, sizeof(a));
	if (ngui_diff_rect(a, b, 32, 24, &r))
		return 1;
	b[3 * 32 + 2] ^= 0xFFFFu;
	b[5 * 32 + 7] ^= 0xFFFFu;
	if (!ngui_diff_rect(a, b, 32, 24, &r))
		return 1;
	if (r.x != 2 || r.y != 3 || r.w != 6 || r.h != 3)
		return 1;
	/* An unaligned canvas width (odd pixel count) must still compare
	 * correctly; 33 pixels per row makes alternate rows 2 mod 4. */
	memset(a, 0x22, sizeof(a));
	memcpy(b, a, sizeof(a));
	if (ngui_diff_rect(a, b, 33, 24, &r))
		return 1;
	b[23 * 33 + 32] ^= 0xFFFFu;
	if (!ngui_diff_rect(a, b, 33, 24, &r) ||
	    r.x != 32 || r.y != 23 || r.w != 1 || r.h != 1)
		return 1;
	return 0;
}

/* Exercise ngui_text_area() twice: the first call builds the visual-line
 * cache, the second must hit it and paint exactly the same pixels.  Then
 * change the text and check that the hash invalidates the layout. */
static int test_text_area(struct ngui *proto)
{
	static char text[256] =
		"line one\n"
		"line two is a bit longer and wraps around the pane for sure\n"
		"\n"
		"line four\n";
	static unsigned short a[180 * 120], b[180 * 120];
	struct ngui ui = *proto;
	struct ngui_text_area ta;
	unsigned int line1, col1;

	memset(&ta, 0, sizeof(ta));
	ta.text = text;
	ta.cap = sizeof(text);
	ta.len = (unsigned int)strlen(text);
	ta.cursor = 4;
	ui.px = a;
	ui.w = 180;
	ui.h = 120;
	ui.nclip = 0;
	ui.focus = 7;
	ui.caret_on = 1;
	memset(a, 0x33, sizeof(a));
	ngui_text_area(&ui, 7, rect(2, 2, 176, 116), &ta);
	line1 = ta.line;
	col1 = ta.column;
	if (line1 != 1 || col1 != 5) {
		fprintf(stderr, "ta1 %u:%u\n", line1, col1);
		return 1;
	}
	if (ta.scroll.content_h <= 0) {
		fprintf(stderr, "ta1 ch %d\n", ta.scroll.content_h);
		return 1;
	}

	/* Same state again: this is the cache-hit path. */
	memcpy(b, a, sizeof(a));
	ngui_text_area(&ui, 7, rect(2, 2, 176, 116), &ta);
	if (memcmp(a, b, sizeof(a)) != 0) {
		fprintf(stderr, "ta2 pixels differ\n");
		return 1;
	}
	if (ta.line != line1 || ta.column != col1) {
		fprintf(stderr, "ta2 %u:%u\n", ta.line, ta.column);
		return 1;
	}

	/* Caret at the end: the trailing newline leaves an empty line 5. */
	ta.cursor = ta.len;
	ngui_text_area(&ui, 7, rect(2, 2, 176, 116), &ta);
	if (ta.line != 5) {
		fprintf(stderr, "ta3 line %u col %u len %u\n",
			ta.line, ta.column, ta.len);
		return 1;
	}

	/* Append a fifth line in place; a changed hash must rebuild.  The
	 * leading newline adds an empty line, so the end is line 7. */
	memcpy(text + ta.len, "\nfive\n", 6);
	ta.len += 6;
	ta.text[ta.len] = '\0';
	ta.cursor = ta.len;
	ngui_text_area(&ui, 7, rect(2, 2, 176, 116), &ta);
	if (ta.line != 7) {
		fprintf(stderr, "ta4 line %u col %u len %u\n",
			ta.line, ta.column, ta.len);
		return 1;
	}

	/* A long unbroken line must wrap into more visual rows than lines. */
	{
		static char longline[400];
		int i;

		for (i = 0; i < 399; i++)
			longline[i] = (i == 200) ? '\n' : 'a';
		longline[399] = '\0';
		memset(&ta, 0, sizeof(ta));
		ta.text = longline;
		ta.cap = sizeof(longline);
		ta.len = 399;
		ta.cursor = 399;
		memset(a, 0x44, sizeof(a));
		ngui_text_area(&ui, 7, rect(2, 2, 176, 116), &ta);
		if (ta.line != 2 || ta.column != 199)
			return 1;
		if (ta.scroll.content_h <= ta.scroll.view_h)
			return 1;
	}

	/* A document larger than the cache's initial segment table: the
	 * realloc growth and the many-row binary search must agree. */
	{
		char *big = (char *)malloc(65536);
		int i;

		if (!big)
			return 1;
		for (i = 0; i < 65535; i++)
			big[i] = ((i % 40) == 39) ? '\n' : 'a';
		big[65535] = '\0';
		memset(&ta, 0, sizeof(ta));
		ta.text = big;
		ta.cap = 65536;
		ta.len = 65535;
		ta.cursor = 65535;
		memset(a, 0x55, sizeof(a));
		ngui_text_area(&ui, 7, rect(2, 2, 176, 116), &ta);
		if (ta.line < 1000)
			return 1;
		if (ta.scroll.content_h <= ta.scroll.view_h)
			return 1;
		free(big);
	}
	return 0;
}

static unsigned long long rdtsc(void)
{
	unsigned int lo, hi;

	__asm__ volatile ("rdtsc" : "=a"(lo), "=d"(hi));
	return ((unsigned long long)hi << 32) | lo;
}

static unsigned char *read_file(const char *path, unsigned int *len)
{
	FILE *f = fopen(path, "rb");
	long n;
	unsigned char *p;

	if (!f)
		return 0;
	fseek(f, 0, SEEK_END);
	n = ftell(f);
	fseek(f, 0, SEEK_SET);
	if (n <= 0 || n > (long)UFONT_MAX_FILE) {
		fclose(f);
		return 0;
	}
	p = (unsigned char *)malloc((size_t)n);
	if (!p || fread(p, 1, (size_t)n, f) != (size_t)n) {
		free(p);
		fclose(f);
		return 0;
	}
	fclose(f);
	*len = (unsigned int)n;
	return p;
}

static struct ngui_rect rect(int x, int y, int w, int h)
{
	struct ngui_rect r;

	r.x = x;
	r.y = y;
	r.w = w;
	r.h = h;
	return r;
}

/* Text is drawn through the proportional face; bold/italic/mono are pointed
 * at the same face so the test does not depend on the other font files. */
static void draw_scene(struct ngui *ui)
{
	static const char *long_label =
		"A long label that has to be truncated: 0123456789 abcdefghij";
	static const char *text =
		"The quick brown fox jumps over the lazy dog 0123456789";

	ngui_fill_rect(ui, rect(0, 0, W, H), ui->theme.bg);
	/* Clipping at the canvas edges and through a pushed clip. */
	ngui_fill_rect(ui, rect(-7, -5, 48, 41), ui->theme.panel);
	ngui_fill_rect(ui, rect(W - 12, H - 9, 40, 30),
		       ui->theme.panel_alt);
	ngui_fill_rect(ui, rect(3, 5, 1, 37), ui->theme.accent);
	ngui_frame(ui, rect(8, 8, 120, 80), ui->theme.border);
	ngui_frame(ui, rect(9, 9, 118, 78), ui->theme.accent);
	ngui_push_clip(ui, rect(20, 20, 80, 50));
	ngui_fill_rect(ui, rect(10, 10, 130, 90), ui->theme.selection);
	ngui_text_px(ui, 12, 28, "Clip & blend: Wg 09", 18,
		     ui->theme.text, 14, 0, 0, 0);
	ngui_pop_clip(ui);
	/* Rounded fills and frames, including asymmetric corners. */
	ngui_fill_round_rect(ui, rect(150, 10, 100, 40), 6, 6, 6, 6,
			     ui->theme.panel_alt);
	ngui_frame_round(ui, rect(150, 60, 100, 40), 8, 4, 8, 4, 2,
			 ui->theme.accent);
	ngui_fill_round_rect(ui, rect(262, 10, 44, 44), 22, 22, 22, 22,
			     ui->theme.button_down);
	ngui_line(ui, 264, 12, 303, 51, ui->theme.text);
	ngui_line(ui, 303, 12, 264, 51, ui->theme.text_dim);
	/* Text paths. */
	ngui_text(ui, 12, 110, text, ui->theme.text);
	ngui_text_ellipsis(ui, rect(12, 130, 150, 18), 12, 130,
			   long_label, ui->theme.text_dim);
	ngui_text_px(ui, 12, 158, "Proportional 14px: AVWTo .,;!", 29,
		     ui->theme.text, 14, 0, 0, 0);
	ngui_text_px(ui, 12, 184, "Size 12", 7, ui->theme.text, 12, 0, 0, 0);
	ngui_text_px(ui, 80, 184, "Bold", 4, ui->theme.text, 16, 1, 0, 0);
	ngui_text_px(ui, 140, 184, "Italic", 6, ui->theme.text, 16, 0, 1, 0);
	ngui_text_px(ui, 200, 184, "Mono", 4, ui->theme.text, 16, 0, 0, 1);
	ngui_text_utf8(ui, 12, 212, "utf8: \xC3\x84\xC3\xA9 \xC3\xBC",
		       ui->theme.text);
	/* A second ellipsis at a width where only the dots fit. */
	ngui_text_ellipsis(ui, rect(12, 232, 22, 18), 12, 232, long_label,
			   ui->theme.text);
}

static double bench_fill(struct ngui *ui)
{
	int i;
	unsigned long long t0 = rdtsc();

	for (i = 0; i < 200; i++)
		ngui_fill_rect(ui, rect(10, 10, 320, 220), ui->theme.panel);
	return (double)(rdtsc() - t0) / 200.0;
}

static double bench_round(struct ngui *ui)
{
	int i;
	unsigned long long t0 = rdtsc();

	for (i = 0; i < 100; i++)
		ngui_fill_round_rect(ui, rect(10, 10, 320, 220), 8, 8, 8, 8,
				     ui->theme.panel);
	return (double)(rdtsc() - t0) / 100.0;
}

static double bench_text(struct ngui *ui)
{
	static const char *s =
		"The quick brown fox jumps over the lazy dog 0123456789";
	int i;
	unsigned long long t0 = rdtsc();

	for (i = 0; i < 100; i++)
		ngui_text_px(ui, 10, 20, s, (unsigned int)strlen(s),
			     ui->theme.text, 14, 0, 0, 0);
	return (double)(rdtsc() - t0) / 100.0;
}

static double bench_width(struct ngui *ui)
{
	static const char *s =
		"The quick brown fox jumps over the lazy dog 0123456789";
	int i;
	unsigned long long t0 = rdtsc();

	for (i = 0; i < 20000; i++)
		(void)ngui_text_width_ui(ui, s);
	return (double)(rdtsc() - t0) / 20000.0;
}

static double bench_ellipsis(struct ngui *ui)
{
	static const char *s =
		"A long label that has to be truncated: 0123456789 abcdefghij";
	int i;
	unsigned long long t0 = rdtsc();

	for (i = 0; i < 2000; i++)
		ngui_text_ellipsis(ui, rect(10, 20, 120, 18), 10, 20, s,
				   ui->theme.text_dim);
	return (double)(rdtsc() - t0) / 2000.0;
}

int main(void)
{
	struct ngui ui;
	struct ufont_face *face;
	unsigned char *data;
	unsigned int len = 0;
	unsigned int crc;

	data = read_file("fonts/sans.ttf", &len);
	if (!data) {
		fprintf(stderr, "cannot read fonts/sans.ttf\n");
		return 1;
	}
	if (test_diff() != 0) {
		fprintf(stderr, "damage diff test failed\n");
		return 1;
	}
	if (test_sprite() != 0) {
		fprintf(stderr, "sprite cache test failed\n");
		return 1;
	}
	face = ufont_face_open_mem(data, len);
	free(data);
	if (!face) {
		fprintf(stderr, "cannot parse fonts/sans.ttf\n");
		return 1;
	}

	memset(&ui, 0, sizeof(ui));
	ui.px = fb;
	ui.w = W;
	ui.h = H;
	ui.theme = ngui_theme_dark;
	ui.font = face;
	ui.font_bold = face;
	ui.font_italic = face;
	ui.font_bold_italic = face;
	ui.font_mono = face;
	ui.font_px = 14;
	ui.nclip = 0;
	ui.win_select = -1;

	if (test_progress(&ui) != 0) {
		fprintf(stderr, "progress shimmer test failed\n");
		return 1;
	}
	if (test_text_area(&ui) != 0) {
		fprintf(stderr, "text-area layout test failed\n");
		return 1;
	}

	/* A non-zero pattern so alpha and partial-coverage blends are checked,
	 * not only opaque stores. */
	memset(fb, 0x5A, sizeof(fb));
	draw_scene(&ui);
	crc = crc32_of((const unsigned char *)fb, sizeof(fb));
	printf("scene crc %08x\n", crc);
	if (SCENE_CRC && crc != SCENE_CRC) {
		fprintf(stderr, "scene changed: expected %08x, got %08x\n",
			SCENE_CRC, crc);
		return 1;
	}

	printf("cycles: fill 320x220 %.0f  round %.0f  text58 %.0f  "
	       "width58 %.0f  ellipsis %.0f\n",
	       bench_fill(&ui), bench_round(&ui), bench_text(&ui),
	       bench_width(&ui), bench_ellipsis(&ui));

	ufont_reset();
	return 0;
}
