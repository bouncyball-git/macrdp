cmake_minimum_required(VERSION 3.20)

# The single source of truth for the version (see --version). configure.sh sets
# the "-dev" suffix for the dev modes (debug/asan).
project(macrdp VERSION 1.0.0 LANGUAGES C OBJC)
set(MACRDP_VERSION_SUFFIX "" CACHE STRING "Version suffix; configure.sh sets -dev for dev builds")
set(MACRDP_VERSION "${PROJECT_VERSION}${MACRDP_VERSION_SUFFIX}")

if(NOT APPLE)
	message(FATAL_ERROR "macrdp targets macOS only (for Linux/Wayland see wayrdp)")
endif()

# ScreenCaptureKit audio + SCStreamConfiguration.capturesAudio need macOS 13.
if(NOT CMAKE_OSX_DEPLOYMENT_TARGET)
	set(CMAKE_OSX_DEPLOYMENT_TARGET 13.0 CACHE STRING "Minimum macOS version" FORCE)
endif()

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE)
	set(CMAKE_BUILD_TYPE Debug)
endif()

set(MACRDP_SANITIZE "none" CACHE STRING "Sanitizer to enable: none or address")
option(MACRDP_DIAGNOSTICS "Compile the --capture-test/--input-test/--auth-test diagnostic modes" ON)
option(MACRDP_FUZZ "Build only the libFuzzer parser harnesses" OFF)

add_compile_options(-Wall -Wextra)

if(MACRDP_DIAGNOSTICS)
	add_compile_definitions(MACRDP_DIAGNOSTICS)
endif()

string(TOLOWER "${MACRDP_SANITIZE}" _macrdp_san)
if(_macrdp_san MATCHES "^(on|true|1|address|asan)$")
	add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer -g)
	add_link_options(-fsanitize=address,undefined)
elseif(NOT _macrdp_san MATCHES "^(off|false|0|none|)$")
	message(FATAL_ERROR "MACRDP_SANITIZE must be none or address (got '${MACRDP_SANITIZE}')")
endif()

# Fuzz build: only the dependency-free config parser + its harness.
if(MACRDP_FUZZ)
	add_executable(fuzz_config fuzz/fuzz_config.c src/config.c src/log.c)
	target_include_directories(fuzz_config PRIVATE src)
	target_compile_options(fuzz_config PRIVATE -fsanitize=fuzzer,address,undefined -g)
	target_link_options(fuzz_config PRIVATE -fsanitize=fuzzer,address,undefined)
	return()
endif()

# FreeRDP is built from source by scripts/build-freerdp.sh into deps/install
# (override with -DMACRDP_FREERDP_PREFIX=...). Its pkg-config files go first on the
# search path so a stray system/Homebrew FreeRDP can never be picked up instead.
set(MACRDP_FREERDP_PREFIX "${CMAKE_CURRENT_SOURCE_DIR}/deps/install" CACHE PATH
	"Prefix of the source-built FreeRDP (scripts/build-freerdp.sh)")
if(NOT EXISTS "${MACRDP_FREERDP_PREFIX}/lib/pkgconfig/freerdp-server3.pc")
	message(FATAL_ERROR "FreeRDP not found in ${MACRDP_FREERDP_PREFIX} — run scripts/build-freerdp.sh first")
endif()
set(ENV{PKG_CONFIG_PATH} "${MACRDP_FREERDP_PREFIX}/lib/pkgconfig:$ENV{PKG_CONFIG_PATH}")

find_package(PkgConfig REQUIRED)
pkg_check_modules(RDP REQUIRED IMPORTED_TARGET freerdp3 freerdp-server3 winpr3 winpr-tools3)
# H.264 (VideoToolbox/x264), AAC, clipboard PNG<->DIB, audio resampling.
pkg_check_modules(AV REQUIRED IMPORTED_TARGET libavcodec libavutil libswscale libswresample)

