# 4-server redirect mesh (ports 27015-27018)

A ready-to-use example of four ReHLDS instances on one host, all running this
fork, fully interconnected: a player on any of them can open the in-game
`/server` menu and jump to any of the other three, seamlessly, with no reconnect
prompt and nothing installed on the client.

This directory ships, for each server `A`..`D`:

- `redirect_targets_<N>.txt` -- that server's destination list (the other three,
  each with a friendly name). This is BOTH the security whitelist and the
  `/server` menu.
- `server_<N>.cfg` -- a minimal `server.cfg` fragment that turns the feature on.

and one helper:

- `start-mesh.sh` -- boots all four from a single ReHLDS install for a local
  demo. Edit the paths at the top first.

## Layout

| Server | Port  | Lists (menu) |
|--------|-------|--------------|
| A      | 27015 | B, C, D      |
| B      | 27016 | A, C, D      |
| C      | 27017 | A, B, D      |
| D      | 27018 | A, B, D (+A) |

All four use `127.0.0.1` here because they share a host. For a cross-host mesh,
replace `127.0.0.1` in each `redirect_targets_*.txt` with the real IPs; nothing
else changes (the forwarder binds `INADDR_ANY`, so it routes to any address).

## Install (same-host demo)

For each instance you need its own game directory (so each can hold its own
`redirect_targets_*.txt` and `server.cfg`). The simplest layout is four copies
of the `valve/` (or `cstrike/`) gamedir, or four separate installs. Then, per
instance `N`:

1. Copy `redirect_targets_<N>.txt` into that instance's gamedir as
   `redirect_targets.txt`.
2. Append `server_<N>.cfg` to that instance's `server.cfg` (or copy it in).

Then run `./start-mesh.sh` (after editing its paths), or start each instance by
hand as shown in `start-mesh.sh`.

## Host requirements (32-bit engine)

The GoldSrc engine is 32-bit i386 (`engine_i486.so`). On a 64-bit Linux VPS you
must install the 32-bit C/C++ runtime, or the server will not start:

- Debian/Ubuntu: `dpkg --add-architecture i386 && apt-get update && apt-get install -y libc6:i386 libstdc++6:i386 zlib1g:i386`
- RHEL/Alma/Rocky: `yum install -y glibc.i686 libstdc++.i686 zlib.i686`

Steam's `steamclient.so`/`libsteam_api.so` that ship with HLDS are also 32-bit;
keep them next to the binary as in a normal HLDS install.

## How a redirect behaves across the mesh

- A player's REAL ORIGIN (the server their game is actually connected to) owns a
  single forward connection for them. Every hop -- operator `sv_redirect`, a
  `/server` pick, or a request made on a server where they are only forwarded in
  -- RE-POINTS that one forward. It never chains and never opens a second
  connection.
- A `changelevel` on the destination is seamless (the player rides it like a
  normal map change). A `changelevel` on the origin is invisible to a forwarded
  player (the origin keeps forwarding; it does not send them its own new map).
- Known limitation: because the origin stays in the path as the forwarder, if
  the ORIGIN process restarts or crashes, its forwarded players drop. Only map
  changes are transparent. See `../../REDIRECT.md`.
