/* Platform window backend for the Linux browser harness. */
#ifndef LINUX_WINDOW_H
#define LINUX_WINDOW_H

#include "syscall.h"
#include "wm_abi.h"

int linux_window_open(unsigned int w, unsigned int h, const char *title);
void linux_window_close(void);
void *linux_window_fb(void);
unsigned int linux_window_width(void);
unsigned int linux_window_height(void);
void linux_window_present(int x, int y, unsigned int w, unsigned int h);
void linux_window_pump(unsigned int timeout_ms);
int linux_window_pointer(struct win_pointer *out);
int linux_window_event(struct win_event *out);
int linux_window_scroll(struct win_scroll *out);
int linux_window_key(void);
int linux_window_screen(unsigned int *w, unsigned int *h);
int linux_window_key_wait(unsigned int timeout_ms);
const char *linux_window_backend(void);
/* SYS_WIN_SET_CURSOR: enum cursor_shape (cursor_abi.h). */
int linux_window_set_cursor(int shape);

/* Active backend (window.c selects by linux_opts.headless). */
void linux_sdl_close(void);
int linux_sdl_open(unsigned int w, unsigned int h, const char *title);
void *linux_sdl_fb(void);
unsigned int linux_sdl_width(void);
unsigned int linux_sdl_height(void);
void linux_sdl_present(void);
void linux_sdl_pump(unsigned int timeout_ms);
int linux_sdl_pointer(struct win_pointer *out);
int linux_sdl_event(struct win_event *out);
int linux_sdl_scroll(struct win_scroll *out);
int linux_sdl_key(void);
int linux_sdl_screen(unsigned int *w, unsigned int *h);
int linux_sdl_key_wait(unsigned int timeout_ms);
const char *linux_sdl_backend(void);
void linux_sdl_set_cursor(int shape);

void linux_headless_close(void);
int linux_headless_open(unsigned int w, unsigned int h, const char *title);
void *linux_headless_fb(void);
unsigned int linux_headless_width(void);
unsigned int linux_headless_height(void);
void linux_headless_present(void);
void linux_headless_pump(unsigned int timeout_ms);
int linux_headless_pointer(struct win_pointer *out);
int linux_headless_event(struct win_event *out);
int linux_headless_scroll(struct win_scroll *out);
int linux_headless_key(void);
int linux_headless_screen(unsigned int *w, unsigned int *h);
int linux_headless_key_wait(unsigned int timeout_ms);
const char *linux_headless_backend(void);

#endif