add_executable(macrdp
	src/main.c
	src/server.c
	src/peer.c
	src/gfx.c
	src/session.c
	src/notice.c
	src/log.c
	src/auth.c
	src/config.c
	src/display.m
	src/capture/sck.m
	src/input/cgevent.c
	src/input/pointer.c
	src/input/selftest.c
	src/input/evtap.c
	src/input/syskeys.m
	src/encode/encoder.c
	src/encode/progressive.c
	src/encode/h264.c
	src/encode/clearcodec.c
	src/clipboard/clip.c
	src/clipboard/pboard.m
	src/clipboard/img.c
	src/audio/audio.c
	src/audio/sysaudio.m
	src/ui/menubar.m
)

set_source_files_properties(
	src/display.m src/capture/sck.m src/clipboard/pboard.m src/audio/sysaudio.m
	src/input/syskeys.m src/ui/menubar.m
	PROPERTIES COMPILE_OPTIONS "-fobjc-arc")

find_library(PAM_LIBRARY pam REQUIRED)
set(THREADS_PREFER_PTHREAD_FLAG ON)
find_package(Threads REQUIRED)

target_include_directories(macrdp PRIVATE src)
target_link_libraries(macrdp PRIVATE
	PkgConfig::RDP PkgConfig::AV ${PAM_LIBRARY} Threads::Threads
	"-framework ScreenCaptureKit"
	"-framework CoreMedia"
	"-framework CoreVideo"
	"-framework CoreGraphics"
	"-framework ApplicationServices"
	"-framework AppKit"
	"-framework ServiceManagement"
	"-framework Carbon"
	"-framework IOKit"
	"-framework ColorSync"
	"-framework CoreFoundation"
)
target_compile_definitions(macrdp PRIVATE MACRDP_VERSION="${MACRDP_VERSION}")
# Find the source-built FreeRDP dylibs at run time (they use @rpath install names).
set_target_properties(macrdp PROPERTIES
	BUILD_RPATH "${MACRDP_FREERDP_PREFIX}/lib"
	INSTALL_RPATH "${MACRDP_FREERDP_PREFIX}/lib")

install(TARGETS macrdp RUNTIME DESTINATION bin)

# macrdp.app beside the binary: the same executable in a bundle (menu bar mode,
# Start at Login, its own TCC entries). Ad-hoc signed as a whole so macOS treats it
# as one app; the FreeRDP dylibs are still found through the absolute rpath, so
# this bundle is for this machine (a relocatable one bundles the dylibs).
configure_file(packaging/macos/Info.plist.in ${CMAKE_BINARY_DIR}/Info.plist @ONLY)
set(MACRDP_APP ${CMAKE_BINARY_DIR}/macrdp.app)
add_custom_command(TARGET macrdp POST_BUILD
	COMMAND ${CMAKE_COMMAND} -E make_directory ${MACRDP_APP}/Contents/MacOS ${MACRDP_APP}/Contents/Resources
	COMMAND ${CMAKE_COMMAND} -E copy_if_different ${CMAKE_BINARY_DIR}/Info.plist ${MACRDP_APP}/Contents/Info.plist
	# App icon (scripts/make-icon.swift draws it).
	COMMAND ${CMAKE_COMMAND} -E copy_if_different ${CMAKE_SOURCE_DIR}/packaging/macos/macrdp.icns ${MACRDP_APP}/Contents/Resources/macrdp.icns
	# Copy beside, then rename over: a running macrdp keeps its own (old) file instead
	# of having its executable rewritten under it.
	COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:macrdp> ${MACRDP_APP}/Contents/MacOS/macrdp.new
	COMMAND ${CMAKE_COMMAND} -E rename ${MACRDP_APP}/Contents/MacOS/macrdp.new ${MACRDP_APP}/Contents/MacOS/macrdp
	# Stable local identity if set up (scripts/signing.sh), so Screen Recording and
	# Accessibility grants survive rebuilds; ad-hoc otherwise.
	COMMAND ${CMAKE_SOURCE_DIR}/scripts/signing.sh sign ${MACRDP_APP} --identifier com.macrdp.server
	COMMENT "Assembling macrdp.app"
	VERBATIM)
