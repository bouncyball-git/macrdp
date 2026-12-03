# macrdp — Implementation Plan

> A port of [wayrdp](https://github.com/bouncyball-git/wayrdp) (Wayland-native RDP server, pure C on
> libfreerdp) to **macOS**. Same product, same RDP core, new platform layer.
> Work phase by phase; each phase has a *Done when* to verify before moving on.
> When a FreeRDP detail matters, read the real headers in `deps/install/include`
> — never guess a signature.

---

## 1. Mission

A **single-session RDP server for macOS** that shares the **live console
session** of the user it runs as. It captures the screen with
**ScreenCaptureKit**, encodes **AVC420 / H.264** (VideoToolbox) or **RemoteFX
Progressive / ClearCodec**, streams over **RDPGFX**, and injects input with
**CGEvent**. Admin-only; no headless or virtual display.

## 2. Scope & non-goals

**In scope (v1):** live capture of one display (picked by UUID or the main
display); RDPGFX with per-client codec negotiation; keyboard, unicode and
absolute pointer input; Retina-correct pointer mapping; PAM auth (TLS) + NLA
(NTLM SAM); the single-owner session model; clipboard (text + images); audio
output; launchd packaging.

**Non-goals (v1):** the login window / lock screen (needs a root daemon — §8);
multiple displays streamed at once (wayrdp's whole-desktop grab); virtual
displays; RemoteApp; drive redirection.

## 3. Locked decisions

1. **Reuse wayrdp's RDP core unchanged where possible.** listener/peer/gfx/
   session/encoders/config/log/notice/auth state machine and the CLIPRDR/RDPSND
   protocol halves are platform-neutral C on FreeRDP + WinPR. Diff against
   wayrdp should stay small and mechanical in those files.
2. **Platform code lives behind the existing subsystem headers** (`capture.h`,
   `input.h`, `display.h`, `clip.h`'s backend, `audio.h`'s backend). Objective-C
   (`.m`) only in those backends; everything else stays C11.
3. **FreeRDP is built from source** (`scripts/build-freerdp.sh`, pinned 3.34.1)
   into `deps/install`, server stack only, no FreeRDP-side FFmpeg. No Homebrew
   freerdp.
4. **Homebrew provides only generic deps:** cmake, ninja, pkgconf, openssl,
   ffmpeg (libavcodec/libswscale for H.264, AAC and clipboard PNG).
5. **Identifiers are renamed `wayrdp_` → `macrdp_`**; the code is otherwise kept
   recognisable so fixes can be cherry-picked between the two trees.
6. **License Apache-2.0.**

## 4. Platform mapping

| wayrdp (Linux) | macrdp (macOS) | File |
|---|---|---|
| xdg-desktop-portal + PipeWire | ScreenCaptureKit `SCStream` (BGRA, dirty rects from `SCStreamFrameInfoDirtyRects`) | `src/capture/sck.m` |
| Portal restore tokens | not needed — TCC "Screen Recording" grant is per binary | — |
| SPA cursor metadata | `showsCursor = NO` + `NSCursor.currentSystemCursor` polled (shape, hotspot) | `src/capture/sck.m` |
| uinput keyboard + abs pointer | `CGEventPost(kCGHIDEventTap)`; set-1 scancode → `kVK_*` table; click-state for double clicks; explicit modifier flags | `src/input/cgevent.c` |
| LED-based lock sync | `IOHIDSetModifierLockState` (Caps Lock) | `src/input/cgevent.c` |
| kscreen-doctor + `/sys/class/drm` | `CGGetActiveDisplayList`, `CGDisplayBounds`, `CGDisplayCreateUUIDFromDisplayID`, `NSScreen.localizedName` | `src/display.m` |
| DRM "any connector connected" probe | active display count + `CGDisplayIsAsleep`; wake with `IOPMAssertionDeclareUserActivity` | `src/server.c` |
| Wayland ext-data-control | `NSPasteboard` (poll `changeCount`; eager fetch from client) | `src/clipboard/pboard.m` |
| PipeWire sink monitor | ScreenCaptureKit audio (`capturesAudio`, 48 kHz float → S16) | `src/audio/sckaudio.m` |
| NVENC → VAAPI → x264 | `h264_videotoolbox` → `libx264` | `src/encode/h264.c` |
| `loginctl lock-session` / `terminate-user` | `pmset displaysleepnow` / loginwindow `aevtrlgo` | `src/auth.c` |
| systemd user unit, udev, `input` group | launchd LaunchAgent, code-signed binary/app bundle, TCC onboarding | `packaging/` |

### Coordinate model (Retina)

`macrdp_capture_info`: `width/height` = captured **pixels**;
`origin_x/y`, `log_w/log_h` = the display's `CGDisplayBounds` in global
**points** (origin may be negative on secondary displays). Pointer mapping:
`pt = origin + rdp * log / surface` in floating point, posted with
`CGEventCreateMouseEvent` — the same model as wayrdp's HiDPI path, minus the
uinput ABS-range desktop clamp.

### Modifier policy

Default is `auto`, chosen per connection from the client's OS type (General
capability set): Apple clients (Windows App on Mac sends Cmd as Win) get the
positional layout Ctrl→Control, Alt→Option, Win→Command; every other client gets
Ctrl⇄Command swapped so a PC user's Ctrl+C/V/Z just works. `--modifiers default`
or `ctrl-cmd` forces one layout for all clients.

