#!/usr/bin/env bash
# End-to-end loopback test: macrdp ⇄ FreeRDP's headless sample client on localhost.
#
#   scripts/loopback-test.sh [seconds-per-case]     (default 6)
#
# Isolated: a throwaway config dir (XDG_CONFIG_HOME) gets its own certificate and
# an NLA SAM with a throwaway password, so neither ~/.config/macrdp nor your login
# password is touched. Needs: build/debug/macrdp (./build.sh), deps/client/bin/
# sfreerdp (scripts/build-test-client.sh), and Screen Recording permission for the
# app running this script (the server captures the real display).
#
# Each sfreerdp case connects with a different graphics pipeline setup and passes
# when the server delivered the initial full frame and kept streaming with the
# expected codec. The "input" case drives RDP input with tests/rdp_input_probe.c
# and verifies what the server injects (needs Accessibility; nothing is typed).
set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SERVER="${SERVER:-$ROOT/build/debug/macrdp}"
CLIENT="$ROOT/deps/client/bin/sfreerdp"
SECS="${1:-6}"
PORT="${PORT:-33891}"
PW="macrdp-loopback-$$"
USER_NAME="$(id -un)"

[[ -x "$SERVER" ]] || { echo "missing $SERVER — run ./build.sh" >&2; exit 2; }
[[ -x "$CLIENT" ]] || { echo "missing $CLIENT — run scripts/build-test-client.sh" >&2; exit 2; }

T="$(mktemp -d "${TMPDIR:-/tmp}/macrdp-loopback.XXXXXX")"
export XDG_CONFIG_HOME="$T"
SAM="$T/macrdp/sam"
SLOG="$T/server.log"
echo "== work dir: $T"

srv_pid=""
cleanup() {
	[[ -n "$srv_pid" ]] && kill -INT "$srv_pid" 2>/dev/null && wait "$srv_pid" 2>/dev/null
}
trap cleanup EXIT

printf '%s\n%s\n' "$PW" "$PW" | "$SERVER" --set-nla-password --ntlm-sam "$SAM" >/dev/null ||
	{ echo "set-nla-password failed" >&2; exit 2; }

"$SERVER" --port "$PORT" --bind 127.0.0.1 --ntlm-sam "$SAM" --capture-idle-timeout 30 \
	>"$SLOG" 2>&1 &
srv_pid=$!
# Wait for the listener via the log (a TCP probe would show up as a failed peer).
for _ in $(seq 1 100); do
	grep -q 'listening on' "$SLOG" && break
	kill -0 "$srv_pid" 2>/dev/null || break
	sleep 0.1
done
grep -q 'listening on' "$SLOG" || { echo "server did not start:"; cat "$SLOG"; exit 2; }

fails=0
# name | expected codec text in the server's "session: streaming" line | client args
run_case() {
	local name="$1" want="$2"
	shift 2
	local clog="$T/client-$name.log"
	local mark
	mark=$(wc -l <"$SLOG")

	"$CLIENT" /v:127.0.0.1:"$PORT" /u:"$USER_NAME" /p:"$PW" /cert:ignore "$@" >"$clog" 2>&1 &
	local cpid=$!
	sleep "$SECS"
	kill -INT "$cpid" 2>/dev/null
	sleep 1
	kill -KILL "$cpid" 2>/dev/null
	wait "$cpid" 2>/dev/null
	sleep 1 # let the server log the disconnect

	local out
	out=$(tail -n +"$((mark + 1))" "$SLOG")
	local stream frames initial
	stream=$(grep -m1 'session: streaming' <<<"$out")
	initial=$(grep -m1 'initial full frame delivered' <<<"$out")
	frames=$(grep 'frames sent' <<<"$out" | tail -1)

	local ok=1
	[[ -n "$initial" ]] || ok=0
	[[ "$stream" == *"$want"* ]] || ok=0
	if ((ok)); then
		echo "PASS  $name"
	else
		echo "FAIL  $name"
		fails=$((fails + 1))
	fi
	echo "      ${stream#*\] }"
	[[ -n "$initial" ]] && echo "      ${initial#*\] }"
	[[ -n "$frames" ]] && echo "      ${frames#*\] }"
	# Errors, minus the transport teardown every client kill produces.
	grep -E '\[error\]|\[ERROR\]|\[warn\]' <<<"$out" |
		grep -vE 'BIO_read retries exceeded|ERRCONNECT_CONNECT_TRANSPORT_FAILED' |
		head -5 | sed 's/^/      ! /'
	if ((!ok)); then
		echo "      --- client log (tail) ---"
		tail -8 "$clog" | sed 's/^/      /'
	fi
}

run_case avc420 "AVC420" /gfx:AVC420:on
run_case progressive "Progressive" /gfx:AVC420:off,progressive:on
run_case avc420-sound "AVC420" /gfx:AVC420:on /sound:sys:fake

# RDP input end to end: a scripted FreeRDP client sends keyboard/unicode/mouse input;
# the server's injected CGEvents are verified (and swallowed) by an event tap in the
# probe, so nothing is typed or clicked locally. Needs Accessibility for this app.
PROBE="$ROOT/build/test/rdp-input-probe"
if "$ROOT/scripts/build-input-probe.sh" >"$T/probe-build.log" 2>&1; then
	plog="$T/client-input.log"
	"$PROBE" /v:127.0.0.1:"$PORT" /u:"$USER_NAME" /p:"$PW" /cert:ignore /gfx:AVC420:on /kbd:unicode:on \
		>"$plog" 2>&1 &
	ppid_=$!
	( sleep 60; kill -KILL "$ppid_" 2>/dev/null ) &
	watchdog=$!
	wait "$ppid_"
	prc=$?
	kill "$watchdog" 2>/dev/null
	wait "$watchdog" 2>/dev/null
	if ((prc == 0)); then
		echo "PASS  input"
	else
		echo "FAIL  input (exit $prc)"
		fails=$((fails + 1))
	fi
	grep -E '^(PASS|FAIL|probe:)' "$plog" | sed 's/^/      /'
	((prc == 0)) || grep -vE '^(PASS|FAIL|probe:)|\[WARN\]' "$plog" | tail -5 | sed 's/^/      /'
	sleep 1
else
	echo "FAIL  input (probe build failed: $T/probe-build.log)"
	fails=$((fails + 1))
fi

echo "== server log: $SLOG"
grep -E 'h264:|audio:|clipboard:|input:' "$SLOG" | sed 's/^/   /' | sort -u | head -12
if ((fails)); then
	echo "== $fails case(s) FAILED"
	trap - EXIT
	cleanup
	exit 1
fi
echo "== all cases passed"
