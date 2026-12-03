#import <CoreAudio/CoreAudioTypes.h>
#import <CoreMedia/CoreMedia.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>

#include <libavutil/channel_layout.h>
#include <libavutil/samplefmt.h>
#include <libswresample/swresample.h>

#include <stdlib.h>

#include "../log.h"
#include "sysaudio.h"

/* SCK delivers float32 (usually non-interleaved) at 48 kHz; RDPSND wants S16 at
 * 44.1 kHz (see audio.c for why 44.1). libswresample does format, layout and rate. */
#define MACRDP_SYSAUDIO_IN_RATE 48000
#define MACRDP_SYSAUDIO_OUT_RATE 44100

@class MacrdpAudioOutput;

struct macrdp_sysaudio
{
	__strong SCStream*          stream;
	__strong MacrdpAudioOutput* output;
	__strong dispatch_queue_t   queue;

	void (*on_samples)(void* user, const void* pcm, size_t bytes);
	void* user;

	SwrContext* swr;
	int         swr_rate, swr_planar, swr_ch; /* input format swr was built for */
	int16_t*    out;
	size_t      out_cap; /* in frames */
};

static int swr_setup(struct macrdp_sysaudio* a, int rate, int planar, int ch)
{
	if (a->swr && a->swr_rate == rate && a->swr_planar == planar && a->swr_ch == ch)
		return 0;
	swr_free(&a->swr);
	AVChannelLayout in_l, out_l = AV_CHANNEL_LAYOUT_STEREO;
	av_channel_layout_default(&in_l, ch);
	if (swr_alloc_set_opts2(&a->swr, &out_l, AV_SAMPLE_FMT_S16, MACRDP_SYSAUDIO_OUT_RATE, &in_l,
	                        planar ? AV_SAMPLE_FMT_FLTP : AV_SAMPLE_FMT_FLT, rate, 0, NULL) < 0 ||
	    swr_init(a->swr) < 0)
	{
		av_channel_layout_uninit(&in_l);
		swr_free(&a->swr);
		return -1;
	}
	av_channel_layout_uninit(&in_l);
	a->swr_rate = rate;
	a->swr_planar = planar;
	a->swr_ch = ch;
	wlog_info("audio: system output %d Hz %d ch %s float → %d Hz S16 stereo", rate, ch,
	          planar ? "planar" : "interleaved", MACRDP_SYSAUDIO_OUT_RATE);
	return 0;
}

static void handle_audio(struct macrdp_sysaudio* a, CMSampleBufferRef sb)
{
	CMFormatDescriptionRef                fd = CMSampleBufferGetFormatDescription(sb);
	const AudioStreamBasicDescription*    asbd = fd ? CMAudioFormatDescriptionGetStreamBasicDescription(fd) : NULL;
	if (!asbd || asbd->mFormatID != kAudioFormatLinearPCM ||
	    !(asbd->mFormatFlags & kAudioFormatFlagIsFloat) || asbd->mBitsPerChannel != 32)
		return;
	const int planar = (asbd->mFormatFlags & kAudioFormatFlagIsNonInterleaved) != 0;
	const int ch = (int)asbd->mChannelsPerFrame;
	if (ch < 1 || ch > 8 || swr_setup(a, (int)asbd->mSampleRate, planar, ch) < 0)
		return;

	/* Room for an AudioBufferList with one buffer per channel. */
	struct
	{
		AudioBufferList list;
		AudioBuffer     more[8];
	} abl;
	CMBlockBufferRef block = NULL;
	if (CMSampleBufferGetAudioBufferListWithRetainedBlockBuffer(
	        sb, NULL, &abl.list, sizeof(abl), NULL, NULL,
	        kCMSampleBufferFlag_AudioBufferList_Assure16ByteAlignment, &block) != noErr)
		return;

	const int      frames = (int)CMSampleBufferGetNumSamples(sb);
	const uint8_t* in[8] = { 0 };
	const int      nbuf = (int)abl.list.mNumberBuffers;
	for (int i = 0; i < nbuf && i < 8; i++)
		in[i] = abl.list.mBuffers[i].mData;

	const int out_max = swr_get_out_samples(a->swr, frames);
	if (out_max > 0 && (size_t)out_max > a->out_cap)
	{
		int16_t* nb = realloc(a->out, (size_t)out_max * 4);
		if (nb)
		{
			a->out = nb;
			a->out_cap = (size_t)out_max;
		}
	}
	if (out_max > 0 && a->out && (size_t)out_max <= a->out_cap)
	{
		uint8_t*  outp[1] = { (uint8_t*)a->out };
		const int got = swr_convert(a->swr, outp, out_max, in, frames);
		if (got > 0)
			a->on_samples(a->user, a->out, (size_t)got * 4);
	}
	CFRelease(block);
}