Keyboard details (all covered by `--input-test` and the loopback probe):
- AltGr arrives from Windows as left Ctrl + right Alt; the Ctrl is held back
  ~50 ms and dropped if Right Alt follows, so AltGr is Option alone.
- The client's Num Lock (from Synchronize, then the Num Lock key) decides digits
  vs navigation on the keypad; Caps Lock is set on the Mac via IOHID.
- A Synchronize (client regained focus) releases every held key first, so a
  modifier released while the client was unfocused can't stay stuck.
- Media keys (volume, mute, play/pause, next/previous) are posted as
  NSSystemDefined events, like the Mac keyboard driver; Menu → ContextualMenu,
  Print Screen/SysRq → F13, Ctrl+Break → F15; Pause, power and browser keys are
  dropped.
- FreeRDP drops a Synchronize received before the connection is ACTIVE, but
  Windows clients send theirs during finalization;
  `patches/freerdp/0001-accept-sync-event-during-finalization.patch` fixes that.
- Some Windows clients send extended keys with the E0 prefix in the keyCode
  high byte (0x0148 = Up) instead of keyboardFlags; FreeRDP dropped it, turning
  arrows/Home/End/PgUp/PgDn/Insert/Delete into keypad keys.
  `patches/freerdp/0002-keyboard-event-prefix-in-keycode-high-byte.patch`.
- Client autorepeat is posted as plain keyDowns: AppKit ignores injected events
  flagged autorepeat (a held letter, Backspace or arrow acts once). Modifiers
  don't repeat. Each scancode's release undoes what its press posted; stray
  releases are dropped.
- Insert → Help (its Mac position); Shift+Insert → Cmd+V, Ctrl+Insert → Cmd+C,
  Shift+Delete → Cmd+X (Windows clipboard keys).

## 5. Permissions (TCC)

- **Screen Recording** — ScreenCaptureKit. Without it `SCShareableContent`
  fails; we log a clear hint and the client gets the "no display" notice.
- **Accessibility** — `CGEventPost`. Checked with `AXIsProcessTrusted()` at
  input open; prompts once via `AXIsProcessTrustedWithOptions`.
