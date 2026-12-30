#!/usr/bin/env bash
#
# Regression e2e for the connect-packet re-capture fix: a player that was redirected, then dropped and
# RECONNECTED to the origin, must be redirectable again. Before the fix the origin only captured the connect
# packet on the first fresh connect (and read it from net_message at a point the reconnect path could
# clobber), so a reconnected player hit "sv_redirect: <player> has no stored connect packet; cannot redirect".
#
# Two loopback ReHLDS instances (origin A :28015, destination B :28016). The synthetic client:
#   1. connects to A (signon #1, A's map),
#   2. is redirected A->B by the operator (signon #2, B's map),
#   3. on seeing signon #2 it fully re-handshakes to A (models a drop+reconnect) -> signon #3, A's map,
#   4. is redirected A->B again -> signon #4, B's map  <-- must succeed (the fix).
#
# Usage: tests/redirect/run-e2e-reconnect.sh   (override via the environment)

set -euo pipefail

REPO_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
HLDS_DIR="${HLDS_DIR:-/srv/work/re-experiments/hlds-test}"
HLDS_HOME="${HLDS_HOME:-/srv/work/re-experiments/steam-home}"
HLDS_GAME="${HLDS_GAME:-valve}"
BIND_IP="${BIND_IP:-127.0.0.1}"
MAXPLAYERS="${MAXPLAYERS:-8}"
A_PORT="${A_PORT:-28015}"; A_MAP="${A_MAP:-crossfire}"
B_PORT="${B_PORT:-28016}"; B_MAP="${B_MAP:-bounce}"
PLAYER_NAME="redirect-probe"
PLAY_SECONDS="${PLAY_SECONDS:-5}"
SUSTAIN_SECONDS="${SUSTAIN_SECONDS:-8}"
REDIRECT_TIMEOUT="${REDIRECT_TIMEOUT:-4}"
BOOT_TIMEOUT_SECONDS=90
STEP_TIMEOUT_SECONDS=25

RUN_DIR="$(mktemp -d "${TMPDIR:-/tmp}/rehlds-redirect-reconnect.XXXXXX")"
CLIENT_LOG="$RUN_DIR/client.log"
failures=0
fail() { echo "FAIL: $*"; failures=$((failures + 1)); }
pass() { echo "PASS: $*"; }

declare -a STARTED_PIDS=()
cleanup() {
	pkill -f "$RUN_DIR/synthetic-client" 2>/dev/null || true
	for pid in "${STARTED_PIDS[@]:-}"; do [ -n "$pid" ] && kill "$pid" 2>/dev/null || true; done
	for port in "$A_PORT" "$B_PORT"; do fuser -k "$port/udp" 2>/dev/null || true; done
	sleep 0.5
}
trap cleanup EXIT

wait_count() { # file pattern min timeout
	local file="$1" pattern="$2" min="$3" timeout="$4"
	local deadline=$((SECONDS + timeout)) count
	while [ "$SECONDS" -lt "$deadline" ]; do
		if [ -f "$file" ]; then
			count=$(grep -cE -- "$pattern" "$file" 2>/dev/null); count=${count:-0}
			[ "$count" -ge "$min" ] && return 0
		fi
		sleep 0.2
	done
	return 1
}
wait_for() { local file="$1" pat="$2" to="$3"; local d=$((SECONDS + to)); while [ "$SECONDS" -lt "$d" ]; do [ -f "$file" ] && grep -qE -- "$pat" "$file" && return 0; sleep 0.2; done; return 1; }
start_server() {
	local name="$1" port="$2" map="$3"
	local fifo="$RUN_DIR/$name.console"
	rm -f "$fifo"; mkfifo "$fifo"
	( cd "$HLDS_DIR"; exec env HOME="$HLDS_HOME" ./hlds_run -game "$HLDS_GAME" -norestart +ip "$BIND_IP" -port "$port" \
		+sv_lan 1 +sv_timeout 60 +sv_redirect_enable 1 +sv_redirect_timeout "$REDIRECT_TIMEOUT" \
		+sv_redirect_whitelist redirect_targets.txt +hostname "redirect-$name" +map "$map" \
		+maxplayers "$MAXPLAYERS" -nomaster -insecure <>"$fifo" >"$RUN_DIR/server-$name.log" 2>&1 ) &
	STARTED_PIDS+=("$!")
}
console() { echo "$1" > "$RUN_DIR/$2.console"; }

