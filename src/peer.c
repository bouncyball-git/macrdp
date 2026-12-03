#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <freerdp/channels/drdynvc.h>
#include <freerdp/channels/wtsvc.h>
#include <freerdp/crypto/certificate.h>
#include <freerdp/crypto/privatekey.h>
#include <freerdp/freerdp.h>
#include <freerdp/peer.h>
#include <freerdp/pointer.h>
#include <freerdp/server/rdpgfx.h>
#include <freerdp/settings.h>

#include <winpr/crt.h>
#include <winpr/sam.h>
#include <winpr/sysinfo.h>
#include <winpr/synch.h>
#include <winpr/thread.h>
#include <winpr/wtsapi.h>

#include "auth.h"
#include "audio/audio.h"
#include "clipboard/clip.h"
#include "gfx.h"
#include "input/input.h"
#include "input/pointer.h"
#include "log.h"
#include "notice.h"
#include "peer.h"
#include "session.h"

/* Idle poll cadence; while streaming we poll at the frame interval instead. */
#define MACRDP_PEER_POLL_MS 200
/* Streaming poll fallback. The loop is normally woken by frame-acknowledge events,
 * so this is the worst-case wait before we notice a new capture frame between acks
 * (e.g. the first change after a pause). ~8ms ≈ half a 60fps frame, so a capture
 * frame is picked up within half a frame instead of a whole one; it does not raise
 * the frame rate (capture/encode bound), only trims latency. */
#define MACRDP_FRAME_POLL_MS 8

static BOOL peer_context_new(freerdp_peer* client, rdpContext* ctx)
{
	macrdp_peer_context* c = (macrdp_peer_context*)ctx;

	c->view_pending = -1; /* no view switch requested (0 is a valid view: whole desktop) */

	c->vcm = WTSOpenServerA((LPSTR)client->context);
	if (!c->vcm || c->vcm == INVALID_HANDLE_VALUE)
	{
		wlog_error("peer: WTSOpenServer failed");
		return FALSE;
	}
	return TRUE;
}

static void peer_context_free(freerdp_peer* client, rdpContext* ctx)
{
	macrdp_peer_context* c = (macrdp_peer_context*)ctx;

	(void)client;
	if (!c)
		return;
	if (c->session)
	{
		macrdp_session_stop(c->session);
		c->session = NULL;
	}
	if (c->input)
	{
		macrdp_input_close(c->input);
		c->input = NULL;
	}
	if (c->authenticated)
	{
		macrdp_auth_logout(c->owner_user);
		c->authenticated = FALSE;
	}
	if (c->audio)
	{
		macrdp_audio_close(c->audio);
		c->audio = NULL;
	}
	if (c->clip)
	{
		macrdp_clip_close(c->clip);
		c->clip = NULL;
	}
	if (c->disp)
	{
		if (c->disp_opened)
			(void)c->disp->Close(c->disp);
		disp_server_context_free(c->disp);
		c->disp = NULL;
	}
	macrdp_gfx_uninit(c);
	if (c->vcm && c->vcm != INVALID_HANDLE_VALUE)
		WTSCloseServer(c->vcm);
	c->vcm = NULL;
}

/* MS-RDPEDISP: the client tells us how big its viewport is (window resize, rotate,
 * monitor change). We cannot resize a physical monitor, so instead of ignoring it —
 * which leaves the client scrolling or scaling a too-large desktop — we remember the
 * size and downscale the streamed view into it (see fit_to_client in gfx.c). */
static UINT peer_disp_monitor_layout(DispServerContext* context,
                                     const DISPLAY_CONTROL_MONITOR_LAYOUT_PDU* pdu)
{
	macrdp_peer_context* ctx = (macrdp_peer_context*)context->custom;
	if (!pdu || pdu->NumMonitors < 1 || !pdu->Monitors)
		return CHANNEL_RC_OK;
	if (!ctx->respect_client_res)
		return CHANNEL_RC_OK; /* operator asked for a 1:1 stream */

	/* Single-session server: the first monitor is the viewport we stream into. */
	const int w = (int)pdu->Monitors[0].Width;
	const int h = (int)pdu->Monitors[0].Height;
	if (w < 64 || h < 64 || w > 16384 || h > 16384)
	{
		wlog_warn("disp: client requested an implausible %dx%d — ignored", w, h);
		return CHANNEL_RC_OK;
	}
	if (w == ctx->fit_w && h == ctx->fit_h)
		return CHANNEL_RC_OK; /* nothing changed */

	wlog_info("disp: client viewport is now %dx%d (%u monitor(s)) — refitting", w, h,
	          pdu->NumMonitors);
	ctx->fit_w = w;
	ctx->fit_h = h;
	ctx->fit_pending = 1; /* the peer loop rebuilds the stream at the new size */
	return CHANNEL_RC_OK;
}

static BOOL peer_capabilities(freerdp_peer* client)
{
	(void)client;
	return TRUE;
}

/* Extract a (possibly UNICODE) auth-identity field as a fresh UTF-8 string. */
static char* identity_field(const SEC_WINNT_AUTH_IDENTITY* id, const void* field, ULONG len)
{
	if (!field)
		return NULL;
	if (id->Flags & SEC_WINNT_AUTH_IDENTITY_UNICODE)
		return ConvertWCharNToUtf8Alloc((const WCHAR*)field, len, NULL);
	return _strdup((const char*)field);
}

/* Reduce an RDP username to the bare account: clients send `DOMAIN\user` (Windows
 * often prefixes the computer name even for a local account) or the UPN
 * `user@domain`. The allowlist holds bare names and PAM needs the bare system user,
 * so we always compare/authenticate on just the account. Writes the bare name to out. */
static void account_name(const char* user, char* out, size_t cap)
{
	const char* slash = user ? strrchr(user, '\\') : NULL;
	const char* base = slash ? slash + 1 : (user ? user : "");
	snprintf(out, cap, "%s", base);
	char* at = strchr(out, '@'); /* strip a UPN domain suffix */
	if (at)
		*at = '\0';
}

/* Is `acct` (no domain) a user in the NLA SAM file? */
static BOOL sam_has_user(const char* sam_path, const char* acct)
{
	if (!sam_path || !acct || !*acct)
		return FALSE;
	WINPR_SAM* sam = SamOpen(sam_path, TRUE);
	if (!sam)
		return FALSE;
	WINPR_SAM_ENTRY* e = SamLookupUserA(sam, acct, (UINT32)strlen(acct), NULL, 0);
	const BOOL       found = e != NULL;
	if (e)
		SamFreeEntry(sam, e);
	SamClose(sam);
	return found;
}

/* Logon callback: fires right after protocol negotiation. With NLA (automatic=
 * TRUE) the identity is already verified by the library, so authorize + claim
 * here. On the TLS path (automatic=FALSE) the identity is still empty — the
 * client's credentials arrive later in the ClientInfo PDU — so we defer PAM auth
 * to PostConnect and just allow the handshake to continue. Returns FALSE to deny. */
