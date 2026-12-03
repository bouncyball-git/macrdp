/* RDP input probe: end-to-end check of macrdp's input path over a real RDP session.
 *
 *   rdp-input-probe /v:127.0.0.1:<port> /u:<user> /p:<pw> /cert:ignore [/gfx:...]
 *
 * A minimal FreeRDP client (built against deps/client) connects to a running macrdp
 * and, once streaming is live, sends a scripted sequence of RDP keyboard, unicode
 * and mouse input. The server injects it with CGEvent; this process watches those
 * events through the evtap recorder (events tagged MACRDP_EVENT_TAG, i.e. posted by
 * macrdp) and swallows them, so nothing reaches the focused app. Checks cover
 * peer.c's translation: scancode/extended flags, Shift chords, unicode, pointer
 * scaling from the (downscaled) client desktop to global points, clicks that carry
 * their own position, double clicks, wheel/hwheel and X buttons.
 *
 * Exit status: 0 all checks passed, 1 a check failed, 2 setup/connect failure. */
#include <Carbon/Carbon.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include <freerdp/client.h>
#include <freerdp/client/cmdline.h>
#include <freerdp/freerdp.h>
#include <freerdp/gdi/gdi.h>
#include <freerdp/input.h>
#include <freerdp/scancode.h>
#include <winpr/sysinfo.h>

#include "evtap.h"

typedef struct
{
	rdpClientContext common;
} probe_ctx;

static BOOL probe_desktop_resize(rdpContext* context)
{
	return gdi_resize(context->gdi, freerdp_settings_get_uint32(context->settings, FreeRDP_DesktopWidth),
	                  freerdp_settings_get_uint32(context->settings, FreeRDP_DesktopHeight));
}

static BOOL probe_pre_connect(freerdp* instance)
{
	rdpContext* c = instance->context;
	/* Look like the Windows mstsc this server is mostly used from: the server's
	 * "auto" modifier layout then swaps Ctrl⇄Cmd. */
	if (!freerdp_settings_set_uint32(c->settings, FreeRDP_OsMajorType, OSMAJORTYPE_WINDOWS))
		return FALSE;
	return PubSub_SubscribeChannelConnected(c->pubSub, freerdp_client_OnChannelConnectedEventHandler) >= 0 &&
	       PubSub_SubscribeChannelDisconnected(c->pubSub, freerdp_client_OnChannelDisconnectedEventHandler) >= 0;
}

static BOOL probe_post_connect(freerdp* instance)
{
	if (!gdi_init(instance, PIXEL_FORMAT_XRGB32))
		return FALSE;
	instance->context->update->DesktopResize = probe_desktop_resize;
	return TRUE;
}

static void probe_post_disconnect(freerdp* instance)
{
	rdpContext* c = instance->context;
	PubSub_UnsubscribeChannelConnected(c->pubSub, freerdp_client_OnChannelConnectedEventHandler);
	PubSub_UnsubscribeChannelDisconnected(c->pubSub, freerdp_client_OnChannelDisconnectedEventHandler);
	gdi_free(instance);
}

static BOOL probe_client_new(freerdp* instance, rdpContext* context)
{
	(void)context;
	instance->PreConnect = probe_pre_connect;
	instance->PostConnect = probe_post_connect;
	instance->PostDisconnect = probe_post_disconnect;
	return TRUE;
}

static int probe_entry(RDP_CLIENT_ENTRY_POINTS* ep)
{
	ZeroMemory(ep, sizeof(*ep));
	ep->Version = RDP_CLIENT_INTERFACE_VERSION;
	ep->Size = sizeof(RDP_CLIENT_ENTRY_POINTS_V1);
	ep->ContextSize = sizeof(probe_ctx);
	ep->ClientNew = probe_client_new;
	return 0;
}

/* Run the client's event loop for `ms` (decodes frames, sends acks). */
static BOOL pump(rdpContext* c, DWORD ms)
{
	const UINT64 end = GetTickCount64() + ms;
	for (;;)
	{
		const UINT64 now = GetTickCount64();
		if (now >= end)
			return TRUE;
		if (freerdp_shall_disconnect_context(c))
			return FALSE;
		HANDLE      h[MAXIMUM_WAIT_OBJECTS];
		const DWORD n = freerdp_get_event_handles(c, h, ARRAYSIZE(h));
		if (n == 0)
			return FALSE;
		if (WaitForMultipleObjects(n, h, FALSE, (DWORD)(end - now)) == WAIT_FAILED)
			return FALSE;
		if (!freerdp_check_event_handles(c))
			return FALSE;
	}
}

