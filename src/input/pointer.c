#include "pointer.h"
#include "../log.h"

int macrdp_pointer_geometry(const macrdp_capture_info* cap, macrdp_input_geometry* out)
{
	out->out_x = cap->origin_x;
	out->out_y = cap->origin_y;
	out->out_w = cap->log_w > 0 ? cap->log_w : cap->width;
	out->out_h = cap->log_h > 0 ? cap->log_h : cap->height;
	out->surface_w = cap->width;
	out->surface_h = cap->height;
	out->desk_w = 0;
	out->desk_h = 0;
	wlog_info("input: captured display %dx%d pt at (%d,%d), surface %dx%d px", out->out_w,
	          out->out_h, out->out_x, out->out_y, out->surface_w, out->surface_h);
	return 0;
}

static double clampd(double v, double lo, double hi)
{
	return v < lo ? lo : (v > hi ? hi : v);
}

void macrdp_pointer_map(const macrdp_input_geometry* g, int rdp_x, int rdp_y, double* gx,
                        double* gy)
{
	/* Pixel centres: rdp pixel x covers [x, x+1) in surface space. */
	const double sx = g->surface_w > 0 ? (double)g->out_w / g->surface_w : 1.0;
	const double sy = g->surface_h > 0 ? (double)g->out_h / g->surface_h : 1.0;
	double       x = g->out_x + ((double)rdp_x + 0.5) * sx;
	double       y = g->out_y + ((double)rdp_y + 0.5) * sy;
	/* Keep the pointer on the captured display (an edge pixel would otherwise land a
	 * fraction past it, onto a neighbouring display). */
	*gx = clampd(x, g->out_x, g->out_x + g->out_w - 0.01);
	*gy = clampd(y, g->out_y, g->out_y + g->out_h - 0.01);
}
