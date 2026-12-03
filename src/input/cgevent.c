#include <ApplicationServices/ApplicationServices.h>
#include <Carbon/Carbon.h> /* kVK_* virtual key codes */
#include <IOKit/hidsystem/IOHIDLib.h>
#include <IOKit/hidsystem/IOHIDParameter.h>
#include <IOKit/hidsystem/ev_keymap.h> /* NX_KEYTYPE_* media keys */

#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../log.h"
#include "input.h"
#include "pointer.h"
#include "syskeys.h"

/* CGEvent input backend (docs/PLAN.md §4, Phase 4). Events go into the HID event
 * tap — the same point real hardware enters — so every app, the Dock and the
 * window server see them. Requires the Accessibility permission.
 *
 * macOS derives very little from posted events on its own, so we track the state
 * a real keyboard/mouse driver would: modifier flags (stamped on every event, so
 * Cmd-click and Shift-drag work), held keys (autorepeat flag), held buttons (drag
 * events instead of moves) and click counts (double/triple click). */

#define NO_KEY 0xFFFF
#define MACRDP_WHEEL_LINES 3          /* lines per wheel notch (Windows default) */
#define MACRDP_DOUBLE_CLICK_MS 500    /* macOS default double-click interval */
#define MACRDP_DOUBLE_CLICK_DIST 4.0  /* points */

static macrdp_modmap g_modmap = MACRDP_MODMAP_AUTO;

struct macrdp_input
{
	macrdp_input_geometry g;
	CGEventSourceRef      src;
	io_connect_t          hid; /* IOHIDSystem connection for Caps Lock (0 = none) */

	CGEventFlags flags;      /* modifier flags derived from held modifier keys */
	uint8_t      keydown[128]; /* held mac virtual keys */
	CGPoint      pos;        /* last pointer position (global points) */
	int          buttons;    /* bitmask of held buttons: 1<<0 left, 1<<1 right, 1<<2 other... */

	/* Click counting (per button number). */
	int     last_click_button;
	long    last_click_ms;
	CGPoint last_click_pos;
	int     click_count;

	UniChar high_surrogate; /* pending UTF-16 high half (0 = none) */
	bool    numlock;        /* the CLIENT's Num Lock (macOS has none): off = keypad navigates */

	macrdp_modmap modmap;     /* effective layout (never AUTO) */
	uint8_t       media_down; /* bit per held media key (see media_key) */
	uint8_t       unmapped_logged[32]; /* bit per scancode (base 0-127, ext 128-255) */

	/* What each held scancode posted (SC_IDX), so its release undoes exactly that —
	 * even if Num Lock or the layout changed while it was down — a stray release is
	 * dropped, and a repeat re-posts the same key. NO_KEY = not held; VK_CONSUMED =
	 * held, but its press was handled in full (Num Lock, a clipboard shortcut). */
	uint16_t sc_vk[256];
};

#define SC_IDX(sc, ext) (((ext) ? 128 : 0) | ((sc) & 0x7F))
#define VK_CONSUMED 0xFFFD

