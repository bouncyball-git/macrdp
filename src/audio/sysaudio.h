#ifndef MACRDP_SYSAUDIO_H
#define MACRDP_SYSAUDIO_H

#include <stddef.h>

/* Capture of the system audio output — the mix of everything the Mac is playing —
 * via ScreenCaptureKit, converted to interleaved S16LE 44100 Hz stereo and
 * delivered to a callback on a capture thread. Feeds RDPSND (audio.c). Needs the
 * Screen Recording permission (SCK gates audio on it too). */

typedef struct macrdp_sysaudio macrdp_sysaudio;

/* `on_samples` receives interleaved S16LE stereo PCM (`bytes` = frames*4). Returns
 * NULL if capture can't start. */
macrdp_sysaudio* macrdp_sysaudio_open(void (*on_samples)(void* user, const void* pcm,
                                                         size_t bytes),
                                      void* user);

void macrdp_sysaudio_close(macrdp_sysaudio* a);

#endif /* MACRDP_SYSAUDIO_H */
