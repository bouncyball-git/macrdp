#ifndef MACRDP_PEER_H
#define MACRDP_PEER_H

#include <signal.h>

#include <freerdp/freerdp.h>
#include <freerdp/listener.h>
#include <freerdp/peer.h>
#include <freerdp/server/disp.h>
#include <freerdp/server/rdpgfx.h>

#include "capture/capture.h"
#include "input/input.h"
#include "session.h"

/* Shared, process-lifetime parameters handed to every peer thread via
 * listener->info / client->ContextExtra. Must outlive all peer threads. */
typedef struct
{
	const char*                  cert_file;
	const char*                  key_file;
	const char*                  capture_display;   /* preferred display UUID to capture (NULL = auto) */
	int                          respect_client_res; /* honour the client's requested resolution */
	const char*                  ntlm_sam;          /* NLA NTLM SAM file; NULL = TLS-only + PAM */
	int                          h264_bitrate_kbps; /* AVC420 bitrate; <=0 = auto */
	macrdp_h264_encoder          h264_encoder;      /* AVC420 backend preference */
	macrdp_codec_pref            codec_pref;        /* AUTO, or force ClearCodec */
	int                          clipboard;    /* CLIPRDR clipboard redirection enabled */
	int                          audio;        /* RDPSND audio output enabled */
	macrdp_capture*              capture;      /* shared live capture, NULL until opened */
	volatile int                 capture_failed; /* background capture open failed (no display) */
	const volatile sig_atomic_t* stop;
} macrdp_peer_params;

/* Per-peer context (extends rdpContext). Owns the virtual channel manager, the
 * RDPGFX server channel, and (while streaming) the capture→encode→send session. */
typedef struct
{
	rdpContext           _p;
	HANDLE               vcm;
	RdpgfxServerContext* gfx;
	DispServerContext*   disp;        /* MS-RDPEDISP: the client's requested viewport size */
	BOOL                 disp_opened;
	/* Size the client asked for via Display Control (0 = never asked). We cannot
	 * resize a physical monitor, so we downscale the view into it instead. */
	int                  fit_w, fit_h;
	int                  fit_pending;       /* a new request arrived; rebuild the stream */
	int                  respect_client_res; /* from params; 0 = always stream 1:1 */
	BOOL                 gfx_opened;      /* GFX dynamic channel Open() succeeded */
	BOOL                 caps_ready;      /* CapsConfirm sent + surface created */
	BOOL                 resize_requested; /* DesktopResize to capture size issued */
	BOOL                 resizing;         /* following a host resolution change; the GFX
	                                        * surface is rebuilt on the next reactivation */
	/* Which monitor the client is shown: 0 = the whole desktop (one surface per
	 * monitor), 1..N = cropped to that monitor. Switched live by Ctrl+Alt+<n> — the
	 * capture is unchanged, we just stream a different region and resize the client. */
	int                  view_mode;
	int                  view_pending; /* hotkey request; -1 = none */
	int                  view_x, view_y;         /* view origin within the capture */
	int                  view_src_w, view_src_h; /* view size in CAPTURE pixels (pre-scale) */
	int                  n_monitors;     /* monitors in the capture (1 = nothing to crop) */
	int                  mod_ctrl, mod_alt; /* modifier state, for the switch hotkey */
	int                  ptr_x, ptr_y; /* last pointer position injected (RDP coords) */
	BOOL                 ptr_known;
	/* Input received from the client (diagnostics, logged periodically). */
	unsigned             in_keys, in_unicode, in_mouse, in_rel, in_logged;
	UINT64               in_log_ms;
	BOOL                 dbg_held; /* a button is down (debug logging only) */
	BOOL                 pause_seq; /* inside a Pause (E1 Ctrl + Num Lock) sequence */
	BOOL                 sync_seen; /* client sent Synchronize; sync_flags valid */
	UINT32               sync_flags;
	/* AltGr detection: a left Ctrl press held back until the next input. */
	BOOL                 lctrl_pending, lctrl_fake, lctrl_held;
	UINT64               lctrl_pending_ms;
	UINT16               surface_id; /* base/first surface id */
	/* Streamed surfaces: one covering the whole capture normally, or one per monitor
	 * when the grab is the whole multi-output desktop (filled by macrdp_gfx_*). */
	macrdp_surface_region surfaces[MACRDP_MAX_SURFACES];
	int                   n_surfaces;
	int                  cap_w, cap_h;         /* VIEW size = the client desktop (0 if none) */
	int                  capture_w, capture_h; /* full capture size, for host-resize detection */
	macrdp_codec         codec;        /* negotiated codec (set at CapsConfirm) */
	macrdp_codec_pref    codec_pref;   /* operator preference (from params) */
	macrdp_h264_encoder  h264_encoder; /* AVC420 backend preference (from params) */
	macrdp_session*      session;      /* owned; created once GFX is ready */
	macrdp_input*        input;        /* owned; CGEvent injector (NULL if unavailable) */
	BOOL                 authenticated; /* Logon succeeded → must release on teardown */
	char                 owner_user[256];
	/* Cursor forwarding: last shape seq sent, to detect a shape change (position is
	 * not forwarded — the client tracks it locally). 0 = nothing sent yet. */
	uint64_t             cur_shape_seq;
	/* Client sent Suppress Output (minimized / lost focus): pause all graphics +
	 * pointer sends until it allows output again, else it protocol-errors. */
	BOOL                 output_suppressed;
	BOOL                 notice_shown;    /* a status notice is currently painted (no capture) */
	int                  notice_kind;     /* which notice: 0 none, 1 connecting, 2 no-display */
	struct macrdp_clip*  clip;            /* CLIPRDR⇄pasteboard clipboard bridge (NULL = off) */
	BOOL                 clip_attempted;  /* tried to open the clipboard bridge once */
	struct macrdp_audio* audio;           /* RDPSND⇄system audio output (NULL = off) */
	BOOL                 audio_attempted; /* tried to open the audio channel once */
	volatile int         kick;            /* operator asked to disconnect this client */
	UINT64               connected_ms;    /* GetTickCount64 at accept */
} macrdp_peer_context;

/* freerdp_listener PeerAccepted callback: spawns the per-peer thread. */
BOOL macrdp_peer_accepted(freerdp_listener* listener, freerdp_peer* client);

/* ---- Connected clients, for the menu bar (any thread) ---- */

typedef struct
{
	int  id;            /* stable for the connection's lifetime */
	char host[64];      /* client address */
	char user[64];      /* account, "" until logged on */
	int  w, h;          /* client desktop size, 0 until streaming */
	char codec[16];     /* "H.264", "RemoteFX", "ClearCodec", "" until negotiated */
	int  streaming;     /* graphics pipeline up */
	long seconds;       /* connected for */
} macrdp_peer_info;

/* Fill up to `max` entries; returns the number of connections (may exceed max). */
int macrdp_peers_list(macrdp_peer_info* out, int max);

/* Disconnect one client (id) or all (-1). Returns immediately; the peer thread
 * winds down on its next loop iteration. */
void macrdp_peers_disconnect(int id);

#endif /* MACRDP_PEER_H */
