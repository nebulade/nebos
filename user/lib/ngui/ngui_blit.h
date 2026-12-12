/* Private interface between ngui.c (drawing logic, -Os) and ngui_blit.c
 * (the hot loops, -O2).  Not a public toolkit header. */
#ifndef NGUI_BLIT_H
#define NGUI_BLIT_H

#include "ngui.h"

void ngui_fill_span(unsigned short *p, int n, unsigned short color);

int ngui_diff_rect(const unsigned short *cur, const unsigned short *prev,
		   int w, int h, struct ngui_rect *out);

const unsigned char *ngui_sprite_get(enum app_icon icon, int size,
				     const unsigned char *src);
void ngui_blit_sprite(unsigned short *dst, int dw, int dh, int x, int y,
		      const unsigned char *sp, int size,
		      int cx, int cy, int cw, int ch);
void ngui_sprite_reset(void);

#endif
