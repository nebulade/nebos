/* Fast division by 255 for alpha blending (x <= 65534).
 *
 * The blend paths are built with -Os (the pack and user image windows are
 * size-limited), and at -Os GCC compiles a constant /255 into a hardware
 * DIV/IDIV instead of the magic-number multiply it uses at -O2.  A Pentium's
 * integer divide is ~40 cycles and not pipelined, so an antialiased glyph
 * pixel (three channels) spent ~120 cycles in divisions alone.  This exact
 * form is three cheap ALU operations:
 *
 *   (x + 1 + (x >> 8)) >> 8  == x / 255   for 0 <= x <= 65534
 *
 * which covers every s*a + d*(255-a) + 127 product of two 8-bit values.
 */
#ifndef DIV255_H
#define DIV255_H

static inline unsigned int div255(unsigned int x)
{
	return (x + 1u + (x >> 8)) >> 8;
}

#endif