static BOOL peer_logon(freerdp_peer* client, const SEC_WINNT_AUTH_IDENTITY* identity, BOOL automatic)
{
	macrdp_peer_context* ctx = (macrdp_peer_context*)client->context;

	if (!automatic)
		return TRUE; /* TLS: authenticate in PostConnect from settings */

	char* user = identity_field(identity, identity->User, identity->UserLength);
	BOOL  from_settings = FALSE;
	if (!user || !*user)
	{
		/* FreeRDP >= 3.x (seen with 3.34) no longer fills the Logon identity on the
		 * NLA server path; the client's TSCredentials land in the settings instead. */
		free(user);
		const char* su = freerdp_settings_get_string(client->context->settings, FreeRDP_Username);
		user = su ? _strdup(su) : NULL;
		from_settings = TRUE;
	}
	char acct[256];
	account_name(user, acct, sizeof(acct));
	/* The settings name is what the client CLAIMS in its (NTLM-encrypted) credentials,
	 * not necessarily the account NTLM verified. Only accept names the SAM holds —
	 * --set-nla-password writes exactly the allowed user — so a client authenticated
	 * as one SAM user can't claim to be someone else. */
	const macrdp_peer_params* params = (const macrdp_peer_params*)client->ContextExtra;
	if (from_settings && *acct && !sam_has_user(params->ntlm_sam, acct))
	{
		wlog_warn("peer: NLA credentials name '%s', which is not in the SAM — refused", acct);
		free(user);
		return FALSE;
	}
	BOOL ok = *acct && macrdp_auth_authorize(acct);
	if (ok)
	{
		ctx->authenticated = TRUE;
		snprintf(ctx->owner_user, sizeof(ctx->owner_user), "%s", acct);
	}
	else
		/* FreeRDP drops the connection on a FALSE Logon without saying why. */
		wlog_warn("peer: NLA logon for '%s' (account '%s', flags 0x%x) refused", user ? user : "(null)",
		          acct, (unsigned)identity->Flags);
	free(user);
	return ok;
}

/* ---- FreeRDP input callbacks → CGEvent. ctx->input is NULL until streaming
 * starts, so all of these no-op safely before then. ---- */

/* Forward one key to the injector, tracking left/right Ctrl and Alt for the
 * Ctrl+Alt+<n> view-switch chord (only keys that really reach the Mac count, so
 * AltGr's dropped fake Ctrl never makes AltGr+<digit> a view switch). */
static void key_forward(macrdp_peer_context* ctx, UINT8 code, BOOL ext, BOOL down)
{
	if (code == 0x1D)
		ctx->mod_ctrl = down;
	else if (code == 0x38)
		ctx->mod_alt = down;
	if (ctx->input)
		macrdp_input_key(ctx->input, code, ext, down);
}

/* Send a held-back left Ctrl press (see peer_keyboard_event: AltGr). */
static void lctrl_flush(macrdp_peer_context* ctx)
{
	if (!ctx->lctrl_pending)
		return;
	ctx->lctrl_pending = FALSE;
	ctx->lctrl_held = TRUE;
	key_forward(ctx, 0x1D, FALSE, TRUE);
}

static BOOL peer_keyboard_event(rdpInput* input, UINT16 flags, UINT8 code)
{
	macrdp_peer_context* ctx = (macrdp_peer_context*)input->context;
	const BOOL           ext = (flags & KBD_FLAGS_EXTENDED) != 0;
	const BOOL           down = (flags & KBD_FLAGS_RELEASE) == 0;
	wlog_debug("input: key 0x%02X flags 0x%04X%s%s", code, flags, ext ? " ext" : "",
	           down ? " down" : " up");
	ctx->in_keys++;

	/* Pause arrives as E1-prefixed Ctrl followed by a plain Num Lock scancode. macOS
	 * has no Pause; swallow the pair so it neither presses Ctrl nor flips Num Lock. */
	if (flags & KBD_FLAGS_EXTENDED1)
	{
		if (code == 0x1D)
			ctx->pause_seq = down;
		return TRUE;
	}
	if (code == 0x45 && !ext && ctx->pause_seq)
		return TRUE;

	/* AltGr: Windows clients send it as a synthesized LEFT Ctrl press immediately
	 * followed by Right Alt (E0 38). On a Mac AltGr is Option alone — with the Ctrl it
	 * becomes Control+Option+key and types nothing. So a left Ctrl press is held back
	 * until the next input: Right Alt → it was AltGr's fake Ctrl, drop it (and its
	 * repeats and release); anything else (or ~50 ms passing) → send it. */
	if (code == 0x1D && !ext)
	{
		if (down)
		{
			if (ctx->lctrl_fake || ctx->lctrl_pending)
				return TRUE; /* autorepeat while AltGr / still undecided */
			if (ctx->lctrl_held)
			{
				key_forward(ctx, code, ext, TRUE); /* autorepeat of a real Ctrl */
				return TRUE;
			}
			ctx->lctrl_pending = TRUE;
			ctx->lctrl_pending_ms = GetTickCount64();
			return TRUE;
		}
		if (ctx->lctrl_fake)
		{
			ctx->lctrl_fake = FALSE;
			return TRUE;
		}
		lctrl_flush(ctx);
		ctx->lctrl_held = FALSE;
		key_forward(ctx, code, ext, FALSE);
		return TRUE;
	}
	if (ctx->lctrl_pending)
	{
		if (code == 0x38 && ext && down)
		{
			ctx->lctrl_pending = FALSE;
			ctx->lctrl_fake = TRUE;
		}
		else
			lctrl_flush(ctx);
	}

	/* Ctrl+Alt+1..9 shows that monitor, Ctrl+Alt+0 the whole desktop. Swallowed — it
	 * is a server-side view switch and must never reach the session. Scancodes:
	 * 0x02='1' … 0x0A='9', 0x0B='0'. */
	if (down && ctx->mod_ctrl && ctx->mod_alt && !ext && code >= 0x02 && code <= 0x0B)
	{
		ctx->view_pending = (code == 0x0B) ? 0 : (code - 0x01);
		return TRUE;
	}

	key_forward(ctx, code, ext, down);
	return TRUE;
}

/* Unicode keyboard input (soft keyboards / IME send this instead of scancodes).
 * Type the character on key-down; the release is implicit in the injected tap. */
static BOOL peer_unicode_keyboard_event(rdpInput* input, UINT16 flags, UINT16 code)
{
	macrdp_peer_context* ctx = (macrdp_peer_context*)input->context;
	ctx->in_unicode++;
	lctrl_flush(ctx);
	if (ctx->input && (flags & KBD_FLAGS_RELEASE) == 0)
		macrdp_input_unicode(ctx->input, code);
	return TRUE;
}

/* Lock-key state sync (sent at focus-in / connect). */
static BOOL peer_synchronize_event(rdpInput* input, UINT32 flags)
{
	macrdp_peer_context* ctx = (macrdp_peer_context*)input->context;
	wlog_info("input: client lock state: Caps %s, Num %s", (flags & KBD_SYNC_CAPS_LOCK) ? "on" : "off",
	          (flags & KBD_SYNC_NUM_LOCK) ? "on" : "off");
	ctx->sync_flags = flags;
	ctx->sync_seen = TRUE;
	/* A Synchronize is sent when the client (re)gains focus; keys it released while
	 * unfocused (Alt in Alt+Tab, say) never reached us. Clients re-send whatever is
	 * still held, so start from nothing held — no stuck modifiers. */
	ctx->lctrl_pending = ctx->lctrl_fake = ctx->lctrl_held = FALSE;
	ctx->mod_ctrl = ctx->mod_alt = FALSE;
	ctx->pause_seq = FALSE;
	if (ctx->input)
		macrdp_input_release_keys(ctx->input);
	if (ctx->input)
		macrdp_input_sync_locks(ctx->input, (flags & KBD_SYNC_CAPS_LOCK) != 0,
		                        (flags & KBD_SYNC_NUM_LOCK) != 0,
		                        (flags & KBD_SYNC_SCROLL_LOCK) != 0);
	return TRUE;
}

/* Move the injected pointer to (x,y) unless it is already there. */
static void pointer_to(macrdp_peer_context* ctx, UINT16 x, UINT16 y)
{
	if (ctx->ptr_known && ctx->ptr_x == x && ctx->ptr_y == y)
		return;
	macrdp_input_motion(ctx->input, x, y);
	ctx->ptr_x = x;
	ctx->ptr_y = y;
	ctx->ptr_known = TRUE;
}

