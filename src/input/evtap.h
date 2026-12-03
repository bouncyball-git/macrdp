/* Event-tap recorder for the input tests.
 *
 * An active session event tap that records every event carrying MACRDP_EVENT_TAG
 * (i.e. injected by macrdp — this process or a macrdp server) and swallows it, so
 * a test can verify exactly what the window server received without anything
 * reaching the focused app. The local user's own input passes untouched. Needs
 * Accessibility. Test-only; not used by the server. */
#ifndef MACRDP_EVTAP_H
#define MACRDP_EVTAP_H

#include <ApplicationServices/ApplicationServices.h>
#include <stdbool.h>

#define MACRDP_EVTAP_MAX 64

typedef struct
{
	CGEventType  type;
	int64_t      keycode;
	CGEventFlags flags;
	UniChar      str[4];
	UniCharCount n;
	CGPoint      loc;
	int64_t      click;
	int64_t      button;
	int64_t      repeat;
	int64_t      dy, dx;
	int          sys_key; /* NSSystemDefined media key: NX_KEYTYPE_*, else -1 */
	bool         sys_down;
} macrdp_evrec;

#define MACRDP_EVTAP_SYSDEFINED ((CGEventType)14) /* NX_SYSDEFINED */

/* Modifier bits worth asserting on (Caps Lock and the device-dependent low bits are
 * environment; Fn is added by the system for some keys). */
#define MACRDP_EVTAP_MODS                                                                     \
	(kCGEventFlagMaskShift | kCGEventFlagMaskControl | kCGEventFlagMaskAlternate |            \
	 kCGEventFlagMaskCommand | kCGEventFlagMaskNumericPad)

bool macrdp_evtap_start(void); /* false: no tap (Accessibility missing) */
void macrdp_evtap_stop(void);

/* Wait until `want` events were recorded (or ~1s passed), plus a short grace period
 * that catches unexpected extras; move them to out (MACRDP_EVTAP_MAX slots). */
int macrdp_evtap_take(int want, macrdp_evrec* out);

const char* macrdp_evtap_type_name(CGEventType t);
void        macrdp_evtap_sleep_ms(long ms);

/* PASS/FAIL reporting with running totals. */
void macrdp_evtap_result(bool ok, const char* name, const char* detail);
int  macrdp_evtap_failures(void);
int  macrdp_evtap_passes(void);

typedef struct
{
	CGEventType  type;
	int64_t      keycode;
	CGEventFlags mods;
} macrdp_key_exp;

/* Expect exactly these key events, in order (type, key code, modifier flags). */
void macrdp_evtap_check_keys(const char* name, const macrdp_evrec* got, int n,
                             const macrdp_key_exp* exp, int ne);

#endif /* MACRDP_EVTAP_H */
