/* Menu bar status item: shows and controls the RDP server running in this process.
 *
 * The server (macrdp_server_run) runs on its own thread exactly as in headless
 * mode; this file only adds the AppKit side on the main thread. The menu is
 * rebuilt each time it opens, from macrdp_server_get_state() and
 * macrdp_peers_list(), so it never shows stale state; the icon is refreshed by a
 * timer. Nothing here touches the streaming path. */
#import <AppKit/AppKit.h>
#import <ServiceManagement/ServiceManagement.h>

#include <ApplicationServices/ApplicationServices.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../log.h"
#include "../peer.h"
#include "menubar.h"

static macrdp_server_config          g_cfg;      /* our copy; .stop → g_srv_stop */
static volatile sig_atomic_t         g_srv_stop; /* stops the listener (Stop Server, Quit) */
static const volatile sig_atomic_t*  g_quit;     /* main's SIGINT/SIGTERM flag */
static pthread_t                     g_srv_th;
static volatile int                  g_srv_running;
static int                           g_srv_rc;

static void* server_thread(void* arg)
{
	(void)arg;
	g_srv_rc = macrdp_server_run(&g_cfg);
	g_srv_running = 0;
	return NULL;
}

bool macrdp_menubar_in_bundle(void)
{
	@autoreleasepool
	{
		NSString* p = NSBundle.mainBundle.bundlePath;
		return p && [p.pathExtension isEqualToString:@"app"];
	}
}

/* "3 min", "2 h 05 min" */
static NSString* duration(long s)
{
	if (s < 60)
		return @"less than a minute";
	if (s < 3600)
		return [NSString stringWithFormat:@"%ld min", s / 60];
	return [NSString stringWithFormat:@"%ld h %02ld min", s / 3600, (s / 60) % 60];
}

/* Where our log goes: the file stderr points at, if it is one. */
static NSString* log_path(void)
{
	char        buf[PATH_MAX];
	struct stat st;
	if (fstat(STDERR_FILENO, &st) != 0 || !S_ISREG(st.st_mode))
		return nil;
	if (fcntl(STDERR_FILENO, F_GETPATH, buf) != 0)
		return nil;
	return [NSString stringWithUTF8String:buf];
}

/* IPv4 addresses a client can use (no loopback, no link-local), plus the Bonjour name. */
static NSArray<NSString*>* local_addresses(void)
{
	NSMutableArray*  out = [NSMutableArray array];
	struct ifaddrs*  ifs = NULL;
	if (getifaddrs(&ifs) == 0)
	{
		for (struct ifaddrs* i = ifs; i; i = i->ifa_next)
		{
			if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET || !(i->ifa_flags & IFF_UP) ||
			    (i->ifa_flags & IFF_LOOPBACK))
				continue;
			const struct in_addr a = ((const struct sockaddr_in*)i->ifa_addr)->sin_addr;
			if ((ntohl(a.s_addr) >> 16) == 0xA9FE) /* 169.254/16 */
				continue;
			char s[INET_ADDRSTRLEN];
			if (inet_ntop(AF_INET, &a, s, sizeof(s)))
			{
				NSString* str = [NSString stringWithUTF8String:s];
				if (![out containsObject:str])
					[out addObject:str];
			}
		}
		freeifaddrs(ifs);
	}
	NSString* host = NSProcessInfo.processInfo.hostName; /* e.g. "nics-mac.local" */
	if (host.length && ![host isEqualToString:@"localhost"])
		[out addObject:host];
	return out;
}

static NSImage* symbol(NSString* name, NSString* fallback, NSString* desc)
{
	NSImage* img = [NSImage imageWithSystemSymbolName:name accessibilityDescription:desc];
	if (!img && fallback)
		img = [NSImage imageWithSystemSymbolName:fallback accessibilityDescription:desc];
	img.template = YES;
	return img;
}

@interface MacrdpMenu : NSObject <NSMenuDelegate>
@property(strong) NSStatusItem* item;
@property(strong) NSTimer*      timer;
@property BOOL                  quitting;
@property double                quitStarted;
@end

@implementation MacrdpMenu

- (void)setup
{
	self.item = [NSStatusBar.systemStatusBar statusItemWithLength:NSVariableStatusItemLength];
	self.item.menu = [[NSMenu alloc] initWithTitle:@"macrdp"];
	self.item.menu.delegate = self;
	self.item.menu.autoenablesItems = NO;
	[self refreshIcon];
	self.timer = [NSTimer scheduledTimerWithTimeInterval:0.5
	                                              target:self
	                                            selector:@selector(tick)
	                                            userInfo:nil
	                                             repeats:YES];
	[NSRunLoop.currentRunLoop addTimer:self.timer forMode:NSRunLoopCommonModes];
}

