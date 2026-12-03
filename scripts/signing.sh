#!/bin/sh
# Code signing for macrdp builds, with a STABLE local identity.
#
#   scripts/signing.sh setup              create the local identity (once; idempotent)
#   scripts/signing.sh sign PATH [ARGS]   codesign PATH (extra ARGS go to codesign)
#   scripts/signing.sh identity           print what `sign` would use
#
# Why: macOS ties Screen Recording and Accessibility grants to the app's designated
# requirement. An ad-hoc signature's requirement is its cdhash, which changes on
# every build — System Settings keeps showing the toggle ON while the rebuilt app
# is refused. Signed with one certificate, the requirement is
#   identifier "com.macrdp.server" and certificate leaf = H"<cert hash>"
# which every build shares, so the grants survive rebuilds.
#
# The identity is a self-signed code-signing certificate ("macrdp Local Signing") in
# its own keychain, ~/Library/Keychains/macrdp-signing.keychain-db, whose random
# password is kept in ~/.config/macrdp/signing-keychain.pass (0600). The login
# keychain and the keychain search list are not touched; no password prompts.
# Remove: security delete-keychain ~/Library/Keychains/macrdp-signing.keychain-db
#
# Which identity `sign` uses: $CODESIGN_IDENTITY if set (e.g. a Developer ID in the
# login keychain), else the local identity if set up, else ad-hoc ("-").
set -eu

NAME="macrdp Local Signing"
KC="$HOME/Library/Keychains/macrdp-signing.keychain-db"
CONF="${XDG_CONFIG_HOME:-$HOME/.config}/macrdp"
PASSFILE="$CONF/signing-keychain.pass"

local_hash() {
	[ -f "$KC" ] && [ -f "$PASSFILE" ] || return 1
	security unlock-keychain -p "$(cat "$PASSFILE")" "$KC" 2>/dev/null || return 1
	security find-certificate -c "$NAME" -Z "$KC" 2>/dev/null | awk '/SHA-1/ { print $3; exit }'
}

setup() {
	if h=$(local_hash) && [ -n "$h" ]; then
		echo "signing: local identity '$NAME' present ($h)"
		return 0
	fi
	echo "signing: creating local code-signing identity '$NAME' in $KC"
	mkdir -p "$CONF"
	tmp=$(mktemp -d)
	trap 'rm -rf "$tmp"' EXIT
	(umask 077 && openssl rand -hex 24 >"$PASSFILE")
	pw=$(cat "$PASSFILE")
	p12=$(openssl rand -hex 12)
	openssl req -x509 -newkey rsa:3072 -nodes -days 7300 -subj "/CN=$NAME" \
		-addext "keyUsage=critical,digitalSignature" \
		-addext "extendedKeyUsage=critical,codeSigning" \
		-addext "basicConstraints=critical,CA:false" \
		-keyout "$tmp/key.pem" -out "$tmp/cert.pem" 2>/dev/null
	openssl pkcs12 -export -legacy -inkey "$tmp/key.pem" -in "$tmp/cert.pem" \
		-out "$tmp/id.p12" -passout "pass:$p12"
	[ -f "$KC" ] && security delete-keychain "$KC" 2>/dev/null || true
	security create-keychain -p "$pw" "$KC"
	security set-keychain-settings "$KC" # no auto-lock timeout
	security unlock-keychain -p "$pw" "$KC"
	security import "$tmp/id.p12" -k "$KC" -P "$p12" -T /usr/bin/codesign >/dev/null
	# Let codesign use the key without a confirmation dialog.
	security set-key-partition-list -S apple-tool:,apple:,codesign: -s -k "$pw" "$KC" >/dev/null
	echo "signing: identity $(local_hash) ready — back up $KC and $PASSFILE to keep signing"
	echo "         updates with the same identity (permissions then survive updates too)"
}

identity() {
	if [ -n "${CODESIGN_IDENTITY:-}" ]; then
		echo "$CODESIGN_IDENTITY"
	elif h=$(local_hash) && [ -n "$h" ]; then
		echo "$h ($NAME)"
	else
		echo "- (ad-hoc)"
	fi
}

sign() {
	path=$1
	shift
	if [ -n "${CODESIGN_IDENTITY:-}" ]; then
		codesign --force --sign "$CODESIGN_IDENTITY" "$@" "$path"
	elif h=$(local_hash) && [ -n "$h" ]; then
		codesign --force --sign "$h" --keychain "$KC" "$@" "$path"
	else
		codesign --force --sign - "$@" "$path"
	fi
}

case "${1:-}" in
	setup) setup ;;
	identity) identity ;;
	sign)
		shift
		[ $# -ge 1 ] || { echo "usage: $0 sign PATH [codesign args]" >&2; exit 2; }
		sign "$@"
		;;
	*) sed -n '2,6p' "$0" >&2; exit 2 ;;
esac
