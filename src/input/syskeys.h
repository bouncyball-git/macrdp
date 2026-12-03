#ifndef MACRDP_SYSKEYS_H
#define MACRDP_SYSKEYS_H

#include <stdbool.h>
#include <stdint.h>
#include <ApplicationServices/ApplicationServices.h>

/* Post a media/system key (NX_KEYTYPE_* from IOKit/hidsystem/ev_keymap.h) as the
 * NSSystemDefined event macOS's own keyboard driver produces; `tag` goes into
 * kCGEventSourceUserData. */
bool macrdp_post_system_key(int nx_keytype, bool down, int64_t tag);

/* If ev is such a media-key event, return true with its NX_KEYTYPE_* and state. */
bool macrdp_decode_system_key(CGEventRef ev, int* nx_keytype, bool* down);

#endif /* MACRDP_SYSKEYS_H */
