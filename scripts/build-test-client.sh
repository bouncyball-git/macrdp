#!/usr/bin/env bash
# Build FreeRDP's headless sample client (sfreerdp) for loopback-testing macrdp.
#
#   scripts/build-test-client.sh        -> deps/client/bin/sfreerdp
#
# A separate, client-only FreeRDP build from the same source tree as
# scripts/build-freerdp.sh, installed to its own prefix so it can never leak into
# the server build. FreeRDP's FFmpeg support is ON here (unlike the server build)
# so the client can decode AVC420 and the H.264 path is really exercised.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
FREERDP_VERSION="${FREERDP_VERSION:-3.34.1}"
SRC="$ROOT/deps/src/FreeRDP-$FREERDP_VERSION"
BUILD="$ROOT/deps/build/freerdp-client-$FREERDP_VERSION"
PREFIX="$ROOT/deps/client"
JOBS="${JOBS:-$(sysctl -n hw.ncpu)}"

[[ -d "$SRC" ]] || { echo "error: run scripts/build-freerdp.sh first (it fetches $SRC)" >&2; exit 1; }

OPENSSL_ROOT_DIR="${OPENSSL_ROOT_DIR:-}"
if [[ -z "$OPENSSL_ROOT_DIR" ]]; then
	for f in openssl@3 openssl@4; do
		if p="$(brew --prefix "$f" 2>/dev/null)" && [[ -d "$p/include/openssl" ]]; then
			OPENSSL_ROOT_DIR="$p"
			break
		fi
	done
fi

[[ "${CLEAN:-0}" == 1 ]] && rm -rf "$BUILD"

cmake -S "$SRC" -B "$BUILD" -G Ninja \
	-DCMAKE_BUILD_TYPE=RelWithDebInfo \
	-DCMAKE_INSTALL_PREFIX="$PREFIX" \
	-DCMAKE_INSTALL_NAME_DIR=@rpath \
	-DCMAKE_INSTALL_RPATH=@loader_path/../lib \
	-DOPENSSL_ROOT_DIR="$OPENSSL_ROOT_DIR" \
	-DBUILD_SHARED_LIBS=ON \
	-DBUILD_TESTING=OFF \
	-DWITH_VERBOSE_WINPR_ASSERT=OFF \
	-DWITH_SERVER=OFF \
	-DWITH_CLIENT=ON \
	-DWITH_CLIENT_COMMON=ON \
	-DWITH_CLIENT_CHANNELS=ON \
	-DWITH_SAMPLE=ON \
	-DWITH_CLIENT_SDL=OFF \
	-DWITH_CLIENT_MAC=OFF \
	-DWITH_X11=OFF \
	-DWITH_WAYLAND=OFF \
	-DWITH_FFMPEG=ON \
	-DWITH_SWSCALE=ON \
	-DWITH_DSP_FFMPEG=OFF \
	-DWITH_VIDEO_FFMPEG=OFF \
	-DWITH_CAIRO=OFF \
	-DWITH_FUSE=OFF \
	-DWITH_PCSC=OFF \
	-DWITH_SMARTCARD_EMULATE=OFF \
	-DWITH_KRB5=OFF \
	-DWITH_CUPS=OFF \
	-DWITH_PULSE=OFF \
	-DWITH_OSS=OFF \
	-DWITH_ALSA=OFF \
	-DWITH_MACAUDIO=OFF \
	-DWITH_OPUS=OFF \
	-DWITH_FAAD2=OFF \
	-DWITH_FAAC=OFF \
	-DWITH_SOXR=OFF \
	-DWITH_LAME=OFF \
	-DWITH_JPEG=OFF \
	-DWITH_URIPARSER=OFF \
	-DWITH_WEBVIEW=OFF \
	-DWITH_AAD=OFF \
	-DWITH_FIDO=OFF \
	-DWITH_JSON_DISABLED=ON \
	-DWITH_MANPAGES=OFF \
	-DWITH_DOCUMENTATION=OFF \
	-DCHANNEL_URBDRC=OFF \
	"$@"

cmake --build "$BUILD" -j "$JOBS"
cmake --install "$BUILD"
echo "==> $PREFIX/bin/sfreerdp"