static BOOL peer_mouse_event(rdpInput* input, UINT16 flags, UINT16 x, UINT16 y)
{
	macrdp_peer_context* ctx = (macrdp_peer_context*)input->context;
	ctx->in_mouse++;
	lctrl_flush(ctx); /* Ctrl+click: the held-back Ctrl must land first */
	/* Drag diagnostics (--log-level debug): every pointer PDU that carries a button
	 * flag, and every move while a button is held. */
	if (flags & (PTR_FLAGS_BUTTON1 | PTR_FLAGS_BUTTON2 | PTR_FLAGS_BUTTON3))
	{
		ctx->dbg_held = (flags & PTR_FLAGS_DOWN) != 0;
		wlog_debug("input: ptr 0x%04X at (%u,%u)%s", flags, x, y,
		           (flags & PTR_FLAGS_DOWN) ? " DOWN" : " up");
	}
	else if (ctx->dbg_held)
		wlog_debug("input: ptr 0x%04X at (%u,%u) [held]", flags, x, y);
	if (!ctx->input)
		return TRUE;

	/* A button event carries its own position and lands there even without
	 * PTR_FLAGS_MOVE (touch-mode clients click without moving first). Wheel events
	 * don't: many clients send them at (0,0), so they use the current position. */
	if (flags & PTR_FLAGS_MOVE)
	{
		macrdp_input_motion(ctx->input, x, y);
		ctx->ptr_x = x;
		ctx->ptr_y = y;
		ctx->ptr_known = TRUE;
	}
	else if (flags & (PTR_FLAGS_BUTTON1 | PTR_FLAGS_BUTTON2 | PTR_FLAGS_BUTTON3))
		pointer_to(ctx, x, y);

	/* Button transitions: a press (DOWN set) or a PDU without MOVE (a release).
	 * Some clients (Windows) repeat the held button's bit on every move during a drag
	 * — 0x1800 = MOVE|BUTTON1, no DOWN — meaning "still held", not "released"; Windows
	 * servers treat it that way, and reading it as a release ended every drag on its
	 * first move. */
	const BOOL down = (flags & PTR_FLAGS_DOWN) != 0;
	if ((flags & PTR_FLAGS_MOVE) && !down)
		flags &= (UINT16) ~(PTR_FLAGS_BUTTON1 | PTR_FLAGS_BUTTON2 | PTR_FLAGS_BUTTON3);
	if (flags & PTR_FLAGS_BUTTON1) /* left */
		macrdp_input_button(ctx->input, 1, down);
	if (flags & PTR_FLAGS_BUTTON2) /* right */
		macrdp_input_button(ctx->input, 3, down);
	if (flags & PTR_FLAGS_BUTTON3) /* middle */
		macrdp_input_button(ctx->input, 2, down);

	if (flags & PTR_FLAGS_WHEEL)
		macrdp_input_button(ctx->input, (flags & PTR_FLAGS_WHEEL_NEGATIVE) ? 5 : 4, TRUE);
	if (flags & PTR_FLAGS_HWHEEL)
		macrdp_input_button(ctx->input, (flags & PTR_FLAGS_WHEEL_NEGATIVE) ? 6 : 7, TRUE);
	return TRUE;
}

/* Client minimized / lost focus → it sends Suppress Output (allow=0) and expects
 * the server to STOP sending display updates; sending anyway makes mstsc and the
 * MS mobile clients abort with a protocol error. We pause graphics + pointer sends
 * while suppressed and force a full repaint when output is re-allowed. */
static BOOL peer_suppress_output(rdpContext* context, BYTE allow, const RECTANGLE_16* area)
{
	macrdp_peer_context* ctx = (macrdp_peer_context*)context;
	(void)area;
	ctx->output_suppressed = (allow == 0);
	if (allow && ctx->session)
		macrdp_session_request_full(ctx->session); /* repaint cleanly on resume */
	if (allow && !ctx->session)
		ctx->notice_shown = FALSE; /* no capture → repaint the "no display" notice on resume */
	wlog_info("peer: client %s display output", allow ? "resumed" : "suppressed");
	return TRUE;
}

/* Client asks the server to resend regions (re-expose / restore, or a keepalive
 * probe). Repaint exactly those rectangles — not the whole surface — so a tiny
 * request (e.g. a 1x1 keepalive) costs ~one tile instead of a full frame. RDP
 * refresh areas are inclusive; convert to (x,y,w,h) and clamp to the surface. */
static BOOL peer_refresh_rect(rdpContext* context, BYTE count, const RECTANGLE_16* areas)
{
	macrdp_peer_context* ctx = (macrdp_peer_context*)context;
	if (!ctx->session)
	{
		ctx->notice_shown = FALSE; /* no capture → repaint the "no display" notice next loop */
		return TRUE;
	}
	if (!areas || count == 0)
		return TRUE;

	macrdp_rect rects[64];
	int         n = 0;
	for (BYTE i = 0; i < count && n < (int)ARRAYSIZE(rects); i++)
	{
		const RECTANGLE_16* a = &areas[i];
		if (a->right < a->left || a->bottom < a->top)
			continue;
		int x = a->left, y = a->top;
		int w = (int)a->right - (int)a->left + 1; /* inclusive → pixel count */
		int h = (int)a->bottom - (int)a->top + 1;
		if (ctx->cap_w > 0 && x + w > ctx->cap_w)
			w = ctx->cap_w - x;
		if (ctx->cap_h > 0 && y + h > ctx->cap_h)
			h = ctx->cap_h - y;
		if (w <= 0 || h <= 0)
			continue;
		rects[n++] = (macrdp_rect){ .x = x, .y = y, .w = w, .h = h };
	}
	if (n > 0)
		macrdp_session_request_rects(ctx->session, rects, n);
	return TRUE;
}

/* Relative pointer (mouse-capture mode). Not advertised, so clients shouldn't send it;
 * counted so the input diagnostics show it if one does. */
static BOOL peer_rel_mouse_event(rdpInput* input, UINT16 flags, INT16 dx, INT16 dy)
{
	macrdp_peer_context* ctx = (macrdp_peer_context*)input->context;
	(void)flags;
	(void)dx;
	(void)dy;
	ctx->in_rel++;
	return TRUE;
}

static BOOL peer_ext_mouse_event(rdpInput* input, UINT16 flags, UINT16 x, UINT16 y)
{
	macrdp_peer_context* ctx = (macrdp_peer_context*)input->context;
	lctrl_flush(ctx);
	if (!ctx->input)
		return TRUE;
	if (flags & (PTR_XFLAGS_BUTTON1 | PTR_XFLAGS_BUTTON2))
		pointer_to(ctx, x, y);
	const BOOL down = (flags & PTR_XFLAGS_DOWN) != 0;
	if (flags & PTR_XFLAGS_BUTTON1) /* X1 */
		macrdp_input_button(ctx->input, 8, down);
	if (flags & PTR_XFLAGS_BUTTON2) /* X2 */
		macrdp_input_button(ctx->input, 9, down);
	return TRUE;
}

