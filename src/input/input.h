#ifndef MACRDP_INPUT_H
#define MACRDP_INPUT_H

#include <stdbool.h>
#include <stdint.h>

/* Input subsystem: CGEvent injection into the HID event stream (needs the
 * Accessibility permission). See docs/PLAN.md §4.
 *
 * Pointer mapping: CoreGraphics takes GLOBAL coordinates in POINTS, with the main
 * display's top-left at (0,0) and other displays possibly at negative offsets. RDP
 * surface coordinates (capture pixels, maybe downscaled) are mapped into the
 * captured display's point rectangle in floating point, so Retina displays get
 * sub-point precision. */

typedef struct macrdp_input macrdp_input;

typedef struct
{
	int desk_w, desk_h;       /* unused on macOS (kept for wayrdp parity) */
	int out_x, out_y;         /* captured display origin, global points */
	int out_w, out_h;         /* captured view size, points */
	int surface_w, surface_h; /* RDP surface size (what the client sees) */
} macrdp_input_geometry;

/* Modifier layout: positional (Ctrl→Control, Alt→Option, Win→Command), or with
 * Ctrl and Command swapped so a PC user's Ctrl+C/V/Z behaves as on Windows. */
typedef enum
{
	MACRDP_MODMAP_AUTO,     /* per client: CTRL_CMD for PC clients, DEFAULT for Apple ones */
	MACRDP_MODMAP_DEFAULT,  /* positional */
	MACRDP_MODMAP_CTRL_CMD, /* Ctrl⇄Command swapped */
} macrdp_modmap;

/* Parse "auto" / "default" (or "positional") / "ctrl-cmd" (or "swap"); NULL, "" and
 * anything else → AUTO. */
macrdp_modmap macrdp_modmap_from_string(const char* s);

/* Configured layout (set once at startup; may be AUTO). */
void          macrdp_input_set_modmap(macrdp_modmap m);
macrdp_modmap macrdp_input_get_modmap(void);

/* Effective layout of one injector (AUTO is resolved by the caller from the client
 * OS; passing AUTO means DEFAULT). Open uses the configured one, AUTO → DEFAULT. */
void macrdp_input_use_modmap(macrdp_input* in, macrdp_modmap m);

/* Returns NULL if the process lacks the Accessibility permission (a system prompt
 * is raised once) or the geometry is invalid. */
macrdp_input* macrdp_input_open(const macrdp_input_geometry* geom);

/* scancode: RDP AT set-1 scancode; extended: E0-prefixed key; down: press/release. */
void macrdp_input_key(macrdp_input* in, int scancode, bool extended, bool down);

/* Type one UTF-16 code unit (call on the key-down). Surrogate pairs are joined:
 * a high surrogate is held until its low half arrives. Any character can be typed —
 * CGEvent carries the string itself, independent of the keyboard layout. */
void macrdp_input_unicode(macrdp_input* in, uint32_t codeunit);

/* Align with the client's lock state: Caps Lock is set on the Mac; Num Lock is kept
 * as the client's state (macOS has none) and decides whether the keypad types digits
 * or navigates; Scroll Lock is ignored. */
void macrdp_input_sync_locks(macrdp_input* in, bool caps, bool num, bool scroll);

/* x,y: RDP surface coordinates. */
void macrdp_input_motion(macrdp_input* in, int x, int y);

/* button: 1=left 2=middle 3=right 4/5=wheel up/down 6/7=hwheel 8/9=X1/X2.
 * Wheel "buttons" emit one notch on down and ignore up. */
void macrdp_input_button(macrdp_input* in, int button, bool down);

/* Release every key still held (modifiers included; Caps Lock state untouched) —
 * for a client focus change (Synchronize), where its releases were never sent. */
void macrdp_input_release_keys(macrdp_input* in);

void macrdp_input_close(macrdp_input* in);

/* Every event macrdp posts carries this in kCGEventSourceUserData ("macrdp"), so
 * our own injected input can be told apart from the local user's. */
#define MACRDP_EVENT_TAG 0x6D6163726470LL

/* --input-test: inject a scripted sequence through the backend and verify it with a
 * session event tap that swallows it (nothing reaches the focused app). Prints a
 * PASS/FAIL line per check; returns 0 when all pass. */
int macrdp_input_selftest(const macrdp_input_geometry* geom);

#endif /* MACRDP_INPUT_H */
