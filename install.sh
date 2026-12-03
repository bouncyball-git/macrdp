#!/bin/sh
# Install macrdp for the current user and run it at login (LaunchAgent).
#
#   ./install.sh                         # PREFIX=~/.local/opt/macrdp, ad-hoc signed
#   CODESIGN_IDENTITY="Apple Development: …" ./install.sh   (else the local identity,
#                                                            see scripts/signing.sh)
#
# Layout: $PREFIX/bin/macrdp + $PREFIX/lib/<FreeRDP dylibs> (self-contained; the
# Homebrew ffmpeg/openssl it links stay where Homebrew put them).
#
# Permissions: macOS ties Screen Recording + Accessibility grants to the code
# signature. An ad-hoc signature ("-") changes on every build, so each reinstall
# needs the grants again; sign with a real identity (any Apple Development
# certificate) to keep them.
set -eu
cd "$(dirname "$0")"

PREFIX="${PREFIX:-$HOME/.local/opt/macrdp}"
LABEL=com.macrdp.server
AGENT="$HOME/Library/LaunchAgents/$LABEL.plist"
CONF_DIR="$HOME/.config/macrdp"
LOG="$CONF_DIR/log/macrdp.log"

./build.sh release

echo ">> Installing to $PREFIX"
mkdir -p "$PREFIX/bin" "$PREFIX/lib" "$CONF_DIR/log"
install -m 0755 build/release/macrdp "$PREFIX/bin/macrdp"
for lib in deps/install/lib/lib*.dylib; do
	# Keep symlinks as symlinks (libfreerdp3.dylib -> libfreerdp3.3.dylib -> ...).
	cp -a "$lib" "$PREFIX/lib/"
done

# Point the binary at its own lib/ instead of the build tree.
BIN="$PREFIX/bin/macrdp"
for rp in $(otool -l "$BIN" | awk '/LC_RPATH/{getline; getline; print $2}'); do
	install_name_tool -delete_rpath "$rp" "$BIN"
done
install_name_tool -add_rpath "@executable_path/../lib" "$BIN"

echo ">> Code-signing (identity: $(scripts/signing.sh identity))"
for lib in "$PREFIX"/lib/lib*.dylib; do
	[ -L "$lib" ] || scripts/signing.sh sign "$lib"
done
scripts/signing.sh sign "$BIN" --identifier "$LABEL"
case "$(scripts/signing.sh identity)" in
	-*) echo "   (ad-hoc: Screen Recording / Accessibility must be re-granted after each reinstall)" ;;
esac

if [ ! -f "$CONF_DIR/macrdp.conf" ]; then
	install -m 0600 packaging/macrdp.conf.example "$CONF_DIR/macrdp.conf"
	echo ">> Wrote default config $CONF_DIR/macrdp.conf"
fi

echo ">> Installing LaunchAgent $AGENT"
mkdir -p "$(dirname "$AGENT")"
sed -e "s#@BIN@#$BIN#" -e "s#@LOG@#$LOG#" packaging/launchd/$LABEL.plist.in >"$AGENT"
launchctl bootout "gui/$(id -u)/$LABEL" 2>/dev/null || true
launchctl bootstrap "gui/$(id -u)" "$AGENT"

cat <<EOF

macrdp is running (launchctl print gui/$(id -u)/$LABEL). Log: $LOG

First connection: macOS will ask for
  • Screen & System Audio Recording  (System Settings → Privacy & Security)
  • Accessibility                    (same pane) — for keyboard and mouse
Enable "macrdp" in both, then reconnect.

Optional: NLA (what Windows clients expect):  $BIN --set-nla-password
Uninstall: ./uninstall.sh
EOF
