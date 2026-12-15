/* Cirrus Logic GD5446 hardware acceleration (BitBLT engine). */
#ifndef CIRRUS_H
#define CIRRUS_H

struct blit_hw;
struct surface;

void cirrus_init(unsigned int bus, unsigned int dev);
int  cirrus_available(void);
const struct blit_hw *cirrus_blit_hw(void);

/* Fill/copy rectangles in a VRAM target surface (vram != 0).  Return 0 on
 * success, -1 if the geometry or engine state is not supported. */
int cirrus_fill_surface(const struct surface *t, unsigned int x,
			unsigned int y, unsigned int w, unsigned int h,
			unsigned int rgb);
int cirrus_copy_rect(const struct surface *dt, unsigned int dx,
		     unsigned int dy, const struct surface *st,
		     unsigned int sx, unsigned int sy,
		     unsigned int w, unsigned int h);

/* Hardware cursor (32x32). */
struct cursor_image;
void cirrus_cursor_setup(const struct cursor_image *img);
void cirrus_cursor_load(const struct cursor_image *img);
/* (x,y) is the image's top-left; negative values are clamped to 0. */
void cirrus_cursor_move(int x, int y);
void cirrus_cursor_show(int show);

#endif
