#ifndef MACRDP_PBOARD_H
#define MACRDP_PBOARD_H

#include <stddef.h>
#include <stdint.h>

/* The macOS general pasteboard, reduced to what the CLIPRDR bridge (clip.c) needs:
 * change detection, and text (UTF-8) / image (PNG) read + write. macOS has no
 * "pasteboard changed" notification, so changes are found by polling changeCount;
 * our own writes are remembered and not reported back. All calls on one thread. */

typedef struct macrdp_pboard macrdp_pboard;

macrdp_pboard* macrdp_pboard_open(void);

/* Returns 1 if another app changed the pasteboard since the last poll (the first
 * poll reports the current contents), 0 otherwise; sets what it can serve. */
int macrdp_pboard_poll(macrdp_pboard* p, int* has_text, int* has_image);

/* Read the current contents into a malloc'd buffer (caller frees). 0 on success. */
int macrdp_pboard_read_text(macrdp_pboard* p, uint8_t** utf8, size_t* len);
int macrdp_pboard_read_png(macrdp_pboard* p, uint8_t** png, size_t* len);

/* Replace the pasteboard with the given text and/or PNG (either may be NULL). The
 * image is published as PNG and TIFF, which is what most Mac apps paste. */
int macrdp_pboard_write(macrdp_pboard* p, const char* utf8, size_t text_len, const uint8_t* png,
                        size_t png_len);

void macrdp_pboard_close(macrdp_pboard* p);

#endif /* MACRDP_PBOARD_H */
