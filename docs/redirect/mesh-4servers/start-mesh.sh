#!/usr/bin/env bash
#
# Boot a 4-server redirect mesh on one host (ports 27015-27018) for a demo.
#
# Prerequisites:
#   - A ReHLDS install built from this fork (engine_i486.so from this tree in place).
#   - Four game directories, one per instance, each already containing its own
#     redirect_targets.txt (copied from redirect_targets_<N>.txt here) and a
#     server.cfg that includes server_<N>.cfg.
#   - 32-bit runtime libs installed (see README.md).
#
# This is a convenience launcher for a local demo. In production, run each
# instance under your process manager (systemd, supervisor, ...) the same way
# you already run HLDS, just adding the three cvars from server_<N>.cfg.

set -euo pipefail

# ---- EDIT THESE ----
HLDS_DIR="${HLDS_DIR:-/path/to/your/hlds}"      # dir with hlds_run + engine_i486.so
GAME="${GAME:-cstrike}"                          # cstrike (Counter-Strike 1.6)
MAXPLAYERS="${MAXPLAYERS:-16}"
# One gamedir per instance (so each has its own redirect_targets.txt + server.cfg).
# For the simplest demo these can all be the same dir IF you only need one shared
# whitelist; a real mesh wants per-instance gamedirs. Edit to taste.
BIND_IP="${BIND_IP:-0.0.0.0}"
# --------------------

declare -A PORT=( [A]=27015 [B]=27016 [C]=27017 [D]=27018 )
declare -A MAP=(  [A]=de_dust2 [B]=de_aztec [C]=de_inferno [D]=de_nuke )

if [ ! -x "$HLDS_DIR/hlds_run" ]; then
	echo "Set HLDS_DIR to your ReHLDS install (no hlds_run at $HLDS_DIR)." >&2
	exit 1
fi

pids=()
cleanup() { for p in "${pids[@]:-}"; do kill "$p" 2>/dev/null || true; done; }
trap cleanup EXIT INT TERM

for N in A B C D; do
	echo "Starting server $N on ${BIND_IP}:${PORT[$N]} (map ${MAP[$N]})"
	( cd "$HLDS_DIR"; exec ./hlds_run -game "$GAME" -norestart \
		+ip "$BIND_IP" -port "${PORT[$N]}" \
		+map "${MAP[$N]}" +maxplayers "$MAXPLAYERS" \
		+exec server.cfg ) &
	pids+=("$!")
	sleep 1
done

echo "Mesh up on ports ${PORT[A]}-${PORT[D]}. Ctrl-C to stop all."
wait