static long mono_ms(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

macrdp_modmap macrdp_modmap_from_string(const char* s)
{
	if (s && (strcmp(s, "ctrl-cmd") == 0 || strcmp(s, "swap") == 0))
		return MACRDP_MODMAP_CTRL_CMD;
	if (s && (strcmp(s, "default") == 0 || strcmp(s, "positional") == 0))
		return MACRDP_MODMAP_DEFAULT;
	return MACRDP_MODMAP_AUTO; /* unset, "auto", or unknown */
}

void macrdp_input_set_modmap(macrdp_modmap m)
{
	g_modmap = m;
}

macrdp_modmap macrdp_input_get_modmap(void)
{
	return g_modmap;
}

void macrdp_input_use_modmap(macrdp_input* in, macrdp_modmap m)
{
	if (in)
		in->modmap = (m == MACRDP_MODMAP_CTRL_CMD) ? MACRDP_MODMAP_CTRL_CMD : MACRDP_MODMAP_DEFAULT;
}

/* ---- scancode → virtual key ---- */

/* AT set-1 (non-extended) → kVK_*. */
static uint16_t base_key(int sc)
{
	switch (sc)
	{
		case 0x01: return kVK_Escape;
		case 0x02: return kVK_ANSI_1;
		case 0x03: return kVK_ANSI_2;
		case 0x04: return kVK_ANSI_3;
		case 0x05: return kVK_ANSI_4;
		case 0x06: return kVK_ANSI_5;
		case 0x07: return kVK_ANSI_6;
		case 0x08: return kVK_ANSI_7;
		case 0x09: return kVK_ANSI_8;
		case 0x0A: return kVK_ANSI_9;
		case 0x0B: return kVK_ANSI_0;
		case 0x0C: return kVK_ANSI_Minus;
		case 0x0D: return kVK_ANSI_Equal;
		case 0x0E: return kVK_Delete; /* Backspace */
		case 0x0F: return kVK_Tab;
		case 0x10: return kVK_ANSI_Q;
		case 0x11: return kVK_ANSI_W;
		case 0x12: return kVK_ANSI_E;
		case 0x13: return kVK_ANSI_R;
		case 0x14: return kVK_ANSI_T;
		case 0x15: return kVK_ANSI_Y;
		case 0x16: return kVK_ANSI_U;
		case 0x17: return kVK_ANSI_I;
		case 0x18: return kVK_ANSI_O;
		case 0x19: return kVK_ANSI_P;
		case 0x1A: return kVK_ANSI_LeftBracket;
		case 0x1B: return kVK_ANSI_RightBracket;
		case 0x1C: return kVK_Return;
		case 0x1D: return kVK_Control;
		case 0x1E: return kVK_ANSI_A;
		case 0x1F: return kVK_ANSI_S;
		case 0x20: return kVK_ANSI_D;
		case 0x21: return kVK_ANSI_F;
		case 0x22: return kVK_ANSI_G;
		case 0x23: return kVK_ANSI_H;
		case 0x24: return kVK_ANSI_J;
		case 0x25: return kVK_ANSI_K;
		case 0x26: return kVK_ANSI_L;
		case 0x27: return kVK_ANSI_Semicolon;
		case 0x28: return kVK_ANSI_Quote;
		case 0x29: return kVK_ANSI_Grave;
		case 0x2A: return kVK_Shift;
		case 0x2B: return kVK_ANSI_Backslash;
		case 0x2C: return kVK_ANSI_Z;
		case 0x2D: return kVK_ANSI_X;
		case 0x2E: return kVK_ANSI_C;
		case 0x2F: return kVK_ANSI_V;
		case 0x30: return kVK_ANSI_B;
		case 0x31: return kVK_ANSI_N;
		case 0x32: return kVK_ANSI_M;
		case 0x33: return kVK_ANSI_Comma;
		case 0x34: return kVK_ANSI_Period;
		case 0x35: return kVK_ANSI_Slash;
		case 0x36: return kVK_RightShift;
		case 0x37: return kVK_ANSI_KeypadMultiply;
		case 0x38: return kVK_Option;
		case 0x39: return kVK_Space;
		case 0x3A: return kVK_CapsLock;
		case 0x3B: return kVK_F1;
		case 0x3C: return kVK_F2;
		case 0x3D: return kVK_F3;
		case 0x3E: return kVK_F4;
		case 0x3F: return kVK_F5;
		case 0x40: return kVK_F6;
		case 0x41: return kVK_F7;
		case 0x42: return kVK_F8;
		case 0x43: return kVK_F9;
		case 0x44: return kVK_F10;
		case 0x45: return kVK_ANSI_KeypadClear; /* Num Lock sits there on Mac keypads */
		case 0x46: return kVK_F14;              /* Scroll Lock (macOS convention) */
		case 0x47: return kVK_ANSI_Keypad7;
		case 0x48: return kVK_ANSI_Keypad8;
		case 0x49: return kVK_ANSI_Keypad9;
		case 0x4A: return kVK_ANSI_KeypadMinus;
		case 0x4B: return kVK_ANSI_Keypad4;
		case 0x4C: return kVK_ANSI_Keypad5;
		case 0x4D: return kVK_ANSI_Keypad6;
		case 0x4E: return kVK_ANSI_KeypadPlus;
		case 0x4F: return kVK_ANSI_Keypad1;
		case 0x50: return kVK_ANSI_Keypad2;
		case 0x51: return kVK_ANSI_Keypad3;
		case 0x52: return kVK_ANSI_Keypad0;
		case 0x53: return kVK_ANSI_KeypadDecimal;
		case 0x54: return kVK_F13; /* SysRq (Alt+Print Screen) — Print Screen's key */
		case 0x56: return kVK_ISO_Section; /* ISO key left of Z */
		case 0x57: return kVK_F11;
		case 0x58: return kVK_F12;
		case 0x59: return kVK_ANSI_KeypadEquals;
		case 0x64: return kVK_F13;
		case 0x65: return kVK_F14;
		case 0x66: return kVK_F15;
		case 0x67: return kVK_F16;
		case 0x68: return kVK_F17;
		case 0x69: return kVK_F18;
		case 0x6A: return kVK_F19;
		case 0x6B: return kVK_F20;
		case 0x70: return kVK_JIS_Kana;
		case 0x71: return kVK_JIS_Eisu; /* Korean Hanja → LANG2 */
		case 0x72: return kVK_JIS_Kana; /* Korean Hangul → LANG1 */
		case 0x73: return kVK_JIS_Underscore; /* JIS Ro */
		case 0x79: return kVK_JIS_Kana;       /* Henkan */
		case 0x7B: return kVK_JIS_Eisu;       /* Muhenkan */
		case 0x7D: return kVK_JIS_Yen;
		case 0x7E: return kVK_JIS_KeypadComma;
		default: return NO_KEY;
	}
}

/* E0-prefixed (extended) set-1 → kVK_*. */
static uint16_t ext_key(int sc)
{
	switch (sc)
	{
		case 0x1C: return kVK_ANSI_KeypadEnter;
		case 0x1D: return kVK_RightControl;
		case 0x35: return kVK_ANSI_KeypadDivide;
		case 0x37: return kVK_F13; /* Print Screen (macOS convention) */
		case 0x46: return kVK_F15; /* Ctrl+Break (Pause's key, macOS convention) */
		case 0x5D: return kVK_ContextualMenu; /* Menu / Apps key */
		case 0x71: return kVK_JIS_Eisu;       /* Hanja (some clients send it E0) */
		case 0x72: return kVK_JIS_Kana;       /* Hangul */
		case 0x38: return kVK_RightOption;
		case 0x47: return kVK_Home;
		case 0x48: return kVK_UpArrow;
		case 0x49: return kVK_PageUp;
		case 0x4B: return kVK_LeftArrow;
		case 0x4D: return kVK_RightArrow;
		case 0x4F: return kVK_End;
		case 0x50: return kVK_DownArrow;
		case 0x51: return kVK_PageDown;
		case 0x52: return kVK_Help; /* Insert */
		case 0x53: return kVK_ForwardDelete;
		case 0x5B: return kVK_Command;      /* Left Win */
		case 0x5C: return kVK_RightCommand; /* Right Win */
		default: return NO_KEY;
	}
}

/* Keypad scancodes with Num Lock off (Windows semantics): navigation keys. NO_KEY =
 * not a keypad navigation key (keep the normal mapping); NO_KEY_NAV_NONE = keypad 5,
 * which does nothing without Num Lock. */
#define NO_KEY_NAV_NONE 0xFFFE
static uint16_t keypad_nav_key(int scancode)
{
	switch (scancode)
	{
		case 0x47: return kVK_Home;
		case 0x48: return kVK_UpArrow;
		case 0x49: return kVK_PageUp;
		case 0x4B: return kVK_LeftArrow;
		case 0x4C: return NO_KEY_NAV_NONE;
		case 0x4D: return kVK_RightArrow;
		case 0x4F: return kVK_End;
		case 0x50: return kVK_DownArrow;
		case 0x51: return kVK_PageDown;
		case 0x52: return kVK_Help; /* Insert */
		case 0x53: return kVK_ForwardDelete;
		default: return NO_KEY;
	}
}

/* Media keys (E0-prefixed scancode → NX_KEYTYPE_*). */
static const struct
{
	int sc, nx;
} MEDIA_KEYS[] = {
	{ 0x20, NX_KEYTYPE_MUTE }, { 0x2E, NX_KEYTYPE_SOUND_DOWN }, { 0x30, NX_KEYTYPE_SOUND_UP },
	{ 0x22, NX_KEYTYPE_PLAY }, /* Play/Pause */
	{ 0x19, NX_KEYTYPE_NEXT }, { 0x10, NX_KEYTYPE_PREVIOUS },
};

/* Index into MEDIA_KEYS (also the bit in media_down), -1 if not a media key. */
static int media_key(int sc)
{
	for (int i = 0; i < (int)(sizeof(MEDIA_KEYS) / sizeof(MEDIA_KEYS[0])); i++)
		if (MEDIA_KEYS[i].sc == sc)
			return i;
	return -1;
}

/* E0-prefixed keys deliberately not forwarded (nonzero = say why once). */
static const char* ignored_ext_key(int sc)
{
	switch (sc)
	{
		case 0x2A:
		case 0x36: return ""; /* Windows "fake shift" around navigation keys — silent */
		case 0x5E:
		case 0x5F:
		case 0x63: return "power/sleep/wake keys are not forwarded";
		case 0x24:
		case 0x32:
		case 0x65:
		case 0x66:
		case 0x67:
		case 0x68:
		case 0x69:
		case 0x6A:
		case 0x6B:
		case 0x6C:
		case 0x6D: return "browser/launch keys have no macOS equivalent";
		default: return NULL;
	}
}

/* Apply the modifier layout policy to a resolved key. */
static uint16_t apply_modmap(const struct macrdp_input* in, uint16_t vk)
{
	if (in->modmap != MACRDP_MODMAP_CTRL_CMD)
		return vk;
	switch (vk)
	{
		case kVK_Control: return kVK_Command;
		case kVK_RightControl: return kVK_RightCommand;
		case kVK_Command: return kVK_Control;
		case kVK_RightCommand: return kVK_RightControl;
		default: return vk;
	}
}

/* The modifier flag a key contributes (0 for ordinary keys). */
static CGEventFlags modifier_flag(uint16_t vk)
{
	switch (vk)
	{
		case kVK_Shift:
		case kVK_RightShift: return kCGEventFlagMaskShift;
		case kVK_Control:
		case kVK_RightControl: return kCGEventFlagMaskControl;
		case kVK_Option:
		case kVK_RightOption: return kCGEventFlagMaskAlternate;
		case kVK_Command:
		case kVK_RightCommand: return kCGEventFlagMaskCommand;
		case kVK_Function: return kCGEventFlagMaskSecondaryFn;
		default: return 0;
	}
}

/* Recompute modifier flags from the held keys (a flag stays set while either side
 * is held). Caps Lock state comes from IOHID, not from held keys. */
static void recompute_flags(struct macrdp_input* in)
{
	CGEventFlags f = 0;
	for (int vk = 0; vk < 128; vk++)
		if (in->keydown[vk])
			f |= modifier_flag((uint16_t)vk);
	if (in->hid)
	{
		bool caps = false;
		if (IOHIDGetModifierLockState(in->hid, kIOHIDCapsLockState, &caps) == KERN_SUCCESS && caps)
			f |= kCGEventFlagMaskAlphaShift;
	}
	in->flags = f;
}

/* Keypad and arrow keys carry the NumericPad flag on real hardware; some apps
 * (and the arrow-key text navigation) look at it. */
static int is_keypad_or_arrow(uint16_t vk)
{
	switch (vk)
	{
		case kVK_LeftArrow:
		case kVK_RightArrow:
		case kVK_UpArrow:
		case kVK_DownArrow:
		case kVK_ANSI_KeypadDecimal:
		case kVK_ANSI_KeypadMultiply:
		case kVK_ANSI_KeypadPlus:
		case kVK_ANSI_KeypadClear:
		case kVK_ANSI_KeypadDivide:
		case kVK_ANSI_KeypadEnter:
		case kVK_ANSI_KeypadMinus:
		case kVK_ANSI_KeypadEquals:
		case kVK_ANSI_Keypad0:
		case kVK_ANSI_Keypad1:
		case kVK_ANSI_Keypad2:
		case kVK_ANSI_Keypad3:
		case kVK_ANSI_Keypad4:
		case kVK_ANSI_Keypad5:
		case kVK_ANSI_Keypad6:
		case kVK_ANSI_Keypad7:
		case kVK_ANSI_Keypad8:
		case kVK_ANSI_Keypad9: return 1;
		default: return 0;
	}
}

static void post(CGEventRef ev)
{
	if (!ev)
		return;
	CGEventPost(kCGHIDEventTap, ev);
	CFRelease(ev);
}

/* Post one key event with the current modifier flags. A client autorepeat is just
 * another keyDown: AppKit ignores injected events flagged kCGKeyboardEventAutorepeat
 * (a held letter, Backspace or arrow then acts only once — press-and-hold swallows
 * the rest), so the flag is never set. */
static void post_key(struct macrdp_input* in, uint16_t vk, bool down)
{
	CGEventRef ev = CGEventCreateKeyboardEvent(in->src, (CGKeyCode)vk, down);
	if (!ev)
		return;
	CGEventFlags f = in->flags;
	if (is_keypad_or_arrow(vk))
		f |= kCGEventFlagMaskNumericPad;
	CGEventSetFlags(ev, f);
	post(ev);
}

/* A whole Cmd+<key> press, whatever modifiers are held (Windows' Shift+Insert,
 * Ctrl+Insert and Shift+Delete clipboard shortcuts). */
static void post_cmd_shortcut(struct macrdp_input* in, uint16_t vk)
{
	for (int d = 1; d >= 0; d--)
	{
		CGEventRef ev = CGEventCreateKeyboardEvent(in->src, (CGKeyCode)vk, d);
		if (!ev)
			return;
		CGEventSetFlags(ev, kCGEventFlagMaskCommand);
		post(ev);
	}
}

/* ---- lifecycle ---- */

static io_connect_t open_hid_system(void)
{
	io_service_t svc =
	    IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(kIOHIDSystemClass));
	if (!svc)
		return 0;
	io_connect_t conn = 0;
	if (IOServiceOpen(svc, mach_task_self(), kIOHIDParamConnectType, &conn) != KERN_SUCCESS)
		conn = 0;
	IOObjectRelease(svc);
	return conn;
}

