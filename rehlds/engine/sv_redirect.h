/*
*
*    This program is free software; you can redistribute it and/or modify it
*    under the terms of the GNU General Public License as published by the
*    Free Software Foundation; either version 2 of the License, or (at
*    your option) any later version.
*
*    This program is distributed in the hope that it will be useful, but
*    WITHOUT ANY WARRANTY; without even the implied warranty of
*    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
*    General Public License for more details.
*
*    You should have received a copy of the GNU General Public License
*    along with this program; if not, write to the Free Software Foundation,
*    Inc., 59 Temple Place, Suite 330, Boston, MA  02111-1307  USA
*
*/

#pragma once

// This header is always included after precompiled.h, so cvar_t, client_t and netadr_t are already defined.

// Seamless connected-player redirect, folded entirely into ReHLDS (no external relay).
//
// An operator runs "sv_redirect <#userid|name|all> <ip:port>", or a player types "/server" in chat, and a
// connected native client is moved to another server with no visible reconnect prompt, under
// cl_filterstuffcmd 1, with nothing installed client-side. Both ends must run this fork: the destination
// adopts the client's netchan sequence space via the "seqadopt" connectionless command (see SV_SeqAdopt in
// sv_main.cpp).
//
// One connection per player: the player's REAL ORIGIN (the server where the client's UDP socket terminates)
// owns exactly one forward socket for them, and every hop re-points that single forward to the new
// destination (A->B then ->C becomes A->C, never a chain and never a second connection). A redirect asked
// for on a server that is only a destination for the player is routed back to the real origin, which does
// the re-point.
//
// The forward state lives in a parallel array, not in client_t, specifically so it survives the origin's
// own map changes (which reset client_t): an origin changelevel is invisible to a forwarded player.
//
// Anchor offload (sv_redirect_offload_anchor, default 1): the origin does not keep a playable client_t slot
// just to anchor the forward. Once the handover is confirmed (the player is demonstrably on the destination),
// the forward state is migrated out of the player-slot array into a standalone "relay session" (a pool sized
// by sv_redirect_max_sessions, held outside client_t), and the origin's client_t slot is freed WITHOUT
// closing the forward socket or disconnecting the player. The origin then stops counting the player in
// maxplayers / status / A2S and that playable slot becomes available to a new real player, yet keeps relaying
// the player both ways through the relay session. With the cvar 0 the forward stays anchored in the client_t
// slot, exactly as before.
//
// Everything here is inert unless sv_redirect_enable is 1; with it 0 the engine behaves byte-identically to
// stock.

extern cvar_t sv_redirect_enable;
extern cvar_t sv_redirect_whitelist;
extern cvar_t sv_redirect_timeout;
extern cvar_t sv_redirect_release;
extern cvar_t sv_redirect_offload_anchor;
extern cvar_t sv_redirect_max_sessions;
extern cvar_t sv_redirect_session_timeout;

const int REDIRECT_IP_OCTETS = 4;
const int REDIRECT_NAME_MAX = 48;
const int REDIRECT_DISPLAY_MAX = 32;

// A parsed whitelist line. Every entry is a validation rule (may contain "*" octet wildcards; "0.0.0.0" and
// "*.*.*.*" mean any IP; an entry with no port matches every port). An entry additionally appears in the
// player-facing "/server" menu only when it is CONCRETE (all four octets literal AND an explicit port) and
// carries a friendly name -- a wildcard/port-less rule is validation-only and never a menu option.
struct redirect_whitelist_entry_t
{
	bool octetWildcard[REDIRECT_IP_OCTETS];
	unsigned char octet[REDIRECT_IP_OCTETS];
	bool anyPort;
	unsigned short port; // host byte order, meaningful only when anyPort is false
	bool concrete;       // all octets literal AND !anyPort -> usable as a concrete destination
	bool hasName;
	char name[REDIRECT_NAME_MAX];
	// Optional cosmetic DISPLAY address shown to players instead of the forward address (e.g. a public IP
	// when the forward target is a same-host loopback). Empty = show the forward address. The forward
	// address (octets/port above) is always what is validated and redirected to; display is never matched.
	char display[REDIRECT_DISPLAY_MAX];
};

// Pure helpers, free of engine state, so the unit tests can exercise them directly.
bool SV_Redirect_ParseWhitelistLine(const char *line, redirect_whitelist_entry_t *out);
bool SV_Redirect_EntryMatch(const redirect_whitelist_entry_t *entry, const netadr_t *adr);
bool SV_Redirect_ListMatch(const redirect_whitelist_entry_t *entries, int count, const netadr_t *adr);
// True when the entry is a usable "/server" menu option (concrete address + friendly name).
bool SV_Redirect_EntryIsMenuOption(const redirect_whitelist_entry_t *entry);

// Engine integration points, all no-ops unless the feature is enabled.
void SV_Redirect_RegisterCvars(void);               // from SV_Init, with the other cvars
void SV_Redirect_RegisterCommands(void);            // from the server command registration block
void SV_Redirect_LoadWhitelist(void);               // from SV_ActivateServer (once per map) and the reload command
void SV_Redirect_StashConnectPacket(void);          // from the top of SV_ConnectClient, snapshots net_message
void SV_Redirect_CaptureConnect(client_t *cl);      // from SV_ConnectClient, stores the snapshot into the slot
void SV_Redirect_MarkAdopted(client_t *cl, const netadr_t *originControl); // from SV_SeqAdopt, on the destination
void SV_Redirect_HandleReleaseCommand(const netadr_t *from); // from SV_ConnectionlessPacket, on the destination being abandoned
void SV_Redirect_RunFrame(void);                    // from SV_Frame, after SV_ReadPackets
bool SV_Redirect_FilterClientPacket(client_t *cl);  // from SV_ReadPackets; true when the packet was forwarded
// From the very top of SV_ReadPackets, before the connectionless/new-connection dispatch: routes a datagram
// whose source matches an offloaded player's relay session (a forwarded-away player who no longer owns a
// client_t). Returns true when the datagram was consumed by the relay forwarder; a connectionless datagram
// from such a source instead tears the session down and returns false so normal handling proceeds.
bool SV_Redirect_FilterSessionPacket(const netadr_t *from, unsigned char *data, int len);
// Defined in host.cpp: frees an origin client_t slot whose player has just been migrated to a relay session,
// releasing the engine slot (maxplayers/status/A2S) and notifying the mod, but sending nothing to the player.
void SV_Redirect_FreeClientSlot(client_t *cl);
bool SV_Redirect_IsForwarding(const client_t *cl);  // true only on the player's real origin while it forwards them
bool SV_Redirect_SayCommand(client_t *cl, const char *cmd); // from SV_ParseStringCommand; true when "/server" handled
void SV_Redirect_ClientCleanup(const client_t *cl); // from SV_DropClient, to release the client's forward state
