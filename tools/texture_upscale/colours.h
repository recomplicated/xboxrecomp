/*
 * The network's picture with the title's own colours: it may add detail, but shifts colours
 * by a few levels (dark greys turn reddish). This puts back what is off over a few texels
 * and leaves the detail: a correction of each texel brings the title's roughness back too,
 * and looks like a sharpening filter. Alpha stays within what the title has around a texel:
 * leaves get no holes, and clear stays clear (an alpha of 1 where the title has 0 passes its
 * alpha test, and hides what is drawn behind it later). Faint alpha beside an edge goes where
 * it makes the picture cover more than the title's: the same test draws wires thicker.
 * A picture that is soft itself, a glow or a gradient, is drawn larger smoothly instead where
 * the network's strays from it.
 */
#ifndef TEXTURE_UPSCALE_COLOURS_H
#define TEXTURE_UPSCALE_COLOURS_H

#include <stdint.h>

/* The picture for the network to see: where the title's (w x h of RGBA) is clear and one colour
 * all over, black mostly, the colours nearest to it go on. Else the network draws that as the
 * picture's edge, and it darkens. But not where its colours fade to black with its alpha.
 * To free(); NULL: no memory. Any thread. */
uint8_t *own_filled(const uint8_t *own, uint32_t w, uint32_t h);

/* `larger`: 2 w x 2 h of RGBA, changed in place, made of own_filled(); `own`: w x h, the title's. `wrap_x`, `wrap_y`:
 * the picture goes on past its edge from the other side. 0: no memory. Any thread. */
int own_colours(uint8_t *larger, const uint8_t *own, uint32_t w, uint32_t h, int wrap_x,
                int wrap_y);

#endif