@interface MacrdpAudioOutput : NSObject <SCStreamOutput, SCStreamDelegate>
{
@public
	struct macrdp_sysaudio* sa;
}
@end

@implementation MacrdpAudioOutput
- (void)stream:(SCStream*)stream
    didOutputSampleBuffer:(CMSampleBufferRef)sb
                   ofType:(SCStreamOutputType)type
{
	(void)stream;
	if (type == SCStreamOutputTypeAudio && CMSampleBufferIsValid(sb))
		handle_audio(sa, sb);
}

- (void)stream:(SCStream*)stream didStopWithError:(NSError*)error
{
	(void)stream;
	wlog_warn("audio: capture stopped: %s", error.localizedDescription.UTF8String);
}
@end

static int wait_done(void (^start)(void (^done)(NSError*)), const char* what)
{
	__block NSError*     err = nil;
	dispatch_semaphore_t sem = dispatch_semaphore_create(0);
	start(^(NSError* e) {
		err = e;
		dispatch_semaphore_signal(sem);
	});
	if (dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC)) != 0 ||
	    err)
	{
		wlog_warn("audio: %s failed: %s", what,
		          err ? err.localizedDescription.UTF8String : "timed out");
		return -1;
	}
	return 0;
}

macrdp_sysaudio* macrdp_sysaudio_open(void (*on_samples)(void* user, const void* pcm,
                                                         size_t bytes),
                                      void* user)
{
	if (!CGPreflightScreenCaptureAccess())
	{
		wlog_warn("audio: Screen Recording permission not granted — no audio");
		return NULL;
	}

	/* SCK audio rides on a display stream; pick any display and keep the (unused)
	 * video tiny and slow. */
	__block SCShareableContent* content = nil;
	dispatch_semaphore_t        sem = dispatch_semaphore_create(0);
	[SCShareableContent getShareableContentWithCompletionHandler:^(SCShareableContent* sc,
	                                                               NSError* e) {
		(void)e;
		content = sc;
		dispatch_semaphore_signal(sem);
	}];
	dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC));
	SCDisplay* display = content.displays.firstObject;
	if (!display)
	{
		wlog_warn("audio: no display to attach the audio stream to");
		return NULL;
	}

	struct macrdp_sysaudio* a = calloc(1, sizeof(*a));
	if (!a)
		return NULL;
	a->on_samples = on_samples;
	a->user = user;

	SCStreamConfiguration* cfg = [[SCStreamConfiguration alloc] init];
	cfg.capturesAudio = YES;
	cfg.excludesCurrentProcessAudio = YES;
	cfg.sampleRate = MACRDP_SYSAUDIO_IN_RATE;
	cfg.channelCount = 2;
	cfg.width = 2;
	cfg.height = 2;
	cfg.minimumFrameInterval = CMTimeMake(1, 1);
	cfg.showsCursor = NO;

	SCContentFilter* filter = [[SCContentFilter alloc] initWithDisplay:display
	                                                  excludingWindows:@[]];
	a->output = [[MacrdpAudioOutput alloc] init];
	a->output->sa = a;
	a->queue = dispatch_queue_create("macrdp.audio", DISPATCH_QUEUE_SERIAL);
	a->stream = [[SCStream alloc] initWithFilter:filter configuration:cfg delegate:a->output];

	NSError* err = nil;
	if (![a->stream addStreamOutput:a->output
	                           type:SCStreamOutputTypeAudio
	             sampleHandlerQueue:a->queue
	                          error:&err])
	{
		wlog_warn("audio: addStreamOutput failed: %s", err.localizedDescription.UTF8String);
		a->stream = nil;
		macrdp_sysaudio_close(a);
		return NULL;
	}
	SCStream* stream = a->stream;
	if (wait_done(^(void (^done)(NSError*)) {
		    [stream startCaptureWithCompletionHandler:done];
	    },
	              "start") != 0)
	{
		a->stream = nil;
		macrdp_sysaudio_close(a);
		return NULL;
	}
	wlog_info("audio: capturing the system output (ScreenCaptureKit)");
	return a;
}

void macrdp_sysaudio_close(macrdp_sysaudio* a)
{
	if (!a)
		return;
	if (a->stream)
	{
		SCStream* stream = a->stream;
		wait_done(^(void (^done)(NSError*)) {
			[stream stopCaptureWithCompletionHandler:done];
		},
		          "stop");
		a->stream = nil;
	}
	if (a->queue)
	{
		dispatch_sync(a->queue, ^{
		    }); /* no callback in flight after this */
		a->queue = nil;
	}
	a->output = nil;
	swr_free(&a->swr);
	free(a->out);
	free(a);
}