/* ---- server control ---- */

- (void)startServer
{
	if (g_srv_running)
		return;
	g_srv_stop = 0;
	g_srv_running = 1;
	if (pthread_create(&g_srv_th, NULL, server_thread, NULL) != 0)
	{
		g_srv_running = 0;
		wlog_error("menubar: cannot start the server thread");
		return;
	}
	pthread_detach(g_srv_th); /* Quit waits on g_srv_running instead */
}

- (void)stopServer
{
	g_srv_stop = 1;
}

- (void)toggleServer:(id)sender
{
	(void)sender;
	if (g_srv_running)
		[self stopServer];
	else
		[self startServer];
	[self refreshIcon];
}

- (void)quit:(id)sender
{
	(void)sender;
	if (self.quitting)
		return;
	wlog_info("menubar: quit requested");
	self.quitting = YES;
	self.quitStarted = NSDate.timeIntervalSinceReferenceDate;
	[self stopServer];
}

/* Timer: icon, signals, and finishing a quit once the server thread and the peer
 * threads have wound down (bounded, so a stuck peer can't block Quit). */
- (void)tick
{
	if (g_quit && *g_quit && !self.quitting)
		[self quit:nil];
	if (self.quitting)
	{
		macrdp_peer_info p[1];
		const BOOL       idle = !g_srv_running && macrdp_peers_list(p, 1) == 0;
		if (idle || NSDate.timeIntervalSinceReferenceDate - self.quitStarted > 5.0)
		{
			[self.timer invalidate];
			[NSStatusBar.systemStatusBar removeStatusItem:self.item];
			[NSApp stop:nil];
			/* -stop: takes effect after the next event; post one. */
			[NSApp postEvent:[NSEvent otherEventWithType:NSEventTypeApplicationDefined
			                                    location:NSZeroPoint
			                               modifierFlags:0
			                                   timestamp:0
			                                windowNumber:0
			                                     context:nil
			                                     subtype:0
			                                       data1:0
			                                       data2:0]
			         atStart:YES];
			return;
		}
	}
	[self refreshIcon];
}

- (void)refreshIcon
{
	macrdp_peer_info          peers[4];
	const int                 np = macrdp_peers_list(peers, 4);
	const macrdp_server_state st = macrdp_server_get_state();
	NSImage*                  img;
	NSString*                 tip;
	BOOL                      dim = NO;
	if (st == MACRDP_SERVER_FAILED)
	{
		char err[160];
		macrdp_server_error(err, sizeof(err));
		img = symbol(@"exclamationmark.triangle", nil, @"macrdp: error");
		tip = [NSString stringWithFormat:@"macrdp: %s", err];
	}
	else if (np > 0)
	{
		img = symbol(@"rectangle.inset.filled.and.person.filled", @"display.2",
		             @"macrdp: client connected");
		tip = peers[0].user[0]
		          ? [NSString stringWithFormat:@"macrdp: %s connected from %s", peers[0].user,
		                                       peers[0].host]
		          : [NSString stringWithFormat:@"macrdp: %s connecting", peers[0].host];
	}
	else
	{
		img = symbol(@"display", nil, @"macrdp");
		dim = st != MACRDP_SERVER_LISTENING;
		tip = st == MACRDP_SERVER_LISTENING
		          ? [NSString stringWithFormat:@"macrdp: listening on port %d", g_cfg.port]
		          : @"macrdp: stopped";
	}
	NSStatusBarButton* b = self.item.button;
	if (img)
	{
		b.image = img;
		b.title = @"";
	}
	else
		b.title = @"RDP";
	b.appearsDisabled = dim;
	b.toolTip = tip;
}

/* ---- menu ---- */

static NSMenuItem* add(NSMenu* m, NSString* title, SEL action, id target)
{
	NSMenuItem* it = [m addItemWithTitle:title action:action keyEquivalent:@""];
	it.target = target;
	it.enabled = action != NULL;
	return it;
}

