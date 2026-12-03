#ifndef MACRDP_CLIP_H
#define MACRDP_CLIP_H

#include <freerdp/freerdp.h>
#include <winpr/synch.h>

/* Bidirectional clipboard bridge: the CLIPRDR server channel (over the peer's
 * `vcm`) glued to the macOS pasteboard (pboard.m). Both are driven on the peer
 * thread — macrdp_clip_get_handles() hands the loop the channel event, and
 * macrdp_clip_pump() services it and polls the pasteboard for local changes. */

typedef struct macrdp_clip macrdp_clip;

/* Open the CLIPRDR channel and attach to the local pasteboard. Returns NULL if the
 * channel can't open (clipboard then absent, non-fatal to the session). */
macrdp_clip* macrdp_clip_open(HANDLE vcm, rdpContext* rdpcontext);

/* Append this subsystem's wait handles (the CLIPRDR channel event) to out[0..max).
 * Returns the number appended. */
int macrdp_clip_get_handles(macrdp_clip* c, HANDLE* out, int max);

/* Service the channel + pasteboard once (call each loop tick / when a handle fires).
 * Returns <0 if a connection died (caller should drop clipboard). */
int macrdp_clip_pump(macrdp_clip* c);

void macrdp_clip_close(macrdp_clip* c);

#endif /* MACRDP_CLIP_H */
