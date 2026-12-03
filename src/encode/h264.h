#ifndef MACRDP_H264_H
#define MACRDP_H264_H

#include <stdint.h>

#include <freerdp/channels/rdpgfx.h>

/* AVC420 / H.264 codec (internal to the encode subsystem; public interface is
 * encoder.h). libavcodec with VideoToolbox (hardware) or x264 (software). */

#include <stdbool.h>

#include "encoder.h" /* macrdp_h264_encoder */

typedef struct macrdp_h264 macrdp_h264;

/* Whether an H.264 encoder (the `enc` backend, AUTO = first that works) can be
 * opened at width x height. Used to decide whether to negotiate AVC420, so the
 * confirmed codec never diverges from what the session can stream. */
bool macrdp_h264_available(int width, int height, macrdp_h264_encoder enc);

/* Pay the encoder's one-time, mostly process-global init cost (HW driver/context/
 * JIT, triggered by the first encode) up front at startup, so the first client's
 * connect doesn't stall on it. Best-effort: silently does nothing if open fails. */
void macrdp_h264_prewarm(int width, int height, macrdp_h264_encoder enc);

/* Open an H.264 encoder. bitrate_kbps <= 0 selects an automatic, resolution-
 * scaled bitrate; `enc` selects the backend (AUTO tries VideoToolbox → x264).
 * Returns NULL if no backend could be opened. */
macrdp_h264* macrdp_h264_open(int width, int height, int bitrate_kbps, macrdp_h264_encoder enc);

/* Encode one full-frame BGRx buffer into an AVC420 bitmap stream (H.264 data +
 * region metablock). *out is valid until the next frame/close. Returns 0 on a
 * new frame, >0 if there was no new data, <0 on error. */
int macrdp_h264_frame(macrdp_h264* h, const uint8_t* bgrx, int stride,
                      RDPGFX_AVC420_BITMAP_STREAM* out);

void macrdp_h264_close(macrdp_h264* h);

#endif /* MACRDP_H264_H */
