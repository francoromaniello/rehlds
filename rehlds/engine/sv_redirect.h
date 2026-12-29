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
// An operator on the ORIGIN server runs "sv_redirect <#userid|name|all> <ip:port>" and a connected native
// client is moved to the DESTINATION server with no visible reconnect prompt, under cl_filterstuffcmd 1,
// with nothing installed client-side. Both ends must run this fork: the destination adopts the client's
// netchan sequence space through the "seqadopt" connectionless command (see SV_SeqAdopt in sv_main.cpp).
//
// The origin keeps the client's UDP connection and FORWARDS the redirected player's datagrams to and from
// the destination, so the client only ever talks to the origin's address. The destination may be on the
// same host or on another machine; the forward target is an arbitrary ip:port. The only out-of-scope case
// is a destination running an unmodified HLDS/engine (it cannot seqadopt).
//
// Everything here is inert unless sv_redirect_enable is 1. With it 0 the engine behaves byte-identically to
// stock: no whitelist is loaded, no packet is intercepted, no socket is opened.

extern cvar_t sv_redirect_enable;
extern cvar_t sv_redirect_whitelist;
extern cvar_t sv_redirect_timeout;

const int REDIRECT_IP_OCTETS = 4;

// A parsed whitelist entry. Each octet is either a literal 0-255 or a wildcard that matches any value; an
// entry with no explicit port matches the destination on every port. "0.0.0.0" (and "*.*.*.*") parse to an
// all-wildcard address, i.e. any IP. See SV_Redirect_ParseWhitelistLine.
struct redirect_whitelist_entry_t
{
	bool octetWildcard[REDIRECT_IP_OCTETS];
	unsigned char octet[REDIRECT_IP_OCTETS];
	bool anyPort;
	unsigned short port; // host byte order, meaningful only when anyPort is false
};

// Pure helpers, free of engine state, so the unit tests can exercise them directly.
//
// SV_Redirect_ParseWhitelistLine returns false for a blank line, a comment ("//" or "#") or a malformed
// entry; it returns true and fills out for a valid entry.
bool SV_Redirect_ParseWhitelistLine(const char *line, redirect_whitelist_entry_t *out);

// Does the destination address match this single entry? adr must be an NA_IP address; its port is in network
// byte order (as netadr_t stores it).
bool SV_Redirect_EntryMatch(const redirect_whitelist_entry_t *entry, const netadr_t *adr);

// Does the destination match any entry in the list?
bool SV_Redirect_ListMatch(const redirect_whitelist_entry_t *entries, int count, const netadr_t *adr);

// Engine integration points, all no-ops unless the feature is enabled.
void SV_Redirect_RegisterCvars(void);               // from SV_Init, with the other cvars
void SV_Redirect_RegisterCommands(void);            // from SV_InitOperatorCommands-era registration
void SV_Redirect_LoadWhitelist(void);               // from SV_ActivateServer (once per map) and the reload command
void SV_Redirect_CaptureConnect(client_t *cl);      // from SV_ConnectClient, to store the client's connect packet
void SV_Redirect_RunFrame(void);                    // from SV_Frame, after SV_ReadPackets
bool SV_Redirect_FilterClientPacket(client_t *cl);  // from SV_ReadPackets; true when the packet was forwarded
bool SV_Redirect_IsForwarding(const client_t *cl);  // from SV_SendClientMessages, to suppress the origin's own send
void SV_Redirect_ClientCleanup(const client_t *cl); // from SV_DropClient, to release the client's forward state
