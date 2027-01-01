#!/usr/bin/env bash
#
# Headless end-to-end proof of PROACTIVE SLOT RELEASE on a 4-server loopback mesh built from this tree. A
# single native-protocol client that only ever talks to server A is redirected across the mesh; after each
# hop this test samples every server's active player count and proves the slot on the server the player LEFT
# is freed within a couple of seconds -- not left occupied until that server's sv_timeout.
#
# It proves, with sv_timeout set deliberately high so any release is unambiguously proactive:
#   0. The origin A is a permanent anchor: it keeps exactly one slot for the whole session and is never
#      dropped (the real client always talks to A; A relays to the current destination).
#   1. A -> B: A keeps its anchor slot, B gains the forwarded-in slot (A=1 B=1).
#   2. B -> C (routed back through A): the abandoned B slot drops to 0 quickly while C gains one (A=1 B=0 C=1).
#   3. C -> D: the abandoned C slot drops to 0 (A=1 B=0 C=0 D=1).
#   4. D -> B re-point: the abandoned D slot drops to 0 and B is re-adopted cleanly (A=1 B=1 C=0 D=0).
#   5. The whole session is seamless: the client never sees a disconnect, A never drops it.
#
# Gated by sv_redirect_release (default 1). Run with RELEASE=0 to watch the old timeout-only behaviour (the
# left-behind slots then stay occupied) -- useful as a before/after contrast.
#
# This test runs with sv_redirect_offload_anchor 0: it asserts the ORIGIN anchor behaviour (A keeps exactly
# one playable slot for the whole session). The anchor-offload behaviour (origin frees that slot too) is
# proven separately by run-e2e-anchor-offload.sh.
#
# Usage: tests/redirect/run-e2e-slot-release.sh   (override anything via the environment)

set -euo pipefail

REPO_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"

HLDS_DIR="${HLDS_DIR:-/srv/work/re-experiments/hlds-test}"
HLDS_HOME="${HLDS_HOME:-/srv/work/re-experiments/steam-home}"
HLDS_GAME="${HLDS_GAME:-valve}"
BIND_IP="${BIND_IP:-127.0.0.1}"
MAXPLAYERS="${MAXPLAYERS:-8}"
RELEASE="${RELEASE:-1}"

A_PORT="${A_PORT:-28015}"; A_MAP="${A_MAP:-crossfire}"
B_PORT="${B_PORT:-28016}"; B_MAP="${B_MAP:-bounce}"
C_PORT="${C_PORT:-28017}"; C_MAP="${C_MAP:-boot_camp}"
D_PORT="${D_PORT:-28018}"; D_MAP="${D_MAP:-datacore}"

PLAYER_NAME="redirect-probe"
# sv_timeout is kept high on purpose: a slot that frees fast here can only be the proactive release, never a
# timeout. The release budget is how long after the client reaches the new server the old slot may linger.
SV_TIMEOUT="${SV_TIMEOUT:-90}"
REDIRECT_TIMEOUT="${REDIRECT_TIMEOUT:-4}"
RELEASE_BUDGET_MS="${RELEASE_BUDGET_MS:-3000}"
SUSTAIN_SECONDS="${SUSTAIN_SECONDS:-90}"
BOOT_TIMEOUT_SECONDS=90
STEP_TIMEOUT_SECONDS=25

RUN_DIR="$(mktemp -d "${TMPDIR:-/tmp}/rehlds-redirect-slotrelease.XXXXXX")"
CLIENT_LOG="$RUN_DIR/client.log"

failures=0
fail() { echo "FAIL: $*"; failures=$((failures + 1)); }
pass() { echo "PASS: $*"; }

