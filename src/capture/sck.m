#import <AppKit/AppKit.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>

#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../display.h"
#include "../log.h"
#include "capture.h"

/* ScreenCaptureKit capture of one display (docs/PLAN.md §4, Phase 3).
 *
 * Zero-copy: SCK hands us IOSurface-backed CVPixelBuffers from a pool of
 * `queueDepth` surfaces. We retain the newest one (`ready`) and, on grab, give it
 * to the consumer (`held`, base address locked) until its next grab. So at most two
 * pool buffers are pinned and the consumer reads the surface directly — the same
 * single-consumer ping-pong contract wayrdp's PipeWire backend had, without the
 * memcpy.
 *
 * Damage: SCK attaches per-frame dirty rects; idle frames (nothing changed) are
 * flagged SCFrameStatusIdle and carry no buffer, so a static screen costs nothing.
 * Damage is accumulated across frames the consumer skips under flow control.
 *
 * Cursor: the stream is configured WITHOUT the cursor (no damage on mouse moves);
 * the system cursor's shape is polled from NSCursor and forwarded as an RDP pointer,
 * so the client draws it locally with zero latency. */

#define MACRDP_SCK_MAX_DAMAGE 64
#define MACRDP_SCK_QUEUE_DEPTH 5
#define MACRDP_SCK_FPS 60
#define MACRDP_CURSOR_POLL_MS 33
#define MACRDP_CURSOR_MAX_EDGE 256
#define MACRDP_GEOM_CHECK_MS 1000

@class MacrdpSCKOutput;

struct macrdp_capture
{
	__strong SCStream*              stream;
	__strong SCStreamConfiguration* config;
	__strong MacrdpSCKOutput*       output;
	__strong dispatch_queue_t       queue;  /* frame callbacks (serial) */
	__strong dispatch_source_t      cursor_timer;
	__strong dispatch_queue_t       cursor_queue;
	int                             cursor_suspended; /* timer suspended (balance resume) */

	CGDirectDisplayID   display_id;
	macrdp_capture_info info;
	int                 px_w, px_h; /* configured capture size */
	long                geom_checked_ms;

	pthread_mutex_t mu;
	pthread_cond_t  cv;
	int             active;  /* stream running (not paused) */
	int             errored; /* stream stopped with an error */
	int             have_frame;

	CVPixelBufferRef ready; /* newest complete frame not yet grabbed (retained) */
	CVPixelBufferRef held;  /* the consumer's current frame (retained + locked) */
	uint64_t         seq, last_grab_seq;
	int              force_full, redeliver;

	/* Damage accumulated since the last grab; grab_* is the snapshot for it. */
	macrdp_rect dmg[MACRDP_SCK_MAX_DAMAGE];
	int         dmg_n, dmg_full;
	macrdp_rect grab_dmg[MACRDP_SCK_MAX_DAMAGE];
	int         grab_dmg_n, grab_dmg_full;

	/* Cursor, under mu. */
	int      cur_present;
	int      cur_x, cur_y, cur_hx, cur_hy, cur_w, cur_h;
	uint64_t cur_hash, cur_pos_seq, cur_shape_seq;
	uint8_t* cur_bgra;
	size_t   cur_cap;
	double   cur_scale; /* shape pixels per point; 0 = the capture's own density */
};

