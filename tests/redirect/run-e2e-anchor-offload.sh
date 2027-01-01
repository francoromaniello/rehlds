#!/usr/bin/env bash
#
# Headless end-to-end proof of ORIGIN ANCHOR OFFLOAD (sv_redirect_offload_anchor) on a 4-server loopback mesh
# built from this tree. A single native-protocol client that only ever talks to server A is forwarded across
# the mesh. With offload on (the default) the origin A stops counting the forwarded-away player entirely: it
# migrates the forward into a relay session held outside the player array and frees the client_t slot, while
# still relaying the player both ways and never interrupting their live session on the destination.
#
# It proves, with offload ON (OFFLOAD=1, default):
#   0. Baseline: the player signs on to A; A shows exactly one player.
#   1. A -> B: once the handover is confirmed, A drops to 0 players (the anchor is offloaded to a relay
#      session), B shows 1. The player never disconnects.
#   2. Capacity: with the player forwarded away, A still accepts up to maxplayers brand-new real players -- the
#      relay session does not occupy a playable slot.
#   3. Multi-hop B -> C -> D and a D -> B re-point all keep A at 0 and move the single destination slot; the
#      player never disconnects and runs a single handshake across the whole session.
#   4. Disconnect cleanup: when the real client vanishes, the relay session times out
#      (sv_redirect_session_timeout), the current destination's slot is released, and nothing leaks.
#
# Run with OFFLOAD=0 to prove the fallback: A then keeps the anchor slot (A stays 1 the whole session), which
# is the pre-offload behaviour.
#
# Usage: tests/redirect/run-e2e-anchor-offload.sh   (override anything via the environment)

set -euo pipefail

REPO_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"

HLDS_DIR="${HLDS_DIR:-/srv/work/re-experiments/hlds-test}"
HLDS_HOME="${HLDS_HOME:-/srv/work/re-experiments/steam-home}"
HLDS_GAME="${HLDS_GAME:-valve}"
BIND_IP="${BIND_IP:-127.0.0.1}"
MAXPLAYERS="${MAXPLAYERS:-4}"
OFFLOAD="${OFFLOAD:-1}"

A_PORT="${A_PORT:-28025}"; A_MAP="${A_MAP:-crossfire}"
B_PORT="${B_PORT:-28026}"; B_MAP="${B_MAP:-bounce}"
C_PORT="${C_PORT:-28027}"; C_MAP="${C_MAP:-boot_camp}"
D_PORT="${D_PORT:-28028}"; D_MAP="${D_MAP:-datacore}"

PLAYER_NAME="offload-probe"
# Low on purpose: the relayed probe is never subject to sv_timeout (offload on: it has no client_t and the
# relay session refreshes its own activity; offload off: FilterClientPacket keeps last_received fresh), so a
# low value only speeds up reclaiming the throwaway filler clients after they are killed.
SV_TIMEOUT="${SV_TIMEOUT:-12}"
REDIRECT_TIMEOUT="${REDIRECT_TIMEOUT:-4}"
# Kept low so the vanished-client session teardown is observable within the test window.
SESSION_TIMEOUT="${SESSION_TIMEOUT:-5}"
SETTLE_BUDGET_MS="${SETTLE_BUDGET_MS:-3000}"
SESSION_TEARDOWN_BUDGET_MS="${SESSION_TEARDOWN_BUDGET_MS:-12000}"
SUSTAIN_SECONDS="${SUSTAIN_SECONDS:-180}"
BOOT_TIMEOUT_SECONDS=90
STEP_TIMEOUT_SECONDS=25

# The origin's expected player count while a player is forwarded away: 0 with offload on, 1 (anchor) with it off.
ORIGIN_EXPECT=$([ "$OFFLOAD" = "1" ] && echo 0 || echo 1)

RUN_DIR="$(mktemp -d "${TMPDIR:-/tmp}/rehlds-redirect-offload.XXXXXX")"
CLIENT_LOG="$RUN_DIR/client.log"

failures=0
fail() { echo "FAIL: $*"; failures=$((failures + 1)); }
pass() { echo "PASS: $*"; }

declare -a STARTED_PIDS=()
declare -a FILLER_PIDS=()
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
		+sv_redirect_enable 1 +sv_redirect_timeout "$REDIRECT_TIMEOUT" +sv_redirect_release 1 \
		+sv_redirect_offload_anchor "$OFFLOAD" +sv_redirect_session_timeout "$SESSION_TIMEOUT" \
		+sv_redirect_whitelist "redirect_targets_$name.txt" \
		+hostname "offload-$name" +map "$map" +maxplayers "$MAXPLAYERS" -nomaster -insecure \
		<>"$fifo" >"$RUN_DIR/server-$name.log" 2>&1 ) &
	STARTED_PIDS+=("$!")
}
console() { echo "$1" > "$RUN_DIR/$2.console"; }

