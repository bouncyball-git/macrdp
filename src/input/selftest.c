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
#include "syskeys.h"

#include <IOKit/hidsystem/ev_keymap.h>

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
	macrdp_input_use_modmap(in, MACRDP_MODMAP_DEFAULT); /* whatever the config says */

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
		macrdp_input_use_modmap(in, MACRDP_MODMAP_CTRL_CMD);
		macrdp_input_key(in, 0x1D, false, true);
		press(in, 0x2E, false);
		macrdp_input_key(in, 0x1D, false, false);
		macrdp_input_use_modmap(in, MACRDP_MODMAP_DEFAULT);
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

	/* 5c. Every scancode a PC keyboard (101/102/104/105/106/107-key, JIS, Korean)
	 * sends produces exactly one clean press/release pair: same key code down and up,
	 * no modifier left behind. Caps Lock (would flip the real lock) and Num Lock
	 * (client state, tested above) are covered separately; media keys below. */
	{
		const bool caps = (CGEventSourceFlagsState(kCGEventSourceStateHIDSystemState) &
		                   kCGEventFlagMaskAlphaShift) != 0;
		macrdp_input_sync_locks(in, caps, true, false); /* keypad types digits */
		static const uint16_t keys[] = { /* 0xE0xx = E0-prefixed */
			/* main block, F1-F12, keypad (Num Lock on), ISO, F13-F20, JIS, Korean */
			0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08,
			0x09, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F, 0x10,
			0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18,
			0x19, 0x1A, 0x1B, 0x1C, 0x1D, 0x1E, 0x1F, 0x20,
			0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27, 0x28,
			0x29, 0x2A, 0x2B, 0x2C, 0x2D, 0x2E, 0x2F, 0x30,
			0x31, 0x32, 0x33, 0x34, 0x35, 0x36, 0x37, 0x38,
			0x39, 0x3B, 0x3C, 0x3D, 0x3E, 0x3F, 0x40, 0x41,
			0x42, 0x43, 0x44, 0x46, 0x47, 0x48, 0x49, 0x4A,
			0x4B, 0x4C, 0x4D, 0x4E, 0x4F, 0x50, 0x51, 0x52,
			0x53, 0x54, 0x56, 0x57, 0x58, 0x59, 0x64, 0x65,
			0x66, 0x67, 0x68, 0x69, 0x6A, 0x6B, 0x70, 0x71,
			0x72, 0x73, 0x79, 0x7B, 0x7D, 0x7E,
			/* E0: keypad Enter/divide, right Ctrl/Alt, Print Screen, Ctrl+Break,
			 * navigation block, arrows, Win, Menu */
			0xE01C, 0xE01D, 0xE035, 0xE037, 0xE038, 0xE046,
			0xE047, 0xE048, 0xE049, 0xE04B, 0xE04D, 0xE04F,
			0xE050, 0xE051, 0xE052, 0xE053, 0xE05B, 0xE05C,
			0xE05D,
		};
		const int nk = (int)(sizeof(keys) / sizeof(keys[0]));
		int       bad = 0;
		char      why[256] = "";
		for (int i0 = 0; i0 < nk; i0 += MACRDP_EVTAP_MAX / 2)
		{
			const int i1 = i0 + MACRDP_EVTAP_MAX / 2 < nk ? i0 + MACRDP_EVTAP_MAX / 2 : nk;
			for (int i = i0; i < i1; i++)
				press(in, keys[i] & 0xFF, keys[i] >> 8);
			n = macrdp_evtap_take(2 * (i1 - i0), got);
			for (int i = i0; i < i1; i++)
			{
				const int           k = 2 * (i - i0);
				const macrdp_evrec* d = k < n ? &got[k] : NULL;
				const macrdp_evrec* u = k + 1 < n ? &got[k + 1] : NULL;
				const CGEventFlags  dm = d ? d->flags & MACRDP_EVTAP_MODS & ~kCGEventFlagMaskNumericPad : 0;
				const CGEventFlags  um = u ? u->flags & MACRDP_EVTAP_MODS & ~kCGEventFlagMaskNumericPad : 0;
				const bool          isflag = d && d->type == kCGEventFlagsChanged;
				const bool ok = d && u && d->keycode == u->keycode &&
				                (isflag ? (u->type == kCGEventFlagsChanged && dm != 0 && um == 0)
				                        : (d->type == kCGEventKeyDown && u->type == kCGEventKeyUp &&
				                           dm == 0 && um == 0));
				if (!ok && bad++ < 4)
					snprintf(why + strlen(why), sizeof(why) - strlen(why), "%s%s0x%02X ",
					         bad > 1 ? "" : "bad: ", (keys[i] >> 8) ? "E0 " : "", keys[i] & 0xFF);
			}
			if (n != 2 * (i1 - i0) && bad++ < 4)
				snprintf(why + strlen(why), sizeof(why) - strlen(why), "[%d events for %d keys] ",
				         n, i1 - i0);
		}
		char name[96];
		snprintf(name, sizeof(name), "keys: all %d PC scancodes press+release cleanly", nk);
		macrdp_evtap_result(bad == 0, name, why);
	}

	/* 5d. Keys whose macOS counterpart is a convention, checked by key code. */
	{
		press(in, 0x5D, true); /* Menu */
		press(in, 0x37, true); /* Print Screen */
		press(in, 0x46, true); /* Ctrl+Break */
		press(in, 0x56, false); /* ISO \| */
		const macrdp_key_exp e[] = {
			{ kCGEventKeyDown, kVK_ContextualMenu, 0 }, { kCGEventKeyUp, kVK_ContextualMenu, 0 },
			{ kCGEventKeyDown, kVK_F13, 0 },            { kCGEventKeyUp, kVK_F13, 0 },
			{ kCGEventKeyDown, kVK_F15, 0 },            { kCGEventKeyUp, kVK_F15, 0 },
			{ kCGEventKeyDown, kVK_ISO_Section, 0 },    { kCGEventKeyUp, kVK_ISO_Section, 0 },
		};
		n = macrdp_evtap_take(8, got);
		macrdp_evtap_check_keys("keys: Menu/PrtSc/Break/ISO", got, n, e, 8);
	}

	/* 5e. Keys with no Mac meaning (power, browser) and fake shifts post nothing. */
	{
		press(in, 0x5E, true);
		press(in, 0x6A, true);
		press(in, 0x2A, true);
		n = macrdp_evtap_take(1, got);
		macrdp_evtap_result(n == 0, "keys: power/browser/fake-shift ignored", "events were posted");
	}

	/* 5f. Media keys are NSSystemDefined events (what changes the volume), not key
	 * codes; a release without a press is dropped. Up then down: net no change even
	 * if the tap missed them. */
	{
		press(in, 0x30, true); /* Volume Up */
		press(in, 0x2E, true); /* Volume Down */
		macrdp_input_key(in, 0x20, true, false); /* stray Mute release */
		n = macrdp_evtap_take(4, got);
		const int want[4] = { NX_KEYTYPE_SOUND_UP, NX_KEYTYPE_SOUND_UP, NX_KEYTYPE_SOUND_DOWN,
			                  NX_KEYTYPE_SOUND_DOWN };
		bool      ok = n == 4;
		for (int i = 0; ok && i < 4; i++)
			ok = got[i].type == MACRDP_EVTAP_SYSDEFINED && got[i].sys_key == want[i] &&
			     got[i].sys_down == (i % 2 == 0);
		char why[96];
		snprintf(why, sizeof(why), "%d events, first %s key %d", n,
		         n ? macrdp_evtap_type_name(got[0].type) : "-", n ? got[0].sys_key : -1);
		macrdp_evtap_result(ok, "keys: media keys (volume) as system events", why);
	}

	/* 5g. release_keys (client regained focus): held modifiers come back up. */
	{
		macrdp_input_key(in, 0x2A, false, true);
		macrdp_input_key(in, 0x5B, true, true);
		macrdp_evtap_take(2, got);
		macrdp_input_release_keys(in);
		n = macrdp_evtap_take(2, got);
		const CGEventFlags left = n == 2 ? got[1].flags & MACRDP_EVTAP_MODS : ~0ull;
		macrdp_evtap_result(n == 2 && got[0].type == kCGEventFlagsChanged &&
		                        got[1].type == kCGEventFlagsChanged && left == 0,
		                    "keys: release_keys lifts held Shift+Cmd", "modifiers still set");
	}

	/* 6. Client autorepeat: each repeated down is another plain keyDown (AppKit
	 * ignores injected events flagged autorepeat — a held key would act once); a
	 * held modifier's repeats post nothing. */
	{
		macrdp_input_key(in, 0x2A, false, true);
		macrdp_input_key(in, 0x2A, false, true); /* Shift repeat: nothing */
		macrdp_input_key(in, 0x1E, false, true);
		macrdp_input_key(in, 0x1E, false, true);
		macrdp_input_key(in, 0x1E, false, true);
		macrdp_input_key(in, 0x1E, false, false);
		macrdp_input_key(in, 0x2A, false, false);
		n = macrdp_evtap_take(6, got);
		bool ok = n == 6 && got[0].type == kCGEventFlagsChanged && got[5].type == kCGEventFlagsChanged;
		for (int i = 1; ok && i <= 3; i++)
			ok = got[i].type == kCGEventKeyDown && got[i].keycode == kVK_ANSI_A && got[i].repeat == 0 &&
			     (got[i].flags & kCGEventFlagMaskShift);
		char why[96];
		snprintf(why, sizeof(why), "%d events (want 6), repeat flags %lld %lld", n,
		         n > 2 ? (long long)got[2].repeat : -1, n > 3 ? (long long)got[3].repeat : -1);
		macrdp_evtap_result(ok && got[4].type == kCGEventKeyUp, "keys: held Shift+A repeats as plain keyDowns",
		                    why);
	}

	/* 6b. A release undoes what the press posted, even if Num Lock flipped while the
	 * key was down; a release without a press posts nothing. */
	{
		const bool caps = (CGEventSourceFlagsState(kCGEventSourceStateHIDSystemState) &
		                   kCGEventFlagMaskAlphaShift) != 0;
		macrdp_input_sync_locks(in, caps, false, false);
		macrdp_input_key(in, 0x4B, false, true);  /* keypad 4, Num Lock off → Left down */
		macrdp_input_sync_locks(in, caps, true, false);
		macrdp_input_key(in, 0x4B, false, false); /* → Left up, not Keypad4 up */
		macrdp_input_key(in, 0x57, false, false); /* stray F11 release */
		const macrdp_key_exp e[] = {
			{ kCGEventKeyDown, kVK_LeftArrow, kCGEventFlagMaskNumericPad },
			{ kCGEventKeyUp, kVK_LeftArrow, kCGEventFlagMaskNumericPad },
		};
		n = macrdp_evtap_take(2, got);
		macrdp_evtap_check_keys("keys: release matches press; stray release dropped", got, n, e, 2);
	}

	/* 6c. Windows clipboard keys: Shift+Insert → Cmd+V, Ctrl+Insert → Cmd+C,
	 * Shift+Delete → Cmd+X; plain Insert is Help. */
	{
		macrdp_input_key(in, 0x2A, false, true);
		press(in, 0x52, true);
		press(in, 0x53, true);
		macrdp_input_key(in, 0x2A, false, false);
		macrdp_input_key(in, 0x1D, false, true);
		press(in, 0x52, true);
		macrdp_input_key(in, 0x1D, false, false);
		press(in, 0x52, true);
		const macrdp_key_exp e[] = {
			{ kCGEventFlagsChanged, kVK_Shift, kCGEventFlagMaskShift },
			{ kCGEventKeyDown, kVK_ANSI_V, kCGEventFlagMaskCommand },
			{ kCGEventKeyUp, kVK_ANSI_V, kCGEventFlagMaskCommand },
			{ kCGEventKeyDown, kVK_ANSI_X, kCGEventFlagMaskCommand },
			{ kCGEventKeyUp, kVK_ANSI_X, kCGEventFlagMaskCommand },
			{ kCGEventFlagsChanged, kVK_Shift, 0 },
			{ kCGEventFlagsChanged, kVK_Control, kCGEventFlagMaskControl },
			{ kCGEventKeyDown, kVK_ANSI_C, kCGEventFlagMaskCommand },
			{ kCGEventKeyUp, kVK_ANSI_C, kCGEventFlagMaskCommand },
			{ kCGEventFlagsChanged, kVK_Control, 0 },
			{ kCGEventKeyDown, kVK_Help, 0 },
			{ kCGEventKeyUp, kVK_Help, 0 },
		};
		n = macrdp_evtap_take(12, got);
		macrdp_evtap_check_keys("keys: Shift/Ctrl+Insert, Shift+Delete clipboard", got, n, e, 12);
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