static BOOL peer_post_connect(freerdp_peer* client)
{
	macrdp_peer_context* ctx = (macrdp_peer_context*)client->context;
	rdpSettings*         settings = client->context->settings;

	/* TLS path: the client's credentials are now available in settings (sent in
	 * the ClientInfo PDU). Authenticate via PAM. (NLA already authenticated in the
	 * Logon callback, so ctx->authenticated is already set there.) */
	if (!ctx->authenticated)
	{
		const char* user = freerdp_settings_get_string(settings, FreeRDP_Username);
		const char* pass = freerdp_settings_get_string(settings, FreeRDP_Password);
		char        acct[256];
		account_name(user, acct, sizeof(acct));
		if (!user || !*acct || !macrdp_auth_login(acct, pass))
		{
			wlog_warn("peer: authentication failed for '%s' — rejecting", user ? user : "(none)");
			return FALSE;
		}
		ctx->authenticated = TRUE;
		snprintf(ctx->owner_user, sizeof(ctx->owner_user), "%s", acct);
	}

	/* The session claim (above, NLA in Logon or PAM here) opened the capture via the
	 * auth hook. Read its geometry now so Activate can resize the client desktop to it
	 * and the GFX surface is built at the capture size (see PLAN.md §4). */
	macrdp_peer_params* params = (macrdp_peer_params*)client->ContextExtra;
	/* Every RDP client states the desktop size it wants in the connect PDU. Take it as
	 * the initial fit target BEFORE we overwrite the settings with our own size —
	 * otherwise the fit would depend on the client also speaking Display Control, which
	 * only reports LATER changes (window resize) and which many clients never send. */
	if (ctx->respect_client_res)
	{
		const int cw = (int)freerdp_settings_get_uint32(settings, FreeRDP_DesktopWidth);
		const int ch = (int)freerdp_settings_get_uint32(settings, FreeRDP_DesktopHeight);
		if (cw >= 64 && ch >= 64 && cw <= 16384 && ch <= 16384)
		{
			ctx->fit_w = cw;
			ctx->fit_h = ch;
			wlog_info("peer: client asks for %dx%d — views will be fitted to it", cw, ch);
		}
	}

	if (params->capture)
	{
		macrdp_capture_info info;
		macrdp_capture_info_get(params->capture, &info);
		macrdp_gfx_set_view(ctx, info.width, info.height); /* → surfaces + cap_w/cap_h */
	}

	{
		const char* ch = freerdp_settings_get_string(settings, FreeRDP_ClientHostname);
		wlog_info("peer: client '%s', build %" PRIu32 ", OS type %" PRIu32 ".%" PRIu32
		          ", keyboard layout 0x%08" PRIX32 " type %" PRIu32,
		          ch ? ch : "", freerdp_settings_get_uint32(settings, FreeRDP_ClientBuild),
		          freerdp_settings_get_uint32(settings, FreeRDP_OsMajorType),
		          freerdp_settings_get_uint32(settings, FreeRDP_OsMinorType),
		          freerdp_settings_get_uint32(settings, FreeRDP_KeyboardLayout),
		          freerdp_settings_get_uint32(settings, FreeRDP_KeyboardType));
	}
	wlog_info("peer: %s connected, desktop %" PRIu32 "x%" PRIu32 "x%" PRIu32, client->hostname,
	          freerdp_settings_get_uint32(settings, FreeRDP_DesktopWidth),
	          freerdp_settings_get_uint32(settings, FreeRDP_DesktopHeight),
	          freerdp_settings_get_uint32(settings, FreeRDP_ColorDepth));

	rdpInput* input = client->context->input;
	input->KeyboardEvent = peer_keyboard_event;
	input->UnicodeKeyboardEvent = peer_unicode_keyboard_event;
	input->SynchronizeEvent = peer_synchronize_event;
	input->MouseEvent = peer_mouse_event;
	input->ExtendedMouseEvent = peer_ext_mouse_event;
	input->RelMouseEvent = peer_rel_mouse_event;
	client->context->update->SuppressOutput = peer_suppress_output;
	client->context->update->RefreshRect = peer_refresh_rect;

	/* Display Control is optional: without it we simply stream 1:1 as before. */
	macrdp_peer_context* pctx = (macrdp_peer_context*)client->context;
	pctx->disp = disp_server_context_new(pctx->vcm);
	if (pctx->disp)
	{
		pctx->disp->custom = pctx;
		pctx->disp->rdpcontext = client->context;
		pctx->disp->MaxNumMonitors = 1; /* single-session server */
		pctx->disp->MaxMonitorAreaFactorA = 8192;
		pctx->disp->MaxMonitorAreaFactorB = 8192;
		pctx->disp->DispMonitorLayout = peer_disp_monitor_layout;
	}
	else
		wlog_warn("disp: could not create the Display Control channel — streaming 1:1");

	return macrdp_gfx_init(pctx);
}

static BOOL peer_activate(freerdp_peer* client)
{
	macrdp_peer_context* ctx = (macrdp_peer_context*)client->context;
	rdpSettings*         settings = client->context->settings;

	/* The GFX surface is created at the capture size, so the client desktop must
	 * match (surface ≤ desktop — see PLAN.md §4). A GFX client gets the new size from
	 * ResetGraphics when the surface is built, so just record it: a DesktopResize
	 * here re-runs the capability exchange, and clients that send Refresh Rect in
	 * that window (Windows App does) are dropped by libfreerdp ("refresh rect request
	 * from client before activation") — an endless connect/reconnect loop. */
	if (ctx->cap_w > 0 && ctx->gfx &&
	    ((int)freerdp_settings_get_uint32(settings, FreeRDP_DesktopWidth) != ctx->cap_w ||
	     (int)freerdp_settings_get_uint32(settings, FreeRDP_DesktopHeight) != ctx->cap_h))
	{
		if (!freerdp_settings_set_uint32(settings, FreeRDP_DesktopWidth, (UINT32)ctx->cap_w) ||
		    !freerdp_settings_set_uint32(settings, FreeRDP_DesktopHeight, (UINT32)ctx->cap_h))
			return FALSE;
		wlog_info("peer: client desktop will be %dx%d (set by ResetGraphics)", ctx->cap_w,
		          ctx->cap_h);
	}

	/* Non-GFX clients only know the size from (re)activation. */
	if (ctx->cap_w > 0 &&
	    ((int)freerdp_settings_get_uint32(settings, FreeRDP_DesktopWidth) != ctx->cap_w ||
	     (int)freerdp_settings_get_uint32(settings, FreeRDP_DesktopHeight) != ctx->cap_h))
	{
		/* We already asked once and the client came back still mismatched → it
		 * refused/ignored the resize. Don't proceed into a broken (surface >
		 * desktop) state; drop the connection with a clear reason. */
		if (ctx->resize_requested)
		{
			wlog_error("peer: client refused resize to %dx%d (stayed %" PRIu32 "x%" PRIu32
			           ") — disconnecting",
			           ctx->cap_w, ctx->cap_h,
			           freerdp_settings_get_uint32(settings, FreeRDP_DesktopWidth),
			           freerdp_settings_get_uint32(settings, FreeRDP_DesktopHeight));
			return FALSE;
		}
		ctx->resize_requested = TRUE;
		if (!freerdp_settings_set_uint32(settings, FreeRDP_DesktopWidth, (UINT32)ctx->cap_w) ||
		    !freerdp_settings_set_uint32(settings, FreeRDP_DesktopHeight, (UINT32)ctx->cap_h))
			return FALSE;
		wlog_info("peer: resizing client desktop to capture %dx%d", ctx->cap_w, ctx->cap_h);
		return client->context->update->DesktopResize(client->context->update->context);
	}

	/* Reactivation after a host display-resolution change (peer_begin_resize): the
	 * desktop now matches the new capture size, so rebuild the GFX surface at it and
	 * re-arm caps_ready — the peer loop then restarts the session + input. */
	if (ctx->resizing)
	{
		ctx->resizing = FALSE;
		if (!macrdp_gfx_resize(ctx))
			return FALSE;
		ctx->caps_ready = TRUE;
		wlog_info("peer: reactivated at %dx%d after host resize", ctx->cap_w, ctx->cap_h);
	}

	wlog_info("peer: activated %" PRIu32 "x%" PRIu32,
	          freerdp_settings_get_uint32(settings, FreeRDP_DesktopWidth),
	          freerdp_settings_get_uint32(settings, FreeRDP_DesktopHeight));
	return TRUE;
}

/* The live capture changed resolution (host display mode change). Tear down the
 * stream + input bound to the old geometry and issue a server-side DesktopResize;
 * peer_activate rebuilds the GFX surface on reactivation and the peer loop restarts
 * the session at the new size. */