macrdp_input* macrdp_input_open(const macrdp_input_geometry* geom)
{
	if (geom->out_w <= 0 || geom->out_h <= 0 || geom->surface_w <= 0 || geom->surface_h <= 0)
	{
		wlog_error("input: invalid geometry");
		return NULL;
	}

	/* Posting into the HID tap needs Accessibility. Ask once (raises the system
	 * prompt / adds us to the list); without it every event would be dropped. */
	const void*     keys[] = { kAXTrustedCheckOptionPrompt };
	const void*     vals[] = { kCFBooleanTrue };
	CFDictionaryRef opts = CFDictionaryCreate(NULL, keys, vals, 1, &kCFTypeDictionaryKeyCallBacks,
	                                          &kCFTypeDictionaryValueCallBacks);
	const Boolean   trusted = AXIsProcessTrustedWithOptions(opts);
	CFRelease(opts);
	if (!trusted)
	{
		wlog_warn("input: Accessibility permission not granted — input disabled. Allow this "
		          "program in System Settings → Privacy & Security → Accessibility, then "
		          "reconnect");
		return NULL;
	}

	struct macrdp_input* in = calloc(1, sizeof(*in));
	if (!in)
		return NULL;
	in->g = *geom;
	in->src = CGEventSourceCreate(kCGEventSourceStateHIDSystemState);
	if (!in->src)
	{
		free(in);
		return NULL;
	}
	/* Don't suppress the local mouse/keyboard after each injected event. */
	CGEventSourceSetLocalEventsSuppressionInterval(in->src, 0.0);
	CGEventSourceSetUserData(in->src, MACRDP_EVENT_TAG);
	in->numlock = true; /* until the client's Synchronize says otherwise */
	for (int i = 0; i < 256; i++)
		in->sc_vk[i] = NO_KEY;
	in->hid = open_hid_system();
	if (!in->hid)
		wlog_warn("input: IOHIDSystem unavailable — Caps Lock sync disabled");

	CGEventRef cur = CGEventCreate(NULL);
	in->pos = cur ? CGEventGetLocation(cur) : CGPointZero;
	if (cur)
		CFRelease(cur);
	recompute_flags(in);

	in->modmap = g_modmap == MACRDP_MODMAP_CTRL_CMD ? MACRDP_MODMAP_CTRL_CMD : MACRDP_MODMAP_DEFAULT;
	wlog_info("input: CGEvent injection ready");
	return in;
}

