#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <freerdp/channels/cliprdr.h>
#include <freerdp/server/cliprdr.h>
#include <winpr/crt.h>
#include <winpr/synch.h>

#include "../log.h"
#include "clip.h"
#include "img.h"
#include "pboard.h"

/* Per-operation clipboard tracing — silent by default; swap to wlog_info to debug
 * the format-list / data-request flow. */
#define clip_dbg(...) \
	do               \
	{                \
	} while (0)

/* Standard Windows clipboard format ids (WinUser.h) we bridge: text + bitmap. */
#define CF_TEXT 1
#define CF_DIB 8
#define CF_UNICODETEXT 13
#define CF_DIBV5 17

/* How often the pasteboard is polled for local changes (macOS has no notification). */
#define MACRDP_PBOARD_POLL_MS 250

/* Client→local is EAGER: when the client announces new contents we fetch every
 * format we bridge right away and publish them on the pasteboard together. macOS
 * could defer this with a data provider, but that needs an AppKit run loop on the
 * owning thread; RDP clipboards are small enough that eager is the simpler choice. */
#define MACRDP_CLIP_MAX_FETCH 2

struct macrdp_clip
{
	CliprdrServerContext* ctx;
	macrdp_pboard*        pb;
	BOOL                  opened;
	long                  next_poll_ms;

	/* local→client: what the current local pasteboard can serve. */
	BOOL local_has_text;
	BOOL local_has_image;

	/* client→local fetch: formats still to request, the one in flight, and what has
	 * arrived so far (committed to the pasteboard once the queue drains). */
	int      fetch[MACRDP_CLIP_MAX_FETCH];
	int      fetch_n, fetch_i;
	int      inflight_format; /* 0 = no request outstanding */
	BOOL     restart;         /* a newer client format list arrived mid-fetch */
	int      restart_fetch[MACRDP_CLIP_MAX_FETCH];
	int      restart_n;
	char*    got_text;
	size_t   got_text_len;
	uint8_t* got_png;
	size_t   got_png_len;
};

