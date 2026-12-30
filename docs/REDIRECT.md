# Seamless player redirect (in-engine)

This fork can move an already-connected native Half-Life/Counter-Strike 1.6
client from one server to another **seamlessly** -- the same way a `changelevel`
feels, with no reconnect prompt, no password re-entry, and **nothing installed
on the client** -- driven entirely by the server. There is no external relay or
proxy: the capability lives inside ReHLDS.

It works under `cl_filterstuffcmd 1` (the retail default that blocks stuffed
`connect`/`retry`), same-host or cross-host, as long as **both** the origin and
the destination run this fork.

The feature is **off by default**. With `sv_redirect_enable 0` the engine
behaves byte-for-byte like stock ReHLDS.

---

## 1. Quick start for server operators

You do not need to be a programmer. Three steps:

1. **Turn it on.** In your `server.cfg`:

   ```
   sv_redirect_enable 1
   sv_redirect_whitelist "redirect_targets.txt"
   sv_redirect_timeout 10
   ```

2. **List the servers you allow.** Create `redirect_targets.txt` in your game
   directory (next to `maps/` and `server.cfg`, e.g. `cstrike/` or `valve/`).
   One destination per line, optional friendly name:

   ```
   192.0.2.10:27015    Dust2 24/7
   192.0.2.10:27016    Surf Beginner
   203.0.113.5:27015   Retro Pub
   ```

   A copy you can edit is in `docs/redirect/redirect_targets.example.txt`. The
   file is read once when a map starts; after editing it run `sv_redirect_reload`
   on the console (or change the map).

   If several of your servers run on the **same machine**, forward to
   `127.0.0.1:<port>` and add your public IP as a display address so players
   still see it (`127.0.0.1:27016  203.0.113.10:27016  Aztec`); see "Whitelist
   file format" below.

3. **Use it.**
   - Players type `/server` (or `/servers`) in chat to open a menu of the
     servers above and press a number to jump.
   - Operators can move anyone from the console:
     `sv_redirect <#userid | name | all> <ip:port>`.

A full 4-server example (ports 27015-27018, each wired to the other three) is in
`docs/redirect/mesh-4servers/`.

### Host requirements

The GoldSrc engine is 32-bit i386 (`engine_i486.so`). On a 64-bit Linux VPS,
install the 32-bit runtime or the server will not start:

- Debian/Ubuntu: `dpkg --add-architecture i386 && apt-get update && apt-get install -y libc6:i386 libstdc++6:i386 zlib1g:i386`
- RHEL/Alma/Rocky: `yum install -y glibc.i686 libstdc++.i686 zlib.i686`

---

## 2. Cvars and commands

### Cvars

| Cvar                   | Default               | Meaning |
|------------------------|-----------------------|---------|
| `sv_redirect_enable`   | `0`                   | Master switch. `0` = feature fully inert, stock behaviour. `1` = enabled. |
| `sv_redirect_whitelist`| `redirect_targets.txt`| File (in the gamedir) listing allowed destinations / menu entries. |
| `sv_redirect_timeout`  | `10`                  | Seconds to wait for the destination handshake and for the client to come back after the injected reconnect before giving up and dropping the player. |
| `sv_redirect_release`  | `1`                   | Proactively free the slot a player leaves behind on a destination (on a re-point, or when the origin tears their forward down) instead of waiting for that server's `sv_timeout`. `1` = release immediately once the player has moved; `0` = leave the old slot to time out on its own. See "Freeing the slot the player left behind" below. |
| `sv_redirect_offload_anchor` | `1`             | Stop the origin from holding a playable `client_t` slot just to anchor a forwarded-away player. Once a handover is confirmed, the forward is migrated into a standalone **relay session** (held outside the player array) and the origin's `client_t` slot is freed -- without closing the forward socket or disconnecting the player. The player then no longer counts in `maxplayers` / `status` / A2S on the origin, and that playable slot becomes available to a new real player, while the origin keeps relaying both ways. `0` = keep the forward anchored in the `client_t` slot (pre-offload behaviour). See "Offloading the origin anchor" below. |
| `sv_redirect_max_sessions` | `32`              | How many offloaded relay sessions this origin may hold at once (clamped to a compile-time ceiling of `REDIRECT_SESSION_POOL_MAX` = 128). When the pool is full the origin keeps the next player anchored in its `client_t` slot instead (best-effort offload). |
| `sv_redirect_session_timeout` | `60`           | Seconds a relay session may go without any datagram from its real client before it is assumed gone and torn down (forward socket closed, current destination released). Mirrors `sv_timeout` for an ordinary client; the relayed player is otherwise never subject to `sv_timeout` on the origin. |