static long mono_ms(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

/* Accumulate one damage rect (clamped, deduped). Under mu. */
static void dmg_add(struct macrdp_capture* c, int x, int y, int w, int h, int fw, int fh)
{
	if (c->dmg_full)
		return;
	if (x < 0)
	{
		w += x;
		x = 0;
	}
	if (y < 0)
	{
		h += y;
		y = 0;
	}
	if (x + w > fw)
		w = fw - x;
	if (y + h > fh)
		h = fh - y;
	if (w <= 0 || h <= 0)
		return;
	for (int i = 0; i < c->dmg_n; i++)
		if (c->dmg[i].x == x && c->dmg[i].y == y && c->dmg[i].w == w && c->dmg[i].h == h)
			return;
	if (c->dmg_n >= MACRDP_SCK_MAX_DAMAGE)
	{
		c->dmg_full = 1; /* too fragmented — repaint the whole surface */
		return;
	}
	c->dmg[c->dmg_n++] = (macrdp_rect){ .x = x, .y = y, .w = w, .h = h };
}

/* ---- SCK callbacks ---- */

@interface MacrdpSCKOutput : NSObject <SCStreamOutput, SCStreamDelegate>
{
@public
	struct macrdp_capture* cap; /* not owned; outlives the stream */
}
@end

@implementation MacrdpSCKOutput

- (void)stream:(SCStream*)stream
    didOutputSampleBuffer:(CMSampleBufferRef)sb
                   ofType:(SCStreamOutputType)type
{
	(void)stream;
	if (type != SCStreamOutputTypeScreen || !CMSampleBufferIsValid(sb))
		return;
	struct macrdp_capture* c = cap;

	CFArrayRef atts = CMSampleBufferGetSampleAttachmentsArray(sb, false);
	if (!atts || CFArrayGetCount(atts) < 1)
		return;
	NSDictionary* info = (__bridge NSDictionary*)CFArrayGetValueAtIndex(atts, 0);
	NSNumber*     status = info[SCStreamFrameInfoStatus];
	if (!status || status.integerValue != SCFrameStatusComplete)
		return; /* idle (unchanged), blank, suspended, started/stopped markers */

	CVPixelBufferRef pb = CMSampleBufferGetImageBuffer(sb);
	if (!pb)
		return;
	const int fw = (int)CVPixelBufferGetWidth(pb);
	const int fh = (int)CVPixelBufferGetHeight(pb);

	NSArray* dirty = info[SCStreamFrameInfoDirtyRects];

	pthread_mutex_lock(&c->mu);
	const int first = !c->have_frame;
	if (first || !dirty)
		c->dmg_full = 1; /* first paint, or no damage info → whole surface */
	else
	{
		for (id d in dirty)
		{
			CGRect r;
			if (!CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef)d, &r))
			{
				c->dmg_full = 1;
				break;
			}
			/* Round outward to whole pixels. */
			const int x0 = (int)floor(r.origin.x), y0 = (int)floor(r.origin.y);
			const int x1 = (int)ceil(r.origin.x + r.size.width);
			const int y1 = (int)ceil(r.origin.y + r.size.height);
			dmg_add(c, x0, y0, x1 - x0, y1 - y0, fw, fh);
		}
	}

	if (c->ready)
		CVPixelBufferRelease(c->ready); /* consumer skipped it; its damage is kept */
	c->ready = CVPixelBufferRetain(pb);
	c->have_frame = 1;
	c->seq++;
	pthread_cond_broadcast(&c->cv);
	pthread_mutex_unlock(&c->mu);
}

- (void)stream:(SCStream*)stream didStopWithError:(NSError*)error
{
	(void)stream;
	struct macrdp_capture* c = cap;
	wlog_error("capture: stream stopped: %s", error.localizedDescription.UTF8String);
	pthread_mutex_lock(&c->mu);
	c->errored = 1;
	c->active = 0;
	pthread_cond_broadcast(&c->cv);
	pthread_mutex_unlock(&c->mu);
}

@end

/* ---- cursor ---- */

/* Render the current system cursor at `scale` pixels per point into BGRA
 * (premultiplied, top-down) and update the cursor state if the shape changed. */