static long mono_ms(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

/* ---- text helpers ---- */

/* LF → CRLF (UTF-8 stays valid; only 0x0A bytes touched). Returns malloc'd, *outlen set. */
static char* lf_to_crlf(const char* in, size_t inlen, size_t* outlen)
{
	size_t lf = 0;
	for (size_t i = 0; i < inlen; i++)
		if (in[i] == '\n' && (i == 0 || in[i - 1] != '\r'))
			lf++;
	char* out = malloc(inlen + lf + 1);
	if (!out)
		return NULL;
	size_t o = 0;
	for (size_t i = 0; i < inlen; i++)
	{
		if (in[i] == '\n' && (i == 0 || in[i - 1] != '\r'))
			out[o++] = '\r';
		out[o++] = in[i];
	}
	out[o] = '\0';
	*outlen = o;
	return out;
}

/* CRLF → LF in place (drop 0x0D before 0x0A). */
static void crlf_to_lf(char* s, size_t* len)
{
	size_t o = 0;
	for (size_t i = 0; i < *len; i++)
	{
		if (s[i] == '\r' && i + 1 < *len && s[i + 1] == '\n')
			continue;
		s[o++] = s[i];
	}
	*len = o;
}

/* ===== local clipboard → RDP client ===== */

/* Local pasteboard changed: advertise to the client what we can serve. */
static void on_local_change(macrdp_clip* c, int has_text, int has_image)
{
	c->local_has_text = has_text ? TRUE : FALSE;
	c->local_has_image = has_image ? TRUE : FALSE;

	CLIPRDR_FORMAT fmts[2];
	UINT32         nfmt = 0;
	if (c->local_has_text)
	{
		fmts[nfmt].formatId = CF_UNICODETEXT;
		fmts[nfmt].formatName = NULL;
		nfmt++;
	}
	if (c->local_has_image)
	{
		fmts[nfmt].formatId = CF_DIB;
		fmts[nfmt].formatName = NULL;
		nfmt++;
	}
	clip_dbg("clipboard: local pasteboard changed, text=%d image=%d", has_text, has_image);

	/* Never advertise an empty clipboard: a 0-format ServerFormatList makes the client
	 * treat the server as the (empty) clipboard owner and drop its own data. */
	if (nfmt == 0)
		return;

	CLIPRDR_FORMAT_LIST list = { .common = { .msgType = CB_FORMAT_LIST },
		                         .numFormats = nfmt,
		                         .formats = fmts };
	if (c->ctx->ServerFormatList(c->ctx, &list) != CHANNEL_RC_OK)
		wlog_warn("clipboard: ServerFormatList failed");
}

/* Client wants data for a format we advertised → read from the local pasteboard. */
static UINT on_client_format_data_request(CliprdrServerContext* ctx,
                                          const CLIPRDR_FORMAT_DATA_REQUEST* req)
{
	macrdp_clip* c = ctx->custom;
	BYTE*        out = NULL; /* malloc'd reply payload, freed below */
	UINT32       outlen = 0;

	clip_dbg("clipboard: client requested format %u", req->requestedFormatId);

	if ((req->requestedFormatId == CF_UNICODETEXT || req->requestedFormatId == CF_TEXT) &&
	    c->local_has_text)
	{
		uint8_t* utf8 = NULL;
		size_t   len = 0;
		if (macrdp_pboard_read_text(c->pb, &utf8, &len) == 0)
		{
			size_t crlen = 0;
			char*  cr = lf_to_crlf((char*)utf8, len, &crlen); /* RDP text wants CRLF */
			free(utf8);
			if (cr)
			{
				size_t wlen = 0;
				WCHAR* wide = ConvertUtf8NToWCharAlloc(cr, crlen, &wlen); /* UTF-16, NUL-term */
				free(cr);
				if (wide)
				{
					out = (BYTE*)wide;
					outlen = (UINT32)((wlen + 1) * sizeof(WCHAR)); /* include NUL */
				}
			}
		}
	}
	else if (req->requestedFormatId == CF_DIB && c->local_has_image)
	{
		uint8_t* png = NULL;
		size_t   plen = 0;
		if (macrdp_pboard_read_png(c->pb, &png, &plen) == 0)
		{
			uint8_t* dib = NULL;
			size_t   dlen = 0;
			if (macrdp_img_png_to_dib(png, plen, &dib, &dlen) == 0)
			{
				out = dib;
				outlen = (UINT32)dlen;
			}
			free(png);
		}
	}

	CLIPRDR_FORMAT_DATA_RESPONSE resp = {
		.common = { .msgType = CB_FORMAT_DATA_RESPONSE,
		            .msgFlags = out ? CB_RESPONSE_OK : CB_RESPONSE_FAIL,
		            .dataLen = outlen },
		.requestedFormatData = out,
	};
	UINT rc = ctx->ServerFormatDataResponse(ctx, &resp);
	free(out);
	return rc;
}

/* ===== RDP client clipboard → local ===== */

static void fetch_reset(macrdp_clip* c)
{
	free(c->got_text);
	free(c->got_png);
	c->got_text = NULL;
	c->got_png = NULL;
	c->got_text_len = c->got_png_len = 0;
	c->fetch_n = c->fetch_i = 0;
	c->inflight_format = 0;
}

/* Request the next queued format, or publish what we have once the queue drains. */
static void fetch_next(macrdp_clip* c)
{
	while (c->fetch_i < c->fetch_n)
	{
		const int fmt = c->fetch[c->fetch_i++];
		CLIPRDR_FORMAT_DATA_REQUEST req = { .common = { .msgType = CB_FORMAT_DATA_REQUEST },
			                                .requestedFormatId = (UINT32)fmt };
		if (c->ctx->ServerFormatDataRequest(c->ctx, &req) == CHANNEL_RC_OK)
		{
			c->inflight_format = fmt;
			return;
		}
	}
	c->inflight_format = 0;
	if (c->got_text || c->got_png)
	{
		macrdp_pboard_write(c->pb, c->got_text, c->got_text_len, c->got_png, c->got_png_len);
		clip_dbg("clipboard: published client data (text=%zu png=%zu bytes)", c->got_text_len,
		         c->got_png_len);
	}
	fetch_reset(c);
}

static void fetch_start(macrdp_clip* c, const int* fmts, int n)
{
	fetch_reset(c);
	for (int i = 0; i < n && i < MACRDP_CLIP_MAX_FETCH; i++)
		c->fetch[c->fetch_n++] = fmts[i];
	fetch_next(c);
}

/* Client advertised its formats → fetch the ones we bridge. */
static UINT on_client_format_list(CliprdrServerContext* ctx, const CLIPRDR_FORMAT_LIST* list)
{
	macrdp_clip* c = ctx->custom;
	BOOL         text = FALSE, image = FALSE;
	for (UINT32 i = 0; i < list->numFormats; i++)
	{
		UINT32 id = list->formats[i].formatId;
		if (id == CF_UNICODETEXT || id == CF_TEXT)
			text = TRUE;
		else if (id == CF_DIB || id == CF_DIBV5)
			image = TRUE;
	}

	/* Acknowledge first — the server channel does NOT do this automatically, and mstsc
	 * stalls its clipboard exchange (incl. answering our data request) without it. */
	CLIPRDR_FORMAT_LIST_RESPONSE ack = { .common = { .msgType = CB_FORMAT_LIST_RESPONSE,
		                                             .msgFlags = CB_RESPONSE_OK } };
	UINT rc = ctx->ServerFormatListResponse(ctx, &ack);

	int fmts[MACRDP_CLIP_MAX_FETCH];
	int n = 0;
	if (text)
		fmts[n++] = CF_UNICODETEXT;
	if (image)
		fmts[n++] = CF_DIB;
	clip_dbg("clipboard: client offered text=%d image=%d", text, image);
	if (n == 0)
		return rc;

	if (c->inflight_format)
	{
		/* A response for the old list is still due and carries no format id — let it
		 * arrive, drop it, then start over with this list. */
		c->restart = TRUE;
		c->restart_n = n;
		memcpy(c->restart_fetch, fmts, sizeof(fmts[0]) * (size_t)n);
		return rc;
	}
	fetch_start(c, fmts, n);
	return rc;
}

/* Client's data for our outstanding request → convert and stage it. */
static UINT on_client_format_data_response(CliprdrServerContext* ctx,
                                           const CLIPRDR_FORMAT_DATA_RESPONSE* resp)
{
	macrdp_clip* c = ctx->custom;
	if (!c->inflight_format)
		return CHANNEL_RC_OK;

	if (c->restart)
	{
		c->restart = FALSE;
		fetch_start(c, c->restart_fetch, c->restart_n);
		return CHANNEL_RC_OK;
	}

	if ((resp->common.msgFlags & CB_RESPONSE_OK) && resp->requestedFormatData && resp->common.dataLen)
	{
		if (c->inflight_format == CF_UNICODETEXT)
		{
			size_t nwch = resp->common.dataLen / sizeof(WCHAR);
			size_t u8len = 0;
			char*  utf8 =
			    ConvertWCharNToUtf8Alloc((const WCHAR*)resp->requestedFormatData, nwch, &u8len);
			if (utf8)
			{
				while (u8len && utf8[u8len - 1] == '\0')
					u8len--; /* drop the CF_UNICODETEXT terminator */
				crlf_to_lf(utf8, &u8len);
				free(c->got_text);
				c->got_text = utf8;
				c->got_text_len = u8len;
			}
		}
		else if (c->inflight_format == CF_DIB)
		{
			uint8_t* png = NULL;
			size_t   plen = 0;
			if (macrdp_img_dib_to_png(resp->requestedFormatData, resp->common.dataLen, &png,
			                          &plen) == 0)
			{
				free(c->got_png);
				c->got_png = png;
				c->got_png_len = plen;
			}
		}
	}
	fetch_next(c);
	return CHANNEL_RC_OK;
}

/* ---- init / lifecycle ---- */

/* Pumped model: send ServerCapabilities + MonitorReady ourselves (the channel only
 * auto-sends these from its own Start thread, which we don't use). Mirrors
 * cliprdr_server_init() in FreeRDP. */
static UINT clip_send_init(CliprdrServerContext* ctx)
{
	CLIPRDR_GENERAL_CAPABILITY_SET gen = { .capabilitySetType = CB_CAPSTYPE_GENERAL,
		                                   .capabilitySetLength = CB_CAPSTYPE_GENERAL_LEN,
		                                   .version = CB_CAPS_VERSION_2,
		                                   .generalFlags = CB_USE_LONG_FORMAT_NAMES };
	CLIPRDR_CAPABILITIES caps = { .common = { .msgType = CB_CLIP_CAPS,
		                                      .dataLen = 4 + CB_CAPSTYPE_GENERAL_LEN },
		                          .cCapabilitiesSets = 1,
		                          .capabilitySets = (CLIPRDR_CAPABILITY_SET*)&gen };
	UINT rc = ctx->ServerCapabilities(ctx, &caps);
	if (rc != CHANNEL_RC_OK)
		return rc;
	CLIPRDR_MONITOR_READY ready = { .common = { .msgType = CB_MONITOR_READY } };
	return ctx->MonitorReady(ctx, &ready);
}

macrdp_clip* macrdp_clip_open(HANDLE vcm, rdpContext* rdpcontext)
{
	macrdp_clip* c = calloc(1, sizeof(*c));
	if (!c)
		return NULL;

	c->ctx = cliprdr_server_context_new(vcm);
	if (!c->ctx)
	{
		wlog_error("clipboard: cliprdr_server_context_new failed");
		free(c);
		return NULL;
	}
	c->ctx->rdpcontext = rdpcontext;
	c->ctx->custom = c;
	c->ctx->useLongFormatNames = TRUE;
	c->ctx->autoInitializationSequence = FALSE; /* we drive init in the pumped model */
	c->ctx->ClientFormatList = on_client_format_list;
	c->ctx->ClientFormatDataRequest = on_client_format_data_request;
	c->ctx->ClientFormatDataResponse = on_client_format_data_response;

	if (c->ctx->Open(c->ctx) != CHANNEL_RC_OK)
	{
		wlog_warn("clipboard: CLIPRDR channel not available (client didn't offer it)");
		cliprdr_server_context_free(c->ctx);
		free(c);
		return NULL;
	}
	if (clip_send_init(c->ctx) != CHANNEL_RC_OK)
	{
		wlog_warn("clipboard: CLIPRDR init (caps/monitor-ready) failed");
		c->ctx->Close(c->ctx);
		cliprdr_server_context_free(c->ctx);
		free(c);
		return NULL;
	}
	c->opened = TRUE;

	c->pb = macrdp_pboard_open();
	if (!c->pb)
	{
		c->ctx->Close(c->ctx);
		cliprdr_server_context_free(c->ctx);
		free(c);
		return NULL;
	}
	wlog_info("clipboard: CLIPRDR bridge active (text + images)");
	return c;
}

int macrdp_clip_get_handles(macrdp_clip* c, HANDLE* out, int max)
{
	int n = 0;
	if (!c)
		return 0;
	if (c->opened && n < max)
		out[n++] = c->ctx->GetEventHandle(c->ctx);
	return n;
}

int macrdp_clip_pump(macrdp_clip* c)
{
	if (!c)
		return 0;
	if (c->opened)
	{
		/* Poll the channel ONLY when it signals data. Since FreeRDP 3.28 cliprdr's
		 * CheckEventHandle goes straight into ChannelPduTracker_poll(), whose
		 * WTSVirtualChannelRead() fails with ERROR_NO_DATA on an empty queue; the
		 * tracker cannot tell that apart from a real fault and reports !ok, so
		 * CheckEventHandle returns ERROR_INVALID_DATA. We are pumped every loop tick,
		 * not just when the fd signals, so calling it unconditionally tore the bridge
		 * down on the very first idle tick — a second after it came up. FreeRDP's own
		 * cliprdr thread gates the call on exactly this wait. */
		HANDLE ev = c->ctx->GetEventHandle(c->ctx);
		if (ev && WaitForSingleObject(ev, 0) == WAIT_OBJECT_0)
		{
			if (c->ctx->CheckEventHandle(c->ctx) != CHANNEL_RC_OK)
				return -1;
		}
	}
	/* Local pasteboard changes, polled (throttled — changeCount is an IPC call). */
	const long now = mono_ms();
	if (now >= c->next_poll_ms)
	{
		c->next_poll_ms = now + MACRDP_PBOARD_POLL_MS;
		int has_text = 0, has_image = 0;
		if (macrdp_pboard_poll(c->pb, &has_text, &has_image))
			on_local_change(c, has_text, has_image);
	}
	return 0;
}

void macrdp_clip_close(macrdp_clip* c)
{
	if (!c)
		return;
	fetch_reset(c);
	if (c->pb)
		macrdp_pboard_close(c->pb);
	if (c->ctx)
	{
		if (c->opened)
			c->ctx->Close(c->ctx);
		cliprdr_server_context_free(c->ctx);
	}
	free(c);
}
