#ifndef MACRDP_DISPLAY_H
#define MACRDP_DISPLAY_H

#include <stddef.h>
#include <stdint.h>

/* Enumerate the active displays via CoreGraphics (+ NSScreen for the human name).
 * Used to pick which display to capture (by UUID) and for --list-displays. */

#define MACRDP_DISPLAY_MAX 16

typedef struct
{
	char     uuid[48];      /* CGDisplayCreateUUIDFromDisplayID — stable across reboots */
	char     connector[32]; /* "display-<CGDirectDisplayID>" (macOS has no port name) */
	char     model[64];     /* NSScreen.localizedName, e.g. "Built-in Retina Display" */
	char     serial[24];    /* CGDisplaySerialNumber as text ("" if 0) */
	uint32_t id;            /* CGDirectDisplayID (valid until reconfiguration) */
	int      x, y, w, h;    /* global bounds in points (CGDisplayBounds) */
	int      px_w, px_h;    /* native pixel size of the current mode */
	int      enabled;       /* active (not mirrored-away / asleep-and-removed) */
	int      connected;     /* online */
	int      primary;       /* CGDisplayIsMain */
	int      asleep;        /* CGDisplayIsAsleep */
} macrdp_display;

/* Fill out[0..max) with the active displays. Returns the count (>=0), or -1 on
 * failure. */
int macrdp_display_list(macrdp_display* out, int max);

/* Human label "MODEL (WxH px) [uuid]". */
void macrdp_display_label(const macrdp_display* d, char* buf, size_t n);

/* 1 if at least one active display is awake, 0 if all are asleep/none exist. */
int macrdp_display_any_awake(void);

/* Wake the display(s) as if the local user touched the machine (best-effort). */
void macrdp_display_wake(void);

/* Keep the display from idle-sleeping while a client is connected (hold=1), or
 * release that assertion (hold=0). Idempotent. */
void macrdp_display_hold_awake(int hold);

#endif /* MACRDP_DISPLAY_H */
