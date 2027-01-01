#!/usr/bin/env bash
#
# Headless end-to-end proof of the advanced redirect behaviours, WITHOUT the external relay, on a 4-server
# loopback mesh built from this tree. It mirrors the shipped 4-server deploy (docs/redirect/mesh-4servers/)
# but on throwaway 28xxx ports. Each server's whitelist lists the other three with friendly names, so every
# server offers the same "/server" menu.
#
# It proves, in order, on a single native-protocol client that only ever talks to server A's address:
#   1. /server self-redirect: the client types "/server <n>" in chat and is moved to B seamlessly.
#   2. One connection per player (route-back): an operator runs "sv_redirect" on B (where the player is only
#      forwarded in, not native); B routes the request back to the player's REAL origin A, which re-points
#      its single forward to C. No second forward connection is opened and no A->B->C chain is formed.
#   3. Destination changelevel: C runs "changelevel"; the forwarded player rides it like a normal changelevel
#      over the adopted continuous sequence space (origin forwards verbatim) -- new signon, no disconnect.
#   4. Origin changelevel: A (only the forwarder) runs "changelevel"; it must be INVISIBLE to the forwarded
#      player -- no new signon from A, no disconnect, gameplay with C keeps flowing.
#
# Usage: tests/redirect/run-e2e-mesh.sh   (override anything via the environment)

set -euo pipefail

REPO_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"

HLDS_DIR="${HLDS_DIR:-/srv/work/re-experiments/hlds-test}"
HLDS_HOME="${HLDS_HOME:-/srv/work/re-experiments/steam-home}"
HLDS_GAME="${HLDS_GAME:-valve}"
BIND_IP="${BIND_IP:-127.0.0.1}"
MAXPLAYERS="${MAXPLAYERS:-8}"

A_PORT="${A_PORT:-28015}"; A_MAP="${A_MAP:-crossfire}"
B_PORT="${B_PORT:-28016}"; B_MAP="${B_MAP:-bounce}"
C_PORT="${C_PORT:-28017}"; C_MAP="${C_MAP:-boot_camp}"
D_PORT="${D_PORT:-28018}"; D_MAP="${D_MAP:-datacore}"
C_MAP2="${C_MAP2:-stalkyard}" # destination changelevel target
A_MAP2="${A_MAP2:-snark_pit}" # origin changelevel target (must stay invisible to the forwarded player)

PLAYER_NAME="redirect-probe"
# Cosmetic display address for A's entry for B (RFC 5737 TEST-NET-3, never routed): the forward still goes to
# the loopback B port, but the menu and redirect notice must show this instead.
DISPLAY_ADDR="${DISPLAY_ADDR:-203.0.113.60:$B_PORT}"
PRE_HANDOVER_PLAY_SECONDS="${PRE_HANDOVER_PLAY_SECONDS:-6}"
SUSTAIN_SECONDS="${SUSTAIN_SECONDS:-18}"
REDIRECT_TIMEOUT="${REDIRECT_TIMEOUT:-4}"
HANDOVER_LATENCY_BUDGET_MS="${HANDOVER_LATENCY_BUDGET_MS:-4000}"
BOOT_TIMEOUT_SECONDS=90
STEP_TIMEOUT_SECONDS=25

RUN_DIR="$(mktemp -d "${TMPDIR:-/tmp}/rehlds-redirect-mesh.XXXXXX")"
CLIENT_LOG="$RUN_DIR/client.log"

failures=0
fail() { echo "FAIL: $*"; failures=$((failures + 1)); }
pass() { echo "PASS: $*"; }

declare -a STARTED_PIDS=()
cleanup() {
	pkill -f "$RUN_DIR/synthetic-client" 2>/dev/null || true
	for pid in "${STARTED_PIDS[@]:-}"; do
		[ -n "$pid" ] && kill "$pid" 2>/dev/null || true
	done
	# Belt-and-suspenders: free exactly the throwaway ports this run owns, in case an engine reparented.
	for port in "$A_PORT" "$B_PORT" "$C_PORT" "$D_PORT"; do
		fuser -k "$port/udp" 2>/dev/null || true
	done
	sleep 0.5
}
trap cleanup EXIT

wait_for() {
	local file="$1" pattern="$2" timeout="$3"
	local deadline=$((SECONDS + timeout))
	while [ "$SECONDS" -lt "$deadline" ]; do
		[ -f "$file" ] && grep -qE -- "$pattern" "$file" && return 0
		sleep 0.2
	done
	return 1
}
count_serverinfos() { grep -c "^SERVERINFO" "$CLIENT_LOG" 2>/dev/null || echo 0; }

