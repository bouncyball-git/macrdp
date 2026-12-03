#ifndef MACRDP_CAPTURE_H
#define MACRDP_CAPTURE_H

#include <stdint.h>

#include "../encode/damage.h" /* macrdp_rect */

/* macOS capture subsystem: a ScreenCaptureKit SCStream of one display → BGRx
 * frames + compositor dirty rects + the system cursor. See docs/PLAN.md §4. */

typedef struct macrdp_capture macrdp_capture;

typedef struct
{
	int width, height;       /* captured pixel size */
	int origin_x, origin_y;  /* display's global position in points (may be negative) */
	int log_w, log_h;        /* display's size in points (pixels / backing scale) */
} macrdp_capture_info;

/* Cursor state (system cursor shape + position), for forwarding as RDP pointer
 * updates. pos_seq/shape_seq let the consumer detect a move / reshape without
 * holding any lock — re-read when either changes. */
typedef struct
{
	int      present;        /* a cursor has been reported at least once */
	int      x, y;           /* position in captured pixels */
	int      hot_x, hot_y;   /* hotspot within the shape */
	int      width, height;  /* current shape dimensions */
	uint64_t pos_seq;        /* bumps on every position change */
	uint64_t shape_seq;      /* bumps on every shape (bitmap) change */
} macrdp_cursor_state;

/* Open a capture of the display whose UUID is `prefer_uuid` (NULL/"" or not found =
 * the main display). Blocks until the first frame arrives. Returns NULL if Screen
 * Recording permission is missing or no display can be captured. */
macrdp_capture* macrdp_capture_open(const char* prefer_uuid);
void            macrdp_capture_info_get(macrdp_capture* cap, macrdp_capture_info* info);
/* Returns 0 on a fresh frame, >0 for no-change, <0 on error. */
int             macrdp_capture_grab(macrdp_capture* cap, const uint8_t** bgrx, int* stride);
/* Compositor damage rects for the most recent grab (out[0..n)); *full means
 * repaint the whole surface. Call right after a 0-return grab. */
int  macrdp_capture_damage(macrdp_capture* cap, macrdp_rect* out, int max, int* full);
/* Force the next grab to deliver a full-surface frame (e.g. a new client connecting
 * onto an idle screen), so the first paint isn't gated on compositor damage. */
void macrdp_capture_request_full(macrdp_capture* cap);
/* Re-deliver the current frame on the next grab even if unchanged, without forcing
 * a full repaint — for answering a client RefreshRect on a static screen (the caller
 * supplies the region to encode). */
void macrdp_capture_redeliver(macrdp_capture* cap);
/* Pause (active=0) or resume (active=1) the capture. Paused stops the SCStream
 * (no frames, no recording indicator) but keeps its configuration, so resume is
 * cheap. Used to idle the capture between client connections. */
void macrdp_capture_set_active(macrdp_capture* cap, int active);

/* Render the cursor shape at `px_per_pt` pixels per point — the density the client
 * sees the display at (a downscaled view needs a smaller cursor). 0 = the capture's
 * own density. Takes effect on the next cursor poll (shape_seq bumps). */
void macrdp_capture_set_cursor_scale(macrdp_capture* cap, double px_per_pt);

/* Snapshot the current cursor position/metadata (cheap; safe to call every poll). */
void macrdp_capture_cursor(macrdp_capture* cap, macrdp_cursor_state* out);
/* Copy the current cursor shape as packed BGRA (top-down, width*height*4) into dst.
 * Returns bytes written, or 0 if there's no shape or dst is too small. */
int  macrdp_capture_cursor_shape(macrdp_capture* cap, uint8_t* dst, int dst_cap);
void macrdp_capture_close(macrdp_capture* cap);

#endif /* MACRDP_CAPTURE_H */