static void cursor_poll(struct macrdp_capture* c)
{
	@autoreleasepool
	{
		/* Position (global points → capture pixels). */
		CGEventRef ev = CGEventCreate(NULL);
		CGPoint    pt = ev ? CGEventGetLocation(ev) : CGPointZero;
		if (ev)
			CFRelease(ev);

		pthread_mutex_lock(&c->mu);
		const double sx = c->info.log_w > 0 ? (double)c->info.width / c->info.log_w : 1.0;
		const double sy = c->info.log_h > 0 ? (double)c->info.height / c->info.log_h : 1.0;
		/* The shape is rendered at the density the CLIENT sees (set by the peer for a
		 * scaled view), so it matches the size it has relative to the picture. */
		const double ssx = c->cur_scale > 0 ? c->cur_scale : sx;
		const double ssy = c->cur_scale > 0 ? c->cur_scale : sy;
		const int    px = (int)((pt.x - c->info.origin_x) * sx);
		const int    py = (int)((pt.y - c->info.origin_y) * sy);
		if (px != c->cur_x || py != c->cur_y)
		{
			c->cur_x = px;
			c->cur_y = py;
			c->cur_pos_seq++;
		}
		pthread_mutex_unlock(&c->mu);

		NSCursor* cur = [NSCursor currentSystemCursor];
		NSImage*  img = cur.image;
		if (!img || img.size.width <= 0 || img.size.height <= 0)
			return;

		int w = (int)ceil(img.size.width * ssx);
		int h = (int)ceil(img.size.height * ssy);
		if (w <= 0 || h <= 0)
			return;
		if (w > MACRDP_CURSOR_MAX_EDGE || h > MACRDP_CURSOR_MAX_EDGE)
		{
			w = w > MACRDP_CURSOR_MAX_EDGE ? MACRDP_CURSOR_MAX_EDGE : w;
			h = h > MACRDP_CURSOR_MAX_EDGE ? MACRDP_CURSOR_MAX_EDGE : h;
		}

		NSRect     rect = NSMakeRect(0, 0, img.size.width, img.size.height);
		CGImageRef cg = [img CGImageForProposedRect:&rect context:nil hints:nil];
		if (!cg)
			return;

		const size_t stride = (size_t)w * 4;
		uint8_t*     pix = calloc((size_t)h, stride);
		if (!pix)
			return;
		CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
		CGContextRef    ctx = CGBitmapContextCreate(
            pix, (size_t)w, (size_t)h, 8, stride, cs,
            (CGBitmapInfo)kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
		CGColorSpaceRelease(cs);
		if (!ctx)
		{
			free(pix);
			return;
		}
		/* CG bitmap contexts are bottom-up in user space; drawing the image unflipped
		 * lands row 0 of memory at the image's top, which is what we want. */
		CGContextSetInterpolationQuality(ctx, kCGInterpolationHigh);
		CGContextDrawImage(ctx, CGRectMake(0, 0, w, h), cg);
		CGContextRelease(ctx);

		/* RDP 32bpp pointers carry straight (non-premultiplied) alpha; sending CG's
		 * premultiplied pixels darkens every soft edge on the client. */
		for (size_t i = 0; i < stride * (size_t)h; i += 4)
		{
			const unsigned a = pix[i + 3];
			if (a == 0 || a == 255)
				continue;
			for (int k = 0; k < 3; k++)
			{
				const unsigned v = (pix[i + k] * 255u + a / 2) / a;
				pix[i + k] = (uint8_t)(v > 255 ? 255 : v);
			}
		}

		uint64_t hash = 1469598103934665603ULL; /* FNV-1a over dims + pixels */
		hash = (hash ^ (uint64_t)((w << 16) ^ h)) * 1099511628211ULL;
		for (size_t i = 0; i < stride * (size_t)h; i++)
			hash = (hash ^ pix[i]) * 1099511628211ULL;

		const NSPoint hs = cur.hotSpot; /* points, top-left origin */
		pthread_mutex_lock(&c->mu);
		c->cur_present = 1;
		if (hash != c->cur_hash || c->cur_shape_seq == 0)
		{
			const size_t need = stride * (size_t)h;
			if (c->cur_cap < need)
			{
				uint8_t* nb = realloc(c->cur_bgra, need);
				if (nb)
				{
					c->cur_bgra = nb;
					c->cur_cap = need;
				}
			}
			if (c->cur_cap >= need)
			{
				memcpy(c->cur_bgra, pix, need);
				c->cur_w = w;
				c->cur_h = h;
				c->cur_hx = (int)(hs.x * ssx);
				c->cur_hy = (int)(hs.y * ssy);
				if (c->cur_hx >= w)
					c->cur_hx = w - 1;
				if (c->cur_hy >= h)
					c->cur_hy = h - 1;
				c->cur_hash = hash;
				c->cur_shape_seq++;
			}
		}
		pthread_mutex_unlock(&c->mu);
		free(pix);
	}
}

/* ---- setup ---- */

static SCShareableContent* shareable_content(void)
{
	__block SCShareableContent* content = nil;
	__block NSError*            err = nil;
	dispatch_semaphore_t        sem = dispatch_semaphore_create(0);
	[SCShareableContent getShareableContentExcludingDesktopWindows:NO
	                                           onScreenWindowsOnly:YES
	                                             completionHandler:^(SCShareableContent* sc,
	                                                                 NSError* e) {
		                                             content = sc;
		                                             err = e;
		                                             dispatch_semaphore_signal(sem);
	                                             }];
	if (dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC)) != 0)
	{
		wlog_error("capture: timed out querying shareable content");
		return nil;
	}
	if (err)
	{
		wlog_error("capture: cannot list displays: %s", err.localizedDescription.UTF8String);
		return nil;
	}
	return content;
}

