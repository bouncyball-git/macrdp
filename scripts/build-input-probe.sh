#!/usr/bin/env bash
# Build tests/rdp_input_probe.c against the client-only FreeRDP in deps/client
# (scripts/build-test-client.sh) -> build/test/rdp-input-probe.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
export PKG_CONFIG_PATH="$ROOT/deps/client/lib/pkgconfig"
[[ -f "$PKG_CONFIG_PATH/freerdp-client3.pc" ]] ||
	{ echo "error: run scripts/build-test-client.sh first" >&2; exit 1; }
mkdir -p "$ROOT/build/test"
# shellcheck disable=SC2046
cc -std=gnu11 -O1 -g -Wall -Wextra -Wno-unused-parameter -mmacosx-version-min=13.0 \
	-I"$ROOT/src/input" $(pkg-config --cflags freerdp-client3 freerdp3 winpr3) \
	"$ROOT/tests/rdp_input_probe.c" "$ROOT/src/input/evtap.c" \
	-fobjc-arc "$ROOT/src/input/syskeys.m" \
	-o "$ROOT/build/test/rdp-input-probe" \
	$(pkg-config --libs freerdp-client3 freerdp3 winpr3) \
	-Wl,-rpath,"$ROOT/deps/client/lib" -framework ApplicationServices -framework Carbon -framework AppKit \
	2> >(grep -v 'was built for newer' >&2)
echo "==> $ROOT/build/test/rdp-input-probe"
