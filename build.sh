#!/bin/sh
# Configure and build macrdp in one or more modes; each mode builds in build/<mode>/.
#
#   ./build.sh [debug] [release] [asan] [fuzz] [-package] [--clean]
#
#   debug    (default) -O0 -g, diagnostics on   -> build/debug/macrdp
#   release  optimized, no diagnostic modes    -> build/release/macrdp
#   asan     AddressSanitizer + UBSan          -> build/asan/macrdp
#   fuzz     libFuzzer config-parser harness   -> build/fuzz/fuzz_config
#   -package release build, then a self-contained, signed macrdp.app and
#            dist/macrdp-<version>-<arch>.dmg/.zip (scripts/package.py);
#            CODESIGN_IDENTITY="Developer ID Application: …" signs for real
#
# FreeRDP must be built first: scripts/build-freerdp.sh
set -eu
cd "$(dirname "$0")"

MODES=""
CLEAN=0
PACKAGE=0
for a in "$@"; do
	case "$a" in
		debug | release | asan | fuzz) MODES="$MODES $a" ;;
		-package | --package | package) PACKAGE=1 ;;
		--clean) CLEAN=1 ;;
		-h | --help) awk 'NR > 1 && /^#/ { print; next } NR > 1 { exit }' "$0"; exit 0 ;;
		*) echo "build.sh: unknown argument '$a'" >&2; exit 1 ;;
	esac
done
# Packaging needs the release build.
if [ "$PACKAGE" = 1 ]; then
	case " $MODES " in *" release "*) ;; *) MODES="$MODES release" ;; esac
fi
[ -n "$MODES" ] || MODES=debug

# A stable signing identity, so macOS permissions survive rebuilds (once; see
# scripts/signing.sh). MACRDP_ADHOC=1 skips it.
[ "${MACRDP_ADHOC:-0}" = 1 ] || scripts/signing.sh setup

[ -f deps/install/lib/pkgconfig/freerdp-server3.pc ] || {
	echo ">> FreeRDP not built yet — running scripts/build-freerdp.sh"
	scripts/build-freerdp.sh
}

jobs=$(sysctl -n hw.ncpu)
for m in $MODES; do
	dir="build/$m"
	[ "$CLEAN" = 1 ] && rm -rf "$dir"
	case "$m" in
		debug) flags="-DCMAKE_BUILD_TYPE=Debug -DMACRDP_VERSION_SUFFIX=-dev" ;;
		release) flags="-DCMAKE_BUILD_TYPE=Release -DMACRDP_DIAGNOSTICS=OFF" ;;
		asan) flags="-DCMAKE_BUILD_TYPE=Debug -DMACRDP_SANITIZE=address -DMACRDP_VERSION_SUFFIX=-dev" ;;
		fuzz)
			# Apple clang has no libFuzzer runtime; use Homebrew's LLVM.
			llvm=$(brew --prefix llvm 2>/dev/null || true)
			[ -x "$llvm/bin/clang" ] || { echo "build.sh: fuzz needs 'brew install llvm'" >&2; exit 1; }
			flags="-DMACRDP_FUZZ=ON -DCMAKE_C_COMPILER=$llvm/bin/clang"
			;;
	esac
	# shellcheck disable=SC2086
	cmake -S . -B "$dir" -G Ninja $flags
	cmake --build "$dir" -j"$jobs"
	echo "Built $dir [$m]"
done

if [ "$PACKAGE" = 1 ]; then
	[ "$CLEAN" = 1 ] && rm -rf dist
	python3 scripts/package.py build/release dist
fi