static int wait_completion(void (^start)(void (^done)(NSError*)), const char* what)
{
	__block NSError*     err = nil;
	dispatch_semaphore_t sem = dispatch_semaphore_create(0);
	start(^(NSError* e) {
		err = e;
		dispatch_semaphore_signal(sem);
	});
	if (dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC)) != 0)
	{
		wlog_error("capture: %s timed out", what);
		return -1;
	}
	if (err)
	{
		wlog_error("capture: %s failed: %s", what, err.localizedDescription.UTF8String);
		return -1;
	}
	return 0;
}

/* Read the display's current geometry into info (points) and its pixel size. */
static void read_geometry(CGDirectDisplayID id, macrdp_capture_info* info, int* px_w, int* px_h)
{
	const CGRect b = CGDisplayBounds(id);
	info->origin_x = (int)b.origin.x;
	info->origin_y = (int)b.origin.y;
	info->log_w = (int)b.size.width;
	info->log_h = (int)b.size.height;
	CGDisplayModeRef mode = CGDisplayCopyDisplayMode(id);
	if (mode)
	{
		*px_w = (int)CGDisplayModeGetPixelWidth(mode);
		*px_h = (int)CGDisplayModeGetPixelHeight(mode);
		CGDisplayModeRelease(mode);
	}
	else
	{
		*px_w = (int)CGDisplayPixelsWide(id);
		*px_h = (int)CGDisplayPixelsHigh(id);
	}
	/* Even sizes keep H.264 chroma subsampling happy. */
	*px_w &= ~1;
	*px_h &= ~1;
}

static SCStreamConfiguration* make_config(int w, int h)
{
	SCStreamConfiguration* cfg = [[SCStreamConfiguration alloc] init];
	cfg.width = (size_t)w;
	cfg.height = (size_t)h;
	cfg.minimumFrameInterval = CMTimeMake(1, MACRDP_SCK_FPS);
	cfg.pixelFormat = kCVPixelFormatType_32BGRA;
	cfg.showsCursor = NO;
	cfg.queueDepth = MACRDP_SCK_QUEUE_DEPTH;
	/* Clients assume sRGB; without this a wide-gamut (P3) panel's values would be
	 * shown oversaturated. */
	cfg.colorSpaceName = kCGColorSpaceSRGB;
	cfg.capturesAudio = NO;
	if (@available(macOS 14.0, *))
		cfg.captureResolution = SCCaptureResolutionBest;
	return cfg;
}

