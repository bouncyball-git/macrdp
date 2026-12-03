#import <AppKit/AppKit.h>
#import <ApplicationServices/ApplicationServices.h>
#import <IOKit/pwr_mgt/IOPMLib.h>

#include <pthread.h>
#include <stdio.h>
#include <string.h>

#include "display.h"
#include "log.h"

/* CGDisplayCreateUUIDFromDisplayID lives in ColorSync on current SDKs. */
#if __has_include(<ColorSync/ColorSync.h>)
#import <ColorSync/ColorSync.h>
#endif

static void display_uuid(CGDirectDisplayID id, char* out, size_t n)
{
	out[0] = '\0';
	CFUUIDRef u = CGDisplayCreateUUIDFromDisplayID(id);
	if (!u)
		return;
	CFStringRef s = CFUUIDCreateString(NULL, u);
	if (s)
	{
		CFStringGetCString(s, out, (CFIndex)n, kCFStringEncodingUTF8);
		CFRelease(s);
	}
	CFRelease(u);
}

static void display_name(CGDirectDisplayID id, char* out, size_t n)
{
	snprintf(out, n, "Display %u", (unsigned)id);
	@autoreleasepool
	{
		for (NSScreen* scr in [NSScreen screens])
		{
			NSNumber* num = scr.deviceDescription[@"NSScreenNumber"];
			if (num && num.unsignedIntValue == id)
			{
				NSString* name = scr.localizedName;
				if (name.length)
					snprintf(out, n, "%s", name.UTF8String);
				break;
			}
		}
	}
}

int macrdp_display_list(macrdp_display* out, int max)
{
	CGDirectDisplayID ids[MACRDP_DISPLAY_MAX];
	uint32_t          n = 0;
	if (CGGetActiveDisplayList(MACRDP_DISPLAY_MAX, ids, &n) != kCGErrorSuccess)
		return -1;

	int count = 0;
	for (uint32_t i = 0; i < n && count < max; i++)
	{
		const CGDirectDisplayID id = ids[i];
		/* A mirror target shows the same content as its source — skip it, only the
		 * source is a capturable display. */
		if (CGDisplayIsInMirrorSet(id) && CGDisplayMirrorsDisplay(id) != kCGNullDirectDisplay)
			continue;

		macrdp_display* d = &out[count++];
		memset(d, 0, sizeof(*d));
		d->id = id;
		display_uuid(id, d->uuid, sizeof(d->uuid));
		display_name(id, d->model, sizeof(d->model));
		snprintf(d->connector, sizeof(d->connector), "display-%u", (unsigned)id);
		const uint32_t serial = CGDisplaySerialNumber(id);
		if (serial)
			snprintf(d->serial, sizeof(d->serial), "%u", (unsigned)serial);

		const CGRect b = CGDisplayBounds(id);
		d->x = (int)b.origin.x;
		d->y = (int)b.origin.y;
		d->w = (int)b.size.width;
		d->h = (int)b.size.height;

		CGDisplayModeRef mode = CGDisplayCopyDisplayMode(id);
		if (mode)
		{
			d->px_w = (int)CGDisplayModeGetPixelWidth(mode);
			d->px_h = (int)CGDisplayModeGetPixelHeight(mode);
			CGDisplayModeRelease(mode);
		}
		else
		{
			d->px_w = (int)CGDisplayPixelsWide(id);
			d->px_h = (int)CGDisplayPixelsHigh(id);
		}
		d->enabled = CGDisplayIsActive(id) ? 1 : 0;
		d->connected = CGDisplayIsOnline(id) ? 1 : 0;
		d->primary = CGDisplayIsMain(id) ? 1 : 0;
		d->asleep = CGDisplayIsAsleep(id) ? 1 : 0;
	}
	return count;
}

void macrdp_display_label(const macrdp_display* d, char* buf, size_t n)
{
	snprintf(buf, n, "%s (%dx%d px) [%s]", d->model[0] ? d->model : "?", d->px_w, d->px_h,
	         d->uuid);
}

int macrdp_display_any_awake(void)
{
	macrdp_display disp[MACRDP_DISPLAY_MAX];
	const int      nd = macrdp_display_list(disp, MACRDP_DISPLAY_MAX);
	if (nd < 0)
		return 1; /* can't tell — let the capture decide */
	for (int i = 0; i < nd; i++)
		if (!disp[i].asleep)
			return 1;
	return 0;
}

void macrdp_display_wake(void)
{
	/* The documented way for a remote-control tool to wake the screen: report user
	 * activity. The returned assertion keeps the display on for a short while. */
	IOPMAssertionID id = kIOPMNullAssertionID;
	IOReturn        r = IOPMAssertionDeclareUserActivity(CFSTR("macrdp remote client connected"),
	                                                     kIOPMUserActiveLocal, &id);
	if (r != kIOReturnSuccess)
		wlog_warn("display: could not declare user activity (0x%x)", r);
	else if (id != kIOPMNullAssertionID)
		IOPMAssertionRelease(id);
}

static pthread_mutex_t g_hold_mu = PTHREAD_MUTEX_INITIALIZER;
static IOPMAssertionID g_hold_id = kIOPMNullAssertionID;

void macrdp_display_hold_awake(int hold)
{
	pthread_mutex_lock(&g_hold_mu);
	if (hold && g_hold_id == kIOPMNullAssertionID)
	{
		if (IOPMAssertionCreateWithName(kIOPMAssertPreventUserIdleDisplaySleep,
		                                kIOPMAssertionLevelOn,
		                                CFSTR("macrdp remote session active"),
		                                &g_hold_id) != kIOReturnSuccess)
		{
			g_hold_id = kIOPMNullAssertionID;
			wlog_warn("display: could not prevent display sleep");
		}
	}
	else if (!hold && g_hold_id != kIOPMNullAssertionID)
	{
		IOPMAssertionRelease(g_hold_id);
		g_hold_id = kIOPMNullAssertionID;
	}
	pthread_mutex_unlock(&g_hold_mu);
}
