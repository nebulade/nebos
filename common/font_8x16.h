/* 8x16 bitmap font: 256 chars, 16 bytes each (one byte per row, MSB left).
   Shared by the ring-3 window/terminal renderers and the kernel's early boot
   console; fbtext and panic keep font_8x8. */
#ifndef FONT_8X16_H
#define FONT_8X16_H

#define FONT_8X16_CHARS  256
#define FONT_8X16_ROWS   16

extern const unsigned char font_8x16[FONT_8X16_CHARS * FONT_8X16_ROWS];

#endif
