#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <libavcodec/avcodec.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
#include <libswscale/swscale.h>

#include <freerdp/channels/rdpgfx.h>

#include "../log.h"
#include "h264.h"

/* AVC420 / H.264 via libavcodec directly: VideoToolbox (Apple's hardware encoder,
 * h264_videotoolbox) with libx264 as the software fallback. Produces an Annex-B
 * bitstream + a single full-frame RDPGFX metablock; the RDPGFX server serializes
 * the wire format. BGRx is converted to NV12/YUV420P with swscale. */

/* How long to wait for VideoToolbox's asynchronous output after submitting a
 * frame. VT encodes on its own queue and libavcodec only returns the packet when
 * it is already done, so without a short wait every packet would trail one frame
 * behind (the screen's final state appearing only on the next change). */
#define MACRDP_VT_WAIT_US 40000

struct macrdp_h264
{
	AVCodecContext*    enc;
	struct SwsContext* sws;
	AVFrame*           sw;  /* NV12/YUV420P software frame (swscale target) */
	AVPacket*          pkt; /* current encoded packet (valid until next frame) */
	int                width, height;
	int64_t            pts;
	bool               have_pkt;
	bool               async; /* VideoToolbox: poll for the packet after send */

	/* Stable single-region metablock (no per-frame alloc; never free_h264_metablock'd). */
	RECTANGLE_16              region;
	RDPGFX_H264_QUANT_QUALITY qq;
};

/* Backend candidates in preference order. */
struct backend
{
	const char* name;
	bool        async;
};

static const struct backend* backend_list(macrdp_h264_encoder enc, size_t* n)
{
	static const struct backend vt = { "h264_videotoolbox", true };
	static const struct backend x264 = { "libx264", false };
	static const struct backend autolist[] = { { "h264_videotoolbox", true },
		                                       { "libx264", false } };
	switch (enc)
	{
		case MACRDP_H264_VIDEOTOOLBOX: *n = 1; return &vt;
		case MACRDP_H264_X264: *n = 1; return &x264;
		case MACRDP_H264_AUTO:
		default: *n = sizeof(autolist) / sizeof(autolist[0]); return autolist;
	}
}

static UINT32 auto_bitrate(int w, int h)
{
	/* ~0.15 bits/pixel/frame at 30fps — high enough for sharp screen-content text. */
	return (UINT32)((uint64_t)w * (uint64_t)h * 30 * 3 / 20);
}

/* Try to open one backend; on success fills h->enc and returns 0. */
static int try_backend(struct macrdp_h264* h, const struct backend* b, int bitrate_kbps)
{
	const AVCodec* codec = avcodec_find_encoder_by_name(b->name);
	if (!codec)
		return -1;

	AVCodecContext* ctx = avcodec_alloc_context3(codec);
	if (!ctx)
		return -1;

	const bool x264 = strcmp(b->name, "libx264") == 0;
	ctx->width = h->width;
	ctx->height = h->height;
	ctx->time_base = (AVRational){ 1, 30 };
	ctx->framerate = (AVRational){ 30, 1 };
	ctx->bit_rate = (bitrate_kbps > 0) ? (int64_t)bitrate_kbps * 1000
	                                   : (int64_t)auto_bitrate(h->width, h->height);
	ctx->gop_size = 60;
	ctx->max_b_frames = 0; /* low latency, no reordering */
	ctx->pix_fmt = x264 ? AV_PIX_FMT_YUV420P : AV_PIX_FMT_NV12;

	/* Low-latency, screen-content tuning per backend (best-effort options). */
	if (x264)
	{
		av_opt_set(ctx->priv_data, "preset", "veryfast", 0);
		av_opt_set(ctx->priv_data, "tune", "zerolatency", 0);
	}
	else
	{
		/* Hardware only (no silent software fallback inside VT), real-time rate
		 * control, speed over size, no frame reordering. */
		av_opt_set_int(ctx->priv_data, "allow_sw", 0, 0);
		av_opt_set_int(ctx->priv_data, "realtime", 1, 0);
		av_opt_set_int(ctx->priv_data, "prio_speed", 1, 0);
		av_opt_set(ctx->priv_data, "profile", "high", 0);
	}

	if (avcodec_open2(ctx, codec, NULL) < 0)
	{
		avcodec_free_context(&ctx);
		return -1;
	}

	h->enc = ctx;
	h->async = b->async;
	return 0;
}

static struct macrdp_h264* h264_try_open(int width, int height, int bitrate_kbps,
                                         macrdp_h264_encoder enc)
{
	struct macrdp_h264* h = calloc(1, sizeof(*h));
	if (!h)
		return NULL;
	h->width = width;
	h->height = height;

	size_t               n = 0;
	const struct backend* list = backend_list(enc, &n);
	const struct backend* chosen = NULL;
	for (size_t i = 0; i < n; i++)
	{
		if (try_backend(h, &list[i], bitrate_kbps) == 0)
		{
			chosen = &list[i];
			break;
		}
	}
	if (!chosen)
	{
		macrdp_h264_close(h);
		return NULL;
	}

	/* BGRx → the encoder's input format (NV12 for VideoToolbox, YUV420P for x264). */
	const enum AVPixelFormat sw_fmt = h->enc->pix_fmt;
	h->sws = sws_getContext(width, height, AV_PIX_FMT_BGR0, width, height, sw_fmt, SWS_BILINEAR,
	                        NULL, NULL, NULL);
	h->sw = av_frame_alloc();
	h->pkt = av_packet_alloc();
	if (!h->sws || !h->sw || !h->pkt)
	{
		macrdp_h264_close(h);
		return NULL;
	}
	h->sw->format = sw_fmt;
	h->sw->width = width;
	h->sw->height = height;
	if (av_frame_get_buffer(h->sw, 0) < 0)
	{
		macrdp_h264_close(h);
		return NULL;
	}

	wlog_info("h264: %dx%d via %s, %s %lld kbps @ 30fps", width, height, chosen->name,
	          chosen->async ? "HW(VideoToolbox)" : "SW(x264)", (long long)(h->enc->bit_rate / 1000));
	return h;
}