/* Pump while the server injects, then collect what the tap recorded. */
static int collect(rdpContext* c, int want, macrdp_evrec* got)
{
	pump(c, 250);
	return macrdp_evtap_take(want, got);
}

static void key(rdpInput* in, UINT8 sc, BOOL ext, BOOL down)
{
	freerdp_input_send_keyboard_event_ex(in, down, FALSE, MAKE_RDP_SCANCODE(sc, ext));
}

static void press(rdpInput* in, UINT8 sc, BOOL ext)
{
	key(in, sc, ext, TRUE);
	key(in, sc, ext, FALSE);
}

/* Expected global point for an RDP desktop pixel (pixel centre, main display). */
typedef struct
{
	CGRect disp;
	int    dw, dh;
} map_t;

static CGPoint expect_pt(const map_t* m, int x, int y)
{
	return CGPointMake(m->disp.origin.x + (x + 0.5) * m->disp.size.width / m->dw,
	                   m->disp.origin.y + (y + 0.5) * m->disp.size.height / m->dh);
}

static bool at(CGPoint a, CGPoint b)
{
	return fabs(a.x - b.x) < 0.02 && fabs(a.y - b.y) < 0.02;
}

static void run_script(rdpContext* c)
{
	rdpInput*    in = c->input;
	macrdp_evrec got[MACRDP_EVTAP_MAX];
	int          n;
	char         why[200];

	const map_t m = {
		.disp = CGDisplayBounds(CGMainDisplayID()),
		.dw = (int)freerdp_settings_get_uint32(c->settings, FreeRDP_DesktopWidth),
		.dh = (int)freerdp_settings_get_uint32(c->settings, FreeRDP_DesktopHeight),
	};
	printf("probe: client desktop %dx%d, main display %.0fx%.0f pt at (%.0f,%.0f)\n", m.dw, m.dh,
	       m.disp.size.width, m.disp.size.height, m.disp.origin.x, m.disp.origin.y);

	/* 1. Scancodes → ANSI key codes. */
	{
		press(in, 0x32, FALSE);
		press(in, 0x1E, FALSE);
		press(in, 0x2E, FALSE);
		const macrdp_key_exp e[] = {
			{ kCGEventKeyDown, kVK_ANSI_M, 0 }, { kCGEventKeyUp, kVK_ANSI_M, 0 },
			{ kCGEventKeyDown, kVK_ANSI_A, 0 }, { kCGEventKeyUp, kVK_ANSI_A, 0 },
			{ kCGEventKeyDown, kVK_ANSI_C, 0 }, { kCGEventKeyUp, kVK_ANSI_C, 0 },
		};
		n = collect(c, 6, got);
		macrdp_evtap_check_keys("rdp keys: 'mac'", got, n, e, 6);
	}

	/* 2. Shift chord; extended flag → right Ctrl, arrow. Windows client, so (auto
	 * layout) Ctrl → Command and Win → Control. */
	{
		key(in, 0x2A, FALSE, TRUE);
		press(in, 0x1E, FALSE);
		key(in, 0x2A, FALSE, FALSE);
		press(in, 0x1D, TRUE);
		press(in, 0x5B, TRUE);
		press(in, 0x48, TRUE);
		const macrdp_key_exp e[] = {
			{ kCGEventFlagsChanged, kVK_Shift, kCGEventFlagMaskShift },
			{ kCGEventKeyDown, kVK_ANSI_A, kCGEventFlagMaskShift },
			{ kCGEventKeyUp, kVK_ANSI_A, kCGEventFlagMaskShift },
			{ kCGEventFlagsChanged, kVK_Shift, 0 },
			{ kCGEventFlagsChanged, kVK_RightCommand, kCGEventFlagMaskCommand },
			{ kCGEventFlagsChanged, kVK_RightCommand, 0 },
			{ kCGEventFlagsChanged, kVK_Control, kCGEventFlagMaskControl },
			{ kCGEventFlagsChanged, kVK_Control, 0 },
			{ kCGEventKeyDown, kVK_UpArrow, kCGEventFlagMaskNumericPad },
			{ kCGEventKeyUp, kVK_UpArrow, kCGEventFlagMaskNumericPad },
		};
		n = collect(c, 10, got);
		macrdp_evtap_check_keys("rdp keys: Shift+A, RCtrl→Cmd, Win→Ctrl, Up", got, n, e, 10);
	}

	/* 2a. AltGr: Windows sends it as left Ctrl + right Alt. On a Mac that must be
	 * Option alone (AltGr+Q = '@' on a German layout ↔ Option+Q), never Ctrl+Option. */
	{
		key(in, 0x1D, FALSE, TRUE);
		key(in, 0x38, TRUE, TRUE);
		key(in, 0x1D, FALSE, TRUE); /* autorepeat of the fake Ctrl */
		press(in, 0x10, FALSE);
		key(in, 0x1D, FALSE, FALSE);
		key(in, 0x38, TRUE, FALSE);
		const macrdp_key_exp e[] = {
			{ kCGEventFlagsChanged, kVK_RightOption, kCGEventFlagMaskAlternate },
			{ kCGEventKeyDown, kVK_ANSI_Q, kCGEventFlagMaskAlternate },
			{ kCGEventKeyUp, kVK_ANSI_Q, kCGEventFlagMaskAlternate },
			{ kCGEventFlagsChanged, kVK_RightOption, 0 },
		};
		n = collect(c, 4, got);
		macrdp_evtap_check_keys("rdp keys: AltGr+Q → Option+Q (no Ctrl)", got, n, e, 4);
	}

	/* 2b'. Real left Ctrl: as a chord (Ctrl+C → Cmd+C), and alone (sent after the
	 * short hold-back), so neither is lost to the AltGr detection. */
	{
		key(in, 0x1D, FALSE, TRUE);
		press(in, 0x2E, FALSE);
		key(in, 0x1D, FALSE, FALSE);
		key(in, 0x1D, FALSE, TRUE);
		pump(c, 150);
		key(in, 0x1D, FALSE, FALSE);
		const macrdp_key_exp e[] = {
			{ kCGEventFlagsChanged, kVK_Command, kCGEventFlagMaskCommand },
			{ kCGEventKeyDown, kVK_ANSI_C, kCGEventFlagMaskCommand },
			{ kCGEventKeyUp, kVK_ANSI_C, kCGEventFlagMaskCommand },
			{ kCGEventFlagsChanged, kVK_Command, 0 },
			{ kCGEventFlagsChanged, kVK_Command, kCGEventFlagMaskCommand },
			{ kCGEventFlagsChanged, kVK_Command, 0 },
		};
		n = collect(c, 6, got);
		macrdp_evtap_check_keys("rdp keys: Ctrl+C → Cmd+C, lone Ctrl", got, n, e, 6);
	}

	/* 2c. Ctrl+click: the held-back Ctrl lands before the click and is on it. */
	{
		key(in, 0x1D, FALSE, TRUE);
		freerdp_input_send_mouse_event(in, PTR_FLAGS_DOWN | PTR_FLAGS_BUTTON1, 50, 50);
		freerdp_input_send_mouse_event(in, PTR_FLAGS_BUTTON1, 50, 50);
		key(in, 0x1D, FALSE, FALSE);
		n = collect(c, 5, got);
		int dn = -1;
		for (int i = 0; i < n; i++)
			if (got[i].type == kCGEventLeftMouseDown)
				dn = i;
		snprintf(why, sizeof(why), "%d events, first %s, click flags 0x%llX", n,
		         n ? macrdp_evtap_type_name(got[0].type) : "-",
		         dn >= 0 ? (unsigned long long)(got[dn].flags & MACRDP_EVTAP_MODS) : 0ull);
		macrdp_evtap_result(n >= 4 && got[0].type == kCGEventFlagsChanged && got[0].keycode == kVK_Command &&
		                        dn > 0 && (got[dn].flags & kCGEventFlagMaskCommand),
		                    "rdp keys: Ctrl+click → Cmd+click", why);
		pump(c, 600); /* past the double-click interval for the click tests below */
	}

	/* 2d. A Synchronize (client regained focus) releases keys still held: whatever
	 * was let go while the client was unfocused never reached us. */
	{
		const UINT32 caps = (CGEventSourceFlagsState(kCGEventSourceStateHIDSystemState) &
		                     kCGEventFlagMaskAlphaShift)
		                        ? KBD_SYNC_CAPS_LOCK
		                        : 0;
		key(in, 0x38, FALSE, TRUE); /* Alt down (Alt+Tab away) … */
		freerdp_input_send_synchronize_event(in, caps | KBD_SYNC_NUM_LOCK); /* … focus back */
		const macrdp_key_exp e[] = {
			{ kCGEventFlagsChanged, kVK_Option, kCGEventFlagMaskAlternate },
			{ kCGEventFlagsChanged, kVK_Option, 0 },
		};
		n = collect(c, 2, got);
		macrdp_evtap_check_keys("rdp keys: Synchronize releases held Alt", got, n, e, 2);
	}

	/* 2b. Num Lock off (client Synchronize) → keypad navigates; Pause (E1 Ctrl + Num
	 * Lock) is swallowed and must not flip Num Lock; Num Lock back on → digits. Caps
	 * Lock is sent as it is now, so the Mac's real Caps Lock is left alone. */
	{
		const UINT32 caps = (CGEventSourceFlagsState(kCGEventSourceStateHIDSystemState) &
		                     kCGEventFlagMaskAlphaShift)
		                        ? KBD_SYNC_CAPS_LOCK
		                        : 0;
		freerdp_input_send_synchronize_event(in, caps);
		key(in, 0x2A, FALSE, TRUE);
		press(in, 0x4B, FALSE); /* Shift + keypad 4 → Shift+Left */
		key(in, 0x2A, FALSE, FALSE);
		freerdp_input_send_keyboard_pause_event(in);
		press(in, 0x4B, FALSE); /* still Left */
		freerdp_input_send_synchronize_event(in, caps | KBD_SYNC_NUM_LOCK);
		press(in, 0x4B, FALSE); /* keypad 4 */
		const macrdp_key_exp e[] = {
			{ kCGEventFlagsChanged, kVK_Shift, kCGEventFlagMaskShift },
			{ kCGEventKeyDown, kVK_LeftArrow, kCGEventFlagMaskShift | kCGEventFlagMaskNumericPad },
			{ kCGEventKeyUp, kVK_LeftArrow, kCGEventFlagMaskShift | kCGEventFlagMaskNumericPad },
			{ kCGEventFlagsChanged, kVK_Shift, 0 },
			{ kCGEventKeyDown, kVK_LeftArrow, kCGEventFlagMaskNumericPad },
			{ kCGEventKeyUp, kVK_LeftArrow, kCGEventFlagMaskNumericPad },
			{ kCGEventKeyDown, kVK_ANSI_Keypad4, kCGEventFlagMaskNumericPad },
			{ kCGEventKeyUp, kVK_ANSI_Keypad4, kCGEventFlagMaskNumericPad },
		};
		n = collect(c, 8, got);
		macrdp_evtap_check_keys("rdp keys: Num Lock, Pause", got, n, e, 8);
	}

	/* 3. Unicode input (soft keyboards/IME): é and a surrogate pair. */
	{
		const UINT16 cu[] = { 0x00E9, 0xD83D, 0xDE00 };
		for (size_t i = 0; i < ARRAYSIZE(cu); i++)
			freerdp_input_send_unicode_keyboard_event(in, 0, cu[i]);
		for (size_t i = 0; i < ARRAYSIZE(cu); i++)
			freerdp_input_send_unicode_keyboard_event(in, KBD_FLAGS_RELEASE, cu[i]);
		n = collect(c, 4, got);
		const bool ok = n == 4 && got[0].type == kCGEventKeyDown && got[0].n == 1 &&
		                got[0].str[0] == 0x00E9 && got[2].type == kCGEventKeyDown && got[2].n == 2 &&
		                got[2].str[0] == 0xD83D && got[2].str[1] == 0xDE00;
		snprintf(why, sizeof(why), "%d events; first len %d U+%04X", n, n ? (int)got[0].n : 0,
		         n ? got[0].str[0] : 0);
		macrdp_evtap_result(ok, "rdp unicode: é 😀", why);
	}

	/* 4. Pointer moves scale the client desktop onto the display (in points). */
	{
		const int pts[3][2] = { { 100, 100 }, { m.dw - 1, m.dh - 1 }, { m.dw / 2, m.dh / 3 } };
		for (int i = 0; i < 3; i++)
		{
			freerdp_input_send_mouse_event(in, PTR_FLAGS_MOVE, (UINT16)pts[i][0], (UINT16)pts[i][1]);
			n = collect(c, 1, got);
			const CGPoint w = expect_pt(&m, pts[i][0], pts[i][1]);
			snprintf(why, sizeof(why), "rdp (%d,%d): %d events, at (%.2f,%.2f), want (%.2f,%.2f)",
			         pts[i][0], pts[i][1], n, n ? got[0].loc.x : 0, n ? got[0].loc.y : 0, w.x, w.y);
			char name[64];
			snprintf(name, sizeof(name), "rdp pointer: move to (%d,%d)", pts[i][0], pts[i][1]);
			macrdp_evtap_result(n == 1 && got[0].type == kCGEventMouseMoved && at(got[0].loc, w),
			                    name, why);
		}
	}

	/* 5. A double click sent WITHOUT a preceding move lands at its own position. */
	{
		const int x = 300, y = 200;
		for (int i = 0; i < 2; i++)
		{
			freerdp_input_send_mouse_event(in, PTR_FLAGS_BUTTON1 | PTR_FLAGS_DOWN, x, y);
			freerdp_input_send_mouse_event(in, PTR_FLAGS_BUTTON1, x, y);
		}
		n = collect(c, 5, got);
		const CGPoint w = expect_pt(&m, x, y);
		const bool    ok = n == 5 && got[0].type == kCGEventMouseMoved && at(got[0].loc, w) &&
		                got[1].type == kCGEventLeftMouseDown && at(got[1].loc, w) &&
		                got[1].click == 1 && got[3].type == kCGEventLeftMouseDown &&
		                got[3].click == 2 && got[4].type == kCGEventLeftMouseUp;
		snprintf(why, sizeof(why), "%d events; first %s at (%.2f,%.2f), want (%.2f,%.2f)", n,
		         n ? macrdp_evtap_type_name(got[0].type) : "-", n ? got[0].loc.x : 0,
		         n ? got[0].loc.y : 0, w.x, w.y);
		macrdp_evtap_result(ok, "rdp click: own position + double", why);
	}

	/* 6. Wheel at (0,0) — as many clients send it — scrolls where the pointer is. */
	{
		freerdp_input_send_mouse_event(in, PTR_FLAGS_WHEEL | 0x0078, 0, 0);
		freerdp_input_send_mouse_event(in, PTR_FLAGS_WHEEL | PTR_FLAGS_WHEEL_NEGATIVE | 0x0088, 0, 0);
		freerdp_input_send_mouse_event(in, PTR_FLAGS_HWHEEL | PTR_FLAGS_WHEEL_NEGATIVE | 0x0088, 0, 0);
		freerdp_input_send_mouse_event(in, PTR_FLAGS_HWHEEL | 0x0078, 0, 0);
		n = collect(c, 4, got);
		const CGPoint w = expect_pt(&m, 300, 200);
		bool          ok = n == 4;
		for (int i = 0; ok && i < 4; i++)
			ok = got[i].type == kCGEventScrollWheel && at(got[i].loc, w);
		ok = ok && got[0].dy == 3 && got[1].dy == -3 && got[2].dx == 3 && got[3].dx == -3;
		snprintf(why, sizeof(why), "%d events; dy %lld,%lld dx %lld,%lld", n,
		         n > 0 ? (long long)got[0].dy : 0, n > 1 ? (long long)got[1].dy : 0,
		         n > 2 ? (long long)got[2].dx : 0, n > 3 ? (long long)got[3].dx : 0);
		macrdp_evtap_result(ok, "rdp wheel: up/down/hwheel, in place", why);
	}

	/* 7. Drag as Windows clients send it: press 0x9000, moves 0x1800 (MOVE|BUTTON1
	 * repeated while held — must NOT read as a release), release 0x1000. */
	{
		macrdp_evtap_sleep_ms(600); /* past the double-click interval */
		freerdp_input_send_mouse_event(in, PTR_FLAGS_BUTTON1 | PTR_FLAGS_DOWN, 500, 300);
		for (int i = 1; i <= 3; i++)
			freerdp_input_send_mouse_event(in, PTR_FLAGS_MOVE | PTR_FLAGS_BUTTON1, 500 + 20 * i, 300);
		freerdp_input_send_mouse_event(in, PTR_FLAGS_BUTTON1, 560, 300);
		n = collect(c, 6, got);
		const CGPoint w = expect_pt(&m, 560, 300);
		bool          ok = n == 6 && got[0].type == kCGEventMouseMoved &&
		          got[1].type == kCGEventLeftMouseDown && got[5].type == kCGEventLeftMouseUp &&
		          at(got[5].loc, w);
		for (int i = 2; ok && i < 5; i++)
			ok = got[i].type == kCGEventLeftMouseDragged;
		snprintf(why, sizeof(why), "%d events:", n);
		for (int i = 0; i < n && i < 8; i++)
		{
			strncat(why, " ", sizeof(why) - strlen(why) - 1);
			strncat(why, macrdp_evtap_type_name(got[i].type), sizeof(why) - strlen(why) - 1);
		}
		macrdp_evtap_result(ok, "rdp drag: MOVE|BUTTON1 while held", why);
	}

	/* 8. X1 button at a new position (extended mouse PDU carries x,y too). */
	{
		freerdp_input_send_extended_mouse_event(in, PTR_XFLAGS_DOWN | PTR_XFLAGS_BUTTON1, 400, 250);
		freerdp_input_send_extended_mouse_event(in, PTR_XFLAGS_BUTTON1, 400, 250);
		n = collect(c, 3, got);
		const CGPoint w = expect_pt(&m, 400, 250);
		macrdp_evtap_result(n == 3 && got[0].type == kCGEventMouseMoved && at(got[0].loc, w) &&
		                        got[1].type == kCGEventOtherMouseDown && got[1].button == 3,
		                    "rdp X1 button", "expected move + otherDown(button 3)");
	}
}