/* ---- keyboard ---- */

static void set_caps_lock(struct macrdp_input* in, bool on)
{
	if (!in->hid)
		return;
	IOHIDSetModifierLockState(in->hid, kIOHIDCapsLockState, on);
	recompute_flags(in);
}

void macrdp_input_key(macrdp_input* in, int scancode, bool extended, bool down)
{
	if (!in)
		return;
	if (extended)
	{
		const int mi = media_key(scancode);
		if (mi >= 0)
		{
			/* Track the press so a stray release isn't posted on its own. */
			const uint8_t bit = (uint8_t)(1u << mi);
			if (down || (in->media_down & bit))
				macrdp_post_system_key(MEDIA_KEYS[mi].nx, down, MACRDP_EVENT_TAG);
			in->media_down = down ? (uint8_t)(in->media_down | bit) : (uint8_t)(in->media_down & ~bit);
			return;
		}
	}
	const int idx = SC_IDX(scancode, extended);
	if (!down)
	{
		const uint16_t vk = in->sc_vk[idx];
		in->sc_vk[idx] = NO_KEY;
		if (vk == NO_KEY || vk == VK_CONSUMED)
			return; /* stray release (client shortcut, focus change), or nothing to undo */
		in->keydown[vk] = 0;
		if (vk == kVK_CapsLock)
			return;
		if (modifier_flag(vk))
			recompute_flags(in); /* the modifier's own event carries the new state */
		post_key(in, vk, false);
		return;
	}
	if (in->sc_vk[idx] != NO_KEY)
	{
		/* Client autorepeat: the same key again. macOS never repeats modifiers or
		 * Caps Lock, and a consumed press stays consumed. */
		const uint16_t vk = in->sc_vk[idx];
		if (vk != VK_CONSUMED && vk != kVK_CapsLock && !modifier_flag(vk))
			post_key(in, vk, true);
		return;
	}

	uint16_t vk = extended ? ext_key(scancode) : base_key(scancode);
	if (vk == NO_KEY)
	{
		if (!(in->unmapped_logged[idx / 8] & (1u << (idx % 8))))
		{
			in->unmapped_logged[idx / 8] |= (uint8_t)(1u << (idx % 8));
			const char* why = extended ? ignored_ext_key(scancode) : NULL;
			if (!why)
				wlog_info("input: scancode %s0x%02X has no macOS key — ignored",
				          extended ? "E0 " : "", scancode);
			else if (*why)
				wlog_info("input: scancode E0 0x%02X ignored (%s)", scancode, why);
		}
		return;
	}
	vk = apply_modmap(in, vk);

	/* Num Lock is the client's state, not a key macOS knows: toggle it, post nothing.
	 * With it off, the keypad navigates like on Windows (a PC keyboard's keypad
	 * arrows send these same scancodes) — otherwise they always type digits and
	 * Shift+arrow can't select. */
	if (!extended && scancode == 0x45)
	{
		in->numlock = !in->numlock;
		in->sc_vk[idx] = VK_CONSUMED;
		return;
	}
	if (!extended && !in->numlock)
	{
		const uint16_t nav = keypad_nav_key(scancode);
		if (nav == NO_KEY_NAV_NONE)
		{
			in->sc_vk[idx] = VK_CONSUMED; /* keypad 5 without Num Lock does nothing */
			return;
		}
		if (nav != NO_KEY)
			vk = nav;
	}

	/* Windows clipboard shortcuts on the Insert/Delete keys (a Mac has no Insert:
	 * plain Insert stays Help, its key position). Shift+Insert pastes, Ctrl+Insert
	 * copies (Ctrl is Control or Command, depending on the layout), Shift+Delete
	 * cuts. */
	{
		const CGEventFlags m = in->flags & (kCGEventFlagMaskShift | kCGEventFlagMaskControl |
		                                    kCGEventFlagMaskCommand | kCGEventFlagMaskAlternate);
		const bool         shift_only = m == kCGEventFlagMaskShift;
		const bool ctrl_only = m == kCGEventFlagMaskControl || m == kCGEventFlagMaskCommand;
		uint16_t   shortcut = NO_KEY;
		if (vk == kVK_Help && shift_only)
			shortcut = kVK_ANSI_V;
		else if (vk == kVK_Help && ctrl_only)
			shortcut = kVK_ANSI_C;
		else if (vk == kVK_ForwardDelete && extended && shift_only)
			shortcut = kVK_ANSI_X;
		if (shortcut != NO_KEY)
		{
			post_cmd_shortcut(in, shortcut);
			in->sc_vk[idx] = VK_CONSUMED;
			return;
		}
	}

	/* Caps Lock is a lock state on macOS: toggle it through IOHID on press. A posted
	 * kVK_CapsLock key event does not change the lock. */
	if (vk == kVK_CapsLock)
	{
		if (in->hid)
		{
			bool cur = false;
			IOHIDGetModifierLockState(in->hid, kIOHIDCapsLockState, &cur);
			set_caps_lock(in, !cur);
		}
		in->keydown[vk] = 1;
		in->sc_vk[idx] = vk;
		return;
	}

	in->sc_vk[idx] = vk;
	in->keydown[vk] = 1;
	if (modifier_flag(vk))
		recompute_flags(in);
	post_key(in, vk, true);
}

