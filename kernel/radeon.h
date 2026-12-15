/* ATI Radeon (R200 / RV280) hardware cursor. */
#ifndef RADEON_H
#define RADEON_H

/* Called by ati_init() when the active adapter is a Radeon. */
void radeon_init(unsigned int bus, unsigned int dev, unsigned int device_id);
int  radeon_available(void);
/* 2D GUI engine blit backend, NULL when the engine did not come up. */
struct blit_hw;
const struct blit_hw *radeon_blit_hw(void);

/* Hardware cursor (64x64 ARGB8888). */
struct cursor_image;
void radeon_cursor_setup(const struct cursor_image *img);
void radeon_cursor_load(const struct cursor_image *img);
/* (x,y) is the image's top-left and may be negative. */
void radeon_cursor_move(int x, int y);
void radeon_cursor_show(int show);

#endif
