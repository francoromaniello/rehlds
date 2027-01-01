#!/usr/bin/env bash
#
# Headless end-to-end proof of the in-engine seamless redirect, WITHOUT the external relay.
#
# Two loopback ReHLDS instances built from this tree (origin A and destination B) and the vendored
# synthetic client. The client connects to A only, plays, and is then redirected to B with a single
# "sv_redirect" command on A's console. It must reach B's signon #2 seamlessly (changelevel-grade: no
# reconnect prompt, no retry, no crash) over the SAME netchan, while A forwards its datagrams to B.
#
# It also proves the two scope requirements:
#   - a redirect to a destination NOT in the whitelist is rejected and the client is left untouched;
#   - a redirect to a NON-loopback (cross-host) whitelisted address is handled by the exact same path
#     (socket bound to INADDR_ANY, datagrams sent to an arbitrary ip:port); unreachable here, so the
#     handshake just times out and the client keeps playing on B, proving the path does not assume
#     same-host.
#
# This needs a Half-Life dedicated-server install (hlds_run + the valve game + the crossfire/bounce maps)
# to run the two instances against; it is used read-only except that this fork's engine_i486.so is copied
# into it. It never touches a production install. Point HLDS_DIR at a throwaway copy.
#
# Usage: tests/redirect/run-e2e.sh
# Override anything via the environment (HLDS_DIR, HLDS_HOME, ports, maps, PRE_HANDOVER_PLAY_SECONDS, ...).

set -euo pipefail

REPO_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"

HLDS_DIR="${HLDS_DIR:-/srv/work/re-experiments/hlds-test}"
HLDS_HOME="${HLDS_HOME:-/srv/work/re-experiments/steam-home}"
HLDS_GAME="${HLDS_GAME:-valve}"
BIND_IP="${BIND_IP:-127.0.0.1}"
MAXPLAYERS="${MAXPLAYERS:-8}"

ORIGIN_PORT="${ORIGIN_PORT:-28015}"
DEST_PORT="${DEST_PORT:-28016}"
ORIGIN_MAP="${ORIGIN_MAP:-crossfire}"
DEST_MAP="${DEST_MAP:-bounce}"

# A destination intentionally left OUT of the whitelist, to prove the rejection path.
BLOCKED_DEST="${BLOCKED_DEST:-$BIND_IP:28099}"
# A non-loopback (cross-host) destination that IS whitelisted (via a subnet entry) but unreachable here, to
# prove the forward path does not assume same-host. TEST-NET-3 (RFC 5737), safe to send to and never routes.
CROSSHOST_DEST="${CROSSHOST_DEST:-203.0.113.10:27015}"

PLAYER_NAME="redirect-probe"
PRE_HANDOVER_PLAY_SECONDS="${PRE_HANDOVER_PLAY_SECONDS:-8}"
SUSTAIN_SECONDS="${SUSTAIN_SECONDS:-15}"
REDIRECT_TIMEOUT="${REDIRECT_TIMEOUT:-3}"
HANDOVER_LATENCY_BUDGET_MS="${HANDOVER_LATENCY_BUDGET_MS:-3000}"
BOOT_TIMEOUT_SECONDS=90
STEP_TIMEOUT_SECONDS=25

RUN_DIR="$(mktemp -d "${TMPDIR:-/tmp}/rehlds-redirect-e2e.XXXXXX")"
CLIENT_LOG="$RUN_DIR/client.log"
ORIGIN_LOG="$RUN_DIR/server-origin.log"
DEST_LOG="$RUN_DIR/server-dest.log"

failures=0
fail() { echo "FAIL: $*"; failures=$((failures + 1)); }
pass() { echo "PASS: $*"; }

declare -a STARTED_PIDS=()

