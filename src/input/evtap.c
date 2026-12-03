/* Event-tap recorder for the input tests — see evtap.h. */
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "evtap.h"
#include "syskeys.h"
#include "input.h"


static struct
{
	pthread_mutex_t mu;
	macrdp_evrec          ev[MACRDP_EVTAP_MAX];
	int             n;
	int             dropped;
	CFMachPortRef   tap;
	CFRunLoopRef    rl;
	pthread_cond_t  ready_cv;
	int             ready; /* 1 ok, -1 failed */
} R = { .mu = PTHREAD_MUTEX_INITIALIZER, .ready_cv = PTHREAD_COND_INITIALIZER };

static int g_fail, g_pass;
static pthread_t g_th;

static CGEventRef tap_cb(CGEventTapProxy proxy, CGEventType type, CGEventRef ev, void* user)
{
	(void)proxy;
	(void)user;
	if (type == kCGEventTapDisabledByTimeout || type == kCGEventTapDisabledByUserInput)
	{
		if (R.tap)
			CGEventTapEnable(R.tap, true);
		return ev;
	}
	if (CGEventGetIntegerValueField(ev, kCGEventSourceUserData) != MACRDP_EVENT_TAG)
		return ev; /* the user's own input passes untouched */

	pthread_mutex_lock(&R.mu);
	if (R.n < MACRDP_EVTAP_MAX)
	{
		macrdp_evrec* r = &R.ev[R.n++];
		memset(r, 0, sizeof(*r));
		r->type = type;
		r->keycode = CGEventGetIntegerValueField(ev, kCGKeyboardEventKeycode);
		r->flags = CGEventGetFlags(ev);
		CGEventKeyboardGetUnicodeString(ev, 4, &r->n, r->str);
		r->loc = CGEventGetLocation(ev);
		r->click = CGEventGetIntegerValueField(ev, kCGMouseEventClickState);
		r->button = CGEventGetIntegerValueField(ev, kCGMouseEventButtonNumber);
		r->repeat = CGEventGetIntegerValueField(ev, kCGKeyboardEventAutorepeat);
		r->dy = CGEventGetIntegerValueField(ev, kCGScrollWheelEventDeltaAxis1);
		r->dx = CGEventGetIntegerValueField(ev, kCGScrollWheelEventDeltaAxis2);
		r->sys_key = -1;
		if (type == MACRDP_EVTAP_SYSDEFINED && !macrdp_decode_system_key(ev, &r->sys_key, &r->sys_down))
			r->sys_key = -1;
	}
	else
		R.dropped++;
	pthread_mutex_unlock(&R.mu);
	return NULL; /* swallow: the test must not type or click into the focused app */
}

static void* tap_thread(void* arg)
{
	(void)arg;
	const CGEventMask mask =
	    CGEventMaskBit(kCGEventKeyDown) | CGEventMaskBit(kCGEventKeyUp) |
	    CGEventMaskBit(kCGEventFlagsChanged) | CGEventMaskBit(kCGEventMouseMoved) |
	    CGEventMaskBit(kCGEventLeftMouseDown) | CGEventMaskBit(kCGEventLeftMouseUp) |
	    CGEventMaskBit(kCGEventRightMouseDown) | CGEventMaskBit(kCGEventRightMouseUp) |
	    CGEventMaskBit(kCGEventOtherMouseDown) | CGEventMaskBit(kCGEventOtherMouseUp) |
	    CGEventMaskBit(kCGEventLeftMouseDragged) | CGEventMaskBit(kCGEventRightMouseDragged) |
	    CGEventMaskBit(kCGEventOtherMouseDragged) | CGEventMaskBit(kCGEventScrollWheel) |
	    CGEventMaskBit(MACRDP_EVTAP_SYSDEFINED);
	CFMachPortRef tap = CGEventTapCreate(kCGSessionEventTap, kCGHeadInsertEventTap,
	                                     kCGEventTapOptionDefault, mask, tap_cb, NULL);
	CFRunLoopSourceRef src = tap ? CFMachPortCreateRunLoopSource(NULL, tap, 0) : NULL;

	pthread_mutex_lock(&R.mu);
	R.tap = tap;
	R.rl = CFRunLoopGetCurrent();
	R.ready = src ? 1 : -1;
	pthread_cond_signal(&R.ready_cv);
	pthread_mutex_unlock(&R.mu);
	if (!src)
	{
		if (tap)
			CFRelease(tap);
		return NULL;
	}

	CFRunLoopAddSource(R.rl, src, kCFRunLoopCommonModes);
	CGEventTapEnable(tap, true);
	CFRunLoopRun();
	CGEventTapEnable(tap, false);
	CFRunLoopRemoveSource(R.rl, src, kCFRunLoopCommonModes);
	CFRelease(src);
	CFRelease(tap);
	return NULL;
}

