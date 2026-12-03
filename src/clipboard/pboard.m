#import <AppKit/AppKit.h>

#include <stdlib.h>
#include <string.h>

#include "../log.h"
#include "pboard.h"

struct macrdp_pboard
{
	NSInteger last_count; /* changeCount at the last poll (-1 = never polled) */
	NSInteger self_count; /* changeCount right after our own write (-1 = none) */
};

macrdp_pboard* macrdp_pboard_open(void)
{
	struct macrdp_pboard* p = calloc(1, sizeof(*p));
	if (!p)
		return NULL;
	p->last_count = -1;
	p->self_count = -1;
	return p;
}

int macrdp_pboard_poll(macrdp_pboard* p, int* has_text, int* has_image)
{
	@autoreleasepool
	{
		NSPasteboard*   pb = [NSPasteboard generalPasteboard];
		const NSInteger cc = pb.changeCount;
		if (cc == p->last_count)
			return 0;
		p->last_count = cc;
		if (cc == p->self_count)
			return 0; /* our own write — don't echo it to the client */

		NSArray<NSPasteboardType>* types = pb.types;
		*has_text = [types containsObject:NSPasteboardTypeString];
		*has_image = [types containsObject:NSPasteboardTypePNG] ||
		             [types containsObject:NSPasteboardTypeTIFF];
		return 1;
	}
}

static int dup_bytes(const void* src, size_t n, uint8_t** out, size_t* len)
{
	uint8_t* b = malloc(n ? n : 1);
	if (!b)
		return -1;
	memcpy(b, src, n);
	*out = b;
	*len = n;
	return 0;
}

int macrdp_pboard_read_text(macrdp_pboard* p, uint8_t** utf8, size_t* len)
{
	(void)p;
	@autoreleasepool
	{
		NSString* s = [[NSPasteboard generalPasteboard] stringForType:NSPasteboardTypeString];
		if (!s)
			return -1;
		const char* u = s.UTF8String;
		if (!u)
			return -1;
		return dup_bytes(u, strlen(u), utf8, len);
	}
}

int macrdp_pboard_read_png(macrdp_pboard* p, uint8_t** png, size_t* len)
{
	(void)p;
	@autoreleasepool
	{
		NSPasteboard* pb = [NSPasteboard generalPasteboard];
		NSData*       d = [pb dataForType:NSPasteboardTypePNG];
		if (!d)
		{
			/* Most Mac apps (Preview, screenshots to clipboard) put TIFF. */
			NSData* tiff = [pb dataForType:NSPasteboardTypeTIFF];
			if (!tiff)
				return -1;
			NSBitmapImageRep* rep = [NSBitmapImageRep imageRepWithData:tiff];
			d = [rep representationUsingType:NSBitmapImageFileTypePNG properties:@{}];
		}
		if (!d)
			return -1;
		return dup_bytes(d.bytes, d.length, png, len);
	}
}

int macrdp_pboard_write(macrdp_pboard* p, const char* utf8, size_t text_len, const uint8_t* png,
                        size_t png_len)
{
	@autoreleasepool
	{
		NSString* text = nil;
		if (utf8)
			text = [[NSString alloc] initWithBytes:utf8
			                                length:text_len
			                              encoding:NSUTF8StringEncoding];
		NSData* png_data = nil;
		NSData* tiff_data = nil;
		if (png && png_len)
		{
			png_data = [NSData dataWithBytes:png length:png_len];
			NSBitmapImageRep* rep = [NSBitmapImageRep imageRepWithData:png_data];
			tiff_data = rep.TIFFRepresentation;
		}
		if (!text && !png_data)
			return -1;

		NSMutableArray<NSPasteboardType>* types = [NSMutableArray array];
		if (text)
			[types addObject:NSPasteboardTypeString];
		if (png_data)
			[types addObject:NSPasteboardTypePNG];
		if (tiff_data)
			[types addObject:NSPasteboardTypeTIFF];

		NSPasteboard* pb = [NSPasteboard generalPasteboard];
		[pb declareTypes:types owner:nil];
		BOOL ok = YES;
		if (text)
			ok &= [pb setString:text forType:NSPasteboardTypeString];
		if (png_data)
			ok &= [pb setData:png_data forType:NSPasteboardTypePNG];
		if (tiff_data)
			ok &= [pb setData:tiff_data forType:NSPasteboardTypeTIFF];
		p->self_count = pb.changeCount;
		if (!ok)
			wlog_warn("clipboard: pasteboard write was incomplete");
		return ok ? 0 : -1;
	}
}

void macrdp_pboard_close(macrdp_pboard* p)
{
	free(p);
}
