#!/bin/sh
# Remove the macrdp LaunchAgent and installed files. Keeps ~/.config/macrdp
# (certificate, config, NLA SAM) unless --purge is given.
set -eu

PREFIX="${PREFIX:-$HOME/.local/opt/macrdp}"
LABEL=com.macrdp.server
AGENT="$HOME/Library/LaunchAgents/$LABEL.plist"

launchctl bootout "gui/$(id -u)/$LABEL" 2>/dev/null || true
rm -f "$AGENT"
rm -rf "$PREFIX"
echo "Removed $AGENT and $PREFIX"

if [ "${1:-}" = "--purge" ]; then
	rm -rf "$HOME/.config/macrdp"
	echo "Removed $HOME/.config/macrdp"
fi
echo "Revoke the Screen Recording / Accessibility entries in System Settings if desired."