- Grants attach to the code signature's designated requirement. An ad-hoc
  signature's requirement is its cdhash, so every rebuild is a "different" app:
  System Settings keeps showing the toggle ON while the new build is refused.
  `scripts/signing.sh` therefore creates a self-signed "macrdp Local Signing"
  identity once (own keychain, no prompts) and every build, `-package` and
  `install.sh` sign with it — requirement `identifier "com.macrdp.server" and
  certificate leaf = H"…"`, shared by all builds. `CODESIGN_IDENTITY` overrides
  it (Developer ID for distribution). When started from a terminal, the
  terminal holds the grants instead.

## 6. Build

```bash
scripts/build-freerdp.sh          # once: FreeRDP 3.34.1 -> deps/install
./build.sh                        # debug   -> build/debug/macrdp
./build.sh release                # release -> build/release/macrdp
scripts/build-test-client.sh      # once: headless sfreerdp -> deps/client
scripts/loopback-test.sh          # end-to-end loopback test (NLA, AVC420, Progressive, audio, RDP input)
build/debug/macrdp --input-test   # self-verifying CGEvent injection test (needs Accessibility)
```

CMake finds FreeRDP through `deps/install/lib/pkgconfig` (prepended to
`PKG_CONFIG_PATH` by CMakeLists) and links it with an rpath to
`deps/install/lib`.

## 7. Phases

### Phase 0 — Toolchain ✅
FreeRDP 3.34.1 from source, server stack only (`libfreerdp3`,
`libfreerdp-server3`, `libwinpr3`, `libwinpr-tools3`), installed to
`deps/install` with `@rpath` install names.
*Done when:* `pkg-config --modversion freerdp-server3 winpr-tools3` reports
3.34.1 and the server channel symbols (`rdpgfx_server_context_new`, …) exist.

### Phase 1 — Port the core, build on macOS ✅
Copy wayrdp's portable sources, rename to `macrdp_*`, drop Linux-only units
(portal, pipewire, tokenstore, uinput, wlclip, pwaudio, kscreen fuzzer), CMake
with `OBJC` enabled and Apple frameworks linked. Linux-isms fixed:
`XDG_RUNTIME_DIR` lock path → `$TMPDIR`, `nproc` → `sysctl`.
*Done when:* `./build.sh` produces `build/debug/macrdp`, `--help` runs,
`--clearcodec-test` and `--auth-test` pass.

### Phase 2 — Display enumeration ✅
`display.m`: list active displays with UUID, name, bounds (points), pixel
size, main flag. `--list-displays` prints them.
*Done when:* the list matches System Settings → Displays.

### Phase 3 — Capture (ScreenCaptureKit) ✅ (verified: --capture-test, Retina 3840x2160, pixel-space dirty rects)
`sck.m` implements `capture.h`: SCStream at native pixel size, BGRA, 60 fps
cap, queue depth 3, `showsCursor=NO`. Frame callback copies the IOSurface into
the ping-pong buffer (same contract as pipewire.c: zero-copy grab, accumulated
damage, `request_full`, `redeliver`, pause = `stopCapture`, resume =
`startCapture`). Idle frames (`SCFrameStatusIdle`) produce no work. Cursor
shape via `NSCursor.currentSystemCursor`, hashed for change detection.
*Done when:* `--capture-test` writes correct PPMs at Retina resolution and a
static screen yields no new frames.

### Phase 4 — Input (CGEvent) — ✅ verified (`--input-test`, RDP input probe)
`--input-test` drives the backend directly and checks what the window server
receives through an event tap that swallows the events (nothing is typed):
key codes, modifier `flagsChanged`, Ctrl⇄Cmd, unicode/surrogates, Retina
pointer mapping, click counts, drags, wheel, release-on-close. The loopback
test's `input` case does the same over RDP (`tests/rdp_input_probe.c`): a
scripted FreeRDP client sends scancodes, unicode, moves, clicks without a
prior move, wheel/hwheel and X buttons into a downscaled 1024x576 view.
`cgevent.c` implements `input.h`: scancode table, unicode via
`CGEventKeyboardSetUnicodeString` (surrogate pairs joined), buttons with
click-state, drag events while a button is held, wheel in line units,
Caps Lock via IOHID.
*Done when:* `--input-test` moves the pointer across a Retina display
corner-to-corner and types text; double-click selects a word.

