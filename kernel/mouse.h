#ifndef MOUSE_H
#define MOUSE_H

void mouse_init(void);
void mouse_poll_update(void);
/* IRQ12 handler: PS/2 AUX data, used when a hardware cursor is active. */
void mouse_irq(void);

int mouse_is_present(void);
/* 1 when a PS/2 mouse was detected; the protocol accessors below are
   PS/2-specific (the USB backend lives in usbhid.h). */
int mouse_ps2_present(void);
int mouse_streaming_enabled(void);
/* 1 while the PS/2 mouse driver owns AUX bytes (init probe or streaming). */
int mouse_ps2_owns_aux(void);
/* 1 while mouse_init() owns the controller (IRQ1 must not read it). */
int mouse_ps2_init_active(void);
unsigned int mouse_device_id(void);
int mouse_cursor_visible(void);
/* Active cursor backend: 0 = software, 1 = Cirrus, 2 = Radeon, 3 = Intel. */
int mouse_cursor_backend(void);
/* Human-readable form of the above ("software", "nvidia hw", ...). */
const char *mouse_cursor_backend_name(void);
unsigned int mouse_packet_size(void);

/* Current cursor position (hotspot) in framebuffer pixels. */
unsigned int mouse_get_x(void);
unsigned int mouse_get_y(void);
/* Button state bitmask: bit0 = left, bit1 = right, bit2 = middle. */
unsigned int mouse_buttons_state(void);
/* Consume accumulated wheel/touchpad scroll in pixels.  Positive dy means
 * later content (a wheel-down event under natural scrolling). */
void mouse_scroll_take(int *dx, int *dy);
/* Restore the saved background under the cursor (erase the cursor). Call
   before a scene redraw so mouse_redraw_cursor() re-saves a clean background. */
void mouse_cursor_erase(void);
/* Re-save the region under the cursor and redraw it on top (after the WM
   redraws windows underneath a stationary cursor). */
void mouse_redraw_cursor(void);

/* While a WM frame owns the shadow buffer, movement must update the position
 * and buttons without drawing a software cursor underneath the frame.  The
 * WM erases/redraws the cursor itself at BEGIN/PRESENT. */
void mouse_set_auto_draw(int on);

/* Cursor shape (enum cursor_shape, include/cursor_abi.h).  The WM server
 * resolves the shape under the pointer on every poll; an unknown value
 * selects CURSOR_DEFAULT.  Animated shapes advance from mouse_poll_update. */
void mouse_set_shape(int shape);
int mouse_get_shape(void);
/* Re-fetch the current image after kernel/cursor.c (re)loaded the bundle. */
void mouse_cursor_reload(void);

#endif