bool macrdp_h264_available(int width, int height, macrdp_h264_encoder enc)
{
	if (width <= 0 || height <= 0)
		return false;

	/* The only reliable availability test is to open a real encoder, but that probe
	 * (hardware session init) costs ~100-300ms and runs in-band during GFX caps
	 * negotiation. The result is fixed for a given (size, backend) over the server's
	 * lifetime, so memoize it — otherwise every connection opens the encoder twice (once
	 * here, once for the actual session) and the client's initial black screen drags.
	 * Single capture geometry + single-threaded probe path make a plain static safe. */
	static int                 cached = -1; /* -1 unknown, 0 no, 1 yes */
	static int                 c_w, c_h;
	static macrdp_h264_encoder c_enc;
	if (cached >= 0 && width == c_w && height == c_h && enc == c_enc)
		return cached != 0;

	struct macrdp_h264* h = h264_try_open(width, height, 0, enc);
	if (h)
		macrdp_h264_close(h);
	cached = h ? 1 : 0;
	c_w = width;
	c_h = height;
	c_enc = enc;
	return cached != 0;
}

macrdp_h264* macrdp_h264_open(int width, int height, int bitrate_kbps, macrdp_h264_encoder enc)
{
	if (width <= 0 || height <= 0 || width > UINT16_MAX || height > UINT16_MAX)
		return NULL;
	return h264_try_open(width, height, bitrate_kbps, enc);
}

/* Encode one full-surface BGRx frame to an H.264 packet (h->pkt). Returns 0 with
 * h->have_pkt set, 1 if the encoder needs more input first, <0 on error. */
static int h264_encode(macrdp_h264* h, const uint8_t* bgrx, int stride)
{
	if (h->have_pkt)
	{
		av_packet_unref(h->pkt);
		h->have_pkt = false;
	}

	/* BGRx → NV12/YUV420P. */
	const uint8_t* src[4] = { bgrx, NULL, NULL, NULL };
	const int      srcstride[4] = { stride, 0, 0, 0 };
	if (av_frame_make_writable(h->sw) < 0)
		return -1;
	sws_scale(h->sws, src, srcstride, 0, h->height, h->sw->data, h->sw->linesize);

	AVFrame* frame = h->sw;
	frame->pts = h->pts++;

	if (avcodec_send_frame(h->enc, frame) < 0)
		return -1;
	int r = avcodec_receive_packet(h->enc, h->pkt);
	/* VideoToolbox finishes asynchronously; give it a moment so this frame's packet
	 * goes out now rather than with the next frame (one-in-one-out). */
	for (int waited = 0; r == AVERROR(EAGAIN) && h->async && waited < MACRDP_VT_WAIT_US;
	     waited += 500)
	{
		usleep(500);
		r = avcodec_receive_packet(h->enc, h->pkt);
	}
	if (r == AVERROR(EAGAIN))
		return 1; /* encoder needs more input before output */
	if (r < 0)
		return -1;
	h->have_pkt = true;
	return 0;
}

int macrdp_h264_frame(macrdp_h264* h, const uint8_t* bgrx, int stride,
                      RDPGFX_AVC420_BITMAP_STREAM* out)
{
	int rc = h264_encode(h, bgrx, stride);
	if (rc != 0)
		return rc;

	/* Single full-frame region; qp is informational for the client. */
	h->region = (RECTANGLE_16){ .left = 0, .top = 0, .right = (UINT16)h->width,
		                        .bottom = (UINT16)h->height };
	h->qq = (RDPGFX_H264_QUANT_QUALITY){ .qp = 22, .r = 0, .p = 0, .qualityVal = 0 };

	memset(out, 0, sizeof(*out));
	out->data = h->pkt->data;
	out->length = (UINT32)h->pkt->size;
	out->meta.numRegionRects = 1;
	out->meta.regionRects = &h->region;
	out->meta.quantQualityVals = &h->qq;
	return 0;
}

void macrdp_h264_prewarm(int width, int height, macrdp_h264_encoder enc)
{
	/* Hardware encoders defer part of their session init to the FIRST encode rather
	 * than avcodec_open2. Paying it once here at startup (a throwaway encode of a black
	 * frame) takes it off the critical path of the first client connect, where it
	 * otherwise shows as a black screen. */
	if (width <= 0 || height <= 0)
		return;
	struct macrdp_h264* h = h264_try_open(width, height, 0, enc);
	if (!h)
		return;

	const int stride = width * 4;
	uint8_t*  black = calloc((size_t)stride * height, 1);
	if (black)
	{
		/* Feed frames until the encoder emits its first packet (drives the lazy
		 * init to completion), capped so a backend that never outputs can't hang. */
		for (int i = 0; i < 16 && h264_encode(h, black, stride) > 0; i++)
			;
		free(black);
	}
	macrdp_h264_close(h);
}

void macrdp_h264_close(macrdp_h264* h)
{
	if (!h)
		return;
	if (h->pkt)
		av_packet_free(&h->pkt);
	if (h->sws)
		sws_freeContext(h->sws);
	av_frame_free(&h->sw);
	if (h->enc)
		avcodec_free_context(&h->enc);
	free(h);
}
