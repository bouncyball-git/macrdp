#ifndef MACRDP_GFX_H
#define MACRDP_GFX_H

#include "peer.h"

/* RDPGFX server channel lifecycle. See docs/PLAN.md §5/§7 Phase 2 — in
 * particular the v8.1 caps clamp that avoids the MS mobile-client 0xD06 abort. */

/* Create + initialize the RDPGFX server context. Call from PostConnect. */
BOOL macrdp_gfx_init(macrdp_peer_context* ctx);

/* Open the GFX dynamic channel; safe to call repeatedly (only acts once, when
 * drdynvc has reached the READY state). */
BOOL macrdp_gfx_open(macrdp_peer_context* ctx);

/* Rebuild the surface at the current ctx->cap_w/cap_h after a host resolution
 * change (DeleteSurface + ResetGraphics + CreateSurface + Map). Call once the
 * client has reactivated at the new desktop size. */
BOOL macrdp_gfx_resize(macrdp_peer_context* ctx);

/* Recompute the streamed view for ctx->view_mode against a capw x caph capture:
 * fills ctx->surfaces/n_surfaces (regions in capture coords), the view origin
 * (ctx->view_x/y) and the client desktop size (ctx->cap_w/cap_h). view_mode 0 = the
 * whole desktop (one surface per monitor); 1..N = cropped to that monitor. An
 * out-of-range monitor falls back to the whole desktop. */
void macrdp_gfx_set_view(macrdp_peer_context* ctx, int capw, int caph);

/* Tear down the RDPGFX server context. */
void macrdp_gfx_uninit(macrdp_peer_context* ctx);

#endif /* MACRDP_GFX_H */