void macrdp_input_unicode(macrdp_input* in, uint32_t cu)
{
	if (!in)
		return;
	UniChar buf[2];
	int     n = 0;
	if (cu >= 0xD800 && cu <= 0xDBFF)
	{
		in->high_surrogate = (UniChar)cu; /* wait for the low half */
		return;
	}
	if (cu >= 0xDC00 && cu <= 0xDFFF)
	{
		if (!in->high_surrogate)
			return; /* orphan low surrogate */
		buf[n++] = in->high_surrogate;
		buf[n++] = (UniChar)cu;
		in->high_surrogate = 0;
	}
	else
	{
		in->high_surrogate = 0;
		buf[n++] = (UniChar)cu;
	}

	/* Keycode 0 with an explicit string: the window server delivers the characters
	 * as typed, regardless of the active layout. No modifiers, or a held Cmd from
	 * the client would turn the character into a shortcut. */
	for (int d = 1; d >= 0; d--)
	{
		CGEventRef ev = CGEventCreateKeyboardEvent(in->src, 0, d);
		if (!ev)
			return;
		CGEventSetFlags(ev, 0);
		CGEventKeyboardSetUnicodeString(ev, (UniCharCount)n, buf);
		post(ev);
	}
}

void macrdp_input_sync_locks(macrdp_input* in, bool caps, bool num, bool scroll)
{
	(void)scroll;
	if (!in)
		return;
	in->numlock = num;
	if (!in->hid)
		return;
	bool cur = false;
	if (IOHIDGetModifierLockState(in->hid, kIOHIDCapsLockState, &cur) == KERN_SUCCESS &&
	    cur != caps)
		set_caps_lock(in, caps);
}