declare -a STARTED_PIDS=()
cleanup() {
	pkill -f "$RUN_DIR/synthetic-client" 2>/dev/null || true
	for pid in "${STARTED_PIDS[@]:-}"; do [ -n "$pid" ] && kill "$pid" 2>/dev/null || true; done
	for port in "$A_PORT" "$B_PORT" "$C_PORT" "$D_PORT"; do fuser -k "$port/udp" 2>/dev/null || true; done
	sleep 0.5
}
trap cleanup EXIT

wait_for() {
	local file="$1" pattern="$2" timeout="$3"; local deadline=$((SECONDS + timeout))
	while [ "$SECONDS" -lt "$deadline" ]; do
		[ -f "$file" ] && grep -qE -- "$pattern" "$file" && return 0; sleep 0.2
	done; return 1
}

start_server() {
	local name="$1" port="$2" map="$3"; local fifo="$RUN_DIR/$name.console"
	rm -f "$fifo"; mkfifo "$fifo"
	( cd "$HLDS_DIR"; exec env HOME="$HLDS_HOME" ./hlds_run \
		-game "$HLDS_GAME" -norestart +ip "$BIND_IP" -port "$port" +sv_lan 1 +sv_timeout "$SV_TIMEOUT" \
		+sv_redirect_enable 1 +sv_redirect_timeout "$REDIRECT_TIMEOUT" +sv_redirect_release "$RELEASE" \
		+sv_redirect_offload_anchor 0 \
		+sv_redirect_whitelist "redirect_targets_$name.txt" \
		+hostname "mesh-$name" +map "$map" +maxplayers "$MAXPLAYERS" -nomaster -insecure \
		<>"$fifo" >"$RUN_DIR/server-$name.log" 2>&1 ) &
	STARTED_PIDS+=("$!")
}
console() { echo "$1" > "$RUN_DIR/$2.console"; }

# Active player count on a server: issue `status`, read the freshest "players : N active" line it prints.
slotcount() {
	local name="$1"; local before; before="$(wc -l < "$RUN_DIR/server-$name.log")"
	console "status" "$name"; sleep 0.5
	tail -n +"$before" "$RUN_DIR/server-$name.log" | sed -n 's/.*players *: *\([0-9]*\) active.*/\1/p' | tail -1
}
# Poll a server until its active count hits a target (or a timeout), returning elapsed ms.
wait_slotcount() {
	local name="$1" target="$2" budget_ms="$3"; local t0; t0="$(date +%s%3N)"
	while :; do
		[ "$(slotcount "$name")" = "$target" ] && { echo $(( $(date +%s%3N) - t0 )); return 0; }
		[ $(( $(date +%s%3N) - t0 )) -gt "$budget_ms" ] && { echo $(( $(date +%s%3N) - t0 )); return 1; }
	done
}
report() {
	local label="$1"
	printf '    slots %-22s A=%s B=%s C=%s D=%s\n' "$label" \
		"$(slotcount A)" "$(slotcount B)" "$(slotcount C)" "$(slotcount D)"
}

# ---------------------------------------------------------------------------------------------------------

echo "=== build engine + synthetic client"
cmake -S "$REPO_DIR/rehlds" -B "$REPO_DIR/build" -DCMAKE_BUILD_TYPE="" -DCMAKE_POLICY_VERSION_MINIMUM=3.5 >/dev/null 2>&1 || true
cmake --build "$REPO_DIR/build" --target engine -j "$(nproc)" >/dev/null
g++ -std=c++23 -O2 -I"$REPO_DIR/tests/redirect/synthetic_client" \
	"$REPO_DIR/tests/redirect/synthetic_client/main.cpp" \
	"$REPO_DIR/tests/redirect/synthetic_client/common/byte_buffer.cpp" \
	"$REPO_DIR/tests/redirect/synthetic_client/common/munge.cpp" \
	"$REPO_DIR/tests/redirect/synthetic_client/common/netchan_packet.cpp" \
	"$REPO_DIR/tests/redirect/synthetic_client/common/udp_socket.cpp" \
	-lbz2 -o "$RUN_DIR/synthetic-client"