macrdp_capture* macrdp_capture_open(const char* prefer_uuid)
{
	if (!CGPreflightScreenCaptureAccess())
	{
		wlog_error("capture: Screen Recording permission not granted — allow this program in "
		           "System Settings → Privacy & Security → Screen & System Audio Recording");
		CGRequestScreenCaptureAccess(); /* raises the system prompt once */
		return NULL;
	}

	/* Choose the display: the configured UUID, else the main display. */
	macrdp_display disp[MACRDP_DISPLAY_MAX];
	const int      nd = macrdp_display_list(disp, MACRDP_DISPLAY_MAX);
	const macrdp_display* chosen = NULL;
	for (int i = 0; i < nd; i++)
		if (prefer_uuid && *prefer_uuid && strcasecmp(disp[i].uuid, prefer_uuid) == 0)
			chosen = &disp[i];
	if (!chosen && prefer_uuid && *prefer_uuid)
		wlog_warn("capture: display %s not found — using the main display", prefer_uuid);
	for (int i = 0; i < nd && !chosen; i++)
		if (disp[i].primary)
			chosen = &disp[i];
	if (!chosen && nd > 0)
		chosen = &disp[0];
	if (!chosen)
	{
		wlog_error("capture: no active display");
		return NULL;
	}
	char lbl[200];
	macrdp_display_label(chosen, lbl, sizeof(lbl));

	SCShareableContent* content = shareable_content();
	if (!content)
		return NULL;
	SCDisplay* scd = nil;
	for (SCDisplay* d in content.displays)
		if (d.displayID == chosen->id)
			scd = d;
	if (!scd)
	{
		wlog_error("capture: display [%s] not offered by ScreenCaptureKit", lbl);
		return NULL;
	}

	struct macrdp_capture* c = calloc(1, sizeof(*c));
	if (!c)
		return NULL;
	pthread_mutex_init(&c->mu, NULL);
	pthread_cond_init(&c->cv, NULL);
	c->display_id = chosen->id;
	read_geometry(c->display_id, &c->info, &c->px_w, &c->px_h);
	c->info.width = c->px_w;
	c->info.height = c->px_h;
	c->geom_checked_ms = mono_ms();

	SCContentFilter* filter = [[SCContentFilter alloc] initWithDisplay:scd excludingWindows:@[]];
	c->config = make_config(c->px_w, c->px_h);
	c->output = [[MacrdpSCKOutput alloc] init];
	c->output->cap = c;
	c->queue = dispatch_queue_create("macrdp.capture", DISPATCH_QUEUE_SERIAL);
	c->stream = [[SCStream alloc] initWithFilter:filter configuration:c->config delegate:c->output];

	NSError* err = nil;
	if (![c->stream addStreamOutput:c->output
	                           type:SCStreamOutputTypeScreen
	             sampleHandlerQueue:c->queue
	                          error:&err])
	{
		wlog_error("capture: addStreamOutput failed: %s", err.localizedDescription.UTF8String);
		macrdp_capture_close(c);
		return NULL;
	}

	SCStream* stream = c->stream;
	if (wait_completion(^(void (^done)(NSError*)) {
		    [stream startCaptureWithCompletionHandler:done];
	    },
	                    "startCapture") != 0)
	{
		macrdp_capture_close(c);
		return NULL;
	}
	c->active = 1;

	/* Block until the first frame (SCK always sends a complete frame on start). */
	pthread_mutex_lock(&c->mu);
	struct timespec deadline;
	clock_gettime(CLOCK_REALTIME, &deadline);
	deadline.tv_sec += 5;
	while (!c->have_frame && !c->errored)
		if (pthread_cond_timedwait(&c->cv, &c->mu, &deadline) != 0)
			break;
	const int ok = c->have_frame && !c->errored;
	pthread_mutex_unlock(&c->mu);
	if (!ok)
	{
		wlog_error("capture: no frame from display [%s] within 5s", lbl);
		macrdp_capture_close(c);
		return NULL;
	}

	/* Cursor shape/position poller. */
	c->cursor_queue = dispatch_queue_create("macrdp.cursor", DISPATCH_QUEUE_SERIAL);
	c->cursor_timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, c->cursor_queue);
	dispatch_source_set_timer(c->cursor_timer, DISPATCH_TIME_NOW,
	                          MACRDP_CURSOR_POLL_MS * NSEC_PER_MSEC, 5 * NSEC_PER_MSEC);
	dispatch_source_set_event_handler(c->cursor_timer, ^{
		cursor_poll(c);
	});
	dispatch_resume(c->cursor_timer);

	wlog_info("capture: [%s] %dx%d px, %dx%d pt at (%d,%d)", lbl, c->info.width, c->info.height,
	          c->info.log_w, c->info.log_h, c->info.origin_x, c->info.origin_y);
	return c;
}

void macrdp_capture_info_get(macrdp_capture* c, macrdp_capture_info* info)
{
	pthread_mutex_lock(&c->mu);
	*info = c->info;
	pthread_mutex_unlock(&c->mu);
}

/* Follow a display mode change (resolution / scaling) — reconfigure the stream to
 * the new native pixel size. Consumer thread, throttled. */
