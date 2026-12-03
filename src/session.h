#ifndef MACRDP_SESSION_H
#define MACRDP_SESSION_H

#include <stdint.h>

#include <freerdp/server/rdpgfx.h>

#include "capture/capture.h"
#include "encode/encoder.h"

/* The capture→encode→send loop for one streaming peer. Grabs a frame from the
 * (shared) capture, RemoteFX-Progressive encodes it, and ships it over RDPGFX
 * as a surface frame command. See docs/PLAN.md §5/§7 Phase 4. */

typedef struct macrdp_session macrdp_session;

/* Max surfaces we stream to (one per monitor when the grab is the whole desktop). */
#define MACRDP_MAX_SURFACES 16

/* One GFX surface and the region of the capture it shows. A single-output grab uses
 * one region covering the whole capture; a whole-desktop grab uses one per monitor,
 * so an idle monitor costs no encode at all. */
typedef struct
{
	uint16_t surface_id;
	int      x, y, w, h;   /* source region within the capture buffer */
	int      tw, th;       /* encoded/surface size; == w,h means no scaling */
} macrdp_surface_region;

/* Start streaming the capture to `n_regions` surfaces on `gfx` using `codec` (falls
 * back to Progressive if AVC420 can't be opened). Each region gets its own encoder
 * sized to it. Neither cap nor gfx is owned. Returns NULL on failure. */
macrdp_session* macrdp_session_start(macrdp_capture* cap, RdpgfxServerContext* gfx,
                                     const macrdp_surface_region* regions, int n_regions,
                                     macrdp_codec codec, int bitrate_kbps,
                                     macrdp_h264_encoder h264_enc);

/* Grab + encode + send one frame. Returns 0 if a frame was sent, >0 if there
 * was nothing to send (throttled or no new frame), <0 on error. */
int macrdp_session_tick(macrdp_session* s);

/* Record a client FrameAcknowledge (flow control). */
void macrdp_session_ack(macrdp_session* s, uint32_t frame_id);

/* Client sent SUSPEND_FRAME_ACKNOWLEDGEMENT (it will no longer ack frames, as MS
 * mobile clients do). Stop gating on acks so the stream doesn't freeze. */
void macrdp_session_suspend_acks(macrdp_session* s);

/* Force the next tick to deliver a full-surface frame (e.g. after the client
 * resumes output following a Suppress Output / minimize). */
void macrdp_session_request_full(macrdp_session* s);

/* Repaint specific regions on the next tick (client RefreshRect): encodes just
 * these rects (plus any compositor damage) from the current frame, re-delivering it
 * if the screen is static. Cheap — a 1-tile request costs ~one tile. */
void macrdp_session_request_rects(macrdp_session* s, const macrdp_rect* rects, int n);

void macrdp_session_stop(macrdp_session* s);

#endif /* MACRDP_SESSION_H */