int main(int argc, char* argv[])
{
	int rc = 2;
	if (!macrdp_evtap_start())
	{
		fprintf(stderr, "probe: cannot create the event tap — grant Accessibility to the app "
		                "running this (System Settings → Privacy & Security → Accessibility)\n");
		return 2;
	}

	RDP_CLIENT_ENTRY_POINTS ep;
	probe_entry(&ep);
	rdpContext* c = freerdp_client_context_new(&ep);
	if (!c)
		goto out;
	if (freerdp_client_settings_parse_command_line(c->settings, argc, argv, FALSE) != 0)
	{
		fprintf(stderr, "probe: bad arguments\n");
		goto out;
	}
	if (freerdp_client_start(c) != 0 || !freerdp_connect(c->instance))
	{
		fprintf(stderr, "probe: connect failed (0x%08X)\n", freerdp_get_last_error(c));
		goto out;
	}

	/* Wait for the server to start streaming and open its input: tap a Shift until
	 * the injected event shows up (swallowed, like everything else). */
	macrdp_evrec got[MACRDP_EVTAP_MAX];
	bool         live = false;
	for (int i = 0; i < 40 && !live; i++)
	{
		key(c->input, 0x2A, FALSE, TRUE);
		key(c->input, 0x2A, FALSE, FALSE);
		pump(c, 200);
		live = macrdp_evtap_take(0, got) > 0;
	}
	if (!live)
	{
		fprintf(stderr, "probe: no injected input seen within 8s (server input not live?)\n");
		goto disconnect;
	}
	pump(c, 300);
	macrdp_evtap_take(0, got); /* drain */

	run_script(c);
	printf("probe: %d passed, %d failed\n", macrdp_evtap_passes(), macrdp_evtap_failures());
	rc = macrdp_evtap_failures() ? 1 : 0;

disconnect:
	freerdp_disconnect(c->instance);
	freerdp_client_stop(c);
out:
	if (c)
		freerdp_client_context_free(c);
	macrdp_evtap_stop();
	return rc;
}