static void check_geometry(struct macrdp_capture* c)
{
	const long now = mono_ms();
	if (now - c->geom_checked_ms < MACRDP_GEOM_CHECK_MS)
		return;
	c->geom_checked_ms = now;

	macrdp_capture_info gi = { 0 };
	int                 pw = 0, ph = 0;
	read_geometry(c->display_id, &gi, &pw, &ph);
	pthread_mutex_lock(&c->mu);
	const int moved = gi.origin_x != c->info.origin_x || gi.origin_y != c->info.origin_y ||
	                  gi.log_w != c->info.log_w || gi.log_h != c->info.log_h;
	if (moved)
	{
		c->info.origin_x = gi.origin_x;
		c->info.origin_y = gi.origin_y;
		c->info.log_w = gi.log_w;
		c->info.log_h = gi.log_h;
	}
	const int resized = pw > 0 && ph > 0 && (pw != c->px_w || ph != c->px_h);
	pthread_mutex_unlock(&c->mu);
	if (!resized)
		return;

	wlog_info("capture: display mode changed %dx%d → %dx%d px", c->px_w, c->px_h, pw, ph);
	c->px_w = pw;
	c->px_h = ph;
	c->config.width = (size_t)pw;
	c->config.height = (size_t)ph;
	[c->stream updateConfiguration:c->config
	             completionHandler:^(NSError* e) {
		             if (e)
			             wlog_warn("capture: reconfigure failed: %s",
			                       e.localizedDescription.UTF8String);
	             }];
}

int macrdp_capture_grab(macrdp_capture* c, const uint8_t** bgrx, int* stride)
{
	check_geometry(c);

	int              rc;
	CVPixelBufferRef to_release = NULL;
	pthread_mutex_lock(&c->mu);
	if (c->errored)
		rc = -1;
	else if (!c->ready && !c->held)
		rc = 1;
	else if (!c->ready && !c->force_full && !c->redeliver)
		rc = 1; /* nothing new since the last grab */
	else
	{
		if (c->ready)
		{
			/* Swap the newest frame in; the old one goes back to SCK's pool. */
			to_release = c->held;
			c->held = c->ready;
			c->ready = NULL;
			CVPixelBufferLockBaseAddress(c->held, kCVPixelBufferLock_ReadOnly);
		}
		c->last_grab_seq = c->seq;
		*bgrx = CVPixelBufferGetBaseAddress(c->held);
		*stride = (int)CVPixelBufferGetBytesPerRow(c->held);
		c->info.width = (int)CVPixelBufferGetWidth(c->held);
		c->info.height = (int)CVPixelBufferGetHeight(c->held);

		if (c->force_full)
		{
			c->dmg_full = 1;
			c->force_full = 0;
		}
		c->redeliver = 0;
		c->grab_dmg_full = c->dmg_full;
		c->grab_dmg_n = c->dmg_n;
		memcpy(c->grab_dmg, c->dmg, sizeof(c->dmg[0]) * (size_t)c->dmg_n);
		c->dmg_n = 0;
		c->dmg_full = 0;
		rc = *bgrx ? 0 : -1;
	}
	pthread_mutex_unlock(&c->mu);

	if (to_release)
	{
		CVPixelBufferUnlockBaseAddress(to_release, kCVPixelBufferLock_ReadOnly);
		CVPixelBufferRelease(to_release);
	}
	return rc;
}

int macrdp_capture_damage(macrdp_capture* c, macrdp_rect* out, int max, int* full)
{
	*full = c->grab_dmg_full;
	int n = c->grab_dmg_n < max ? c->grab_dmg_n : max;
	memcpy(out, c->grab_dmg, sizeof(out[0]) * (size_t)n);
	return n;
}

void macrdp_capture_request_full(macrdp_capture* c)
{
	pthread_mutex_lock(&c->mu);
	c->force_full = 1;
	pthread_mutex_unlock(&c->mu);
}

void macrdp_capture_redeliver(macrdp_capture* c)
{
	pthread_mutex_lock(&c->mu);
	c->redeliver = 1;
	pthread_mutex_unlock(&c->mu);
}

