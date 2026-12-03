#ifndef MACRDP_PROGRESSIVE_H
#define MACRDP_PROGRESSIVE_H

#include <stddef.h>
#include <stdint.h>

#include "damage.h" /* macrdp_rect */

/* RemoteFX Progressive codec (internal to the encode subsystem; the public
 * interface is encoder.h). */

typedef struct macrdp_progressive macrdp_progressive;

macrdp_progressive* macrdp_progressive_open(int width, int height);

/* Encode the surface, limited to the damaged region: only the tiles intersecting
 * `rects[0..n)` are compressed (the client keeps the rest), which is what makes a
 * mostly-static screen cheap. `full` (or n<=0) encodes the whole surface — used
 * for forced repaints. The decoder positions tiles by their own coordinates, so
 * the caller still issues a single full-surface SurfaceCommand.
 * 0 = new data (sets out/out_len), >0 = no change, <0 = error. */
int macrdp_progressive_frame(macrdp_progressive* p, const uint8_t* bgrx, int stride,
                             const macrdp_rect* rects, int n, int full, const uint8_t** out,
                             size_t* out_len);

void macrdp_progressive_close(macrdp_progressive* p);

#endif /* MACRDP_PROGRESSIVE_H */
