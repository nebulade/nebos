/* Backend selection for the Linux window. */
#include <unistd.h>

#include "runtime.h"
#include "window.h"

static int open;
static int headless;

int linux_window_open(unsigned int w, unsigned int h, const char *title)
{
	int rv;

	if (open) {
		if ((unsigned int)linux_window_width() == w &&
		    (unsigned int)linux_window_height() == h)
			return 0;
		return -1;
	}
	headless = linux_opts.headless ? 1 : 0;
	rv = headless ? linux_headless_open(w, h, title) :
			linux_sdl_open(w, h, title);
	if (rv == 0)
		open = 1;
	return rv;
}

void linux_window_close(void)
{
	if (!open)
		return;
	if (headless)
		linux_headless_close();
	else
		linux_sdl_close();
	open = 0;
}

void *linux_window_fb(void)
{
	if (!open)
		return 0;
	return headless ? linux_headless_fb() : linux_sdl_fb();
}

unsigned int linux_window_width(void)
{
	if (!open)
		return 0;
	return headless ? linux_headless_width() : linux_sdl_width();
}

unsigned int linux_window_height(void)
{
	if (!open)
		return 0;
	return headless ? linux_headless_height() : linux_sdl_height();
}

void linux_window_present(int x, int y, unsigned int w, unsigned int h)
{
	(void)x;
	(void)y;
	(void)w;
	(void)h;
	if (!open)
		return;
	if (headless)
		linux_headless_present();
	else
		linux_sdl_present();
}

void linux_window_pump(unsigned int timeout_ms)
{
	if (!open) {
		if (timeout_ms)
			usleep(timeout_ms * 1000u);
		return;
	}
	if (headless)
		linux_headless_pump(timeout_ms);
	else
		linux_sdl_pump(timeout_ms);
}

int linux_window_pointer(struct win_pointer *out)
{
	if (!open)
		return -1;
	return headless ? linux_headless_pointer(out) : linux_sdl_pointer(out);
}

int linux_window_event(struct win_event *out)
{
	if (!open)
		return 0;
	return headless ? linux_headless_event(out) : linux_sdl_event(out);
}

int linux_window_scroll(struct win_scroll *out)
{
	if (!open)
		return 0;
	return headless ? linux_headless_scroll(out) : linux_sdl_scroll(out);
}

int linux_window_key(void)
{
	if (!open)
		return 0;
	return headless ? linux_headless_key() : linux_sdl_key();
}

int linux_window_screen(unsigned int *w, unsigned int *h)
{
	if (!open)
		return -1;
	return headless ? linux_headless_screen(w, h) : linux_sdl_screen(w, h);
}

int linux_window_set_cursor(int shape)
{
	if (!open)
		return -1;
	if (!headless)
		linux_sdl_set_cursor(shape);
	return 0;
}

int linux_window_key_wait(unsigned int timeout_ms)
{
	if (!open) {
		linux_window_pump(timeout_ms);
		return 0;
	}
	return headless ? linux_headless_key_wait(timeout_ms) :
			 linux_sdl_key_wait(timeout_ms);
}

const char *linux_window_backend(void)
{
	if (!open)
		return "none";
	return headless ? linux_headless_backend() : linux_sdl_backend();
}