echo "=== install this fork's engine into $HLDS_DIR (throwaway)"
[ -f "$HLDS_DIR/hlds_run" ] || { echo "no HLDS install at $HLDS_DIR (set HLDS_DIR)"; exit 1; }
cp "$REPO_DIR/build/engine_i486.so" "$HLDS_DIR/engine_i486.so"

echo "=== write each server's whitelist (the other three, named)"
cat > "$HLDS_DIR/$HLDS_GAME/redirect_targets_A.txt" <<EOF
$BIND_IP:$B_PORT   Bounce Arena
$BIND_IP:$C_PORT   Boot Camp
$BIND_IP:$D_PORT   Datacore
EOF
cat > "$HLDS_DIR/$HLDS_GAME/redirect_targets_B.txt" <<EOF
$BIND_IP:$A_PORT   Crossfire
$BIND_IP:$C_PORT   Boot Camp
$BIND_IP:$D_PORT   Datacore
EOF
cat > "$HLDS_DIR/$HLDS_GAME/redirect_targets_C.txt" <<EOF
$BIND_IP:$A_PORT   Crossfire
$BIND_IP:$B_PORT   Bounce Arena
$BIND_IP:$D_PORT   Datacore
EOF
cat > "$HLDS_DIR/$HLDS_GAME/redirect_targets_D.txt" <<EOF
$BIND_IP:$A_PORT   Crossfire
$BIND_IP:$B_PORT   Bounce Arena
$BIND_IP:$C_PORT   Boot Camp
EOF

echo "=== boot the 4-server mesh (sv_timeout=$SV_TIMEOUT, sv_redirect_release=$RELEASE)"
start_server A "$A_PORT" "$A_MAP"
start_server B "$B_PORT" "$B_MAP"
start_server C "$C_PORT" "$C_MAP"
start_server D "$D_PORT" "$D_MAP"
for n in A B C D; do
	wait_for "$RUN_DIR/server-$n.log" "Server IP address" "$BOOT_TIMEOUT_SECONDS" \
		|| { echo "server $n did not boot"; tail -20 "$RUN_DIR/server-$n.log"; exit 1; }
done
pass "4-server mesh booted"

echo "=== client connects to A only and sustains ${SUSTAIN_SECONDS}s"
"$RUN_DIR/synthetic-client" --server "$BIND_IP:$A_PORT" --name "$PLAYER_NAME" \
	--expect-serverinfos 4 --timeout $((SUSTAIN_SECONDS + 120)) --sustain "$SUSTAIN_SECONDS" >"$CLIENT_LOG" 2>&1 &
client_pid=$!
wait_for "$CLIENT_LOG" "^SERVERINFO.*map=maps/$A_MAP.bsp" "$STEP_TIMEOUT_SECONDS" \
	&& pass "signon #1 served by origin A ($A_MAP)" || { fail "no signon #1 on A"; cat "$CLIENT_LOG"; exit 1; }
sleep 2
[ "$(slotcount A)" = "1" ] && pass "baseline: A holds exactly one slot" || fail "baseline A slot != 1"
report "baseline (on A)"

assert_counts() { # label a b c d
	local label="$1" ea="$2" eb="$3" ec="$4" ed="$5"
	local a b c d; a="$(slotcount A)"; b="$(slotcount B)"; c="$(slotcount C)"; d="$(slotcount D)"
	if [ "$a" = "$ea" ] && [ "$b" = "$eb" ] && [ "$c" = "$ec" ] && [ "$d" = "$ed" ]; then
		pass "$label -> A=$a B=$b C=$c D=$d (expected $ea $eb $ec $ed)"
	else
		fail "$label -> A=$a B=$b C=$c D=$d (expected $ea $eb $ec $ed)"
	fi
}

