#ifndef MACRDP_POINTER_H
#define MACRDP_POINTER_H

#include "capture/capture.h"
#include "input/input.h"

/* RDP coordinates → global CoreGraphics coordinates (points). See docs/PLAN.md §4. */

/* Fill the input geometry from the capture: the captured display's point rectangle
 * and the surface (pixel) size. Returns 0. */
int macrdp_pointer_geometry(const macrdp_capture_info* cap, macrdp_input_geometry* out);

/* Map an RDP surface coordinate into global points, clamped to the captured view. */
void macrdp_pointer_map(const macrdp_input_geometry* g, int rdp_x, int rdp_y, double* gx,
                        double* gy);

#endif /* MACRDP_POINTER_H */