### Phase 5 — Streaming end to end — verified headless (`scripts/loopback-test.sh`), needs a real client test
Loopback: `scripts/build-test-client.sh` builds FreeRDP's headless `sfreerdp`
into `deps/client`; the test logs in with NLA (throwaway SAM in a temp
`XDG_CONFIG_HOME`) and checks AVC420 via VideoToolbox, Progressive, and
AVC420 + RDPSND stream and get every frame acked.
H.264 backend list → `h264_videotoolbox` (realtime, no B-frames, poll the async
output so it is one-in-one-out) → `libx264`. Notice/Progressive/ClearCodec
paths unchanged.
*Done when:* `sdl-freerdp3 /v:mac /gfx:avc420` and mstsc show the live
desktop with working keyboard + mouse; `/gfx:progressive` works too.

### Phase 6 — Clipboard + audio — implemented, needs a client test
`pboard.m` behind a small backend API (`macrdp_pboard_*`): poll `changeCount`
in the peer pump (throttled), advertise text/PNG; client→local fetches eagerly
on format list and writes UTF-8 + PNG/TIFF. `sckaudio.m` feeds `audio.c`
(unchanged AAC/PCM RDPSND logic) S16LE stereo.
*Done when:* copy/paste text and images both ways; system audio plays on the
client.

### Phase 7b — Menu bar app — implemented
`src/ui/menubar.m`: in menu bar mode (`macrdp.app`, `--menubar`, `menubar =`)
the server runs on a background thread and an `NSStatusItem` on the main thread
shows its state; the menu is rebuilt on open from `macrdp_server_get_state()` and
`macrdp_peers_list()`. Disconnect (per client), Stop/Start Server (the server
loop is re-runnable; the instance lock is kept), permission status (Screen
Recording / Accessibility), Open Log, Open Config Folder, Start at Login
(`SMAppService`), Quit (waits ≤5 s for peers to close). The build assembles an
ad-hoc signed `macrdp.app` (LSUIElement) next to the binary.
*Verified:* menu contents and connected-client icon with a loopback client;
SIGTERM/Quit shut down cleanly. *Still to test by hand:* Disconnect, Stop/Start,
Start at Login, first-run grants for the app.

### Phase 7 — Session hygiene & packaging — implemented (wake/keep-awake, LaunchAgent, install.sh), untested
Wake the display on connect (`IOPMAssertionDeclareUserActivity`) and hold a
`PreventUserIdleDisplaySleep` assertion while streaming; lock/logout on
release; LaunchAgent plist + `install.sh`; ad-hoc codesign step.
*Done when:* `launchctl bootstrap gui/$UID …` runs macrdp at login and the
TCC grants survive a rebuild + re-sign.

## 8. Known risks / open questions

- **Lock screen.** A per-user agent cannot capture or drive the lock screen /
  login window. `--lock-on-release` therefore makes the machine unreachable
  until someone unlocks it locally — keep it off by default and say so in
  `--help`. A root LaunchDaemon path (like Screen Sharing) is a v2 project.
- **Screen-recording reminders.** Recent macOS periodically re-confirms
  screen-recording access for third-party apps; an unattended server may be
  interrupted by that prompt. Needs verification on the target OS.
- **Cursor shape.** `NSCursor.currentSystemCursor` covers standard and most
  app cursors; if it proves unreliable, fall back to `showsCursor=YES`
  (cursor baked into the video) and send a hidden RDP pointer.
- **Multi-display.** v1 streams one display; Ctrl+Alt+<n> could later switch
  the captured `SCDisplay` instead of cropping a desktop-wide grab.
- **VideoToolbox latency.** FFmpeg's VT encoder is asynchronous; we poll for the
  packet briefly after each frame. If that proves fragile, drive
  `VTCompressionSession` directly (also enables zero-copy from the IOSurface).
