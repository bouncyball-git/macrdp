#ifndef MACRDP_SERVER_H
#define MACRDP_SERVER_H

#include <signal.h>

#include "encode/encoder.h"

typedef struct
{
	const char* bind;            /* listen address, NULL = all interfaces */
	int         port;            /* listen port */
	const char* config_dir;      /* ~/.config/macrdp: certificate, SAM, logs */
	const char* capture_display; /* display UUID to capture (NULL = main display) */
	int         respect_client_res; /* honour the client's Display Control size (default on):
	                                 * a physical monitor is downscaled into it */
	const char* log_path;   /* if set, redirect stderr (our log + FreeRDP WLog) here */
	int         use_syslog; /* route macrdp + FreeRDP messages to syslog(3)/journald */
	const char* log_level;  /* minimum level: "info" (default), "warn", "error" */
	const char* syslog_facility; /* syslog facility name: daemon (default), local0..7, ... */

	/* Access control (see auth.h). */
	const char* const* allow_users;   /* NULL-terminated allowlist (NULL = allow any) */
	const char*        pam_service;   /* PAM service name (default "macrdp") */
	int                reconnect_window_s;
	int                capture_idle_timeout_s; /* tear the screencast down after this many seconds
	                                            * with no client (0 = immediately); a reconnect
	                                            * within it just resumes the paused capture */
	int                lock_on_release;   /* lock the screen on release (default 0) */
	int                logout_on_release; /* log the user out on release */
	const char*        ntlm_sam;          /* NLA NTLM SAM file (NULL = TLS-only + PAM) */
	int                 h264_bitrate_kbps; /* AVC420 bitrate; <=0 = auto */
	macrdp_h264_encoder h264_encoder;      /* AVC420 backend (auto/videotoolbox/x264) */
	macrdp_codec_pref   codec_pref;        /* AUTO, or force lossless ClearCodec */

	const char*         modifiers; /* modifier layout: "default" or "ctrl-cmd" (see input.h) */

	int                 clipboard; /* CLIPRDR bidirectional clipboard redirection (default on) */
	int                 audio;     /* RDPSND server→client audio output (default on) */

	const volatile sig_atomic_t* stop; /* set by signal handler → graceful stop */
} macrdp_server_config;

/* Run the RDP listener until *cfg->stop becomes nonzero. Returns 0 on clean
 * shutdown, <0 on fatal error. */
int macrdp_server_run(const macrdp_server_config* cfg);

#endif /* MACRDP_SERVER_H */