echo "=== build engine + synthetic client"
cmake --build "$REPO_DIR/build" --target engine -j "$(nproc)" >/dev/null 2>&1 || \
	{ cmake -S "$REPO_DIR/rehlds" -B "$REPO_DIR/build" -DCMAKE_POLICY_VERSION_MINIMUM=3.5 >/dev/null 2>&1; cmake --build "$REPO_DIR/build" --target engine -j "$(nproc)" >/dev/null; }
g++ -std=c++23 -O2 -I"$REPO_DIR/tests/redirect/synthetic_client" \
	"$REPO_DIR/tests/redirect/synthetic_client/main.cpp" "$REPO_DIR"/tests/redirect/synthetic_client/common/*.cpp \
	-lbz2 -o "$RUN_DIR/synthetic-client"

[ -f "$HLDS_DIR/hlds_run" ] || { echo "no HLDS install at $HLDS_DIR (set HLDS_DIR)"; exit 1; }
cp "$REPO_DIR/build/rehlds/engine_i486.so" "$HLDS_DIR/engine_i486.so"
printf '%s\n' "$BIND_IP:$B_PORT   Destination" > "$HLDS_DIR/$HLDS_GAME/redirect_targets.txt"

echo "=== boot origin A ($A_MAP :$A_PORT) and destination B ($B_MAP :$B_PORT)"
start_server A "$A_PORT" "$A_MAP"; start_server B "$B_PORT" "$B_MAP"
for n in A B; do wait_for "$RUN_DIR/server-$n.log" "Server IP address" "$BOOT_TIMEOUT_SECONDS" || { echo "server $n did not boot"; tail -20 "$RUN_DIR/server-$n.log"; exit 1; }; done
pass "both servers booted"

echo "=== client connects to A; it will reconnect to A after it first reaches B (serverinfo #2)"
"$RUN_DIR/synthetic-client" --server "$BIND_IP:$A_PORT" --name "$PLAYER_NAME" \
	--expect-serverinfos 4 --timeout $((SUSTAIN_SECONDS + 120)) --sustain "$SUSTAIN_SECONDS" \
	--reconnect-after-serverinfo 2 >"$CLIENT_LOG" 2>&1 &
client_pid=$!

wait_count "$CLIENT_LOG" "^SERVERINFO.*map=maps/$A_MAP.bsp" 1 "$STEP_TIMEOUT_SECONDS" \
	&& pass "signon #1 on origin A" || { fail "no signon #1"; cat "$CLIENT_LOG"; exit 1; }
sleep "$PLAY_SECONDS"

echo "=== first redirect A -> B"
console "sv_redirect $PLAYER_NAME $BIND_IP:$B_PORT" A
wait_count "$CLIENT_LOG" "^SERVERINFO.*map=maps/$B_MAP.bsp" 1 "$STEP_TIMEOUT_SECONDS" \
	&& pass "first redirect landed the client on B (signon #2)" || fail "first redirect did not reach B"

echo "=== client drops and reconnects to A (fresh handshake)"
wait_for "$CLIENT_LOG" "^RECONNECT" "$STEP_TIMEOUT_SECONDS" && pass "client issued a fresh reconnect to A" || fail "client never reconnected"
wait_count "$CLIENT_LOG" "^SERVERINFO.*map=maps/$A_MAP.bsp" 2 "$STEP_TIMEOUT_SECONDS" \
	&& pass "reconnect landed back on origin A (signon #3)" || fail "reconnect did not reach A"
sleep 2

echo "=== second redirect A -> B AFTER the reconnect (must work: connect packet re-captured)"
console "sv_redirect $PLAYER_NAME $BIND_IP:$B_PORT" A
if wait_count "$CLIENT_LOG" "^SERVERINFO.*map=maps/$B_MAP.bsp" 2 "$STEP_TIMEOUT_SECONDS"; then
	pass "SECOND redirect after reconnect landed the client on B (signon #4) -- fix confirmed"
else
	fail "second redirect after reconnect FAILED (the reconnect bug)"
fi
grep -q "has no stored connect packet" "$RUN_DIR/server-A.log" \
	&& fail "origin A logged 'no stored connect packet' after the reconnect (bug present)" \
	|| pass "origin A never logged a missing connect packet after the reconnect"

echo "=== let the client finish"
wait "$client_pid" && pass "synthetic client finished cleanly" || fail "synthetic client exited with an error"
grep -q "^SERVER_DISCONNECT" "$CLIENT_LOG" && fail "client got a disconnect" || pass "no unexpected disconnect"

echo; echo "=== client events"; cat "$CLIENT_LOG"; echo "=== run dir: $RUN_DIR"
if [ "$failures" -ne 0 ]; then echo "RESULT: FAILED ($failures failed checks)"; exit 1; fi
echo "RESULT: PASSED"
