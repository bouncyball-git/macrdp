/* Self-verifying input test (--input-test).
 *
 * Drives the real CGEvent backend (cgevent.c) with a scripted RDP-style input
 * sequence and watches the result through an active session event tap. The tap
 * records every event our source posted (tagged with MACRDP_EVENT_TAG) and then
 * SWALLOWS it, so nothing is typed, clicked or scrolled in whatever app has focus.
 * Each step checks what the window server actually received: key codes, modifier
 * flags and event types, unicode strings, Retina pixel→point pointer mapping,
 * click counts, drags, wheel deltas, autorepeat and the Ctrl⇄Cmd layout.
 *
 * Needs Accessibility (same grant as input injection) for the active tap. */
#include <ApplicationServices/ApplicationServices.h>
#include <Carbon/Carbon.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "../log.h"
#include "evtap.h"
#include "input.h"

static void press(macrdp_input* in, int sc, bool ext)
{
	macrdp_input_key(in, sc, ext, true);
	macrdp_input_key(in, sc, ext, false);
}

static bool near(double a, double b)
{
	return fabs(a - b) < 0.02;
}

static void check_motion(macrdp_input* in, const macrdp_input_geometry* g, const char* name, int x,
                         int y, double wx, double wy)
{
	macrdp_evrec got[MACRDP_EVTAP_MAX];
	macrdp_input_motion(in, x, y);
	const int n = macrdp_evtap_take(1, got);
	char      why[160];
	snprintf(why, sizeof(why), "rdp (%d,%d) → %d events, first %s at (%.2f,%.2f), want (%.2f,%.2f)",
	         x, y, n, n ? macrdp_evtap_type_name(got[0].type) : "-", n ? got[0].loc.x : 0, n ? got[0].loc.y : 0,
	         wx, wy);
	(void)g;
	macrdp_evtap_result(n == 1 && got[0].type == kCGEventMouseMoved && near(got[0].loc.x, wx) &&
	           near(got[0].loc.y, wy),
	       name, why);
}