slotcount() {
	local name="$1"; local before; before="$(wc -l < "$RUN_DIR/server-$name.log")"
	console "status" "$name"; sleep 0.5
	tail -n +"$before" "$RUN_DIR/server-$name.log" | sed -n 's/.*players *: *\([0-9]*\) active.*/\1/p' | tail -1
}
wait_slotcount() {
	local name="$1" target="$2" budget_ms="$3"; local t0; t0="$(date +%s%3N)"
	while :; do
		[ "$(slotcount "$name")" = "$target" ] && { echo $(( $(date +%s%3N) - t0 )); return 0; }
		[ $(( $(date +%s%3N) - t0 )) -gt "$budget_ms" ] && { echo $(( $(date +%s%3N) - t0 )); return 1; }
	done
}
assert_counts() { # label a b c d
	local label="$1" ea="$2" eb="$3" ec="$4" ed="$5"
	local a b c d; a="$(slotcount A)"; b="$(slotcount B)"; c="$(slotcount C)"; d="$(slotcount D)"
	if [ "$a" = "$ea" ] && [ "$b" = "$eb" ] && [ "$c" = "$ec" ] && [ "$d" = "$ed" ]; then
		pass "$label -> A=$a B=$b C=$c D=$d (expected $ea $eb $ec $ed)"
	else
		fail "$label -> A=$a B=$b C=$c D=$d (expected $ea $eb $ec $ed)"
	fi
}

# ---------------------------------------------------------------------------------------------------------

echo "=== build engine + synthetic client (OFFLOAD=$OFFLOAD, origin-expected-while-away=$ORIGIN_EXPECT)"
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

echo "=== boot the 4-server mesh (offload_anchor=$OFFLOAD, session_timeout=${SESSION_TIMEOUT}s, maxplayers=$MAXPLAYERS)"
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

# ---- hop 1: A -> B; with offload on, the origin anchor slot must free while the player keeps playing ----
echo "=== (1) operator on A redirects the player to B; origin must offload the anchor (A -> $ORIGIN_EXPECT)"
console "sv_redirect $PLAYER_NAME $BIND_IP:$B_PORT" A
wait_for "$CLIENT_LOG" "^SERVERINFO.*map=maps/$B_MAP.bsp" "$STEP_TIMEOUT_SECONDS" \
	&& pass "player moved A -> B" || fail "player did not reach B"
ms="$(wait_slotcount A "$ORIGIN_EXPECT" "$SETTLE_BUDGET_MS")" \
	&& pass "origin A settled to $ORIGIN_EXPECT player(s) in ${ms}ms after the handover" \
	|| fail "origin A did not settle to $ORIGIN_EXPECT (still $(slotcount A)) after ${ms}ms"
assert_counts "after A->B" "$ORIGIN_EXPECT" 1 0 0
if [ "$OFFLOAD" = "1" ]; then
	grep -q "offloaded $PLAYER_NAME to a relay session" "$RUN_DIR/server-A.log" \
		&& pass "origin A logged the anchor offload to a relay session" \
		|| fail "origin A did not log an anchor offload"
fi

# ---- capacity: with the player forwarded away, A must still accept maxplayers brand-new real players ----
echo "=== (2) capacity: fill A with $MAXPLAYERS brand-new real clients (the relay session must not occupy a slot)"
for k in $(seq 1 "$MAXPLAYERS"); do
	"$RUN_DIR/synthetic-client" --server "$BIND_IP:$A_PORT" --name "filler-$k" \
		--expect-serverinfos 1 --timeout "$((SUSTAIN_SECONDS))" --sustain "$((SUSTAIN_SECONDS))" \
		>"$RUN_DIR/filler-$k.log" 2>&1 &
	FILLER_PIDS+=("$!")
	sleep 1
done
ms="$(wait_slotcount A "$MAXPLAYERS" "$((SETTLE_BUDGET_MS * 3))")" \
	&& pass "A accepted all $MAXPLAYERS real players in ${ms}ms (capacity preserved; relay session takes no slot)" \
	|| fail "A only reached $(slotcount A)/$MAXPLAYERS players (offloaded session appears to consume a slot)"
grep -q "^SERVER_DISCONNECT" "$CLIENT_LOG" && fail "the forwarded player was disconnected during the capacity fill" \
	|| pass "the forwarded player kept playing on B throughout the capacity fill"