void macrdp_capture_set_active(macrdp_capture* c, int active)
{
	if (!c || !c->stream)
		return;
	pthread_mutex_lock(&c->mu);
	const int was = c->active;
	pthread_mutex_unlock(&c->mu);
	if (!!active == was)
		return;

	SCStream* stream = c->stream;
	int       rc;
	if (active)
		rc = wait_completion(^(void (^done)(NSError*)) {
			[stream startCaptureWithCompletionHandler:done];
		},
		                     "resume");
	else
		rc = wait_completion(^(void (^done)(NSError*)) {
			[stream stopCaptureWithCompletionHandler:done];
		},
		                     "pause");

	pthread_mutex_lock(&c->mu);
	if (rc == 0)
		c->active = active ? 1 : 0;
	if (active && rc == 0)
		c->dmg_full = 1; /* the resumed stream's first frame is a full paint */
	if (!active && c->ready)
	{
		CVPixelBufferRelease(c->ready);
		c->ready = NULL;
	}
	pthread_mutex_unlock(&c->mu);
	if (c->cursor_timer && rc == 0)
	{
		if (active && c->cursor_suspended)
		{
			dispatch_resume(c->cursor_timer);
			c->cursor_suspended = 0;
		}
		else if (!active && !c->cursor_suspended)
		{
			dispatch_suspend(c->cursor_timer);
			c->cursor_suspended = 1;
		}
	}
}

void macrdp_capture_set_cursor_scale(macrdp_capture* c, double px_per_pt)
{
	if (!c)
		return;
	pthread_mutex_lock(&c->mu);
	if (fabs(c->cur_scale - px_per_pt) > 1e-3)
	{
		c->cur_scale = px_per_pt;
		c->cur_hash = 0; /* re-render + bump shape_seq on the next poll */
	}
	pthread_mutex_unlock(&c->mu);
}

void macrdp_capture_cursor(macrdp_capture* c, macrdp_cursor_state* out)
{
	pthread_mutex_lock(&c->mu);
	out->present = c->cur_present;
	out->x = c->cur_x;
	out->y = c->cur_y;
	out->hot_x = c->cur_hx;
	out->hot_y = c->cur_hy;
	out->width = c->cur_w;
	out->height = c->cur_h;
	out->pos_seq = c->cur_pos_seq;
	out->shape_seq = c->cur_shape_seq;
	pthread_mutex_unlock(&c->mu);
}

int macrdp_capture_cursor_shape(macrdp_capture* c, uint8_t* dst, int dst_cap)
{
	pthread_mutex_lock(&c->mu);
	const int n = c->cur_w * c->cur_h * 4;
	int       copied = 0;
	if (c->cur_bgra && n > 0 && n <= dst_cap)
	{
		memcpy(dst, c->cur_bgra, (size_t)n);
		copied = n;
	}
	pthread_mutex_unlock(&c->mu);
	return copied;
}

void macrdp_capture_close(macrdp_capture* c)
{
	if (!c)
		return;
	if (c->cursor_timer)
	{
		if (c->cursor_suspended)
			dispatch_resume(c->cursor_timer); /* a suspended source can't be cancelled */
		dispatch_source_cancel(c->cursor_timer);
		c->cursor_timer = nil;
	}
	if (c->cursor_queue)
	{
		dispatch_sync(c->cursor_queue, ^{
		    }); /* drain an in-flight poll */
		c->cursor_queue = nil;
	}
	if (c->stream)
	{
		SCStream* stream = c->stream;
		if (c->active)
			wait_completion(^(void (^done)(NSError*)) {
				[stream stopCaptureWithCompletionHandler:done];
			},
			                "stop");
		[stream removeStreamOutput:c->output type:SCStreamOutputTypeScreen error:nil];
		c->stream = nil;
	}
	if (c->queue)
	{
		dispatch_sync(c->queue, ^{
		    }); /* drain an in-flight frame callback */
		c->queue = nil;
	}
	c->output = nil;
	c->config = nil;
	if (c->ready)
		CVPixelBufferRelease(c->ready);
	if (c->held)
	{
		CVPixelBufferUnlockBaseAddress(c->held, kCVPixelBufferLock_ReadOnly);
		CVPixelBufferRelease(c->held);
	}
	free(c->cur_bgra);
	pthread_cond_destroy(&c->cv);
	pthread_mutex_destroy(&c->mu);
	free(c);
}
