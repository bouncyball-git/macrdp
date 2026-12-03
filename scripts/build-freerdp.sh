#!/usr/bin/env bash
# Build FreeRDP (server stack only) from source into a local prefix.
#
#   scripts/build-freerdp.sh            # clone/build/install FREERDP_VERSION
#   FREERDP_VERSION=3.34.1 scripts/build-freerdp.sh
#   CLEAN=1 scripts/build-freerdp.sh    # wipe the build dir first
#
# Result: deps/install/{include,lib,lib/pkgconfig}. Point pkg-config at it with
#   export PKG_CONFIG_PATH="$PWD/deps/install/lib/pkgconfig"
#
# Only what macrdp needs is built: libfreerdp + libfreerdp-server + server
# channels (rdpgfx, cliprdr, rdpsnd, disp, ...) + WinPR + winpr-tools (makecert).
# No clients, no shadow/proxy, and FreeRDP's own FFmpeg integration is off —
# macrdp drives libavcodec / VideoToolbox itself. patches/freerdp/*.patch are
# applied on top of the release (see each patch's header for why).
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
FREERDP_VERSION="${FREERDP_VERSION:-3.34.1}"
FREERDP_REPO="${FREERDP_REPO:-https://github.com/FreeRDP/FreeRDP.git}"
DEPS="$ROOT/deps"
SRC="$DEPS/src/FreeRDP-$FREERDP_VERSION"
BUILD="$DEPS/build/freerdp-$FREERDP_VERSION"
PREFIX="${PREFIX:-$DEPS/install}"
JOBS="${JOBS:-$(sysctl -n hw.ncpu)}"
# Keep in step with CMAKE_OSX_DEPLOYMENT_TARGET in macrdp's CMakeLists.txt.
DEPLOYMENT_TARGET="${MACOSX_DEPLOYMENT_TARGET:-13.0}"

need() { command -v "$1" >/dev/null || { echo "error: '$1' not found ($2)" >&2; exit 1; }; }
need git "Xcode command line tools"
need cmake "brew install cmake"
need ninja "brew install ninja"
need pkg-config "brew install pkgconf"

# OpenSSL: Homebrew's (macOS ships only LibreSSL, which FreeRDP 3 does not support).
if [[ -z "${OPENSSL_ROOT_DIR:-}" ]]; then
	for f in openssl@3 openssl@4; do
		if p="$(brew --prefix "$f" 2>/dev/null)" && [[ -d "$p/include/openssl" ]]; then
			OPENSSL_ROOT_DIR="$p"
			break
		fi
	done
fi
[[ -n "${OPENSSL_ROOT_DIR:-}" ]] || { echo "error: OpenSSL not found (brew install openssl@3)" >&2; exit 1; }
echo "==> FreeRDP $FREERDP_VERSION, OpenSSL at $OPENSSL_ROOT_DIR, prefix $PREFIX"

if [[ ! -d "$SRC/.git" ]]; then
	mkdir -p "$(dirname "$SRC")"
	git clone --depth 1 --branch "$FREERDP_VERSION" "$FREERDP_REPO" "$SRC"
fi

# macrdp's patches on top of the pinned release (patches/freerdp/*.patch, applied in
# order; idempotent — an already-applied patch is detected and skipped).
for p in "$ROOT"/patches/freerdp/*.patch; do
	[[ -e "$p" ]] || continue
	if git -C "$SRC" apply --reverse --check "$p" 2>/dev/null; then
		echo "==> patch already applied: $(basename "$p")"
	else
		git -C "$SRC" apply "$p"
		echo "==> applied patch: $(basename "$p")"
	fi
done

[[ "${CLEAN:-0}" == 1 ]] && rm -rf "$BUILD"

cmake -S "$SRC" -B "$BUILD" -G Ninja \
	-DCMAKE_BUILD_TYPE=RelWithDebInfo \
	-DCMAKE_OSX_DEPLOYMENT_TARGET="$DEPLOYMENT_TARGET" \
	-DWITH_VERBOSE_WINPR_ASSERT=OFF \
	-DCMAKE_INSTALL_PREFIX="$PREFIX" \
	-DCMAKE_INSTALL_NAME_DIR=@rpath \
	-DCMAKE_INSTALL_RPATH=@loader_path/../lib \
	-DOPENSSL_ROOT_DIR="$OPENSSL_ROOT_DIR" \
	-DBUILD_SHARED_LIBS=ON \
	-DBUILD_TESTING=OFF \
	-DWITH_SERVER=ON \
	-DWITH_SERVER_CHANNELS=ON \
	-DWITH_CHANNELS=ON \
	-DWITH_WINPR_TOOLS=ON \
	-DWITH_CLIENT=OFF \
	-DWITH_CLIENT_COMMON=OFF \
	-DWITH_CLIENT_CHANNELS=OFF \
	-DWITH_CLIENT_SDL=OFF \
	-DWITH_CLIENT_MAC=OFF \
	-DWITH_SHADOW=OFF \
	-DWITH_PROXY=OFF \
	-DWITH_SAMPLE=OFF \
	-DWITH_PLATFORM_SERVER=OFF \
	-DWITH_X11=OFF \
	-DWITH_WAYLAND=OFF \
	-DWITH_FFMPEG=OFF \
	-DWITH_SWSCALE=OFF \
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

echo
echo "==> Installed FreeRDP $FREERDP_VERSION to $PREFIX"
echo "    export PKG_CONFIG_PATH=\"$PREFIX/lib/pkgconfig\""
PKG_CONFIG_PATH="$PREFIX/lib/pkgconfig" pkg-config --modversion freerdp3 freerdp-server3 winpr3 winpr-tools3
