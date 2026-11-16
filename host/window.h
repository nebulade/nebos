/* Platform window backend for the host browser harness. */
#ifndef HOST_WINDOW_H
#define HOST_WINDOW_H

#include "syscall.h"
#include "wm_abi.h"

int host_window_open(unsigned int w, unsigned int h, const char *title);
void host_window_close(void);
void *host_window_fb(void);
unsigned int host_window_width(void);
unsigned int host_window_height(void);
void host_window_present(int x, int y, unsigned int w, unsigned int h);
void host_window_pump(unsigned int timeout_ms);
int host_window_pointer(struct win_pointer *out);
int host_window_event(struct win_event *out);
int host_window_scroll(struct win_scroll *out);
int host_window_key(void);
int host_window_screen(unsigned int *w, unsigned int *h);
int host_window_key_wait(unsigned int timeout_ms);
const char *host_window_backend(void);
/* SYS_WIN_SET_CURSOR: enum cursor_shape (cursor_abi.h). */
int host_window_set_cursor(int shape);

/* Active backend (window.c selects by host_opts.headless). */
void host_sdl_close(void);
int host_sdl_open(unsigned int w, unsigned int h, const char *title);
void *host_sdl_fb(void);
unsigned int host_sdl_width(void);
unsigned int host_sdl_height(void);
void host_sdl_present(void);
void host_sdl_pump(unsigned int timeout_ms);
int host_sdl_pointer(struct win_pointer *out);
int host_sdl_event(struct win_event *out);
int host_sdl_scroll(struct win_scroll *out);
int host_sdl_key(void);
int host_sdl_screen(unsigned int *w, unsigned int *h);
int host_sdl_key_wait(unsigned int timeout_ms);
const char *host_sdl_backend(void);
void host_sdl_set_cursor(int shape);

void host_headless_close(void);
int host_headless_open(unsigned int w, unsigned int h, const char *title);
void *host_headless_fb(void);
unsigned int host_headless_width(void);
unsigned int host_headless_height(void);
void host_headless_present(void);
void host_headless_pump(unsigned int timeout_ms);
int host_headless_pointer(struct win_pointer *out);
int host_headless_event(struct win_event *out);
int host_headless_scroll(struct win_scroll *out);
int host_headless_key(void);
int host_headless_screen(unsigned int *w, unsigned int *h);
int host_headless_key_wait(unsigned int timeout_ms);
const char *host_headless_backend(void);

#endif