The legacy `sv_relay_seqadopt` cvar (used by the earlier external-relay PoC)
still exists and still gates the `seqadopt` connectionless command. It is kept
separate for backward compatibility; the integrated feature does **not** require
it -- `sv_redirect_enable 1` is sufficient, and when the feature is on the
engine also accepts `seqadopt` so a modified destination can adopt the client's
sequence space. Leave `sv_relay_seqadopt` at `0` unless you are still driving the
old relay.

### Commands

- `sv_redirect <#userid | name | all> <ip:port>` -- console/operator command.
  Targets a player by `#userid`, by name, or `all`. The destination must match
  the whitelist or the request is refused and the player is left untouched.
- `sv_redirect_reload` -- reload the whitelist file without a map change.
- `/server`, `/servers` -- player chat commands. Same thing: open the
  interactive redirect menu (see below).

### The `/server` menu

Typing `/server` sends the player a native GoldSrc **ShowMenu** user message --
the same mechanism AMXModX text menus use, which the retail client renders with
no client-side mod. The player presses a number key; the client replies with
`menuselect <n>`, which the engine turns into a redirect. Keys `1`..`8` are
destinations, `9` is "Next" when the list is paginated, `0` exits.

Only whitelist lines that are a **concrete address (exact IP + exact port) with a
friendly name** appear as menu choices. Wildcard or port-less lines are security
rules only (they bound what an operator's `sv_redirect` may target) and are never
shown in the menu.

### Whitelist file format

```
<forward address>[:port]   [display address]   [friendly name]
```

| Pattern              | Matches                                   | In `/server` menu? |
|----------------------|-------------------------------------------|--------------------|
| `1.2.3.4:27015`      | exactly that IP and port                  | yes, if named      |
| `1.2.3.4`            | that IP, **any** port                     | no (no exact port) |
| `1.2.3.*`            | a whole `/24`, any port                   | no (wildcard)      |
| `1.2.*.*`            | a whole `/16`, any port                   | no                 |
| `0.0.0.0` / `*.*.*.*`| **any** IP, any port                      | no                 |
| `0.0.0.0:27015`      | any IP, only port 27015                   | no                 |

`//` and `#` start comments; blank lines are ignored.

**Forward vs display address.** The first address is the **forward** address:
the only one that is validated and that players are actually sent to. An
optional second address is a **display** address, shown in the `/server` menu
and the "Redirecting you to ..." notice instead of the forward address; it is
cosmetic and is never validated or connected to. A token counts as the display
address only if it looks like an address (starts with a digit and contains a
dot); otherwise it is taken as the start of the friendly name, so the old
`<address> <name>` format keeps working unchanged.

The display address exists for the same-host case: forwarding to this machine's
own public IP can fail to complete the return path (NAT hairpin, or the public
IP resolving back to loopback), while a forward to `127.0.0.1` lands reliably.
So you forward to loopback but show the public IP:

```
127.0.0.1:27016   203.0.113.10:27016   Aztec
```

Players see `203.0.113.10:27016`; the engine validates and forwards to
`127.0.0.1:27016`.

---

## 3. How it works (protocol mechanics)

### The constraint: `cl_filterstuffcmd 1`

The retail client, with the default `cl_filterstuffcmd 1`, only honours a
**stuffed `reconnect`**; stuffed `connect` and `retry` are filtered out. So the
server cannot tell the client "go talk to server B at this address". The only
move available is `reconnect`, which re-signons the client **on the same
connection it already has**.

### The model: origin-as-forwarder

Because the client will only ever keep talking to the address it is already
connected to (the origin), the origin stays in the path and **forwards packets**:

1. The origin opens one dedicated UDP socket per redirected player (bound to
   `INADDR_ANY`, so it works same-host and cross-host, never assuming loopback).
2. The origin performs the destination's connection handshake on the player's
   behalf over that socket (it replays the player's stored `connect` packet with
   the destination's fresh challenge spliced in).
3. The origin tells the destination to **adopt** the player's current netchan
   sequence counters (see below), then injects a single whitelisted `reconnect`
   stufftext to the client.
4. The client runs `Netchan_Clear` (which keeps its sequence counters) and
   re-signons -- its `new` goes to the origin, which now **forwards** the
   player's datagrams to the destination and the destination's datagrams back to
   the client, byte-for-byte, until the player disconnects.

The client's address never changes from its point of view; it keeps talking to
the origin the entire time.

### Why sequence adoption is mandatory

A GoldSrc netchan has a single, continuous sequence space per client:
`incoming_sequence`, `outgoing_sequence`, and the reliable toggle bits. The
client drops any packet whose sequence is `<= incoming_sequence`, and -- crucially
-- the inner `clc_move` block is CRC'd and `COM_Munge2`'d with the **full**
packet sequence number. So the client-to-server stream can only be forwarded
unchanged if the destination continues the **same** sequence space.

A fresh connect runs `Netchan_Setup`, which **zeroes** the counters -- that would
desync the forwarded client instantly. A `reconnect` over the existing netchan
runs only `Netchan_Clear`, which preserves the counters; that is exactly why a
real `changelevel` is seamless. The destination must therefore **adopt** the
client's live counters instead of starting from zero. That is what the
`seqadopt <in> <out> <reliable_in_bit> <reliable_bit>` connectionless command
does. Because the origin owns the real counters, it hands the destination exact
values (no estimation).

Without adoption the client sits discarding the destination's low-sequence
packets and only recovers after its sequence counter happens to climb past the
gap -- a visible **35-58 second** stall before `cl_timeout`. With adoption the
handover completes in about a second.

### One connection per player (multi-hop)

A player's **real origin** -- the server where their actual UDP socket terminates
-- owns exactly one forward socket for them. Every subsequent redirect
**re-points** that single socket:

- `A -> B`, then `A -> C` becomes `A -> C` directly. The forward is never
  chained (`A -> B -> C`) and a second connection is never opened.
- A redirect requested on a server where the player is only **forwarded in** (so
  that server is a destination, not the real origin) is **routed back** to the
  real origin via a `redirectback <ip:port>` control message on the same forward
  socket. The origin validates it against its own whitelist and re-points. This
  keeps the "one connection per player" invariant no matter where the request
  originates (operator console on any server, or the player's own `/server`).

The destination records who forwarded a player in (the origin's forward-socket
address) when it processes `seqadopt`, so it knows where to send `redirectback`.

### Data path after a handover (who the client talks to)

This was nailed down deterministically on the loopback mesh (origin instrumented
to print `net_from` on every `seqadopt`), because the exact post-handover path
decides how slots must be freed:

- **The real client always talks to its origin.** `reconnect` re-signons the
  client *on the connection it already has*; it never changes the client's server
  address. Across any number of hops the client keeps sending its netchan to the
  origin, and the origin relays to whatever destination is current.
- **Every destination sees the player from the origin's one forward socket.**
  On a 4-hop run `A -> B -> C -> D` all three destinations adopted the player
  from the *same* source `127.0.0.1:NNNNN` -- the single forward socket the origin
  opened on the first hop and re-points on each later hop.
- **The origin is therefore a permanent packet entry point.** The client cannot
  be moved off it, so every datagram in both directions passes through the origin
  for the whole session. What the origin must *not* do is close the forward socket
  or the relay bookkeeping -- doing so kills the session. Whether that relay state
  needs to live inside a playable `client_t` slot is a separate question, answered
  by anchor offload below. (An origin that appears to "time out" in a mesh is
  really a *left-behind destination* on a low port, not the relay -- see below.)

### Offloading the origin anchor (`sv_redirect_offload_anchor`, default on)

Keeping the relay inside a `client_t` slot made the origin hold a full, **counted
and playable** player slot for someone who is actually playing on a destination:
a player hopping `A -> B -> C` occupies the destination they are on (correct) *and*
a permanent slot on the origin (`status`, A2S player count, `maxplayers`
accounting). For a popular hub origin that is a slot per forwarded-away player
that can never host a real player.

The relay does not, however, need a `client_t`. Everything the forward needs --
the client's `netadr`, the one forward socket, the current destination, the
seq-adoption tracker, the stored connect packet -- is self-contained origin-role
state (`redirect_forward_t`). Anchor offload moves exactly that out of the player
array into a **relay session** (`redirect_session_t`), a lightweight record held
in a pool outside `client_t` (sized by `sv_redirect_max_sessions`), and then frees
the `client_t` slot:

- **When.** On the confirmed-handover edge (`AWAIT_RECONNECT -> FORWARDING`, the
  first client packet that acks the reconnect injection -- the moment the client
  is demonstrably on the destination). `SV_Redirect_FilterClientPacket` calls
  `SV_Redirect_Offload`.
- **How the slot is freed without disconnecting the player.** The forward state is
  struct-copied into the session (socket and all), the slot's copy is neutralised
  (socket invalidated, state `IDLE`) so the normal redirect cleanup becomes a
  no-op, then `SV_Redirect_FreeClientSlot` (host.cpp) tears the `client_t` down:
  it notifies the mod (`pfnClientDisconnect`) and clears every engine slot field
  via the shared `SV_ClearClientSlotState` -- but, unlike `SV_DropClient`, it
  sends **nothing** to the peer. The player is mid-game on the destination and
  only reachable through the relay session; a `svc_disconnect` would end that
  session. The playable slot is now free for a new real player.
- **Inbound path for an offloaded player.** The real client keeps sending its
  netchan to the origin, but there is no longer a `client_t` to match it. At the
  top of `SV_ReadPackets`, before the connectionless / new-connection dispatch,
  `SV_Redirect_FilterSessionPacket` routes a datagram whose source matches a relay
  session's client address into the forwarder (relay to the current destination,
  refresh the seq tracker and the session's activity timestamp). A *connectionless*
  datagram from that source instead means the real client is re-establishing a
  direct connection (it left the destination), so the session is torn down and the
  packet falls through to normal handling.
- **Outbound and re-points.** `SV_Redirect_RunFrame` iterates relay sessions as
  well as player slots, draining each session's forward socket (destination ->
  client, sent straight to the session's client `netadr`) and driving re-point
  handshakes. `redirectback` and `redirect_release` work unchanged -- they key off
  the forward socket, which the session owns.
- **Session timeout.** The relayed player is never subject to the origin's
  `sv_timeout` (it has no `client_t`). Instead each session has its own
  `sv_redirect_session_timeout`: if the real client stops sending entirely, the
  session is torn down, the forward socket closed and the current destination
  released. A re-point the client never completes reverts to the destination it is
  still on rather than stranding a live player.
- **Fallback.** With `sv_redirect_offload_anchor 0`, or when the session pool is
  full, the forward stays anchored in the `client_t` slot exactly as before.

Measured on the loopback mesh: a single player forwarded `A -> B` drops the origin
`A` to **0** players within ~0.5 s of the handover while the player keeps playing
uninterrupted; with the player forwarded away, `A` still accepts a full
`maxplayers` of brand-new real players; and when the real client vanishes the
session times out and releases the destination. With the cvar `0` the same run
holds `A=1` (the anchor) for the whole session.

### Freeing the slot the player left behind

A handover only *adds* the player on the new destination; it does nothing to the
destination the player just left. Because the client no longer talks to that old
destination (it talks to the origin, which now relays elsewhere), the old
destination sees the player go quiet and would hold the slot until its own
`sv_timeout` (60-90 s). A single player bouncing `A -> B -> C -> D` thus pins one
slot on **every** server at once. Gated by `sv_redirect_release` (default on),
the origin frees those slots immediately with a `redirect_release` control
message, mirroring `redirectback`:

- **The message.** `redirect_release` is a connectionless packet the origin sends
  **from the player's forward socket** to a destination it is abandoning. No
  argument is needed: the destination sees it coming from exactly the peer
  address it adopted the player on (one forward socket per player), so it matches
  the orphaned slot by `netchan.remote_address == net_from` **and** `adoptedIn`,
  and `SV_DropClient`s only that client (benign reason `Redirected to another
  server`). It is never sent to the real client and does not touch the player's
  current connection.
- **On a re-point.** `SV_Redirect_BeginHandover` captures the destination being
  abandoned and holds it until the client is confirmed on the new destination --
  the `AWAIT_RECONNECT -> FORWARDING` transition in
  `SV_Redirect_FilterClientPacket`, i.e. the first client packet that acks the
  reconnect injection. Only then is `redirect_release` sent to the old
  destination, so the old slot is never dropped before the player has actually
  moved. (If several re-points pile up before the client moves, the older
  abandoned destinations -- which the client is certainly no longer on -- are
  released at once; only the immediately-previous one is deferred.)
- **On origin teardown.** `SV_Redirect_ClientCleanup` (the player disconnects) and
  the "did not reconnect / dropping" path both release the current destination
  (and any still-pending old one) before the forward socket closes.

Measured on the loopback mesh with `sv_timeout` forced to 90 s: the left-behind
slot drops to 0 in roughly 0.5-1 s after the player reaches the next server,
while the origin's anchor slot and the player's live session are untouched (no
disconnect). With `sv_redirect_release 0` the same run leaves `A=1 B=1 C=1 D=1`
for one player, the old timeout-only behaviour.

### Map changes

- **Destination `changelevel`:** the forwarded player rides it exactly like a
  normal client -- the destination sends its `reconnect`, the player re-signons
  over the adopted continuous sequence space, the origin forwards it all
  verbatim. Seamless, no desync.
- **Origin `changelevel`:** the origin is only the forwarder for a redirected
  player, not their gameplay server. The engine therefore **excludes forwarded
  players** from the origin's per-map client reset: it does not send them its own
  `serverinfo`/`reconnect`, does not reset their netchan, and preserves their
  forward socket and per-player state across the map load. The origin's map
  change is **invisible** to the forwarded player (apart from a brief pause while
  the origin loads, during which forwarding is suspended, like ordinary lag).

  This is possible because the forward state lives in a parallel array
  (`g_redirect[]`), **not** in the `client_t` slot that a changelevel resets.

- **Known limitation:** the origin stays in the packet path as the forwarder, so
  if the **origin process restarts or crashes**, its forwarded players drop.
  Only map changes are transparent; an origin restart is not solvable with this
  model.

---

## 4. Scope

- **In scope:** same-host and cross-host redirects where **both** ends run this
  fork. Any destination `ip:port`, local or remote.
- **Out of scope:** a destination running unmodified HLDS/stock ReHLDS (it cannot
  `seqadopt`, so the handover would stall). Any relay/proxy (there is none).

---

## 5. Technical findings and the stoppers we hit

These are the concrete problems solved while building this, kept for whoever
maintains it next.

1. **Stuffed `connect`/`retry` are filtered (`cl_filterstuffcmd 1`).**
   Confirmed on the real client (`Server tried to send invalid command:
   "retry"`). Only `reconnect` survives. This is *the* reason the origin must
   stay in the path and forward, rather than hand the client B's address.

2. **Two-sequence-space heap corruption.** An early bridge that let the client
   and destination run on different sequence spaces corrupted the client's
   netchan state (the munged `clc_move` CRC is computed over the full sequence).
   Fix: the destination adopts the client's exact sequence space; the
   client-to-server stream is forwarded byte-for-byte with zero offset.

3. **The `seqadopt` `'s'`-dispatch bug.** The connectionless `seqadopt` command
   collided with the single-byte Steam query early-return in
   `SV_ConnectionlessPacket` (`M2A_CHALLENGE == 's'` vs `"seqadopt"[0] == 's'`),
   so it was being swallowed. Fixed (commit `b69fcdf`) by dispatching `seqadopt`
   before that single-byte check.

4. **The ~35-58 s climb.** When adoption did not run, the client discarded the
   destination's low-sequence packets until its own counter climbed past the gap,
   producing a long stall before `cl_timeout`. Adoption removes it; handover is
   ~1 s.

5. **`/server` was reaching the game mod, not the engine.** A client's `say` is
   **not** an engine command -- `SV_ValidateClientCommand` rejects it and the
   engine dispatches it to the game module (`pfnClientCommand`), which needs a
   fully-spawned player. Hooking the engine's `Host_Say` (server-console say) was
   therefore a dead end for client chat. Fix: intercept at
   `SV_ParseStringCommand`, the engine boundary where every client `clc_stringcmd`
   arrives, before it is handed to the mod. `say`/`say_team` beginning with
   `/server` and `menuselect` are handled there; everything else falls through
   untouched.

6. **ShowMenu id must precede the menu.** The `ShowMenu` user message is
   registered once per map (in `SV_Redirect_LoadWhitelist`) so its id is part of
   every client's signon userreg before any menu is sent; otherwise the client
   would receive a menu with an unknown message id.

7. **Connect packet lost on reconnect ("no stored connect packet").** The
   forwarder replays the client's original `connect` datagram to the destination,
   so it has to keep a copy. It was first captured by reading the global
   `net_message` late inside `SV_ConnectClient_internal`. That worked on a fresh
   connect but failed on a **reconnect** (a player who had been redirected, then
   dropped -- e.g. by a map that kicks them, or an origin restart -- and
   reconnected): the reconnect path runs `pfnClientDisconnect` and the Steam
   disconnect notifications before that point, which can consume/overwrite
   `net_message`, so the capture stored nothing and every later redirect printed
   `sv_redirect: <player> has no stored connect packet; cannot redirect`. Fix:
   snapshot the raw datagram at the very **top** of `SV_ConnectClient_internal`
   (`SV_Redirect_StashConnectPacket`, before any disconnect/Steam call can touch
   `net_message`) and copy the snapshot into the slot once it is known
   (`SV_Redirect_CaptureConnect`). The capture now refreshes on every full
   (re)connection. The old message, which blamed "connected before the feature
   was enabled", was also corrected to state the real condition. Covered by
   `tests/redirect/run-e2e-reconnect.sh`. (Known, documented limitation: an
   origin **process** restart still drops its forwarded players, because the
   in-memory forward state is lost; they simply reconnect and can be redirected
   again.)

---

## 6. Files changed

### New

| File | Why |
|------|-----|
| `rehlds/engine/sv_redirect.h` | Public surface of the feature: cvar externs, the whitelist-entry struct, pure matcher helpers, and the engine integration hooks. |
| `rehlds/engine/sv_redirect.cpp` | The whole subsystem: whitelist parse/match (incl. the optional cosmetic display address), per-player forward socket + handshake + packet forwarding, multi-hop re-point, route-back control channel, proactive slot release (`redirect_release`), the `/server` ShowMenu + `menuselect` flow, connect-packet stash/capture, cvar/command registration, map-change exclusions via `IsForwarding`. The origin-role forward state is factored into `redirect_forward_t`, shared by the player-slot path (`redirect_client_t`) and the offloaded-anchor path (`redirect_session_t`, a pool outside the player array) through a single forwarder core (`SV_Redirect_ForwardInbound` / `SV_Redirect_PumpSocket`); anchor offload (`SV_Redirect_Offload`, `SV_Redirect_FilterSessionPacket`, relay-session frame + timeout) lives here. |
| `rehlds/unittests/redirect_tests.cpp` | Unit tests for the whitelist parser/matcher, the named-menu-option rule, and the forward-vs-display address parsing. |
| `tests/redirect/run-e2e.sh` | Minimal headless smoke: two loopback instances, client redirected A->B seamlessly by the in-process forwarder (no relay). |
| `tests/redirect/run-e2e-mesh.sh` | Fuller headless e2e (post-deploy): 4-instance mesh exercising `/server`, route-back/one-connection, destination changelevel, origin changelevel, and the forward-vs-display address. |
| `tests/redirect/run-e2e-reconnect.sh` | Regression e2e for the connect-packet re-capture fix: redirect, then a full client reconnect, then a second redirect must succeed. |
| `tests/redirect/run-e2e-slot-release.sh` | e2e for proactive slot release: a 4-server mesh (run with `sv_redirect_offload_anchor 0`) with `sv_timeout` forced high, asserting the slot on each server the player leaves frees within a couple of seconds (not at `sv_timeout`) while the origin's anchor slot and the live session are untouched. |
| `tests/redirect/run-e2e-anchor-offload.sh` | e2e for origin anchor offload: a 4-server mesh asserting that a forwarded-away player stops counting on the origin (origin drops to 0), that the origin then accepts a full `maxplayers` of brand-new real players, that multi-hop + re-point keep the origin at 0 with the player never disconnecting, and that a vanished client's relay session times out and releases its destination. Runs both ways via `OFFLOAD=1` (default) and `OFFLOAD=0` (fallback: origin keeps the anchor). |
| `tests/redirect/synthetic_client/` | Vendored headless native-protocol probe used by the e2e scripts. |
| `docs/REDIRECT.md` | This document. |
| `docs/redirect/redirect_targets.example.txt` | Commented example whitelist. |
| `docs/redirect/server-origin.cfg`, `server-destination.cfg` | Example `server.cfg` fragments. |
| `docs/redirect/mesh-4servers/` | Ready-to-use 4-server mesh config (per-server whitelists + cfgs + launcher + README). |

### Modified

| File | Change |
|------|--------|
| `rehlds/engine/sv_main.cpp` | Include the header; snapshot the connect packet at the top of `SV_ConnectClient` (`SV_Redirect_StashConnectPacket`) and store it once the slot is known (`SV_Redirect_CaptureConnect`), so it refreshes on every (re)connect; widen the `SV_SeqAdopt` gate to the feature cvar, log the adopting `net_from`, and record the forwarding origin (`SV_Redirect_MarkAdopted`); dispatch the `redirect_release` control message (`SV_Redirect_HandleReleaseCommand`) next to `seqadopt`; route offloaded-player datagrams to their relay session at the top of `SV_ReadPackets` (`SV_Redirect_FilterSessionPacket`) before the connectionless/new-connection dispatch; forward redirected client packets in `SV_ReadPackets`; pump the forwarder in `SV_Frame`; load the whitelist (and register `ShowMenu`) in `SV_ActivateServer`; register cvars/commands in `SV_Init`; skip forwarded players in `SV_SendClientMessages` and in both changelevel client loops (`SV_InactivateClients`, `SV_ActivateServer`). |
| `rehlds/engine/sv_user.cpp` | Include the header; intercept `/server`/`menuselect` in `SV_ParseStringCommand` before the game-mod dispatch. |
| `rehlds/engine/host.cpp` | Include the header; release a player's forward state in `SV_DropClient` (`SV_Redirect_ClientCleanup`, which also frees the slot the player still held on its current/old destination before the socket closes). Factor the engine-slot teardown of `SV_DropClient_internal` into a shared `SV_ClearClientSlotState`, and add `SV_Redirect_FreeClientSlot` -- the anchor-offload slot teardown that notifies the mod and clears the slot but sends nothing to the (still-playing) peer. |
| `rehlds/CMakeLists.txt` | Add `engine/sv_redirect.cpp` and `unittests/redirect_tests.cpp`. |

---

## 7. Tests

### Unit tests (whitelist parser/matcher)

Built into the existing ReHLDS unit-test target and run with the rest of the
suite:

```
cmake -S rehlds -B build-unittests -DCMAKE_BUILD_TYPE=Unittests
cmake --build build-unittests -j
LD_LIBRARY_PATH=rehlds/lib/linux32 ./build-unittests/rehlds/engine_i486
```

The redirect cases cover exact `ip:port`, ip-only (any port), per-octet `*`
wildcards, `0.0.0.0`/`*.*.*.*` = any, cross-host addresses, comment/blank
handling, malformed-line rejection, and the "named concrete = menu option,
wildcard = validation-only" rule.

### Headless smoke (basic path, no relay)

```
tests/redirect/run-e2e.sh
```

Two loopback ReHLDS instances built from this tree (origin `:28015`,
destination `:28016`) and the vendored synthetic client. It asserts the client
reaches the origin's signon, a non-whitelisted redirect is rejected and leaves
the client untouched, and a whitelisted redirect lands the client on the
destination's signon seamlessly (sub-second, single handshake, single
`reconnect`, no stall/retry/crash) while the origin forwards the datagrams. It
also fires a cross-host (non-loopback) whitelisted-but-unreachable redirect to
prove the forward path does not assume same-host.

> Requires a throwaway HLDS install to run the two instances against (point
> `HLDS_DIR` at it). It copies this fork's `engine_i486.so` in and never touches
> a production install. All instances run on loopback `28xxx` ports.

### Fuller headless e2e (post-deploy)

```
tests/redirect/run-e2e-mesh.sh
```

A 4-instance loopback mesh that additionally exercises the `/server` menu
(client opens the menu and selects a key), route-back / one-connection (an
operator request made on a destination is routed back to the real origin, which
re-points its single forward), a `changelevel` on the destination (the player
rides it), a `changelevel` on the origin (invisible to the forwarded player),
and the forward-vs-display address (A's entry for B forwards to a loopback port
but shows a display address; the test asserts the player lands via the forward
while the notice shows the display and never leaks the loopback address). This
is the granular battery intended to run after deployment.

### Reconnect regression (connect-packet re-capture)

```
tests/redirect/run-e2e-reconnect.sh
```

Origin `:28015`, destination `:28016`. The client connects to the origin, is
redirected to the destination, then performs a **full fresh reconnect** to the
origin (modelling a drop/map-kick), and is redirected a second time. Before the
fix the second redirect failed with `no stored connect packet`; the test asserts
the second redirect lands on the destination and that the origin never logs a
missing connect packet. Result: PASSED (signon #1 on A, #2 on B, reconnect back
to A as #3, second redirect to B as #4, no disconnect, 315/315 moves acked).

### Proactive slot release

```
tests/redirect/run-e2e-slot-release.sh
```

A 4-instance loopback mesh with `sv_timeout` forced to 90 s (so any fast release
is unambiguously proactive, never a timeout). A single client connects to A and
is driven `A -> B -> C -> D` and then re-pointed `D -> B`; after each hop the test
samples every server's active player count and asserts the slot on the server the
player left frees within the release budget (default 3 s) while the current
server keeps its slot and the origin keeps exactly one. It also asserts the
origin never drops the player (permanent anchor), the client never sees a
disconnect, and the origin logs the `redirect_release` sends. Result: PASSED --
abandoned slots freed in ~0.5-1 s per hop; per-hop counts `A=1 B=1 C=0 D=0`,
`A=1 B=0 C=1 D=0`, `A=1 B=0 C=0 D=1`, then `A=1 B=1 C=0 D=0` after the re-point.
Run it with `RELEASE=0` to see the old timeout-only behaviour (`A=1 B=1 C=1 D=1`
for one player) for contrast. This test pins `sv_redirect_offload_anchor 0` so it
asserts the anchor-present behaviour; anchor offload is covered next.

### Origin anchor offload

```
tests/redirect/run-e2e-anchor-offload.sh            # OFFLOAD=1 (default)
OFFLOAD=0 tests/redirect/run-e2e-anchor-offload.sh   # fallback
```

A 4-instance loopback mesh proving `sv_redirect_offload_anchor`. A single client
connects to A; after A redirects it to B the test asserts the origin A settles to
**0** players within ~0.5 s (the anchor is offloaded to a relay session) and logs
the offload, while the client never disconnects. It then fills A with a full
`maxplayers` of brand-new real clients to prove the relay session occupies no
playable slot (A goes 0 -> `maxplayers`), drains them, drives multi-hop
`B -> C -> D` and a `D -> B` re-point (origin stays at 0, single handshake, no
disconnect), and finally kills the real client to prove the relay session times
out (`sv_redirect_session_timeout`, forced to 5 s here) and releases its current
destination with no leaked session. Result: PASSED both ways -- `OFFLOAD=1` holds
the origin at 0 across the whole session and accepts 4 fresh players with one
forwarded away; `OFFLOAD=0` holds the origin at 1 (the anchor) throughout, the
pre-offload behaviour.