/* ---- pointer ---- */

static CGEventType drag_type(int buttons)
{
	if (buttons & 1)
		return kCGEventLeftMouseDragged;
	if (buttons & 2)
		return kCGEventRightMouseDragged;
	if (buttons)
		return kCGEventOtherMouseDragged;
	return kCGEventMouseMoved;
}

static CGMouseButton drag_button(int buttons)
{
	if (buttons & 1)
		return kCGMouseButtonLeft;
	if (buttons & 2)
		return kCGMouseButtonRight;
	for (int b = 2; b < 8; b++)
		if (buttons & (1 << b))
			return (CGMouseButton)b;
	return kCGMouseButtonLeft;
}

void macrdp_input_motion(macrdp_input* in, int x, int y)
{
	if (!in)
		return;
	double gx, gy;
	macrdp_pointer_map(&in->g, x, y, &gx, &gy);
	in->pos = CGPointMake(gx, gy);
	CGEventRef ev =
	    CGEventCreateMouseEvent(in->src, drag_type(in->buttons), in->pos, drag_button(in->buttons));
	if (!ev)
		return;
	CGEventSetFlags(ev, in->flags);
	post(ev);
}

static void scroll(struct macrdp_input* in, int32_t dy, int32_t dx)
{
	CGEventRef ev = CGEventCreateScrollWheelEvent(in->src, kCGScrollEventUnitLine, 2, dy, dx);
	if (!ev)
		return;
	CGEventSetLocation(ev, in->pos);
	CGEventSetFlags(ev, in->flags);
	post(ev);
}

