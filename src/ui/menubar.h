#ifndef MACRDP_MENUBAR_H
#define MACRDP_MENUBAR_H

#include <signal.h>
#include <stdbool.h>

#include "../server.h"

/* Menu bar mode: the RDP server runs on a background thread and a status item in
 * the menu bar shows its state (listening port, addresses to connect to, the
 * connected client) and controls it (disconnect, stop/start, permissions, log,
 * start at login, quit). Runs the AppKit event loop on the calling (main) thread
 * until Quit — or until *quit becomes nonzero (SIGINT/SIGTERM). Returns the
 * process exit status. */
int macrdp_menubar_run(const macrdp_server_config* cfg, const volatile sig_atomic_t* quit);

/* Running from an app bundle (…/macrdp.app/Contents/MacOS/macrdp)? */
bool macrdp_menubar_in_bundle(void);

#endif /* MACRDP_MENUBAR_H */