static void peer_begin_resize(freerdp_peer* client, macrdp_peer_context* ctx,
                              const macrdp_capture_info* ci)
{
	rdpSettings* settings = client->context->settings;
	wlog_info("peer: rebuilding stream (capture %dx%d, view %d)", ci->width, ci->height,
	          ctx->view_mode);

	if (ctx->session)
	{
		macrdp_session_stop(ctx->session);
		ctx->session = NULL;
	}
	if (ctx->input)
	{
		macrdp_input_close(ctx->input);
		ctx->input = NULL;
	}

	macrdp_gfx_set_view(ctx, ci->width, ci->height); /* view → surfaces + cap_w/cap_h */
	(void)freerdp_settings_set_uint32(settings, FreeRDP_DesktopWidth, (UINT32)ctx->cap_w);
	(void)freerdp_settings_set_uint32(settings, FreeRDP_DesktopHeight, (UINT32)ctx->cap_h);

	/* With GFX up, resize in place: ResetGraphics + a new surface carry the new
	 * desktop size, and the peer loop restarts session + input. This is what Windows
	 * servers do; a DesktopResize (deactivate/reactivate) instead gets clients that
	 * send Refresh Rect mid-reactivation dropped by libfreerdp (see peer_activate). */
	if (ctx->gfx && ctx->gfx_opened)
	{
		if (macrdp_gfx_resize(ctx))
		{
			ctx->caps_ready = TRUE;
			ctx->resizing = FALSE;
			wlog_info("peer: resized in place to %dx%d (ResetGraphics)", ctx->cap_w, ctx->cap_h);
			return;
		}
		wlog_warn("peer: in-place resize failed — falling back to DesktopResize");
	}

	ctx->caps_ready = FALSE;       /* the surface is stale until rebuilt post-reactivation */
	ctx->resizing = TRUE;          /* peer_activate rebuilds the surface + re-arms caps_ready */
	ctx->resize_requested = FALSE; /* allow peer_activate one DesktopResize retry if needed */

	(void)client->context->update->DesktopResize(client->context->update->context);
}

/* Configure TLS-only security and load the dev certificate. Mirrors FreeRDP's
 * Sample server (server/Sample/sfreerdp.c). */
static BOOL peer_configure(freerdp_peer* client, const macrdp_peer_params* params)
{
	rdpSettings* settings = client->context->settings;

	rdpPrivateKey* key = freerdp_key_new_from_file_enc(params->key_file, NULL);
	if (!key || !freerdp_settings_set_pointer_len(settings, FreeRDP_RdpServerRsaKey, key, 1))
	{
		wlog_error("peer: failed to load private key %s", params->key_file);
		return FALSE;
	}

	rdpCertificate* cert = freerdp_certificate_new_from_file(params->cert_file);
	if (!cert || !freerdp_settings_set_pointer_len(settings, FreeRDP_RdpServerCertificate, cert, 1))
	{
		wlog_error("peer: failed to load certificate %s", params->cert_file);
		return FALSE;
	}

	/* NLA only when the NTLM SAM file actually exists (NTLM needs hashes PAM can't
	 * give — provision it with `macrdp --set-nla-password`); otherwise TLS-only with
	 * PAM auth in the Logon callback. */
	const BOOL nla = params->ntlm_sam != NULL && access(params->ntlm_sam, R_OK) == 0;
	if (nla)
	{
		/* Restrict CredSSP's Negotiate to NTLM only — we authenticate against a local
		 * SAM, not a domain, so we must not advertise/attempt Kerberos (no KDC; clients
		 * that try it stall, and the SPNEGO/Kerberos detour breaks the SAM NLA path). */
		if (!freerdp_settings_set_string(settings, FreeRDP_NtlmSamFile, params->ntlm_sam) ||
		    !freerdp_settings_set_string(settings, FreeRDP_AuthenticationPackageList, "NTLM"))
		{
			wlog_error("peer: failed to set NTLM SAM file / package list");
			return FALSE;
		}
	}
	if (!freerdp_settings_set_bool(settings, FreeRDP_RdpSecurity, FALSE) ||
	    !freerdp_settings_set_bool(settings, FreeRDP_TlsSecurity, TRUE) ||
	    !freerdp_settings_set_bool(settings, FreeRDP_NlaSecurity, nla) ||
	    !freerdp_settings_set_bool(settings, FreeRDP_ExtSecurity, FALSE) ||
	    !freerdp_settings_set_uint32(settings, FreeRDP_EncryptionLevel,
	                                 ENCRYPTION_LEVEL_CLIENT_COMPATIBLE) ||
	    !freerdp_settings_set_uint32(settings, FreeRDP_ColorDepth, 32))
	{
		wlog_error("peer: failed to apply security settings");
		return FALSE;
	}

	/* RDPGFX pipeline (surface commands + frame markers). RDPGFX rides on
	 * drdynvc, so dynamic-channel support must be advertised. */
	if (!freerdp_settings_set_bool(settings, FreeRDP_SupportDynamicChannels, TRUE) ||
	    !freerdp_settings_set_bool(settings, FreeRDP_SupportGraphicsPipeline, TRUE) ||
	    /* MS-RDPEDISP: lets the client report viewport changes mid-session. */
	    !freerdp_settings_set_bool(settings, FreeRDP_SupportDisplayControl, TRUE) ||
	    !freerdp_settings_set_bool(settings, FreeRDP_FrameMarkerCommandEnabled, TRUE) ||
	    !freerdp_settings_set_bool(settings, FreeRDP_SurfaceFrameMarkerEnabled, TRUE) ||
	    /* Absolute pointer only: CGEvent injection maps client coordinates onto the
	     * display; relative (mouse-capture) mode isn't implemented, so don't let
	     * clients switch to it. */
	    !freerdp_settings_set_bool(settings, FreeRDP_HasRelativeMouseEvent, FALSE))
	{
		wlog_error("peer: failed to enable graphics pipeline");
		return FALSE;
	}

	/* The capture is opened on claim (peer_post_connect), so its size isn't known yet
	 * here — cap_w/cap_h are read there, before Activate resizes the client desktop. */
	macrdp_peer_context* ctx = (macrdp_peer_context*)client->context;
	ctx->h264_encoder = params->h264_encoder;
	ctx->codec_pref = params->codec_pref;
	ctx->respect_client_res = params->respect_client_res;
	return TRUE;
}

/* Largest cursor edge we forward (HiDPI cursors run up to ~256). */
#define MACRDP_CURSOR_MAX 256

/* Send the cursor shape as an RDP pointer update. The compositor gives us 32bpp
 * BGRA top-down; RDP wants a bottom-up XOR mask plus a 1bpp AND mask (set where
 * the cursor is mostly transparent, for clients that ignore the alpha channel). Cursors larger than
 * the legacy 96x96 color-pointer limit use the Large Pointer update when the client
 * negotiated it, else are skipped (the previous shape stays). */