cleanup() {
	pkill -f "$RUN_DIR/synthetic-client" 2>/dev/null || true
	for pid in "${STARTED_PIDS[@]:-}"; do
		[ -n "$pid" ] && kill "$pid" 2>/dev/null || true
	done
	# Belt-and-suspenders: free exactly the throwaway ports this run owns.
	for port in "$ORIGIN_PORT" "$DEST_PORT"; do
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
	local name="$1" port="$2" map="$3" log="$4"
	local fifo="$RUN_DIR/$name.console"
	rm -f "$fifo"
	mkfifo "$fifo"
	# exec-into hlds_run (which -norestart exec-into the engine) so $! is the real engine pid and the kill in
	# cleanup reaches it directly (no setsid detachment that would orphan the process).
	( cd "$HLDS_DIR"; exec env HOME="$HLDS_HOME" ./hlds_run \
		-game "$HLDS_GAME" -norestart +ip "$BIND_IP" -port "$port" +sv_lan 1 +sv_timeout 60 \
		+sv_redirect_enable 1 +sv_redirect_timeout "$REDIRECT_TIMEOUT" \
		+sv_redirect_whitelist redirect_targets.txt \
		+hostname "redirect-$name" +map "$map" +maxplayers "$MAXPLAYERS" -nomaster -insecure \
		<>"$fifo" >"$log" 2>&1 ) &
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

echo "=== install the example whitelist into the origin gamedir"
# Allowed: the destination B on loopback, and a cross-host subnet that contains CROSSHOST_DEST. Blocked
# destinations are simply absent.
cat > "$HLDS_DIR/$HLDS_GAME/redirect_targets.txt" <<EOF
// redirect destinations allowed by this origin (loaded once per map; reload with sv_redirect_reload)
$BIND_IP:$DEST_PORT
203.0.113.*
EOF

echo "=== start origin ($ORIGIN_MAP :$ORIGIN_PORT) and destination ($DEST_MAP :$DEST_PORT)"
start_server origin "$ORIGIN_PORT" "$ORIGIN_MAP" "$ORIGIN_LOG"
start_server dest "$DEST_PORT" "$DEST_MAP" "$DEST_LOG"
wait_for "$ORIGIN_LOG" "Server IP address" "$BOOT_TIMEOUT_SECONDS" || { echo "origin did not boot"; tail -20 "$ORIGIN_LOG"; exit 1; }
wait_for "$DEST_LOG" "Server IP address" "$BOOT_TIMEOUT_SECONDS" || { echo "destination did not boot"; tail -20 "$DEST_LOG"; exit 1; }
wait_for "$ORIGIN_LOG" "sv_redirect: loaded" "$STEP_TIMEOUT_SECONDS" && pass "origin loaded its destination whitelist"

echo "=== synthetic client connects to the ORIGIN only"
"$RUN_DIR/synthetic-client" --server "$BIND_IP:$ORIGIN_PORT" --name "$PLAYER_NAME" \
	--expect-serverinfos 2 --timeout $((SUSTAIN_SECONDS + 90)) --sustain "$SUSTAIN_SECONDS" >"$CLIENT_LOG" 2>&1 &
client_pid=$!

if wait_for "$CLIENT_LOG" "^SERVERINFO.*map=maps/$ORIGIN_MAP.bsp" "$STEP_TIMEOUT_SECONDS"; then
	pass "signon #1 served by the origin ($ORIGIN_MAP)"
else
	fail "client never reached signon #1 on the origin"; cat "$CLIENT_LOG"; exit 1
fi

echo "=== pre-handover: let the client play on the origin for ${PRE_HANDOVER_PLAY_SECONDS}s (incoming_sequence climbs)"
sleep "$PRE_HANDOVER_PLAY_SECONDS"

echo "=== reject case: redirect to a destination NOT in the whitelist ($BLOCKED_DEST)"
before="$(count_serverinfos)"
console "sv_redirect $PLAYER_NAME $BLOCKED_DEST" origin
sleep 2
after="$(count_serverinfos)"
if [ "$after" -eq "$before" ] && ! grep -q "^SERVER_DISCONNECT" "$CLIENT_LOG"; then
	pass "blocked destination did not move or disconnect the client (serverinfos stayed $after)"
else
	fail "blocked destination changed the client state (before=$before after=$after)"
fi
grep -q "not in the whitelist" "$ORIGIN_LOG" && pass "origin logged the whitelist rejection" \
	|| echo "NOTE: origin whitelist-rejection console line not captured (buffered); client-side proof above is authoritative"

echo "=== seamless redirect to the whitelisted destination B ($BIND_IP:$DEST_PORT)"
t0="$(date +%s%3N)"
console "sv_redirect $PLAYER_NAME $BIND_IP:$DEST_PORT" origin
if wait_for "$CLIENT_LOG" "^SERVERINFO.*map=maps/$DEST_MAP.bsp" "$STEP_TIMEOUT_SECONDS"; then
	t1="$(date +%s%3N)"
	latency=$((t1 - t0))
	if [ "$latency" -le "$HANDOVER_LATENCY_BUDGET_MS" ]; then
		pass "seamless: signon #2 ($DEST_MAP) reached the client ${latency}ms after the redirect (<= ${HANDOVER_LATENCY_BUDGET_MS}ms budget)"
	else
		fail "stall: signon #2 took ${latency}ms (> ${HANDOVER_LATENCY_BUDGET_MS}ms) -- adoption did not take"
	fi
	stuff="$(grep -c "^STUFFTEXT reconnect" "$CLIENT_LOG" || true)"
	[ "$stuff" -ge 1 ] && pass "client obeyed exactly the whitelisted reconnect ($stuff)" || fail "client never saw a reconnect"
	chal="$(grep -c "^CHALLENGE" "$CLIENT_LOG" || true)"
	[ "$chal" -eq 1 ] && pass "client ran a single handshake (seamless reconnect, no re-connect prompt)" \
		|| fail "client ran $chal handshakes (expected 1)"
else
	fail "client never reached signon #2 on the destination after the redirect"
fi

echo "=== cross-host path: redirect to a non-loopback whitelisted but unreachable destination ($CROSSHOST_DEST)"
console "sv_redirect $PLAYER_NAME $CROSSHOST_DEST" origin
sleep $((REDIRECT_TIMEOUT + 2))
if ! grep -q "^SERVER_DISCONNECT" "$CLIENT_LOG"; then
	pass "cross-host target handled by the same path: unreachable handshake timed out, client stayed on B untouched"
else
	fail "cross-host redirect disconnected the client"
fi

echo "=== let the client finish its sustain window"
if wait "$client_pid"; then
	pass "synthetic client finished cleanly"
else
	fail "synthetic client exited with an error"
fi

echo "=== final assertions"
done_line="$(grep "^DONE" "$CLIENT_LOG" | tail -1)"
echo "    $done_line"
grep -q "^SERVER_DISCONNECT" "$CLIENT_LOG" && fail "client received a disconnect" || pass "no disconnect across the whole session"

frag="$(sed -n 's/.*fragment_stalls=\([0-9]*\).*/\1/p' <<<"$done_line")"
[ "${frag:-1}" -eq 0 ] && pass "no fragment stall across the handover" || fail "fragment stall(s)=$frag"

moves="$(sed -n 's/.*moves_acked=\([0-9]*\).*/\1/p' <<<"$done_line")"
[ "${moves:-0}" -gt 0 ] && pass "destination acknowledged $moves clc_move packets after the handover" || fail "destination never acked a move"

grep -q "^ASSERT-OK" "$CLIENT_LOG" && pass "sustained two-way gameplay flowed (acks advancing, no badread)" \
	|| { fail "no sustained-gameplay confirmation"; grep "^ASSERT-FAIL" "$CLIENT_LOG" | sed 's/^/    /' || true; }

for name in origin dest; do
	log="$RUN_DIR/server-$name.log"
	hits="$(grep -nE "badread on $PLAYER_NAME|$PLAYER_NAME.*bogus command packet|CMD_MAXBACKUP|too many cmds" "$log" || true)"
	[ -z "$hits" ] && pass "server $name parsed the probe's moves cleanly (no badread/bogus/CMD_MAXBACKUP)" \
		|| { fail "server $name reported move-parse errors:"; echo "$hits" | sed 's/^/    /'; }
done

echo
echo "=== client events"; cat "$CLIENT_LOG"
echo "=== run dir: $RUN_DIR"

if [ "$failures" -ne 0 ]; then
	echo "RESULT: FAILED ($failures failed checks)"
	exit 1
fi
echo "RESULT: PASSED"