void macrdp_input_button(macrdp_input* in, int button, bool down)
{
	if (!in)
		return;

	switch (button)
	{
		case 4: /* wheel up */
			if (down)
				scroll(in, MACRDP_WHEEL_LINES, 0);
			return;
		case 5: /* wheel down */
			if (down)
				scroll(in, -MACRDP_WHEEL_LINES, 0);
			return;
		case 6: /* wheel left */
			if (down)
				scroll(in, 0, MACRDP_WHEEL_LINES);
			return;
		case 7: /* wheel right */
			if (down)
				scroll(in, 0, -MACRDP_WHEEL_LINES);
			return;
		default: break;
	}

	/* RDP button → CG button number: left 0, right 1, middle 2, X1 3, X2 4. */
	CGMouseButton cgb;
	CGEventType   type;
	switch (button)
	{
		case 1:
			cgb = kCGMouseButtonLeft;
			type = down ? kCGEventLeftMouseDown : kCGEventLeftMouseUp;
			break;
		case 3:
			cgb = kCGMouseButtonRight;
			type = down ? kCGEventRightMouseDown : kCGEventRightMouseUp;
			break;
		case 2:
			cgb = kCGMouseButtonCenter;
			type = down ? kCGEventOtherMouseDown : kCGEventOtherMouseUp;
			break;
		case 8:
			cgb = (CGMouseButton)3;
			type = down ? kCGEventOtherMouseDown : kCGEventOtherMouseUp;
			break;
		case 9:
			cgb = (CGMouseButton)4;
			type = down ? kCGEventOtherMouseDown : kCGEventOtherMouseUp;
			break;
		default: return;
	}

	const int bit = 1 << (int)cgb;
	if (down)
	{
		/* Click counting: same button, quickly, nearby → double/triple click. Cocoa
		 * reads the count from the event; it does not infer it from timing. */
		const long now = mono_ms();
		const double dx = in->pos.x - in->last_click_pos.x;
		const double dy = in->pos.y - in->last_click_pos.y;
		if (in->last_click_button == (int)cgb && now - in->last_click_ms <= MACRDP_DOUBLE_CLICK_MS &&
		    dx * dx + dy * dy <= MACRDP_DOUBLE_CLICK_DIST * MACRDP_DOUBLE_CLICK_DIST)
			in->click_count++;
		else
			in->click_count = 1;
		in->last_click_button = (int)cgb;
		in->last_click_ms = now;
		in->last_click_pos = in->pos;
		in->buttons |= bit;
	}
	else
		in->buttons &= ~bit;

	CGEventRef ev = CGEventCreateMouseEvent(in->src, type, in->pos, cgb);
	if (!ev)
		return;
	CGEventSetIntegerValueField(ev, kCGMouseEventClickState,
	                            in->last_click_button == (int)cgb ? in->click_count : 1);
	CGEventSetFlags(ev, in->flags);
	post(ev);
}

