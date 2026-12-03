# macrdp

A **single-session RDP server for macOS**, in C on **libfreerdp**.

macrdp shares the **live desktop** of the user it runs as: it captures the screen
with **ScreenCaptureKit**, encodes **AVC420 / H.264** (VideoToolbox) or **RemoteFX
Progressive / ClearCodec**, streams over **RDPGFX**, and injects keyboard and
mouse with **CGEvent**. Any RDP client works — Windows App / mstsc, FreeRDP, the
mobile clients.

It is a port of [wayrdp](https://github.com/bouncyball-git/wayrdp) (the same server for
Wayland): the RDP core is shared, the platform layer is native macOS.

> Status: **v0.9.** Streaming (RemoteFX Progressive, H.264), keyboard and mouse,
> resizing and clipboard verified with a Windows client; audio, NLA and H.264
> verified with FreeRDP over loopback. Menu bar app; `./build.sh -package` makes a
> self-contained app (Apple Silicon; needs a Developer ID to pass Gatekeeper).

## Features

- **Live capture** of one display at native Retina resolution, sRGB, up to 60 fps;
  idle frames cost nothing, changed regions come from ScreenCaptureKit.
- **Codecs** negotiated per client: H.264 via VideoToolbox (x264 fallback),
  RemoteFX Progressive for clients that disable AVC, lossless ClearCodec opt-in.
- **Input**: full keyboard (scancode → Mac key codes, Caps Lock sync, any Unicode
  character), mouse with double-click and drag, wheel; Retina-correct pointer
  mapping; Ctrl⇄Cmd swapped automatically for PC clients (`--modifiers` overrides);
  AltGr, Num Lock/Caps Lock state, media keys and Menu handled.
- **Cursor** shape forwarded as an RDP pointer (drawn locally by the client).
- **Clipboard** (text + images, both directions) and **audio** output.
- **Auth**: TLS + PAM (your macOS password) or NLA; single owner with a
  reconnect window; display woken on connect and kept awake while connected.
- **Menu bar app** (`macrdp.app`): status icon showing the port, the addresses
  to connect to and the connected client; disconnect, stop/start the server,
  permission status with shortcuts to System Settings, log, config folder,
  Start at Login, Quit.

## Build

Needs Xcode command line tools and Homebrew `cmake ninja pkgconf openssl@3 ffmpeg`.
FreeRDP is **built from source** (not Homebrew's) into `deps/`:

```bash
scripts/build-freerdp.sh      # once: FreeRDP 3.34.1 server stack -> deps/install
./build.sh                    # debug   -> build/debug/macrdp
./build.sh release            # release -> build/release/macrdp
                              # (each build also assembles macrdp.app beside it)
./build.sh -package           # release + self-contained dist/macrdp.app,
                              # dist/macrdp-<version>-<arch>.dmg and .zip
```

`-package` copies every non-system library the app uses (FreeRDP, Homebrew's
FFmpeg/OpenSSL and their codecs) into `macrdp.app/Contents/Frameworks`, relinks
them, ships their licence notices in `Contents/Resources/licenses/`, and signs
the app — with the local identity (below), or `CODESIGN_IDENTITY="Developer ID
Application: …"`.
The app requires the newest macOS any bundled library was built for (Homebrew
builds for the running macOS); its `LSMinimumSystemVersion` says which.

## Run

```bash
build/debug/macrdp --list-displays          # pick a display UUID (default: main display)
build/debug/macrdp --port 3389              # TLS + PAM: log in with your Mac account
build/debug/macrdp --modifiers default      # force Ctrl→Control even for PC clients
build/debug/macrdp --set-nla-password       # enable NLA (separate password), exit
open build/debug/macrdp.app                 # menu bar app (or: macrdp --menubar)
```

Started as `macrdp.app` (Finder, `open`, Start at Login) macrdp shows a menu
bar icon and logs to `~/.config/macrdp/log/macrdp.log`; the plain binary stays
headless unless given `--menubar`. The app needs its own Screen Recording and
Accessibility grants — the menu shows whether it has them.

Builds are signed with a stable local identity that `build.sh` creates on first
run (`scripts/signing.sh`: a self-signed certificate in its own keychain,
`~/Library/Keychains/macrdp-signing.keychain-db`). The grants therefore survive
rebuilds; with ad-hoc signing (`MACRDP_ADHOC=1`) every build would need them
again.

On first use macOS asks for **Screen & System Audio Recording** and
**Accessibility** (System Settings → Privacy & Security). When run from a
terminal the grants belong to the terminal app.

Install as a login agent (self-contained in `~/.local/opt/macrdp`):

```bash
./install.sh            # CODESIGN_IDENTITY=... to keep permission grants across reinstalls
./uninstall.sh
```

Diagnostics (debug builds): `--capture-test` (grab frames → `capture-test.ppm`),
`--input-test` (moves the pointer and types — focus a text editor first),
`--auth-test`, `--clearcodec-test`.

## Limitations

- **Lock screen / login window** can't be captured or controlled by a user agent;
  with `--lock-on-release` the next session needs a local unlock.
- One display at a time (choose with `--capture-display`).

## License

GPL-3.0-or-later — see [LICENSE](LICENSE). libfreerdp (Apache-2.0) and FFmpeg
(LGPL/GPL) are compatible with it.
