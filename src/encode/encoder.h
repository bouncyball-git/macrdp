#ifndef MACRDP_ENCODER_H
#define MACRDP_ENCODER_H

#include <stddef.h>
#include <stdint.h>

#include <freerdp/channels/rdpgfx.h>

#include "damage.h" /* macrdp_rect */

/* Encode subsystem. Several codecs share one interface (docs/PLAN.md §6, §7):
 *  - RemoteFX Progressive (RDPGFX 0x0009) for clients that disable AVC (mobile).
 *  - AVC420 / H.264 (RDPGFX 0x000B) for desktop clients, via FreeRDP's
 *    libavcodec (VideoToolbox hardware encoder, x264 as the software fallback).
 *  - ClearCodec (RDPGFX 0x0008) — lossless, pixel-perfect text/UI. Our own
 *    encoder (clearcodec.c); FreeRDP ships only a decoder. Operator-selected,
 *    since full-frame ClearCodec is large on photographic content. */

typedef enum
{
	MACRDP_CODEC_PROGRESSIVE,
	MACRDP_CODEC_AVC420,
	MACRDP_CODEC_CLEARCODEC,
} macrdp_codec;

/* H.264 backend preference (AVC420 only). AUTO tries VideoToolbox → x264. */
typedef enum
{
	MACRDP_H264_AUTO,
	MACRDP_H264_VIDEOTOOLBOX,
	MACRDP_H264_X264,
} macrdp_h264_encoder;

/* Parse "auto"/"videotoolbox"/"x264" (defaults to AUTO on anything else). */
macrdp_h264_encoder macrdp_h264_encoder_from_string(const char* s);

/* Operator codec preference (negotiation policy, not the wire codec itself).
 * AUTO = AVC420 when a local H.264 backend exists, else Progressive (the mobile
 * fallback). CLEAR = force lossless ClearCodec for pixel-perfect text. */
typedef enum
{
	MACRDP_CODEC_PREF_AUTO,   /* full-frame AVC420 when available, else Progressive */
	MACRDP_CODEC_PREF_CLEAR,  /* force lossless ClearCodec (damage-tracked) */
	MACRDP_CODEC_PREF_NO_AVC, /* never AVC/H.264 — force RemoteFX Progressive */
} macrdp_codec_pref;

/* Parse "auto"/"clear"/"no-avc" (anything else, incl. "avc", → AUTO). */
macrdp_codec_pref macrdp_codec_pref_from_string(const char* s);

/* One encoded frame, ready to drop into an RDPGFX_SURFACE_COMMAND. */
typedef struct
{
	uint32_t       codec_id; /* RDPGFX_CODECID_* */
	const uint8_t* data;     /* owned by the encoder; valid until the next frame */
	size_t         length;
	void*          extra; /* &RDPGFX_AVC420_BITMAP_STREAM for AVC420, else NULL */
} macrdp_encoded_frame;

typedef struct macrdp_encoder macrdp_encoder;

/* Open an encoder for `codec` at the given surface size. bitrate_kbps <= 0 means
 * automatic; `h264_enc` selects the AVC420 backend (ignored by Progressive).
 * Returns NULL on failure. */
macrdp_encoder* macrdp_encoder_open(macrdp_codec codec, int width, int height, int bitrate_kbps,
                                    macrdp_h264_encoder h264_enc);

/* Encode one BGRx surface. `rects[0..n)` are the damaged regions and `full` forces
 * a whole-surface encode; Progressive uses them to compress only the changed tiles
 * (one stream, still one full-surface SurfaceCommand). AVC420 ignores them (H.264
 * does its own temporal compression). Returns 0 with *out filled on success, >0 if
 * there was no new data, <0 on error. */
int macrdp_encoder_frame(macrdp_encoder* enc, const uint8_t* bgrx, int stride,
                         const macrdp_rect* rects, int n, int full, macrdp_encoded_frame* out);

/* Encode `n` damage rects at once (the damage path, docs/MULTICODEC.md P2a),
 * filling out[0..n) — each out->data is encoder-owned and valid until the next
 * call; out->extra is NULL. Large frames are encoded across worker threads. Only
 * ClearCodec supports this; other codecs return <0. */
int macrdp_encoder_frame_rects(macrdp_encoder* enc, const uint8_t* bgrx, int stride,
                               const macrdp_rect* rects, int n, macrdp_encoded_frame* out);

/* Whether the active codec supports the per-rect damage path (ClearCodec only). */
int macrdp_encoder_supports_damage(const macrdp_encoder* enc);

void macrdp_encoder_close(macrdp_encoder* enc);

#endif /* MACRDP_ENCODER_H */