start_server() {
	local name="$1" port="$2" map="$3"
	local fifo="$RUN_DIR/$name.console"
	rm -f "$fifo"; mkfifo "$fifo"
	# exec-into hlds_run (which -norestart exec-into the engine) so $! is the real engine pid and the kill in
	# cleanup reaches it directly (no setsid detachment that would orphan the process).
	( cd "$HLDS_DIR"; exec env HOME="$HLDS_HOME" ./hlds_run \
		-game "$HLDS_GAME" -norestart +ip "$BIND_IP" -port "$port" +sv_lan 1 +sv_timeout 60 \
		+sv_redirect_enable 1 +sv_redirect_timeout "$REDIRECT_TIMEOUT" \
		+sv_redirect_whitelist "redirect_targets_$name.txt" \
		+hostname "mesh-$name" +map "$map" +maxplayers "$MAXPLAYERS" -nomaster -insecure \
		<>"$fifo" >"$RUN_DIR/server-$name.log" 2>&1 ) &
	STARTED_PIDS+=("$!")
}
console() { echo "$1" > "$RUN_DIR/$2.console"; }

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

echo "=== write each server's whitelist (the other three, named; A lists B first so '/server 1' == B)"
# A's entry for B uses an optional DISPLAY address ($DISPLAY_ADDR): forward to the loopback B port, but show
# the display address in the menu and the redirect notice. Proves forward != displayed text.
cat > "$HLDS_DIR/$HLDS_GAME/redirect_targets_A.txt" <<EOF
$BIND_IP:$B_PORT   $DISPLAY_ADDR   Bounce Arena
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

echo "=== boot the 4-server mesh (A:$A_PORT $A_MAP, B:$B_PORT $B_MAP, C:$C_PORT $C_MAP, D:$D_PORT $D_MAP)"
start_server A "$A_PORT" "$A_MAP"
start_server B "$B_PORT" "$B_MAP"
start_server C "$C_PORT" "$C_MAP"
start_server D "$D_PORT" "$D_MAP"
for n in A B C D; do
	wait_for "$RUN_DIR/server-$n.log" "Server IP address" "$BOOT_TIMEOUT_SECONDS" \
		|| { echo "server $n did not boot"; tail -20 "$RUN_DIR/server-$n.log"; exit 1; }
done
pass "4-server mesh booted"

echo "=== client connects to A only; after ${PRE_HANDOVER_PLAY_SECONDS}s it opens '/server' and presses key 1"
"$RUN_DIR/synthetic-client" --server "$BIND_IP:$A_PORT" --name "$PLAYER_NAME" \
	--expect-serverinfos 4 --timeout $((SUSTAIN_SECONDS + 120)) --sustain "$SUSTAIN_SECONDS" \
	--say "/server" --say-delay "$PRE_HANDOVER_PLAY_SECONDS" --select 1 --select-delay 2 >"$CLIENT_LOG" 2>&1 &
client_pid=$!

wait_for "$CLIENT_LOG" "^SERVERINFO.*map=maps/$A_MAP.bsp" "$STEP_TIMEOUT_SECONDS" \
	&& pass "signon #1 served by origin A ($A_MAP)" || { fail "no signon #1 on A"; cat "$CLIENT_LOG"; exit 1; }

# ---- 1. /server interactive menu self-redirect A -> B ----
echo "=== (1) /server menu: client opens the menu and selects key 1 -> Bounce Arena (B)"
t0="$(date +%s%3N)"
if wait_for "$CLIENT_LOG" "^SERVERINFO.*map=maps/$B_MAP.bsp" "$STEP_TIMEOUT_SECONDS"; then
	t1="$(date +%s%3N)"; latency=$((t1 - t0))
	pass "/server menu selection moved the player to B ($B_MAP) seamlessly (~${latency}ms after opening the menu)"
	grep -q "^SAY " "$CLIENT_LOG" && pass "client opened the /server menu (chat command intercepted server-side)"
	grep -q "^MENUSELECT 1" "$CLIENT_LOG" && pass "client answered the menu with menuselect"
	grep -q "showing /server menu to $PLAYER_NAME" "$RUN_DIR/server-A.log" \
		&& pass "origin A sent the ShowMenu user message" \
		|| echo "NOTE: ShowMenu server line not captured (buffered/DPrintf); client reaching B is authoritative"
	grep -q "^SERVER_PRINT.*Redirecting you to $DISPLAY_ADDR" "$CLIENT_LOG" \
		&& pass "redirect notice showed the display address ($DISPLAY_ADDR), not the forward address" \
		|| fail "redirect notice did not show the display address ($DISPLAY_ADDR)"
	grep -qE "^SERVER_PRINT.*Redirecting you to $BIND_IP:$B_PORT([^0-9]|$)" "$CLIENT_LOG" \
		&& fail "redirect notice leaked the forward loopback address instead of the display address" \
		|| pass "forward loopback address was not shown to the player"
	grep -q "told $BIND_IP:$B_PORT to adopt" "$RUN_DIR/server-A.log" \
		&& pass "origin A seqadopted to the forward address ($BIND_IP:$B_PORT), not the display" \
		|| echo "NOTE: adopt server line not captured (buffered); client reaching B via forward is authoritative"
else
	fail "/server menu never moved the player to B"; cat "$CLIENT_LOG"
fi

