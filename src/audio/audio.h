#ifndef MACRDP_AUDIO_H
#define MACRDP_AUDIO_H

#include <freerdp/freerdp.h>
#include <winpr/synch.h>

/* Server→client audio: the RDPSND server channel (over the peer's `vcm`) fed by a
 * ScreenCaptureKit capture of the system output (sysaudio.m). Both run their own
 * threads — no peer-loop integration; the peer just opens and closes it. */

typedef struct macrdp_audio macrdp_audio;

/* Open RDPSND and start capturing the session output. Returns NULL if the channel
 * can't open (client didn't request audio) or capture is unavailable. */
macrdp_audio* macrdp_audio_open(HANDLE vcm, rdpContext* rdpcontext);

void macrdp_audio_close(macrdp_audio* a);

#endif /* MACRDP_AUDIO_H */
