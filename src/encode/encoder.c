#include <stdlib.h>
#include <string.h>

#include "clearcodec.h"
#include "encoder.h"
#include "h264.h"
#include "progressive.h"

macrdp_h264_encoder macrdp_h264_encoder_from_string(const char* s)
{
	if (s)
	{
		if (strcmp(s, "videotoolbox") == 0 || strcmp(s, "vt") == 0)
			return MACRDP_H264_VIDEOTOOLBOX;
		if (strcmp(s, "x264") == 0)
			return MACRDP_H264_X264;
	}
	return MACRDP_H264_AUTO;
}

macrdp_codec_pref macrdp_codec_pref_from_string(const char* s)
{
	if (s && (strcmp(s, "clear") == 0 || strcmp(s, "clearcodec") == 0 ||
	          strcmp(s, "lossless") == 0))
		return MACRDP_CODEC_PREF_CLEAR;
	if (s && (strcmp(s, "no-avc") == 0 || strcmp(s, "noavc") == 0 ||
	          strcmp(s, "progressive") == 0))
		return MACRDP_CODEC_PREF_NO_AVC;
	return MACRDP_CODEC_PREF_AUTO; /* incl. "auto" and "avc": full-frame AVC420 */
}

/* Dispatches the public encoder interface to the per-codec implementations
 * (progressive.c / h264.c). */
struct macrdp_encoder
{
	macrdp_codec codec;
	union
	{
		macrdp_progressive* prog;
		macrdp_h264*        h264;
		macrdp_clearcodec*  clear;
	} u;
	RDPGFX_AVC420_BITMAP_STREAM avc420;  /* filled per-frame for AVC420 */
	macrdp_cc_out*              ccout;   /* scratch for the ClearCodec rects path */
	int                         ccout_n; /* allocated ccout slots */
};

macrdp_encoder* macrdp_encoder_open(macrdp_codec codec, int width, int height, int bitrate_kbps,
                                    macrdp_h264_encoder h264_enc)
{
	struct macrdp_encoder* enc = calloc(1, sizeof(*enc));
	if (!enc)
		return NULL;
	enc->codec = codec;

	BOOL ok;
	switch (codec)
	{
		case MACRDP_CODEC_AVC420:
			enc->u.h264 = macrdp_h264_open(width, height, bitrate_kbps, h264_enc);
			ok = enc->u.h264 != NULL; /* caller falls back to progressive */
			break;
		case MACRDP_CODEC_CLEARCODEC:
			enc->u.clear = macrdp_clearcodec_open(width, height);
			ok = enc->u.clear != NULL;
			break;
		default:
			enc->u.prog = macrdp_progressive_open(width, height);
			ok = enc->u.prog != NULL;
			break;
	}
	if (!ok)
	{
		free(enc);
		return NULL;
	}
	return enc;
}

int macrdp_encoder_frame(macrdp_encoder* enc, const uint8_t* bgrx, int stride,
                         const macrdp_rect* rects, int n, int full, macrdp_encoded_frame* out)
{
	if (enc->codec == MACRDP_CODEC_AVC420)
	{
		/* H.264 handles temporal redundancy itself; the damage region is irrelevant. */
		int rc = macrdp_h264_frame(enc->u.h264, bgrx, stride, &enc->avc420);
		if (rc != 0)
			return rc;
		out->codec_id = RDPGFX_CODECID_AVC420;
		out->data = enc->avc420.data;
		out->length = enc->avc420.length;
		out->extra = &enc->avc420;
		return 0;
	}

	const uint8_t* data = NULL;
	size_t         len = 0;
	int            rc;
	if (enc->codec == MACRDP_CODEC_CLEARCODEC)
	{
		rc = macrdp_clearcodec_frame(enc->u.clear, bgrx, stride, &data, &len);
		if (rc != 0)
			return rc;
		out->codec_id = RDPGFX_CODECID_CLEARCODEC;
	}
	else
	{
		/* Progressive: compress only the damaged tiles (huge win on a near-static
		 * screen); `full`/no-damage falls back to the whole surface. */
		rc = macrdp_progressive_frame(enc->u.prog, bgrx, stride, rects, n, full, &data, &len);
		if (rc != 0)
			return rc;
		out->codec_id = RDPGFX_CODECID_CAPROGRESSIVE;
	}
	out->data = data;
	out->length = len;
	out->extra = NULL;
	return 0;
}

int macrdp_encoder_supports_damage(const macrdp_encoder* enc)
{
	return enc->codec == MACRDP_CODEC_CLEARCODEC;
}

int macrdp_encoder_frame_rects(macrdp_encoder* enc, const uint8_t* bgrx, int stride,
                               const macrdp_rect* rects, int n, macrdp_encoded_frame* out)
{
	if (enc->codec != MACRDP_CODEC_CLEARCODEC || n <= 0)
		return -1;

	if (n > enc->ccout_n)
	{
		macrdp_cc_out* p = realloc(enc->ccout, (size_t)n * sizeof(*p));
		if (!p)
			return -1;
		enc->ccout = p;
		enc->ccout_n = n;
	}

	if (macrdp_clearcodec_frame_rects(enc->u.clear, bgrx, stride, rects, n, enc->ccout) != 0)
		return -1;

	for (int i = 0; i < n; i++)
	{
		out[i].codec_id = RDPGFX_CODECID_CLEARCODEC;
		out[i].data = enc->ccout[i].data;
		out[i].length = enc->ccout[i].length;
		out[i].extra = NULL;
	}
	return 0;
}

void macrdp_encoder_close(macrdp_encoder* enc)
{
	if (!enc)
		return;
	switch (enc->codec)
	{
		case MACRDP_CODEC_AVC420: macrdp_h264_close(enc->u.h264); break;
		case MACRDP_CODEC_CLEARCODEC: macrdp_clearcodec_close(enc->u.clear); break;
		default: macrdp_progressive_close(enc->u.prog); break;
	}
	free(enc->ccout);
	free(enc);
}