- (void)menuNeedsUpdate:(NSMenu*)menu
{
	[menu removeAllItems];
	const macrdp_server_state st = macrdp_server_get_state();

	/* State header. */
	NSString* head;
	switch (st)
	{
		case MACRDP_SERVER_LISTENING:
			head = [NSString stringWithFormat:@"macrdp — listening on port %d%@", g_cfg.port,
			                                  macrdp_server_nla() ? @" (NLA)" : @""];
			break;
		case MACRDP_SERVER_STARTING: head = @"macrdp — starting…"; break;
		case MACRDP_SERVER_FAILED:
		{
			char err[160];
			macrdp_server_error(err, sizeof(err));
			head = [NSString stringWithFormat:@"macrdp — %s", err];
			break;
		}
		default: head = g_srv_running ? @"macrdp — stopping…" : @"macrdp — stopped"; break;
	}
	add(menu, head, NULL, nil);

	if (st == MACRDP_SERVER_LISTENING)
	{
		NSString* bind = g_cfg.bind && *g_cfg.bind && strcmp(g_cfg.bind, "0.0.0.0") != 0
		                     ? @(g_cfg.bind)
		                     : nil;
		NSArray*  addrs = bind ? @[ bind ] : local_addresses();
		for (NSString* a in addrs)
		{
			NSString*   s = g_cfg.port == 3389 ? a : [NSString stringWithFormat:@"%@:%d", a, g_cfg.port];
			NSMenuItem* it = add(menu, [NSString stringWithFormat:@"Connect to %@", s],
			                     @selector(copyAddress:), self);
			it.representedObject = s;
			it.toolTip = @"Click to copy";
			it.indentationLevel = 1;
		}
	}

	/* Clients. */
	[menu addItem:NSMenuItem.separatorItem];
	macrdp_peer_info peers[8];
	const int        np = macrdp_peers_list(peers, 8);
	if (np == 0)
		add(menu, @"No client connected", NULL, nil);
	for (int i = 0; i < np && i < 8; i++)
	{
		const macrdp_peer_info* p = &peers[i];
		NSString*               t = p->user[0]
		                                ? [NSString stringWithFormat:@"%s from %s", p->user, p->host]
		                                : [NSString stringWithFormat:@"%s (logging in…)", p->host];
		NSMenuItem*             it = add(menu, t, @selector(noop:), self);
		it.image = symbol(@"person.crop.circle", nil, nil);
		NSMenu* sub = [[NSMenu alloc] initWithTitle:t];
		sub.autoenablesItems = NO;
		if (p->streaming)
			add(sub, [NSString stringWithFormat:@"%d × %d, %s", p->w, p->h, p->codec], NULL, nil);
		add(sub, [NSString stringWithFormat:@"Connected for %@", duration(p->seconds)], NULL, nil);
		[sub addItem:NSMenuItem.separatorItem];
		NSMenuItem* d = add(sub, @"Disconnect", @selector(disconnect:), self);
		d.tag = p->id;
		it.submenu = sub;
	}
	if (np > 1)
		add(menu, @"Disconnect All", @selector(disconnect:), self).tag = -1;

	/* Server control. */
	[menu addItem:NSMenuItem.separatorItem];
	if (g_srv_running)
		add(menu, @"Stop Server", @selector(toggleServer:), self);
	else
	{
		/* Restart only once the previous connections have closed. */
		NSMenuItem* it = add(menu, @"Start Server", np == 0 ? @selector(toggleServer:) : NULL, self);
		if (np)
			it.toolTip = @"Waiting for the last connection to close";
	}

	/* Permissions: what macOS must allow for this process. */
	[menu addItem:NSMenuItem.separatorItem];
	const BOOL screen = CGPreflightScreenCaptureAccess();
	const BOOL access = AXIsProcessTrusted();
	NSMenuItem* sr = add(menu, screen ? @"Screen Recording: allowed" : @"Screen Recording: not allowed — Open Settings…",
	                     screen ? NULL : @selector(grantScreen:), self);
	sr.image = symbol(screen ? @"checkmark.circle" : @"exclamationmark.triangle", nil, nil);
	NSMenuItem* ax = add(menu, access ? @"Accessibility: allowed" : @"Accessibility: not allowed — Open Settings…",
	                     access ? NULL : @selector(grantAccessibility:), self);
	ax.image = symbol(access ? @"checkmark.circle" : @"exclamationmark.triangle", nil, nil);

	/* Files, login item. */
	[menu addItem:NSMenuItem.separatorItem];
	NSString* lp = log_path();
	NSMenuItem* lg = add(menu, @"Open Log", lp ? @selector(openLog:) : NULL, self);
	lg.representedObject = lp;
	if (!lp)
		lg.toolTip = @"Logging to the terminal (not a file)";
	add(menu, @"Open Config Folder", @selector(openConfig:), self);
	if (macrdp_menubar_in_bundle())
	{
		if (@available(macOS 13.0, *))
		{
			NSMenuItem* li = add(menu, @"Start at Login", @selector(toggleLogin:), self);
			li.state = SMAppService.mainAppService.status == SMAppServiceStatusEnabled
			               ? NSControlStateValueOn
			               : NSControlStateValueOff;
		}
	}

	[menu addItem:NSMenuItem.separatorItem];
	NSMenuItem* q = add(menu, @"Quit macrdp", @selector(quit:), self);
	q.keyEquivalent = @"q";
	if (np)
		q.toolTip = @"Disconnects the connected client";
}

