/* Media / system keys (volume, mute, play/pause, next, previous).
 *
 * On macOS these are not key codes: the keyboard driver sends them as
 * NSEventTypeSystemDefined events (subtype 8, NX_KEYTYPE_* in data1), and only
 * those change the volume or drive the Now Playing app. Posting kVK_VolumeUp as an
 * ordinary key event does nothing. */
#import <AppKit/AppKit.h>

#include "syskeys.h"

bool macrdp_post_system_key(int nx_keytype, bool down, int64_t tag)
{
	@autoreleasepool
	{
		const NSInteger state = down ? 0xA : 0xB; /* NX_KEYDOWN / NX_KEYUP */
		NSEvent*        e = [NSEvent otherEventWithType:NSEventTypeSystemDefined
                                        location:NSZeroPoint
                                   modifierFlags:(NSEventModifierFlags)(state << 8)
                                       timestamp:0
                                    windowNumber:0
                                         context:nil
                                         subtype:8 /* NX_SUBTYPE_AUX_CONTROL_BUTTONS */
                                           data1:(nx_keytype << 16) | (state << 8)
                                           data2:-1];
		CGEventRef cg = e.CGEvent;
		if (!cg)
			return false;
		CGEventSetIntegerValueField(cg, kCGEventSourceUserData, tag);
		CGEventPost(kCGHIDEventTap, cg);
		return true;
	}
}

bool macrdp_decode_system_key(CGEventRef ev, int* nx_keytype, bool* down)
{
	@autoreleasepool
	{
		NSEvent* e = [NSEvent eventWithCGEvent:ev];
		if (!e || e.type != NSEventTypeSystemDefined || e.subtype != 8)
			return false;
		*nx_keytype = (int)((e.data1 & 0xFFFF0000) >> 16);
		*down = ((e.data1 & 0xFF00) >> 8) == 0xA;
		return true;
	}
}
