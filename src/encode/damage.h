#ifndef MACRDP_DAMAGE_H
#define MACRDP_DAMAGE_H

/* A changed rectangle of the surface. The damage itself comes from
 * ScreenCaptureKit's per-frame dirty rects (see capture/sck.m) rather than a CPU
 * diff — the capture accumulates it and the session sends only those rects via
 * ClearCodec. This header just defines the shared rect type. */

typedef struct
{
	int x, y, w, h;
} macrdp_rect;

#endif /* MACRDP_DAMAGE_H */