int macrdp_input_selftest(const macrdp_input_geometry* g)
{

	/* Remember where the real cursor is, to put it back afterwards. */
	CGEventRef cur = CGEventCreate(NULL);
	const CGPoint home = cur ? CGEventGetLocation(cur) : CGPointZero;
	if (cur)
		CFRelease(cur);

	macrdp_input* in = macrdp_input_open(g);
	if (!in)
		return 1;

	if (!macrdp_evtap_start())
	{
		wlog_error("input-test: cannot create the event tap — grant Accessibility to the app "
		           "running this test (System Settings → Privacy & Security → Accessibility)");
		macrdp_input_close(in);
		return 1;
	}
	printf("input-test: main display %dx%d pt at (%d,%d), surface %dx%d px — injected events are "
	       "captured and swallowed, nothing is typed\n",
	       g->out_w, g->out_h, g->out_x, g->out_y, g->surface_w, g->surface_h);

	macrdp_evrec got[MACRDP_EVTAP_MAX];
	int    n;

	/* 1. Plain letters via set-1 scancodes → ANSI key codes, no modifiers. */
	{
		const int     sc[] = { 0x32, 0x1E, 0x2E, 0x13, 0x20, 0x19, 0x39, 0x18, 0x25 };
		const int64_t vk[] = { kVK_ANSI_M, kVK_ANSI_A, kVK_ANSI_C, kVK_ANSI_R, kVK_ANSI_D,
			                   kVK_ANSI_P, kVK_Space,  kVK_ANSI_O, kVK_ANSI_K };
		macrdp_key_exp       e[18];
		for (int i = 0; i < 9; i++)
		{
			press(in, sc[i], false);
			e[2 * i] = (macrdp_key_exp){ kCGEventKeyDown, vk[i], 0 };
			e[2 * i + 1] = (macrdp_key_exp){ kCGEventKeyUp, vk[i], 0 };
		}
		n = macrdp_evtap_take(18, got);
		macrdp_evtap_check_keys("keys: 'macrdp ok' scancodes", got, n, e, 18);
	}

	/* 2. Shift chord: modifier events are flagsChanged and the letter carries Shift. */
	{
		macrdp_input_key(in, 0x2A, false, true);
		press(in, 0x1E, false);
		macrdp_input_key(in, 0x2A, false, false);
		const macrdp_key_exp e[] = {
			{ kCGEventFlagsChanged, kVK_Shift, kCGEventFlagMaskShift },
			{ kCGEventKeyDown, kVK_ANSI_A, kCGEventFlagMaskShift },
			{ kCGEventKeyUp, kVK_ANSI_A, kCGEventFlagMaskShift },
			{ kCGEventFlagsChanged, kVK_Shift, 0 },
		};
		n = macrdp_evtap_take(4, got);
		macrdp_evtap_check_keys("keys: Shift+A", got, n, e, 4);
	}

	/* 3. Positional modifiers: Ctrl→Control, Alt→Option, Win (E0 5B)→Command. */
	{
		press(in, 0x1D, false);
		press(in, 0x38, false);
		press(in, 0x5B, true);
		const macrdp_key_exp e[] = {
			{ kCGEventFlagsChanged, kVK_Control, kCGEventFlagMaskControl },
			{ kCGEventFlagsChanged, kVK_Control, 0 },
			{ kCGEventFlagsChanged, kVK_Option, kCGEventFlagMaskAlternate },
			{ kCGEventFlagsChanged, kVK_Option, 0 },
			{ kCGEventFlagsChanged, kVK_Command, kCGEventFlagMaskCommand },
			{ kCGEventFlagsChanged, kVK_Command, 0 },
		};
		n = macrdp_evtap_take(6, got);
		macrdp_evtap_check_keys("keys: Ctrl/Alt/Win positional", got, n, e, 6);
	}

	/* 4. --modifiers ctrl-cmd: Ctrl+C arrives as Cmd+C. */
	{
		macrdp_input_set_modmap(MACRDP_MODMAP_CTRL_CMD);
		macrdp_input_key(in, 0x1D, false, true);
		press(in, 0x2E, false);
		macrdp_input_key(in, 0x1D, false, false);
		macrdp_input_set_modmap(MACRDP_MODMAP_DEFAULT);
		const macrdp_key_exp e[] = {
			{ kCGEventFlagsChanged, kVK_Command, kCGEventFlagMaskCommand },
			{ kCGEventKeyDown, kVK_ANSI_C, kCGEventFlagMaskCommand },
			{ kCGEventKeyUp, kVK_ANSI_C, kCGEventFlagMaskCommand },
			{ kCGEventFlagsChanged, kVK_Command, 0 },
		};
		n = macrdp_evtap_take(4, got);
		macrdp_evtap_check_keys("keys: ctrl-cmd swap (Ctrl+C→Cmd+C)", got, n, e, 4);
	}

	/* 5. Extended keys: arrows carry NumericPad; navigation block; keypad Enter. */
	{
		press(in, 0x4D, true); /* Right */
		press(in, 0x47, true); /* Home */
		press(in, 0x53, true); /* Delete → forward delete */
		press(in, 0x1C, true); /* keypad Enter */
		press(in, 0x1C, false); /* Return */
		const macrdp_key_exp e[] = {
			{ kCGEventKeyDown, kVK_RightArrow, kCGEventFlagMaskNumericPad },
			{ kCGEventKeyUp, kVK_RightArrow, kCGEventFlagMaskNumericPad },
			{ kCGEventKeyDown, kVK_Home, 0 },
			{ kCGEventKeyUp, kVK_Home, 0 },
			{ kCGEventKeyDown, kVK_ForwardDelete, 0 },
			{ kCGEventKeyUp, kVK_ForwardDelete, 0 },
			{ kCGEventKeyDown, kVK_ANSI_KeypadEnter, kCGEventFlagMaskNumericPad },
			{ kCGEventKeyUp, kVK_ANSI_KeypadEnter, kCGEventFlagMaskNumericPad },
			{ kCGEventKeyDown, kVK_Return, 0 },
			{ kCGEventKeyUp, kVK_Return, 0 },
		};
		n = macrdp_evtap_take(10, got);
		macrdp_evtap_check_keys("keys: extended (arrow/Home/Del/Enter)", got, n, e, 10);
	}

	/* 5b. Client Num Lock: off → the keypad navigates (Shift+keypad arrow selects);
	 * the Num Lock key itself only flips that state. Caps Lock is passed through as
	 * it is, so the sync doesn't change the Mac's real Caps Lock. */
	{
		const bool caps = (CGEventSourceFlagsState(kCGEventSourceStateHIDSystemState) &
		                   kCGEventFlagMaskAlphaShift) != 0;
		macrdp_input_sync_locks(in, caps, false, false);
		press(in, 0x4B, false); /* keypad 4 → Left */
		press(in, 0x4C, false); /* keypad 5 → nothing */
		macrdp_input_key(in, 0x2A, false, true);
		press(in, 0x4D, false); /* Shift + keypad 6 → Shift+Right */
		macrdp_input_key(in, 0x2A, false, false);
		press(in, 0x45, false); /* Num Lock → on, no event */
		press(in, 0x4B, false); /* keypad 4 → digit */
		const macrdp_key_exp e[] = {
			{ kCGEventKeyDown, kVK_LeftArrow, kCGEventFlagMaskNumericPad },
			{ kCGEventKeyUp, kVK_LeftArrow, kCGEventFlagMaskNumericPad },
			{ kCGEventFlagsChanged, kVK_Shift, kCGEventFlagMaskShift },
			{ kCGEventKeyDown, kVK_RightArrow, kCGEventFlagMaskShift | kCGEventFlagMaskNumericPad },
			{ kCGEventKeyUp, kVK_RightArrow, kCGEventFlagMaskShift | kCGEventFlagMaskNumericPad },
			{ kCGEventFlagsChanged, kVK_Shift, 0 },
			{ kCGEventKeyDown, kVK_ANSI_Keypad4, kCGEventFlagMaskNumericPad },
			{ kCGEventKeyUp, kVK_ANSI_Keypad4, kCGEventFlagMaskNumericPad },
		};
		n = macrdp_evtap_take(8, got);
		macrdp_evtap_check_keys("keys: Num Lock off/on keypad", got, n, e, 8);
	}

	/* 6. Autorepeat: a second down without an up is flagged as a repeat. */
	{
		macrdp_input_key(in, 0x1E, false, true);
		macrdp_input_key(in, 0x1E, false, true);
		macrdp_input_key(in, 0x1E, false, false);
		n = macrdp_evtap_take(3, got);
		macrdp_evtap_result(n == 3 && got[0].repeat == 0 && got[1].type == kCGEventKeyDown && got[1].repeat == 1 &&
		           got[2].type == kCGEventKeyUp,
		       "keys: autorepeat flag", "second keyDown not marked autorepeat");
	}

	/* 7. Unicode path: the string travels in the event, layout-independent; the
	 * surrogate pair is joined into one event. */
	{
		const uint16_t uni[] = { 0x00E9, 0x00DF, 0x20AC, 0xD83D, 0xDE00 }; /* é ß € 😀 */
		const UniChar  want[4][2] = { { 0x00E9 }, { 0x00DF }, { 0x20AC }, { 0xD83D, 0xDE00 } };
		const int      wlen[4] = { 1, 1, 1, 2 };
		for (size_t i = 0; i < sizeof(uni) / sizeof(uni[0]); i++)
			macrdp_input_unicode(in, uni[i]);
		n = macrdp_evtap_take(8, got);
		bool ok = n == 8;
		char why[160] = "";
		if (!ok)
			snprintf(why, sizeof(why), "expected 8 events, saw %d", n);
		for (int i = 0; ok && i < 4; i++)
		{
			const macrdp_evrec* d = &got[2 * i];
			const macrdp_evrec* u = &got[2 * i + 1];
			if (d->type != kCGEventKeyDown || u->type != kCGEventKeyUp ||
			    (int)d->n != wlen[i] || memcmp(d->str, want[i], sizeof(UniChar) * wlen[i]) != 0 ||
			    (d->flags & MACRDP_EVTAP_MODS) != 0)
			{
				ok = false;
				snprintf(why, sizeof(why), "char %d: %s len %d U+%04X flags 0x%llX", i,
				         macrdp_evtap_type_name(d->type), (int)d->n, d->n ? d->str[0] : 0,
				         (unsigned long long)(d->flags & MACRDP_EVTAP_MODS));
			}
		}
		macrdp_evtap_result(ok, "unicode: é ß € 😀 (surrogates)", why);
	}

	/* 8. Unicode while the client holds Cmd: the character must not become a shortcut. */
	{
		macrdp_input_key(in, 0x5B, true, true);
		macrdp_input_unicode(in, 0x00E9);
		macrdp_input_key(in, 0x5B, true, false);
		n = macrdp_evtap_take(4, got);
		macrdp_evtap_result(n == 4 && got[1].type == kCGEventKeyDown && (got[1].flags & MACRDP_EVTAP_MODS) == 0,
		       "unicode: modifiers cleared", "unicode key event carried modifier flags");
	}

	/* 9. Pointer: RDP surface pixels → global points (pixel centres, clamped). */
	{
		const double sx = (double)g->out_w / g->surface_w, sy = (double)g->out_h / g->surface_h;
		const int    W = g->surface_w, H = g->surface_h;
		check_motion(in, g, "pointer: near top-left", 40, 40, g->out_x + 40.5 * sx,
		             g->out_y + 40.5 * sy);
		check_motion(in, g, "pointer: near bottom-right", W - 41, H - 41,
		             g->out_x + (W - 40.5) * sx, g->out_y + (H - 40.5) * sy);
		check_motion(in, g, "pointer: clamped past the edge", W + 500, H + 500,
		             g->out_x + g->out_w - 0.01, g->out_y + g->out_h - 0.01);
		check_motion(in, g, "pointer: centre", W / 2, H / 2, g->out_x + ((double)(W / 2) + 0.5) * sx,
		             g->out_y + ((double)(H / 2) + 0.5) * sy);
	}

	/* 10. Clicks at the centre: click count 1, then 2 (double click), right, middle. */
	{
		macrdp_input_button(in, 1, true);
		macrdp_input_button(in, 1, false);
		macrdp_input_button(in, 1, true);
		macrdp_input_button(in, 1, false);
		n = macrdp_evtap_take(4, got);
		macrdp_evtap_result(n == 4 && got[0].type == kCGEventLeftMouseDown && got[0].click == 1 &&
		           got[1].type == kCGEventLeftMouseUp && got[2].type == kCGEventLeftMouseDown &&
		           got[2].click == 2 && got[3].click == 2,
		       "buttons: left click, then double", "click state not 1 then 2");

		macrdp_evtap_sleep_ms(600); /* past the double-click interval */
		macrdp_input_button(in, 3, true);
		macrdp_input_button(in, 3, false);
		macrdp_input_button(in, 2, true);
		macrdp_input_button(in, 2, false);
		n = macrdp_evtap_take(4, got);
		macrdp_evtap_result(n == 4 && got[0].type == kCGEventRightMouseDown && got[0].click == 1 &&
		           got[1].type == kCGEventRightMouseUp && got[2].type == kCGEventOtherMouseDown &&
		           got[2].button == 2 && got[3].type == kCGEventOtherMouseUp,
		       "buttons: right + middle", "wrong event types / button number");
	}

	/* 11. Drag: motion with the left button held is a leftMouseDragged. */
	{
		macrdp_evtap_sleep_ms(600);
		macrdp_input_button(in, 1, true);
		macrdp_input_motion(in, g->surface_w / 2 + 20, g->surface_h / 2 + 20);
		macrdp_input_button(in, 1, false);
		n = macrdp_evtap_take(3, got);
		macrdp_evtap_result(n == 3 && got[1].type == kCGEventLeftMouseDragged && got[0].click == 1,
		       "buttons: drag", n == 3 ? macrdp_evtap_type_name(got[1].type) : "wrong event count");
	}

	/* 12. Wheel: one notch = 3 lines; RDP up = +axis1; RDP "negative" hwheel (button 6)
	 * = +axis2, matching FreeRDP's own Mac client (NSEvent deltaX > 0 ↔ negative). */
	{
		macrdp_input_button(in, 4, true);
		macrdp_input_button(in, 4, false); /* up: ignored */
		macrdp_input_button(in, 5, true);
		macrdp_input_button(in, 6, true);
		macrdp_input_button(in, 7, true);
		n = macrdp_evtap_take(4, got);
		char why[160] = "expected 4 scroll events";
		if (n == 4)
			snprintf(why, sizeof(why), "deltas (dy,dx): (%lld,%lld) (%lld,%lld) (%lld,%lld) (%lld,%lld)",
			         (long long)got[0].dy, (long long)got[0].dx, (long long)got[1].dy,
			         (long long)got[1].dx, (long long)got[2].dy, (long long)got[2].dx,
			         (long long)got[3].dy, (long long)got[3].dx);
		macrdp_evtap_result(n == 4 && got[0].type == kCGEventScrollWheel && got[0].dy == 3 && got[0].dx == 0 &&
		           got[1].dy == -3 && got[2].dx == 3 && got[2].dy == 0 && got[3].dx == -3,
		       "wheel: up/down/left/right", why);
	}

	/* 13. Close releases anything still held (no stuck Shift or button). */
	{
		macrdp_input_key(in, 0x2A, false, true);
		macrdp_input_button(in, 1, true);
		macrdp_evtap_take(2, got);
		macrdp_input_close(in);
		in = NULL;
		n = macrdp_evtap_take(2, got);
		bool up_btn = false, up_shift = false;
		for (int i = 0; i < n; i++)
		{
			if (got[i].type == kCGEventLeftMouseUp)
				up_btn = true;
			if (got[i].type == kCGEventFlagsChanged && got[i].keycode == kVK_Shift &&
			    !(got[i].flags & kCGEventFlagMaskShift))
				up_shift = true;
		}
		macrdp_evtap_result(up_btn && up_shift, "close: releases held keys/buttons",
		       up_btn ? "Shift not released" : "button not released");
	}

	macrdp_evtap_sleep_ms(50);
	macrdp_evtap_stop();
	CGWarpMouseCursorPosition(home); /* swallowed moves may still have moved it */
	CGAssociateMouseAndMouseCursorPosition(true);
	printf("input-test: %d passed, %d failed\n", macrdp_evtap_passes(), macrdp_evtap_failures());
	return macrdp_evtap_failures() ? 1 : 0;
}