void macrdp_input_release_keys(macrdp_input* in)
{
	if (!in)
		return;
	for (int vk = 0; vk < 128; vk++)
	{
		if (!in->keydown[vk] || vk == kVK_CapsLock)
			continue;
		in->keydown[vk] = 0;
		recompute_flags(in);
		post_key(in, (uint16_t)vk, false);
	}
	for (int i = 0; i < 256; i++)
		in->sc_vk[i] = NO_KEY;
	for (int i = 0; i < (int)(sizeof(MEDIA_KEYS) / sizeof(MEDIA_KEYS[0])); i++)
		if (in->media_down & (1u << i))
			macrdp_post_system_key(MEDIA_KEYS[i].nx, false, MACRDP_EVENT_TAG);
	in->media_down = 0;
}

void macrdp_input_close(macrdp_input* in)
{
	if (!in)
		return;
	/* Release anything still held, so a client that drops mid-chord doesn't leave a
	 * stuck Cmd/Shift or a button down on the local machine. */
	for (int b = 0; b < 8; b++)
	{
		if (!(in->buttons & (1 << b)))
			continue;
		const CGEventType t = b == 0 ? kCGEventLeftMouseUp
		                     : b == 1 ? kCGEventRightMouseUp
		                              : kCGEventOtherMouseUp;
		post(CGEventCreateMouseEvent(in->src, t, in->pos, (CGMouseButton)b));
	}
	in->buttons = 0;
	macrdp_input_release_keys(in);
	if (in->hid)
		IOServiceClose(in->hid);
	if (in->src)
		CFRelease(in->src);
	free(in);
}