- (void)noop:(id)sender
{
	(void)sender;
}

- (void)copyAddress:(NSMenuItem*)sender
{
	[NSPasteboard.generalPasteboard clearContents];
	[NSPasteboard.generalPasteboard setString:sender.representedObject forType:NSPasteboardTypeString];
}

- (void)disconnect:(NSMenuItem*)sender
{
	macrdp_peers_disconnect((int)sender.tag);
}

- (void)grantScreen:(id)sender
{
	(void)sender;
	CGRequestScreenCaptureAccess(); /* adds us to the list (prompts the first time) */
	[NSWorkspace.sharedWorkspace
	    openURL:[NSURL URLWithString:@"x-apple.systempreferences:com.apple.preference.security?Privacy_ScreenCapture"]];
}

- (void)grantAccessibility:(id)sender
{
	(void)sender;
	NSDictionary* opts = @{ (__bridge NSString*)kAXTrustedCheckOptionPrompt : @YES };
	AXIsProcessTrustedWithOptions((__bridge CFDictionaryRef)opts);
	[NSWorkspace.sharedWorkspace
	    openURL:[NSURL URLWithString:@"x-apple.systempreferences:com.apple.preference.security?Privacy_Accessibility"]];
}

- (void)openLog:(NSMenuItem*)sender
{
	[NSWorkspace.sharedWorkspace openURL:[NSURL fileURLWithPath:sender.representedObject]];
}

- (void)openConfig:(id)sender
{
	(void)sender;
	NSString* dir = g_cfg.config_dir ? @(g_cfg.config_dir) : nil;
	if (!dir)
		return;
	[NSFileManager.defaultManager createDirectoryAtPath:dir
	                        withIntermediateDirectories:YES
	                                         attributes:nil
	                                              error:nil];
	[NSWorkspace.sharedWorkspace openURL:[NSURL fileURLWithPath:dir]];
}

- (void)toggleLogin:(id)sender
{
	(void)sender;
	if (@available(macOS 13.0, *))
	{
		SMAppService* s = SMAppService.mainAppService;
		NSError*      err = nil;
		const BOOL    on = s.status == SMAppServiceStatusEnabled;
		const BOOL    ok = on ? [s unregisterAndReturnError:&err] : [s registerAndReturnError:&err];
		if (ok)
			wlog_info("menubar: start at login %s", on ? "disabled" : "enabled");
		else
		{
			wlog_warn("menubar: start at login: %s", err.localizedDescription.UTF8String);
			NSAlert* a = [NSAlert new];
			a.messageText = @"Could not change Start at Login";
			a.informativeText = err.localizedDescription ?: @"";
			[NSApp activateIgnoringOtherApps:YES];
			[a runModal];
		}
		if (s.status == SMAppServiceStatusRequiresApproval)
			[SMAppService openSystemSettingsLoginItems];
	}
}

@end

int macrdp_menubar_run(const macrdp_server_config* cfg, const volatile sig_atomic_t* quit)
{
	@autoreleasepool
	{
		g_cfg = *cfg;
		g_cfg.stop = &g_srv_stop;
		g_quit = quit;

		[NSApplication sharedApplication];
		[NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory]; /* no Dock icon */
		MacrdpMenu* m = [MacrdpMenu new];
		[m setup];
		[m startServer];
		wlog_info("menubar: status item ready");
		[NSApp run];

		if (g_srv_running)
			wlog_warn("menubar: server thread still running at quit");
		(void)m;
		return g_srv_rc == 0 ? 0 : 1;
	}
}