echo "    draining the $MAXPLAYERS filler clients"
for pid in "${FILLER_PIDS[@]:-}"; do [ -n "$pid" ] && kill "$pid" 2>/dev/null || true; done
FILLER_PIDS=()
wait_slotcount A "$ORIGIN_EXPECT" "$((SV_TIMEOUT * 1000 + 5000))" >/dev/null \
	&& pass "A returned to $ORIGIN_EXPECT after the fillers left" || fail "A did not return to $ORIGIN_EXPECT after fillers left"

# ---- multi-hop B -> C -> D + re-point D -> B, origin stays at ORIGIN_EXPECT throughout ----
echo "=== (3a) B -> C (routed back through A's relay session)"
console "sv_redirect $PLAYER_NAME $BIND_IP:$C_PORT" B
wait_for "$CLIENT_LOG" "^SERVERINFO.*map=maps/$C_MAP.bsp" "$STEP_TIMEOUT_SECONDS" \
	&& pass "player moved B -> C" || fail "player did not reach C"
wait_slotcount B 0 "$SETTLE_BUDGET_MS" >/dev/null && pass "abandoned B slot freed" || fail "abandoned B slot stuck"
assert_counts "after B->C" "$ORIGIN_EXPECT" 0 1 0

echo "=== (3b) C -> D (routed back through A's relay session)"
console "sv_redirect $PLAYER_NAME $BIND_IP:$D_PORT" C
wait_for "$CLIENT_LOG" "^SERVERINFO.*map=maps/$D_MAP.bsp" "$STEP_TIMEOUT_SECONDS" \
	&& pass "player moved C -> D" || fail "player did not reach D"
wait_slotcount C 0 "$SETTLE_BUDGET_MS" >/dev/null && pass "abandoned C slot freed" || fail "abandoned C slot stuck"
assert_counts "after C->D" "$ORIGIN_EXPECT" 0 0 1

echo "=== (3c) D -> B re-point"
console "sv_redirect $PLAYER_NAME $BIND_IP:$B_PORT" D
wait_for "$CLIENT_LOG" "^SERVERINFO.*map=maps/$B_MAP.bsp" "$STEP_TIMEOUT_SECONDS" \
	&& pass "player re-pointed D -> B" || fail "player did not re-reach B"
wait_slotcount D 0 "$SETTLE_BUDGET_MS" >/dev/null && pass "abandoned D slot freed" || fail "abandoned D slot stuck"
assert_counts "after D->B re-point" "$ORIGIN_EXPECT" 1 0 0

echo "=== (3d) seamlessness: one handshake, no disconnect across the whole multi-hop session"
chal="$(grep -c "^CHALLENGE" "$CLIENT_LOG" || true)"
[ "$chal" -eq 1 ] && pass "single client handshake across all hops (one connection, no reconnect prompt)" \
	|| fail "client ran $chal handshakes across the hops (expected 1)"
grep -q "^SERVER_DISCONNECT" "$CLIENT_LOG" && fail "client saw a disconnect across the session" \
	|| pass "client never saw a disconnect across the whole multi-hop session"

# ---- disconnect cleanup: the real client vanishes; the session must time out and release the destination ----
echo "=== (4) disconnect cleanup: kill the real client; the relay session must time out and free B"
kill "$client_pid" 2>/dev/null || true
wait "$client_pid" 2>/dev/null || true
if [ "$OFFLOAD" = "1" ]; then
	ms="$(wait_slotcount B 0 "$SESSION_TEARDOWN_BUDGET_MS")" \
		&& pass "the current destination B freed in ${ms}ms after the client vanished (session timeout released it)" \
		|| fail "destination B still occupied after ${ms}ms (session teardown did not release it)"
	grep -q "relay session for $PLAYER_NAME timed out" "$RUN_DIR/server-A.log" \
		&& pass "origin A logged the vanished-client session teardown" \
		|| fail "origin A did not log a session timeout teardown"
	[ "$(slotcount A)" = "0" ] && pass "origin A holds no leaked session slot after teardown" \
		|| fail "origin A still shows $(slotcount A) after session teardown"
else
	ms="$(wait_slotcount A 0 "$((SV_TIMEOUT * 1000 + 5000))")" \
		&& pass "origin A anchor freed in ${ms}ms after the client vanished (offload-off path)" \
		|| fail "origin A anchor still occupied after ${ms}ms"
fi

echo; echo "=== run dir: $RUN_DIR"
if [ "$failures" -ne 0 ]; then echo "RESULT: FAILED ($failures failed checks)"; exit 1; fi
echo "RESULT: PASSED"