void macrdp_evtap_sleep_ms(long ms)
{
	struct timespec ts = { .tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1000000L };
	nanosleep(&ts, NULL);
}

/* Wait until `want` events were recorded (or 1s passed), take them, clear. A short
 * grace period after reaching `want` catches unexpected extra events. */
int macrdp_evtap_take(int want, macrdp_evrec* out)
{
	for (int t = 0; t < 100; t++)
	{
		pthread_mutex_lock(&R.mu);
		const int n = R.n;
		pthread_mutex_unlock(&R.mu);
		if (n >= want)
			break;
		macrdp_evtap_sleep_ms(10);
	}
	macrdp_evtap_sleep_ms(40);
	pthread_mutex_lock(&R.mu);
	const int n = R.n;
	memcpy(out, R.ev, sizeof(macrdp_evrec) * (size_t)n);
	R.n = 0;
	pthread_mutex_unlock(&R.mu);
	return n;
}

const char* macrdp_evtap_type_name(CGEventType t)
{
	switch (t)
	{
		case kCGEventKeyDown: return "keyDown";
		case kCGEventKeyUp: return "keyUp";
		case kCGEventFlagsChanged: return "flagsChanged";
		case kCGEventMouseMoved: return "mouseMoved";
		case kCGEventLeftMouseDown: return "leftDown";
		case kCGEventLeftMouseUp: return "leftUp";
		case kCGEventRightMouseDown: return "rightDown";
		case kCGEventRightMouseUp: return "rightUp";
		case kCGEventOtherMouseDown: return "otherDown";
		case kCGEventOtherMouseUp: return "otherUp";
		case kCGEventLeftMouseDragged: return "leftDragged";
		case kCGEventRightMouseDragged: return "rightDragged";
		case kCGEventOtherMouseDragged: return "otherDragged";
		case kCGEventScrollWheel: return "scroll";
		case MACRDP_EVTAP_SYSDEFINED: return "systemDefined";
		default: return "?";
	}
}


void macrdp_evtap_result(bool ok, const char* name, const char* detail)
{
	if (ok)
		g_pass++;
	else
		g_fail++;
	printf("%s  %-34s %s\n", ok ? "PASS" : "FAIL", name, ok ? "" : detail);
}


void macrdp_evtap_check_keys(const char* name, const macrdp_evrec* got, int n, const macrdp_key_exp* exp, int ne)
{
	char why[256] = "";
	bool ok = n == ne;
	if (!ok)
		snprintf(why, sizeof(why), "expected %d events, saw %d", ne, n);
	for (int i = 0; ok && i < ne; i++)
	{
		const CGEventFlags m = got[i].flags & MACRDP_EVTAP_MODS;
		if (got[i].type != exp[i].type || got[i].keycode != exp[i].keycode || m != exp[i].mods)
		{
			ok = false;
			snprintf(why, sizeof(why),
			         "#%d: got %s key 0x%02llX mods 0x%llX, want %s key 0x%02llX mods 0x%llX", i,
			         macrdp_evtap_type_name(got[i].type), (long long)got[i].keycode, (unsigned long long)m,
			         macrdp_evtap_type_name(exp[i].type), (long long)exp[i].keycode,
			         (unsigned long long)exp[i].mods);
		}
	}
	if (!ok && n > 0 && !*why)
		snprintf(why, sizeof(why), "first: %s", macrdp_evtap_type_name(got[0].type));
	macrdp_evtap_result(ok, name, why);
}


int macrdp_evtap_failures(void)
{
	return g_fail;
}

int macrdp_evtap_passes(void)
{
	return g_pass;
}

bool macrdp_evtap_start(void)
{
	g_fail = g_pass = 0;
	R.n = R.dropped = 0;
	R.ready = 0;
	pthread_create(&g_th, NULL, tap_thread, NULL);
	pthread_mutex_lock(&R.mu);
	while (!R.ready)
		pthread_cond_wait(&R.ready_cv, &R.mu);
	const int ready = R.ready;
	pthread_mutex_unlock(&R.mu);
	if (ready < 0)
	{
		pthread_join(g_th, NULL);
		return false;
	}
	return true;
}

void macrdp_evtap_stop(void)
{
	pthread_mutex_lock(&R.mu);
	const int dropped = R.dropped;
	pthread_mutex_unlock(&R.mu);
	CFRunLoopStop(R.rl);
	pthread_join(g_th, NULL);
	if (dropped)
		printf("note: %d events overflowed the recorder\n", dropped);
}