# ---- hop 1: A -> B ----
echo "=== (1) operator on A redirects the player to B"
console "sv_redirect $PLAYER_NAME $BIND_IP:$B_PORT" A
wait_for "$CLIENT_LOG" "^SERVERINFO.*map=maps/$B_MAP.bsp" "$STEP_TIMEOUT_SECONDS" \
	&& pass "player moved A -> B" || fail "player did not reach B"
sleep 2; assert_counts "after A->B" 1 1 0 0

# ---- hop 2: B -> C (routed back through A); the abandoned B slot must free fast ----
echo "=== (2) operator on B re-points to C; the abandoned B slot must free proactively"
console "sv_redirect $PLAYER_NAME $BIND_IP:$C_PORT" B
wait_for "$CLIENT_LOG" "^SERVERINFO.*map=maps/$C_MAP.bsp" "$STEP_TIMEOUT_SECONDS" \
	&& pass "player moved B -> C (routed back via A)" || fail "player did not reach C"
ms="$(wait_slotcount B 0 "$RELEASE_BUDGET_MS")" \
	&& pass "abandoned B slot freed in ${ms}ms (<= ${RELEASE_BUDGET_MS}ms, sv_timeout=${SV_TIMEOUT}s)" \
	|| fail "abandoned B slot still occupied after ${ms}ms (budget ${RELEASE_BUDGET_MS}ms)"
assert_counts "after B->C" 1 0 1 0

# ---- hop 3: C -> D ----
echo "=== (3) operator on C re-points to D; the abandoned C slot must free proactively"
console "sv_redirect $PLAYER_NAME $BIND_IP:$D_PORT" C
wait_for "$CLIENT_LOG" "^SERVERINFO.*map=maps/$D_MAP.bsp" "$STEP_TIMEOUT_SECONDS" \
	&& pass "player moved C -> D (routed back via A)" || fail "player did not reach D"
ms="$(wait_slotcount C 0 "$RELEASE_BUDGET_MS")" \
	&& pass "abandoned C slot freed in ${ms}ms" || fail "abandoned C slot still occupied after ${ms}ms"
assert_counts "after C->D" 1 0 0 1

# ---- hop 4: D -> B re-point (back onto a server we visited; must be a clean fresh adopt) ----
echo "=== (4) operator on D re-points back to B; D frees, B is re-adopted cleanly"
console "sv_redirect $PLAYER_NAME $BIND_IP:$B_PORT" D
wait_for "$CLIENT_LOG" "^SERVERINFO.*map=maps/$B_MAP.bsp" "$STEP_TIMEOUT_SECONDS" \
	&& pass "player re-pointed D -> B" || fail "player did not re-reach B"
ms="$(wait_slotcount D 0 "$RELEASE_BUDGET_MS")" \
	&& pass "abandoned D slot freed in ${ms}ms" || fail "abandoned D slot still occupied after ${ms}ms"
assert_counts "after D->B re-point" 1 1 0 0

# ---- seamlessness + anchor invariants ----
echo "=== (5) seamlessness and anchor invariants"
grep -q "^SERVER_DISCONNECT" "$CLIENT_LOG" && fail "client saw a disconnect across the session" \
	|| pass "client never saw a disconnect across the whole multi-hop session"
grep -qE "Dropped.*$PLAYER_NAME|Timed out" "$RUN_DIR/server-A.log" && fail "origin A dropped the player (anchor must not)" \
	|| pass "origin A never dropped the player (permanent anchor)"
grep -q "released abandoned destination" "$RUN_DIR"/server-A.log \
	&& pass "origin A logged proactive release(s) from its forward socket" \
	|| fail "no proactive-release log on origin A"

echo "=== let the client finish its sustain window"
kill "$client_pid" 2>/dev/null || true
wait "$client_pid" 2>/dev/null || true

echo; echo "=== run dir: $RUN_DIR"
if [ "$failures" -ne 0 ]; then echo "RESULT: FAILED ($failures failed checks)"; exit 1; fi
echo "RESULT: PASSED"