# ---- 2. route-back / one connection: operator on B re-points to C via A ----
echo "=== (2) route-back: operator runs sv_redirect on B (player only forwarded there) -> re-point to C"
console "sv_redirect $PLAYER_NAME $BIND_IP:$C_PORT" B
if wait_for "$CLIENT_LOG" "^SERVERINFO.*map=maps/$C_MAP.bsp" "$STEP_TIMEOUT_SECONDS"; then
	pass "request on B routed back to origin A, which re-pointed its single forward to C ($C_MAP)"
else
	fail "route-back did not land the player on C"
fi
grep -q "routed the request to its origin\|routed request -> re-pointing" "$RUN_DIR/server-A.log" "$RUN_DIR/server-B.log" \
	&& pass "route-back was logged (B -> A control message)" \
	|| echo "NOTE: route-back console line not captured (buffered); client-side signon #3 above is authoritative"
chal="$(grep -c "^CHALLENGE" "$CLIENT_LOG" || true)"
[ "$chal" -eq 1 ] && pass "still a single client handshake across both hops (one connection, no re-connect prompt)" \
	|| fail "client ran $chal handshakes across the two hops (expected 1)"

# ---- 3. destination changelevel on C ----
echo "=== (3) destination changelevel: C runs 'changelevel $C_MAP2' (forwarded player rides it)"
before="$(count_serverinfos)"
console "changelevel $C_MAP2" C
if wait_for "$CLIENT_LOG" "^SERVERINFO.*map=maps/$C_MAP2.bsp" "$STEP_TIMEOUT_SECONDS"; then
	pass "forwarded player rode C's changelevel to $C_MAP2 (new signon over the adopted sequence space)"
else
	fail "forwarded player did not survive C's changelevel"
fi
grep -q "^SERVER_DISCONNECT" "$CLIENT_LOG" && fail "C's changelevel disconnected the player" \
	|| pass "no disconnect across C's changelevel"

# From here the client has its 4 expected signons and enters its sustain window on C ($C_MAP2).
wait_for "$CLIENT_LOG" "^SERVERINFO.*map=maps/$C_MAP2.bsp" 2 || true
acked_before="$(grep -c "^MOVE_ACKED\|clc_move" "$CLIENT_LOG" 2>/dev/null || echo 0)"

# ---- 4. origin changelevel on A (must be invisible to the forwarded player) ----
echo "=== (4) origin changelevel: A (only the forwarder) runs 'changelevel $A_MAP2' -- must be invisible"
sleep 2
count_pre="$(count_serverinfos)"
console "changelevel $A_MAP2" A
sleep 6
count_post="$(count_serverinfos)"
if [ "$count_post" -eq "$count_pre" ]; then
	pass "A's changelevel produced NO new signon for the forwarded player (stayed $count_post; A sent it nothing)"
else
	fail "A's changelevel leaked a signon to the forwarded player (before=$count_pre after=$count_post)"
fi
if grep -qE "map=maps/$A_MAP2.bsp" "$CLIENT_LOG"; then
	fail "the forwarded player received A's new map ($A_MAP2) -- origin changelevel was NOT invisible"
else
	pass "the forwarded player never received A's new map ($A_MAP2)"
fi
grep -q "^SERVER_DISCONNECT" "$CLIENT_LOG" && fail "A's changelevel disconnected the forwarded player" \
	|| pass "forwarded player stayed connected through A's changelevel"

echo "=== let the client finish its sustain window on C"
if wait "$client_pid"; then pass "synthetic client finished cleanly"; else fail "synthetic client exited with an error"; fi

echo "=== final assertions"
done_line="$(grep "^DONE" "$CLIENT_LOG" | tail -1)"; echo "    $done_line"
grep -q "^SERVER_DISCONNECT" "$CLIENT_LOG" && fail "client received a disconnect" || pass "no disconnect across the whole mesh session"
frag="$(sed -n 's/.*fragment_stalls=\([0-9]*\).*/\1/p' <<<"$done_line")"
[ "${frag:-1}" -eq 0 ] && pass "no fragment stall across any hop or changelevel" || fail "fragment stall(s)=$frag"
moves="$(sed -n 's/.*moves_acked=\([0-9]*\).*/\1/p' <<<"$done_line")"
[ "${moves:-0}" -gt 0 ] && pass "destination C acknowledged $moves clc_move packets (gameplay flowed after A's changelevel)" || fail "C never acked a move"
grep -q "^ASSERT-OK" "$CLIENT_LOG" && pass "sustained two-way gameplay flowed (acks advancing, no badread)" \
	|| { fail "no sustained-gameplay confirmation"; grep "^ASSERT-FAIL" "$CLIENT_LOG" | sed 's/^/    /' || true; }

echo; echo "=== client events"; cat "$CLIENT_LOG"; echo "=== run dir: $RUN_DIR"
if [ "$failures" -ne 0 ]; then echo "RESULT: FAILED ($failures failed checks)"; exit 1; fi
echo "RESULT: PASSED"
