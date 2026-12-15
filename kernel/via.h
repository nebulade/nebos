/* VIA UniChrome / Chrome9 2D engine (viafb hw_bitblt_1 chips). */
#ifndef VIA_H
#define VIA_H

struct blit_hw;
struct surface;

void via_init(unsigned int bus, unsigned int dev, unsigned int device_id);
const struct blit_hw *via_blit_hw(void);
int via_available(void);

int via_fill_surface(const struct surface *t, unsigned int x,
		     unsigned int y, unsigned int w, unsigned int h,
		     unsigned int rgb);
int via_copy_rect(const struct surface *dt, unsigned int dx,
		  unsigned int dy, const struct surface *st,
		  unsigned int sx, unsigned int sy,
		  unsigned int w, unsigned int h);

#endif