static BOOL peer_send_pointer_shape(freerdp_peer* client, const macrdp_cursor_state* cs,
                                    const uint8_t* bgra)
{
	rdpContext* context = client->context;
	const int   w = cs->width, h = cs->height;

	/* Pick the smallest pointer PDU the client will accept. The New/Color pointer is
	 * capped at 32x32 — or 96x96 only if the client advertised LARGE_POINTER_FLAG_96x96
	 * (MS-RDPBCGR 2.2.9.1.1.4.4 / CVE-2014-0250). Bigger cursors (HiDPI) need the Large
	 * pointer update (<=384), which requires LARGE_POINTER_FLAG_384x384. Sending one that
	 * exceeds the client's limit makes it reject the fast-path PDU and drop the whole
	 * session — so if it fits neither, skip it and keep the previous shape. */
	const UINT32 lpflags = freerdp_settings_get_uint32(context->settings, FreeRDP_LargePointerFlag);
	const int    new_max = (lpflags & LARGE_POINTER_FLAG_96x96) ? 96 : 32;
	const BOOL   fits_new = (w <= new_max && h <= new_max);
	const BOOL   can_large = (lpflags & LARGE_POINTER_FLAG_384x384) && w <= 384 && h <= 384;
	if (!fits_new && !can_large)
	{
		wlog_warn("peer: cursor %dx%d exceeds client pointer limits (flags 0x%x) — not sent", w, h,
		          lpflags);
		return FALSE;
	}
	const BOOL large = !fits_new; /* use Large only when the New/Color pointer won't fit */

	const int    xorStride = w * 4;                    /* 32bpp */
	const size_t xorLen = (size_t)xorStride * h;
	const int    andStride = (((w + 7) / 8) + 1) & ~1; /* 1bpp, padded to 2 bytes */
	const size_t andLen = (size_t)andStride * h;

	uint8_t* xorMask = malloc(xorLen);
	uint8_t* andMask = calloc(1, andLen);
	if (!xorMask || !andMask)
	{
		free(xorMask);
		free(andMask);
		return FALSE;
	}
	/* Both masks are bottom-up. Not every client honours the 32bpp alpha channel
	 * (Windows clients were seen drawing the transparent area as a black box), so
	 * also describe transparency in the 1bpp AND mask: pixels under half alpha
	 * (shadow, soft edges) become "keep the screen" (AND=1, XOR=0); the rest stay as
	 * they are, so alpha-aware clients still get smooth edges on the shape itself. */
	for (int y = 0; y < h; y++)
	{
		const uint8_t* src = bgra + (size_t)y * xorStride;
		uint8_t*       dst = xorMask + (size_t)(h - 1 - y) * xorStride;
		uint8_t*       and = andMask + (size_t)(h - 1 - y) * andStride;
		for (int x = 0; x < w; x++)
		{
			if (src[x * 4 + 3] < 128)
			{
				memset(dst + x * 4, 0, 4);
				and[x / 8] |= (uint8_t)(0x80 >> (x % 8));
			}
			else
				memcpy(dst + x * 4, src + x * 4, 4);
		}
	}

	rdpPointerUpdate* pointer = context->update->pointer;
	BOOL              ok;
	if (large)
	{
		POINTER_LARGE_UPDATE u = { .xorBpp = 32,
			                       .cacheIndex = 0,
			                       .hotSpotX = (UINT16)cs->hot_x,
			                       .hotSpotY = (UINT16)cs->hot_y,
			                       .width = (UINT16)w,
			                       .height = (UINT16)h,
			                       .lengthAndMask = (UINT32)andLen,
			                       .lengthXorMask = (UINT32)xorLen,
			                       .xorMaskData = xorMask,
			                       .andMaskData = andMask };
		ok = pointer->PointerLarge(context, &u);
	}
	else
	{
		POINTER_NEW_UPDATE u = { .xorBpp = 32,
			                     .colorPtrAttr = { .cacheIndex = 0,
			                                       .hotSpotX = (UINT16)cs->hot_x,
			                                       .hotSpotY = (UINT16)cs->hot_y,
			                                       .width = (UINT16)w,
			                                       .height = (UINT16)h,
			                                       .lengthAndMask = (UINT16)andLen,
			                                       .lengthXorMask = (UINT16)xorLen,
			                                       .xorMaskData = xorMask,
			                                       .andMaskData = andMask } };
		ok = pointer->PointerNew(context, &u);
	}
	free(xorMask);
	free(andMask);
	return ok;
}

/* Forward the compositor's cursor SHAPE (on change) as an RDP pointer update, so
 * touch clients with no local cursor still see the right image. We deliberately do
 * NOT forward pointer POSITION: per RDP norms the client tracks the pointer from its
 * own input, and echoing our (lossily-scaled) captured position back fights the
 * client's local cursor and makes it drift. No-op when the compositor supplies no
 * cursor metadata (cur_present stays 0). */
static void peer_push_cursor(freerdp_peer* client, macrdp_peer_context* ctx, macrdp_capture* cap)
{
	macrdp_cursor_state cs;
	macrdp_capture_cursor(cap, &cs);
	if (!cs.present)
		return;

	if (cs.shape_seq == ctx->cur_shape_seq)
		return; /* shape unchanged since last send */

	if (cs.width > 0 && cs.height > 0 && cs.width <= MACRDP_CURSOR_MAX &&
	    cs.height <= MACRDP_CURSOR_MAX)
	{
		uint8_t* bgra = malloc((size_t)cs.width * cs.height * 4);
		if (bgra)
		{
			int n = macrdp_capture_cursor_shape(cap, bgra, cs.width * cs.height * 4);
			if (n == cs.width * cs.height * 4 && peer_send_pointer_shape(client, &cs, bgra))
				ctx->cur_shape_seq = cs.shape_seq;
			free(bgra);
		}
	}
}

/* ---- registry of live peers (menu bar status / disconnect) ---- */

#define MACRDP_MAX_PEERS 16
static pthread_mutex_t      g_peers_mu = PTHREAD_MUTEX_INITIALIZER;
static macrdp_peer_context* g_peers[MACRDP_MAX_PEERS];
static int                  g_peer_ids[MACRDP_MAX_PEERS];
static char                 g_peer_hosts[MACRDP_MAX_PEERS][64];
static int                  g_next_peer_id = 1;

static void peers_add(macrdp_peer_context* ctx, const char* host)
{
	pthread_mutex_lock(&g_peers_mu);
	for (int i = 0; i < MACRDP_MAX_PEERS; i++)
		if (!g_peers[i])
		{
			g_peers[i] = ctx;
			g_peer_ids[i] = g_next_peer_id++;
			snprintf(g_peer_hosts[i], sizeof(g_peer_hosts[i]), "%s", host ? host : "?");
			break;
		}
	pthread_mutex_unlock(&g_peers_mu);
}

static void peers_remove(macrdp_peer_context* ctx)
{
	pthread_mutex_lock(&g_peers_mu);
	for (int i = 0; i < MACRDP_MAX_PEERS; i++)
		if (g_peers[i] == ctx)
			g_peers[i] = NULL;
	pthread_mutex_unlock(&g_peers_mu);
}

int macrdp_peers_list(macrdp_peer_info* out, int max)
{
	int          n = 0;
	const UINT64 now = GetTickCount64();
	pthread_mutex_lock(&g_peers_mu);
	for (int i = 0; i < MACRDP_MAX_PEERS; i++)
	{
		const macrdp_peer_context* c = g_peers[i];
		if (!c)
			continue;
		if (n < max)
		{
			macrdp_peer_info* p = &out[n];
			memset(p, 0, sizeof(*p));
			p->id = g_peer_ids[i];
			snprintf(p->host, sizeof(p->host), "%s", g_peer_hosts[i]);
			if (c->authenticated)
				snprintf(p->user, sizeof(p->user), "%s", c->owner_user);
			p->streaming = c->caps_ready;
			if (c->caps_ready)
			{
				p->w = c->cap_w;
				p->h = c->cap_h;
				snprintf(p->codec, sizeof(p->codec), "%s",
				         c->codec == MACRDP_CODEC_AVC420       ? "H.264"
				         : c->codec == MACRDP_CODEC_CLEARCODEC ? "ClearCodec"
				                                               : "RemoteFX");
			}
			p->seconds = (long)((now - c->connected_ms) / 1000);
		}
		n++;
	}
	pthread_mutex_unlock(&g_peers_mu);
	return n;
}

void macrdp_peers_disconnect(int id)
{
	pthread_mutex_lock(&g_peers_mu);
	for (int i = 0; i < MACRDP_MAX_PEERS; i++)
		if (g_peers[i] && (id < 0 || g_peer_ids[i] == id))
		{
			wlog_info("peer: %s disconnected by the operator", g_peer_hosts[i]);
			g_peers[i]->kick = 1;
		}
	pthread_mutex_unlock(&g_peers_mu);
}

static DWORD WINAPI peer_mainloop(LPVOID arg)
{
	freerdp_peer*       client = (freerdp_peer*)arg;
	macrdp_peer_params* params = (macrdp_peer_params*)client->ContextExtra;
	BOOL                have_ctx = FALSE;

	client->ContextSize = sizeof(macrdp_peer_context);
	client->ContextNew = peer_context_new;
	client->ContextFree = peer_context_free;

	if (!freerdp_peer_context_new(client))
	{
		wlog_error("peer: context_new failed");
		goto cleanup;
	}
	have_ctx = TRUE;
	((macrdp_peer_context*)client->context)->connected_ms = GetTickCount64();
	peers_add((macrdp_peer_context*)client->context, client->hostname);

	if (!peer_configure(client, params))
		goto cleanup;

	client->Capabilities = peer_capabilities;
	client->PostConnect = peer_post_connect;
	client->Activate = peer_activate;
	client->Logon = peer_logon;

	if (!client->Initialize(client))
	{
		wlog_error("peer: Initialize failed");
		goto cleanup;
	}

	macrdp_peer_context* ctx = (macrdp_peer_context*)client->context;

	while (!*params->stop && !ctx->kick)
	{
		HANDLE handles[40];
		DWORD  count = client->GetEventHandles(client, handles, ARRAYSIZE(handles) - 8);
		if (count == 0)
		{
			wlog_error("peer: GetEventHandles failed");
			break;
		}
		handles[count++] = WTSVirtualChannelManagerGetEventHandle(ctx->vcm);
		if (ctx->gfx_opened)
			handles[count++] = rdpgfx_server_get_event_handle(ctx->gfx);
		if (ctx->clip)
			count += (DWORD)macrdp_clip_get_handles(ctx->clip, handles + count,
			                                        (int)(ARRAYSIZE(handles) - count));

		DWORD wait_ms = ctx->session ? MACRDP_FRAME_POLL_MS : MACRDP_PEER_POLL_MS;
		if (ctx->lctrl_pending)
		{
			/* A lone Ctrl press held back for AltGr detection: send it after 50 ms. */
			const UINT64 age = GetTickCount64() - ctx->lctrl_pending_ms;
			if (age >= 50)
				lctrl_flush(ctx);
			else if (wait_ms > 50 - age)
				wait_ms = (DWORD)(50 - age);
		}
		DWORD       status = WaitForMultipleObjects(count, handles, FALSE, wait_ms);
		if (status == WAIT_FAILED)
		{
			wlog_error("peer: WaitForMultipleObjects failed");
			break;
		}
		/* Fall through on WAIT_TIMEOUT too: the transport checks below are cheap
		 * no-ops when nothing is pending, and streaming must tick every iteration. */

		if (!client->CheckFileDescriptor(client))
			break;

		/* Pump the VCM. Defer the drdynvc auto-open (which sends the caps request)
		 * until the channel is actually joined and the peer is activated. Opening
		 * earlier latches the state at INITIALIZED with no request ever sent, so
		 * drdynvc never advances to READY and GFX never comes up. */
		const BOOL drdynvc_joined =
		    client->activated &&
		    WTSVirtualChannelManagerIsChannelJoined(ctx->vcm, DRDYNVC_SVC_CHANNEL_NAME);
		if (!WTSVirtualChannelManagerCheckFileDescriptorEx(ctx->vcm, drdynvc_joined))
			break;

		/* Open the GFX dynamic channel once drdynvc reaches READY. */
		if (drdynvc_joined)
		{
			if (!macrdp_gfx_open(ctx))
				break;
			/* Same gate for Display Control; failure is non-fatal (stream 1:1). It must
			 * wait for READY like GFX: "joined" comes first, and an open attempted
			 * then fails — and is never retried. */
			if (ctx->disp && !ctx->disp_opened &&
			    WTSVirtualChannelManagerGetDrdynvcState(ctx->vcm) == DRDYNVC_STATE_READY)
			{
				ctx->disp_opened = TRUE; /* attempt once */
				if (ctx->disp->Open(ctx->disp) != CHANNEL_RC_OK)
					wlog_warn("disp: Display Control channel did not open — streaming 1:1");
				else
					wlog_info("disp: Display Control channel opened");
			}
		}

		/* Drain inbound GFX PDUs (CapsAdvertise, FrameAcknowledge, ...) only when the
		 * channel signals data — handle_messages returns ERROR_NO_DATA otherwise. */
		if (ctx->gfx_opened)
		{
			HANDLE gfxevent = rdpgfx_server_get_event_handle(ctx->gfx);
			if (gfxevent && WaitForSingleObject(gfxevent, 0) == WAIT_OBJECT_0)
			{
				if (rdpgfx_server_handle_messages(ctx->gfx) != CHANNEL_RC_OK)
				{
					wlog_error("peer: GFX message handling failed");
					break;
				}
			}
		}

		/* Bring up the clipboard bridge once activated — the static CLIPRDR channel is
		 * joined by then. Attempt once; absence (client didn't offer it) is non-fatal. */
		if (client->activated && params->clipboard && !ctx->clip_attempted)
		{
			ctx->clip_attempted = TRUE;
			ctx->clip = macrdp_clip_open(ctx->vcm, client->context);
		}
		if (ctx->clip && macrdp_clip_pump(ctx->clip) < 0)
		{
			wlog_warn("peer: clipboard bridge dropped");
			macrdp_clip_close(ctx->clip);
			ctx->clip = NULL;
		}

		/* Audio output: open RDPSND + sink-monitor capture once activated. Its own
		 * threads do the rest, so there's nothing to pump here. */
		if (client->activated && params->audio && !ctx->audio_attempted)
		{
			ctx->audio_attempted = TRUE;
			ctx->audio = macrdp_audio_open(ctx->vcm, client->context);
		}

		/* Follow host display-resolution changes: when the live capture size no longer
		 * matches what the surface/encoder were built for, rebuild at the new size
		 * (DesktopResize → reactivate → new surface → session restart). Gated on
		 * caps_ready so it only runs once streaming is established, and on !resizing so
		 * a rebuild already in flight isn't retriggered. */
		if (ctx->caps_ready && !ctx->resizing && params->capture)
		{
			macrdp_capture_info ci;
			macrdp_capture_info_get(params->capture, &ci);
			/* A monitor that doesn't exist (Ctrl+Alt+4 on a 3-monitor desktop, or any
			 * crop of a single-output grab) must be ignored — otherwise set_view would
			 * fall back to the whole desktop and yank the user off their monitor. */
			if (ctx->view_pending > 0 &&
			    (ctx->n_monitors <= 1 || ctx->view_pending > ctx->n_monitors))
			{
				wlog_info("peer: ignoring view switch to monitor %d (%d available)",
				          ctx->view_pending, ctx->n_monitors);
				ctx->view_pending = -1;
			}
			/* A new client viewport refits the same view — same rebuild path as a
			 * Ctrl+Alt+<n> switch or a host resolution change. */
			if (ctx->fit_pending)
			{
				ctx->fit_pending = 0;
				peer_begin_resize(client, ctx, &ci);
				continue;
			}
			const int want = (ctx->view_pending >= 0) ? ctx->view_pending : ctx->view_mode;
			if (ci.width > 0 && (ci.width != ctx->capture_w || ci.height != ctx->capture_h ||
			                     want != ctx->view_mode))
			{
				ctx->view_mode = want; /* Ctrl+Alt+<n> switch, or follow a host resize */
				ctx->view_pending = -1;
				peer_begin_resize(client, ctx, &ci);
			}
		}

		/* Once GFX is ready, start the capture→encode→send session and push a
		 * frame each iteration (throttled by frame-ack flow control). The input
		 * device is brought up alongside it (input is best-effort). */
		if (ctx->caps_ready && !ctx->session && params->capture)
		{
			ctx->session = macrdp_session_start(params->capture, ctx->gfx, ctx->surfaces,
			                                    ctx->n_surfaces, ctx->codec,
			                                    params->h264_bitrate_kbps, ctx->h264_encoder);
			macrdp_capture_info    cinfo;
			macrdp_input_geometry  geom;
			macrdp_capture_info_get(params->capture, &cinfo);
			macrdp_pointer_geometry(&cinfo, &geom);
			/* The client sees only the view, and possibly a DOWNSCALED one. Its coords
			 * arrive in the encoded/desktop space (cap_w x cap_h), so the mapping is
			 *   global_pt = display_origin + (view_origin + rdp * view_size / client_size)
			 *                                * points_per_pixel
			 * The view is in CAPTURE pixels; CoreGraphics wants points, so scale it by the
			 * display's point/pixel ratio (0.5 on a 2x Retina panel). */
			const double kx = cinfo.width > 0 ? (double)geom.out_w / cinfo.width : 1.0;
			const double ky = cinfo.height > 0 ? (double)geom.out_h / cinfo.height : 1.0;
			const int    vw = ctx->view_src_w > 0 ? ctx->view_src_w : ctx->cap_w;
			const int    vh = ctx->view_src_h > 0 ? ctx->view_src_h : ctx->cap_h;
			geom.out_x += (int)(ctx->view_x * kx);
			geom.out_y += (int)(ctx->view_y * ky);
			geom.out_w = (int)(vw * kx + 0.5);
			geom.out_h = (int)(vh * ky + 0.5);
			geom.surface_w = ctx->cap_w;
			geom.surface_h = ctx->cap_h;
			if (geom.out_w != geom.surface_w || geom.out_h != geom.surface_h)
				wlog_info("input: pointer mapped from client %dx%d px onto %dx%d pt at (%d,%d)",
				          geom.surface_w, geom.surface_h, geom.out_w, geom.out_h, geom.out_x,
				          geom.out_y);
			ctx->input = macrdp_input_open(&geom);
			ctx->ptr_known = FALSE;
			if (ctx->input)
			{
				/* Modifier layout: "auto" follows the client — PC clients get Ctrl⇄Cmd
				 * (Ctrl+C/V/Z do what a Windows user expects), Apple clients already send
				 * Cmd as Win, so they stay positional. */
				const UINT32 os =
				    freerdp_settings_get_uint32(client->context->settings, FreeRDP_OsMajorType);
				const BOOL apple = os == OSMAJORTYPE_MACINTOSH || os == OSMAJORTYPE_OSX ||
				                   os == OSMAJORTYPE_IOS;
				macrdp_modmap mm = macrdp_input_get_modmap();
				const BOOL    is_auto = mm == MACRDP_MODMAP_AUTO;
				if (is_auto)
					mm = apple ? MACRDP_MODMAP_DEFAULT : MACRDP_MODMAP_CTRL_CMD;
				macrdp_input_use_modmap(ctx->input, mm);
				wlog_info("input: modifiers %s%s (client OS type 0x%04" PRIX32 ")",
				          mm == MACRDP_MODMAP_CTRL_CMD
				              ? "Ctrl→Cmd, Win→Control, Alt→Option"
				              : "Ctrl→Control, Alt→Option, Win→Cmd",
				          is_auto ? " [auto]" : "", os);
			}
			/* The client's Synchronize (lock state) usually arrives before streaming
			 * starts — replay it into the new injector. */
			if (ctx->input && ctx->sync_seen)
				macrdp_input_sync_locks(ctx->input, (ctx->sync_flags & KBD_SYNC_CAPS_LOCK) != 0,
				                        (ctx->sync_flags & KBD_SYNC_NUM_LOCK) != 0,
				                        (ctx->sync_flags & KBD_SYNC_SCROLL_LOCK) != 0);
			/* Cursor shape at the density the client sees: surface px per display pt. */
			if (geom.out_w > 0)
				macrdp_capture_set_cursor_scale(params->capture,
				                                (double)geom.surface_w / geom.out_w);
		}
		/* No capture (yet): paint a status notice so the client sees what's happening
		 * instead of a blank surface. Two stages: while the background open is in flight
		 * show "connecting", and if it fails show "no display". The capture appearing
		 * (success) skips this block — the session-start / resize-follow path takes over.
		 * notice_shown is cleared on resume / RefreshRect so it repaints. */
		if (ctx->caps_ready && !ctx->session && !params->capture && !ctx->output_suppressed)
		{
			int want = params->capture_failed ? 2 : 1; /* 2 = no-display, 1 = connecting */
			if (!ctx->notice_shown || ctx->notice_kind != want)
			{
				rdpSettings* settings = client->context->settings;
				int          nw = (int)freerdp_settings_get_uint32(settings, FreeRDP_DesktopWidth);
				int          nh = (int)freerdp_settings_get_uint32(settings, FreeRDP_DesktopHeight);
				const char*  l1 = want == 2 ? "NO DISPLAY AVAILABLE" : "CONNECTING TO DISPLAY";
				const char*  l2 = want == 2 ? "CHECK THE SERVER DISPLAY" : "PLEASE WAIT";
				if (macrdp_notice_show(ctx->gfx, ctx->surface_id, nw, nh, ctx->codec,
				                       ctx->h264_encoder, params->h264_bitrate_kbps, l1, l2) == 0)
				{
					ctx->notice_shown = TRUE;
					ctx->notice_kind = want;
				}
			}
		}
		/* While the client suppressed output (minimized / lost focus), send nothing —
		 * graphics or pointer — or it aborts with a protocol error. */
		if (ctx->session && !ctx->output_suppressed)
		{
			if (macrdp_session_tick(ctx->session) < 0)
			{
				wlog_error("peer: streaming failed");
				break;
			}
			/* Forward the cursor shape as RDP pointer updates (touch clients have no
			 * local cursor and rely on these). MACRDP_NO_CURSOR=1 disables it. */
			if (params->capture && !getenv("MACRDP_NO_CURSOR"))
				peer_push_cursor(client, ctx, params->capture);
		}

		/* Input diagnostics: what the client sent, and whether we can inject it. */
		const unsigned in_total = ctx->in_keys + ctx->in_unicode + ctx->in_mouse + ctx->in_rel;
		if (in_total != ctx->in_logged && GetTickCount64() - ctx->in_log_ms >= 3000)
		{
			wlog_info("input: from client so far: %u key, %u unicode, %u pointer, %u relative "
			          "(injector %s)",
			          ctx->in_keys, ctx->in_unicode, ctx->in_mouse, ctx->in_rel,
			          ctx->input ? "ready" : "NOT open");
			ctx->in_logged = in_total;
			ctx->in_log_ms = GetTickCount64();
		}
	}

	wlog_info("peer: disconnecting");
	client->Disconnect(client);

cleanup:
	if (have_ctx)
	{
		peers_remove((macrdp_peer_context*)client->context);
		freerdp_peer_context_free(client);
	}
	freerdp_peer_free(client);
	return 0;
}

BOOL macrdp_peer_accepted(freerdp_listener* listener, freerdp_peer* client)
{
	client->ContextExtra = listener->info; /* macrdp_peer_params* */

	HANDLE thread = CreateThread(NULL, 0, peer_mainloop, client, 0, NULL);
	if (!thread)
	{
		wlog_error("peer: CreateThread failed");
		return FALSE;
	}
	CloseHandle(thread); /* detached */
	return TRUE;
}
