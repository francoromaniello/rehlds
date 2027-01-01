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

#include "precompiled.h"
#include "sv_redirect.h"

// Socket headers come from precompiled.h -> osconfig.h, exactly as in net_ws.cpp:
// windows.h + winsock.h on Windows, the POSIX socket headers on Linux. Do not
// include <winsock2.h> here: it conflicts with the winsock.h setup the engine
// already has in every other translation unit (struct redefinitions, linkage clashes).

// Engine network helpers (defined in net_ws.cpp); not declared in a shared header, so declared here.
void NetadrToSockadr(const netadr_t *a, struct sockaddr *s);
void SockadrToNetadr(const struct sockaddr *s, netadr_t *a);
void NET_SendPacket(netsrc_t sock, int length, void *data, const netadr_t &to);
char *NET_AdrToString(const netadr_t &a);
qboolean NET_StringToAdr(const char *s, netadr_t *a);
qboolean NET_CompareAdr(netadr_t &a, netadr_t &b);

#ifdef _WIN32
typedef SOCKET redirect_socket_t;
const redirect_socket_t REDIRECT_INVALID_SOCKET = INVALID_SOCKET;
#else
typedef int redirect_socket_t;
const redirect_socket_t REDIRECT_INVALID_SOCKET = -1;
#endif

// Tunables. The feature stays off unless sv_redirect_enable is 1; stock behaviour is then byte-identical.
cvar_t sv_redirect_enable = { "sv_redirect_enable", "0", 0, 0.0f, nullptr };
cvar_t sv_redirect_whitelist = { "sv_redirect_whitelist", "redirect_targets.txt", 0, 0.0f, nullptr };
cvar_t sv_redirect_timeout = { "sv_redirect_timeout", "10", 0, 0.0f, nullptr };
// Proactively free the slot a player leaves behind on a destination (on a re-point or an origin teardown)
// instead of waiting for that server's sv_timeout. Default on; set to 0 to fall back to timeout-only release.
cvar_t sv_redirect_release = { "sv_redirect_release", "1", 0, 0.0f, nullptr };
// Offload the anchor off the origin's player array: once a handover is confirmed, migrate the forward into a
// standalone relay session and free the origin's playable client_t slot (so the forwarded-away player no
// longer counts in maxplayers / status / A2S), while still relaying both ways. Default on; set to 0 to keep
// the forward anchored in the client_t slot as before.
cvar_t sv_redirect_offload_anchor = { "sv_redirect_offload_anchor", "1", 0, 0.0f, nullptr };
// How many offloaded relay sessions this origin may hold at once (0..REDIRECT_SESSION_POOL_MAX). When the pool
// is full the origin keeps the player anchored in its client_t slot instead (best-effort offload).
cvar_t sv_redirect_max_sessions = { "sv_redirect_max_sessions", "32", 0, 0.0f, nullptr };
// Seconds a relay session may go without any datagram from its real client before it is assumed gone and torn
// down (socket closed, current destination released). Mirrors sv_timeout for an ordinary client.
cvar_t sv_redirect_session_timeout = { "sv_redirect_session_timeout", "60", 0, 0.0f, nullptr };

const int REDIRECT_MAX_WHITELIST_ENTRIES = 256;
// Compile-time ceiling on the relay-session pool; sv_redirect_max_sessions caps how many are actually usable.
const int REDIRECT_SESSION_POOL_MAX = 128;
// How far above the sequence the client last received the destination's adopted outgoing_sequence starts,
// leaving room for the reconnect injection(s) so the destination's first packet lands strictly after them.
const int REDIRECT_SEQ_MARGIN = 16;
const double REDIRECT_HANDSHAKE_RETRANSMIT_SECONDS = 0.5;
const double REDIRECT_RECONNECT_RETRANSMIT_SECONDS = 0.1;
const int REDIRECT_CONNECT_PACKET_MAX = 2048;
const int REDIRECT_NETCHAN_HEADER_SIZE = 8;
const unsigned int REDIRECT_SEQUENCE_MASK = ~((3u) << 30); // clears the reliable (bit 31) and fragment (bit 30) flags
const int REDIRECT_MIN_PACKET_SIZE = 16;                   // Netchan_Transmit pads small packets up to this
const char REDIRECT_COMMENT_SLASH = '/';
const char REDIRECT_COMMENT_HASH = '#';
const char REDIRECT_OCTET_WILDCARD = '*';
// Connectionless reply opcodes the destination sends back (see SV_RejectConnection / SVC_GetChallenge /
// SV_ConnectClient in sv_main.cpp). S2C_CHALLENGE and S2C_CONNECTION come from net.h.
const char REDIRECT_S2C_REJECT = '9';
const char REDIRECT_S2C_BADPASSWORD = '8';
// Control message a destination sends back to a player's real origin to ask it to re-point its single
// forward (keeps one connection per player and avoids chaining). Format: "redirectback <ip:port>".
const char *REDIRECT_BACK_COMMAND = "redirectback ";
// Control message the origin sends from a player's forward socket to a destination it is abandoning, so that
// destination drops the now-orphaned adopted slot immediately instead of waiting for its own sv_timeout. No
// argument: the destination identifies the player by the forward socket address (one socket per player).
const char *REDIRECT_RELEASE_COMMAND = "redirect_release";
const char *REDIRECT_RELEASE_REASON = "Redirected to another server";
const char *REDIRECT_SAY_PREFIX = "/server";

// GoldSrc "ShowMenu" interactive menu (the AMXModX-style user message the retail client renders with no mod).
const int REDIRECT_MENU_ITEMS_PER_PAGE = 8; // destinations on keys 1..8
const int REDIRECT_MENU_NEXT_KEY = 9;       // key 9 pages forward when there are more
const int REDIRECT_MENU_EXIT_SLOT = 10;     // the "0" key is slot 10 in ShowMenu; it exits
const int REDIRECT_MENU_DISPLAY_TIME = -1;  // stay open until the player chooses
const int REDIRECT_MENU_PART_MAX = 175;     // max bytes of menu text per ShowMenu part (more=1 splits)
const int REDIRECT_MENU_TEXT_MAX = 1024;

static redirect_whitelist_entry_t g_redirectWhitelist[REDIRECT_MAX_WHITELIST_ENTRIES];
static int g_redirectWhitelistCount = 0;

// Snapshot of the connect datagram taken at the top of SV_ConnectClient (see SV_Redirect_StashConnectPacket).
static unsigned char g_stashedConnectPacket[REDIRECT_CONNECT_PACKET_MAX];
static int g_stashedConnectPacketLen = 0;

enum redirect_state_t
{
	REDIRECT_IDLE,            // not forwarding; the client is a normal local player
	REDIRECT_AWAIT_RECONNECT, // seqadopt + reconnect sent, waiting for the client to come back on the new server
	REDIRECT_FORWARDING,      // datagrams flow client <-> destination through the origin, byte-for-byte
};

enum redirect_hs_t
{
	REDIRECT_HS_NONE,
	REDIRECT_HS_CHALLENGE,  // getchallenge sent to penDest
	REDIRECT_HS_CONNECTING, // connect sent to penDest
};

// The origin-role forward state for one player: this server relays the player's datagrams to a destination
// through a single dedicated socket. It is held either inside a client_t slot (redirect_client_t, the first
// hop and the offload-disabled path) or inside a standalone relay session (redirect_session_t, after the
// anchor is offloaded off the player array). Keeping it a self-contained struct lets the same forwarder code
// drive both without duplication.
struct redirect_forward_t
{
	redirect_state_t state;
	redirect_socket_t sock; // the one and only forward socket for this player (INV when none)
	netadr_t curDest;       // the destination currently serving the player

	// A destination abandoned on a re-point, held until the client is confirmed on the new destination, then
	// released with REDIRECT_RELEASE_COMMAND (keeps the switch seamless: we never drop the old slot before the
	// client has moved off it).
	netadr_t oldDest;
	bool pendingRelease;

	redirect_hs_t pending;  // a handshake to a (new) destination, carried on the same `sock`
	netadr_t penDest;
	char penChallenge[64];
	double penDeadline;
	double penNextRetransmit;

	int firstInjectedSeq; // sequence of the first reconnect injection, for reconnect detection
	double nextReconnect;
	double reconnectDeadline;

	// netchan tracker: seeded from the client's netchan on the first hop, kept live from forwarded packet
	// headers so a re-point (next hop) seqadopt is accurate even though the origin's own netchan froze.
	int clientSeq;
	int seqToClient;
	int reliableBitToClient;
	int clientReliableAck;

	unsigned char connectPacket[REDIRECT_CONNECT_PACKET_MAX];
	int connectPacketLen;
};

// Per-slot state, kept in a parallel array because (a) client_t is ABI-locked (struct_offsets_tests) and
// (b) it MUST survive the origin's own changelevel, which resets client_t.
struct redirect_client_t
{
	// --- origin role: this server forwards this player through a single socket ---
	redirect_forward_t fwd;

	// --- destination role: the player was forwarded in; their real origin is elsewhere ---
	bool adoptedIn;
	netadr_t originControl; // where to send "redirectback" so the real origin re-points its single forward

	// --- "/server" interactive menu state ---
	bool menuOpen;
	int menuPage;
};

// A relay session: the forward for a player the origin has offloaded off its player array. It owns the same
// forward state as a client slot but has no client_t; the real client is reached directly by clientAddr.
struct redirect_session_t
{
	bool inUse;
	netadr_t clientAddr;          // the real client's peer address on the origin's NS_SERVER socket
	char name[REDIRECT_NAME_MAX]; // last known player name, for logging only
	double lastActivity;          // realtime of the last datagram from the client, for the vanished-client timeout
	redirect_forward_t fwd;
};

static redirect_client_t g_redirect[MAX_CLIENTS];
static redirect_session_t g_redirectSessions[REDIRECT_SESSION_POOL_MAX];

static bool SV_Redirect_Enabled(void)
{
	return sv_redirect_enable.value != 0.0f;
}

static bool SV_Redirect_OffloadEnabled(void)
{
	return sv_redirect_offload_anchor.value != 0.0f;
}

// Active cap on the relay-session pool, clamped to the compile-time ceiling.
static int SV_Redirect_SessionLimit(void)
{
	int limit = (int)sv_redirect_max_sessions.value;
	if (limit < 0)
		limit = 0;
	if (limit > REDIRECT_SESSION_POOL_MAX)
		limit = REDIRECT_SESSION_POOL_MAX;
	return limit;
}

static int SV_Redirect_SlotOf(const client_t *cl)
{
	return (int)(cl - g_psvs.clients);
}

// NET_CompareAdr takes non-const references; wrap it so const addresses (and the common "is this address
// set" check) read cleanly at the call sites.
static bool SV_Redirect_SameAdr(const netadr_t &a, const netadr_t &b)
{
	netadr_t lhs = a, rhs = b;
	return NET_CompareAdr(lhs, rhs) != 0;
}

// ---------------------------------------------------------------------------------------------------------
// Whitelist parsing and matching (pure helpers, exercised by the unit tests)
// ---------------------------------------------------------------------------------------------------------

static bool SV_Redirect_ParseOctet(const char *token, bool *wildcard, unsigned char *value)
{
	if (token[0] == REDIRECT_OCTET_WILDCARD && token[1] == '\0')
	{
		*wildcard = true;
		*value = 0;
		return true;
	}

	for (const char *p = token; *p; p++)
	{
		if (*p < '0' || *p > '9')
			return false;
	}

	int n = Q_atoi(token);
	if (n < 0 || n > 255)
		return false;

	*wildcard = false;
	*value = (unsigned char)n;
	return true;
}

bool SV_Redirect_ParseWhitelistLine(const char *line, redirect_whitelist_entry_t *out)
{
	redirect_whitelist_entry_t entry;
	Q_memset(&entry, 0, sizeof(entry));

	// Skip leading whitespace; reject blank lines and comments.
	const char *p = line;
	while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
		p++;
	if (*p == '\0' || *p == REDIRECT_COMMENT_HASH || (p[0] == REDIRECT_COMMENT_SLASH && p[1] == REDIRECT_COMMENT_SLASH))
		return false;

	// The address token: everything up to whitespace or an inline comment.
	char addr[128];
	int alen = 0;
	while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n' && *p != REDIRECT_COMMENT_HASH)
	{
		if (p[0] == REDIRECT_COMMENT_SLASH && p[1] == REDIRECT_COMMENT_SLASH)
			break;
		if (alen >= (int)sizeof(addr) - 1)
			return false;
		addr[alen++] = *p++;
	}
	addr[alen] = '\0';
	if (alen == 0)
		return false;

	// Optional DISPLAY token (an address shown to players instead of the forward address). It is the next
	// whitespace-delimited token when that token looks like an address (starts with a digit and contains a
	// dot), e.g. "127.0.0.1:27016  189.73.135.209:27016  Aztec". Otherwise there is no display and the
	// remainder is the friendly name, keeping the old "forward  name" format working.
	while (*p == ' ' || *p == '\t')
		p++;
	{
		const char *tokEnd = p;
		while (*tokEnd && *tokEnd != ' ' && *tokEnd != '\t' && *tokEnd != '\r' && *tokEnd != '\n')
			tokEnd++;
		int tokLen = (int)(tokEnd - p);
		bool looksLikeAddr = tokLen > 0 && p[0] >= '0' && p[0] <= '9';
		if (looksLikeAddr)
		{
			bool hasDot = false;
			for (const char *q = p; q < tokEnd; q++)
				if (*q == '.') { hasDot = true; break; }
			looksLikeAddr = hasDot;
		}
		if (looksLikeAddr)
		{
			int dlen = 0;
			for (const char *q = p; q < tokEnd && dlen < REDIRECT_DISPLAY_MAX - 1; q++)
				entry.display[dlen++] = *q;
			entry.display[dlen] = '\0';
			p = tokEnd;
			while (*p == ' ' || *p == '\t')
				p++;
		}
	}

	// The friendly name: the remainder of the line, trimmed, up to an inline comment.
	if (*p && *p != '\r' && *p != '\n' && *p != REDIRECT_COMMENT_HASH && !(p[0] == REDIRECT_COMMENT_SLASH && p[1] == REDIRECT_COMMENT_SLASH))
	{
		int nlen = 0;
		while (*p && *p != '\r' && *p != '\n' && *p != REDIRECT_COMMENT_HASH && !(p[0] == REDIRECT_COMMENT_SLASH && p[1] == REDIRECT_COMMENT_SLASH))
		{
			if (nlen < REDIRECT_NAME_MAX - 1)
				entry.name[nlen++] = *p;
			p++;
		}
		while (nlen > 0 && (entry.name[nlen - 1] == ' ' || entry.name[nlen - 1] == '\t'))
			nlen--;
		entry.name[nlen] = '\0';
		entry.hasName = (nlen > 0);
	}

	// Split off an optional ":port".
	char *colon = Q_strrchr(addr, ':');
	entry.anyPort = true;
	if (colon)
	{
		*colon = '\0';
		const char *portStr = colon + 1;
		if (portStr[0] == '\0')
			return false;
		for (const char *q = portStr; *q; q++)
		{
			if (*q < '0' || *q > '9')
				return false;
		}
		int portNum = Q_atoi(portStr);
		if (portNum <= 0 || portNum > 65535)
			return false;
		entry.anyPort = false;
		entry.port = (unsigned short)portNum;
	}

	// Four octets.
	int octetIndex = 0;
	char *token = addr;
	for (char *q = addr;; q++)
	{
		if (*q == '.' || *q == '\0')
		{
			bool last = (*q == '\0');
			*q = '\0';
			if (octetIndex >= REDIRECT_IP_OCTETS)
				return false;
			if (!SV_Redirect_ParseOctet(token, &entry.octetWildcard[octetIndex], &entry.octet[octetIndex]))
				return false;
			octetIndex++;
			token = q + 1;
			if (last)
				break;
		}
	}
	if (octetIndex != REDIRECT_IP_OCTETS)
		return false;

	// "0.0.0.0" means "any IP", exactly like "*.*.*.*".
	bool allZero = true;
	for (int i = 0; i < REDIRECT_IP_OCTETS; i++)
	{
		if (entry.octetWildcard[i] || entry.octet[i] != 0)
		{
			allZero = false;
			break;
		}
	}
	if (allZero)
	{
		for (int i = 0; i < REDIRECT_IP_OCTETS; i++)
			entry.octetWildcard[i] = true;
	}

	bool anyWildcard = false;
	for (int i = 0; i < REDIRECT_IP_OCTETS; i++)
		anyWildcard = anyWildcard || entry.octetWildcard[i];
	entry.concrete = !anyWildcard && !entry.anyPort;

	*out = entry;
	return true;
}

bool SV_Redirect_EntryMatch(const redirect_whitelist_entry_t *entry, const netadr_t *adr)
{
	if (adr->type != NA_IP)
		return false;

	for (int i = 0; i < REDIRECT_IP_OCTETS; i++)
	{
		if (!entry->octetWildcard[i] && entry->octet[i] != adr->ip[i])
			return false;
	}

	if (!entry->anyPort && entry->port != ntohs(adr->port))
		return false;

	return true;
}

bool SV_Redirect_ListMatch(const redirect_whitelist_entry_t *entries, int count, const netadr_t *adr)
{
	for (int i = 0; i < count; i++)
	{
		if (SV_Redirect_EntryMatch(&entries[i], adr))
			return true;
	}
	return false;
}

bool SV_Redirect_EntryIsMenuOption(const redirect_whitelist_entry_t *entry)
{
	return entry->concrete && entry->hasName;
}

void SV_Redirect_LoadWhitelist(void)
{
	g_redirectWhitelistCount = 0;

	if (!SV_Redirect_Enabled())
		return;

	// Register the ShowMenu user message once per map, before any client connects, so its id is part of the
	// signon userreg every client receives; otherwise a later /server menu would arrive before the client
	// knew the id. Idempotent (SV_RegUserMsg returns the existing id).
	SV_RegUserMsg("ShowMenu", -1);

	const char *fileName = sv_redirect_whitelist.string;
	if (!fileName || !fileName[0])
		return;

	int length = 0;
	unsigned char *data = COM_LoadFileForMe(fileName, &length);
	if (!data)
	{
		Con_Printf("sv_redirect: whitelist file \"%s\" not found in the gamedir; every destination will be rejected until it exists (then run sv_redirect_reload)\n", fileName);
		return;
	}

	int lineStart = 0;
	for (int i = 0; i <= length; i++)
	{
		if (i == length || data[i] == '\n')
		{
			char line[256];
			int n = i - lineStart;
			if (n > (int)sizeof(line) - 1)
				n = (int)sizeof(line) - 1;
			Q_memcpy(line, &data[lineStart], n);
			line[n] = '\0';

			redirect_whitelist_entry_t entry;
			if (SV_Redirect_ParseWhitelistLine(line, &entry))
			{
				if (g_redirectWhitelistCount < REDIRECT_MAX_WHITELIST_ENTRIES)
					g_redirectWhitelist[g_redirectWhitelistCount++] = entry;
				else
					Con_Printf("sv_redirect: whitelist truncated at %d entries\n", REDIRECT_MAX_WHITELIST_ENTRIES);
			}
			lineStart = i + 1;
		}
	}

	COM_FreeFile(data);

	int menuOptions = 0;
	for (int i = 0; i < g_redirectWhitelistCount; i++)
	{
		if (SV_Redirect_EntryIsMenuOption(&g_redirectWhitelist[i]))
			menuOptions++;
	}
	Con_Printf("sv_redirect: loaded %d rule(s) from \"%s\" (%d named /server menu option(s))\n",
		g_redirectWhitelistCount, fileName, menuOptions);
}

// ---------------------------------------------------------------------------------------------------------
// Dedicated per-player forward socket (one per player, owned by the real origin)
// ---------------------------------------------------------------------------------------------------------

static redirect_socket_t SV_Redirect_OpenSocket(void)
{
	redirect_socket_t s = socket(PF_INET, SOCK_DGRAM, IPPROTO_UDP);
	if (s == REDIRECT_INVALID_SOCKET)
		return REDIRECT_INVALID_SOCKET;

#ifdef _WIN32
	u_long nonblocking = 1;
	if (ioctlsocket(s, FIONBIO, &nonblocking) != 0)
	{
		closesocket(s);
		return REDIRECT_INVALID_SOCKET;
	}
#else
	int nonblocking = 1;
	if (SOCKET_FIONBIO(s, nonblocking) != 0)
	{
		close(s);
		return REDIRECT_INVALID_SOCKET;
	}
#endif

	// Bind to any local address/port: the OS picks a routable source for a remote destination and a unique
	// ephemeral port so the destination sees each redirected player as a distinct peer. Never loopback, so
	// the same path works same-host and cross-host.
	struct sockaddr_in local;
	Q_memset(&local, 0, sizeof(local));
	local.sin_family = AF_INET;
	local.sin_addr.s_addr = INADDR_ANY;
	local.sin_port = 0;
	if (bind(s, (struct sockaddr *)&local, sizeof(local)) != 0)
	{
#ifdef _WIN32
		closesocket(s);
#else
		close(s);
#endif
		return REDIRECT_INVALID_SOCKET;
	}

	return s;
}

static void SV_Redirect_CloseSocket(redirect_socket_t *s)
{
	if (*s != REDIRECT_INVALID_SOCKET)
	{
#ifdef _WIN32
		closesocket(*s);
#else
		close(*s);
#endif
		*s = REDIRECT_INVALID_SOCKET;
	}
}

static void SV_Redirect_SendToDest(redirect_socket_t s, const netadr_t *dest, const void *data, int len)
{
	if (s == REDIRECT_INVALID_SOCKET)
		return;

	struct sockaddr to;
	NetadrToSockadr(dest, &to);
	sendto(s, (const char *)data, len, 0, &to, sizeof(to));
}

// Tells a destination we are abandoning to drop the player's now-orphaned slot right away. Sent from the
// player's forward socket so the destination sees it coming from exactly the peer address it adopted, which
// is how it matches the slot (see SV_Redirect_HandleReleaseCommand). Best-effort, connectionless; it never
// touches the real client and the origin keeps relaying the client to its current destination unaffected.
static void SV_Redirect_SendRelease(redirect_forward_t *fwd, const netadr_t *dest)
{
	if (sv_redirect_release.value == 0.0f || fwd->sock == REDIRECT_INVALID_SOCKET || dest->type != NA_IP)
		return;

	char msg[64];
	int n = Q_snprintf(msg, sizeof(msg), "\xFF\xFF\xFF\xFF%s\n", REDIRECT_RELEASE_COMMAND);
	SV_Redirect_SendToDest(fwd->sock, dest, msg, n);
	Con_Printf("sv_redirect: released abandoned destination %s\n", NET_AdrToString(*dest));
}

// ---------------------------------------------------------------------------------------------------------
// Netchan header peeking and hand-built packets
// ---------------------------------------------------------------------------------------------------------

static int SV_Redirect_PeekSequence(const unsigned char *d)
{
	return (int)(*(uint32 *)(d) & REDIRECT_SEQUENCE_MASK);
}

static int SV_Redirect_PeekAck(const unsigned char *d)
{
	return (int)(*(uint32 *)(d + 4) & REDIRECT_SEQUENCE_MASK);
}

static int SV_Redirect_PeekReliableAckBit(const unsigned char *d)
{
	return (int)(*(uint32 *)(d + 4) >> 31);
}

// Builds and sends one svc_stufftext "reconnect" packet in the client's sequence space. Under
// cl_filterstuffcmd 1 the client honours only "reconnect": it runs Netchan_Clear (which preserves the
// sequence counters) and re-sends "new" over the SAME netchan, so there is no visible reconnect prompt.
static void SV_Redirect_SendReconnect(redirect_forward_t *fwd, const netadr_t *clientAddr)
{
	unsigned char buf[64];
	int seq = ++fwd->seqToClient;

	uint32 w1 = (uint32)seq | (1u << 31); // reliable payload
	uint32 w2 = (uint32)fwd->clientSeq | ((uint32)(fwd->reliableBitToClient & 1) << 31);
	*(uint32 *)(buf) = w1;
	*(uint32 *)(buf + 4) = w2;

	int len = REDIRECT_NETCHAN_HEADER_SIZE;
	buf[len++] = svc_stufftext;
	const char *cmd = "reconnect\n";
	Q_memcpy(&buf[len], cmd, Q_strlen(cmd) + 1);
	len += Q_strlen(cmd) + 1;

	while (len < REDIRECT_MIN_PACKET_SIZE)
		buf[len++] = svc_nop;

	COM_Munge2(&buf[REDIRECT_NETCHAN_HEADER_SIZE], len - REDIRECT_NETCHAN_HEADER_SIZE, (unsigned char)seq);

	netadr_t to = *clientAddr;
	NET_SendPacket(NS_SERVER, len, buf, to);
}

static void SV_Redirect_SendSeqAdopt(redirect_forward_t *fwd, redirect_socket_t s, const netadr_t *dest)
{
	int incoming = fwd->clientSeq;
	int outgoing = fwd->seqToClient + REDIRECT_SEQ_MARGIN;
	int incomingReliable = fwd->reliableBitToClient & 1;
	int reliable = fwd->clientReliableAck & 1;

	char data[128];
	int n = Q_snprintf(data, sizeof(data), "\xFF\xFF\xFF\xFF" "seqadopt %d %d %d %d\n",
		incoming, outgoing, incomingReliable, reliable);
	SV_Redirect_SendToDest(s, dest, data, n);

	Con_Printf("sv_redirect: told %s to adopt in=%d out=%d ir=%d rs=%d\n",
		NET_AdrToString(*dest), incoming, outgoing, incomingReliable, reliable);
}

// ---------------------------------------------------------------------------------------------------------
// Destination handshake, performed by the origin on the player's behalf (on the single forward socket)
// ---------------------------------------------------------------------------------------------------------

static void SV_Redirect_SendGetChallenge(redirect_forward_t *fwd)
{
	const char *msg = "\xFF\xFF\xFF\xFF" "getchallenge steam\n";
	SV_Redirect_SendToDest(fwd->sock, &fwd->penDest, msg, Q_strlen(msg) + 1);
}

// Replays the stored connect packet with the challenge token (index 2 of the connectionless body) replaced
// by the one the destination just issued to our socket.
static void SV_Redirect_SendConnect(redirect_forward_t *fwd)
{
	const int markerSize = 4;
	if (fwd->connectPacketLen <= markerSize)
		return;

	const unsigned char *body = fwd->connectPacket + markerSize;
	int bodyLen = fwd->connectPacketLen - markerSize;

	int begin = 0, tokenIndex = 0, i = 0;
	for (; i < bodyLen && tokenIndex < 2; i++)
	{
		if (body[i] == ' ')
			tokenIndex++;
	}
	begin = i;
	int end = begin;
	while (end < bodyLen && body[end] != ' ' && body[end] != '\n' && body[end] != '\0')
		end++;
	if (begin >= bodyLen)
		return;

	unsigned char out[REDIRECT_CONNECT_PACKET_MAX + 64];
	int outLen = markerSize + begin;
	Q_memcpy(out, fwd->connectPacket, outLen);

	int challengeLen = Q_strlen(fwd->penChallenge);
	Q_memcpy(out + outLen, fwd->penChallenge, challengeLen);
	outLen += challengeLen;

	int tailLen = bodyLen - end;
	Q_memcpy(out + outLen, body + end, tailLen);
	outLen += tailLen;

	SV_Redirect_SendToDest(fwd->sock, &fwd->penDest, out, outLen);
}

static void SV_Redirect_AbortPending(redirect_forward_t *fwd, const char *reason)
{
	Con_Printf("sv_redirect: handshake with %s aborted: %s\n", NET_AdrToString(fwd->penDest), reason);
	fwd->pending = REDIRECT_HS_NONE;
	// The single forward socket stays open if we are already forwarding to a current destination.
	if (fwd->state == REDIRECT_IDLE)
		SV_Redirect_CloseSocket(&fwd->sock);
}

// The (pending) destination accepted: begin the handover. On the first hop the tracker is seeded from the
// client's live netchan (seed != nullptr, the player is still a local client); on a re-point the already-live
// tracker is kept (seed == nullptr, as for a relay session with no client_t). clientAddr is where the
// reconnect injection is sent, name is for logging.
static void SV_Redirect_BeginHandover(redirect_forward_t *fwd, const netadr_t *clientAddr, const char *name,
	const netchan_t *seed)
{
	// A re-point abandons the destination currently (or about to be) serving the player. Hold it so it can be
	// released once the client is confirmed on the new destination; releasing it before then could strand a
	// player mid-switch. The IDLE first hop has no previous destination to abandon.
	bool abandoning = (fwd->state == REDIRECT_FORWARDING || fwd->state == REDIRECT_AWAIT_RECONNECT) &&
	                  !SV_Redirect_SameAdr(fwd->curDest, fwd->penDest);
	netadr_t abandoned = fwd->curDest;

	if (fwd->state == REDIRECT_IDLE && seed)
	{
		fwd->clientSeq = seed->incoming_sequence;
		fwd->seqToClient = seed->outgoing_sequence > 0 ? seed->outgoing_sequence - 1 : 0;
		fwd->reliableBitToClient = seed->incoming_reliable_sequence;
		fwd->clientReliableAck = seed->incoming_reliable_acknowledged;
	}

	// Re-point this player's single forward to the new destination (A->C directly, never a chain).
	fwd->curDest = fwd->penDest;
	fwd->pending = REDIRECT_HS_NONE;

	if (abandoning)
	{
		// If an earlier hop left a destination still awaiting release, free it now: the client is certainly no
		// longer on it. Never free the one we are re-pointing to, nor re-send for the same address.
		if (fwd->pendingRelease &&
		    !SV_Redirect_SameAdr(fwd->oldDest, abandoned) &&
		    !SV_Redirect_SameAdr(fwd->oldDest, fwd->curDest))
			SV_Redirect_SendRelease(fwd, &fwd->oldDest);

		fwd->oldDest = abandoned;
		fwd->pendingRelease = true;
	}

	SV_Redirect_SendSeqAdopt(fwd, fwd->sock, &fwd->curDest);

	fwd->firstInjectedSeq = fwd->seqToClient + 1;
	SV_Redirect_SendReconnect(fwd, clientAddr);
	fwd->nextReconnect = realtime + REDIRECT_RECONNECT_RETRANSMIT_SECONDS;
	fwd->reconnectDeadline = realtime + sv_redirect_timeout.value;
	fwd->state = REDIRECT_AWAIT_RECONNECT;

	Con_Printf("sv_redirect: %s now redirected to %s (reconnect injected, forwarding)\n",
		name, NET_AdrToString(fwd->curDest));
}

// Starts (or, if already forwarding, re-points) this origin's single forward for the player to dest. Caller
// has already validated dest against this server's whitelist.
static bool SV_Redirect_StartOrRepoint(redirect_forward_t *fwd, const char *name, const netadr_t *dest)
{
	if (fwd->connectPacketLen <= 0)
	{
		Con_Printf("sv_redirect: %s has no stored connect packet; cannot redirect\n", name);
		return false;
	}

	if (fwd->sock == REDIRECT_INVALID_SOCKET)
	{
		fwd->sock = SV_Redirect_OpenSocket();
		if (fwd->sock == REDIRECT_INVALID_SOCKET)
		{
			Con_Printf("sv_redirect: could not open a forward socket for %s\n", name);
			return false;
		}
	}

	fwd->penDest = *dest;
	fwd->pending = REDIRECT_HS_CHALLENGE;
	fwd->penDeadline = realtime + sv_redirect_timeout.value;
	fwd->penNextRetransmit = realtime + REDIRECT_HANDSHAKE_RETRANSMIT_SECONDS;
	SV_Redirect_SendGetChallenge(fwd);
	return true;
}

// Unified entry for every redirect request (operator command, /server, or a routed-back request): if this
// server is the player's real origin it re-points its single forward; otherwise it routes the request back
// to the real origin so the one forward there is re-pointed (never a second connection, never a chain).
static void SV_Redirect_RequestForClient(client_t *cl, const netadr_t *dest, bool fromOperatorConsole)
{
	redirect_client_t *st = &g_redirect[SV_Redirect_SlotOf(cl)];

	if (st->adoptedIn)
	{
		char msg[160];
		int n = Q_snprintf(msg, sizeof(msg), "\xFF\xFF\xFF\xFF%s%s\n", REDIRECT_BACK_COMMAND, NET_AdrToString(*dest));
		netadr_t to = st->originControl;
		NET_SendPacket(NS_SERVER, n, msg, to);
		if (fromOperatorConsole)
			Con_Printf("sv_redirect: %s is a forwarded-in player; routed the request to its origin %s\n",
				cl->name, NET_AdrToString(st->originControl));
		return;
	}

	SV_Redirect_StartOrRepoint(&st->fwd, cl->name, dest);
}

// Processes one connectionless datagram from the pending destination during a handshake carried on the single
// forward socket. clientAddr/name/seed are threaded through to the handover (seed is the client's netchan on a
// first hop, nullptr on a re-point or a relay session).
static void SV_Redirect_HandlePendingDatagram(redirect_forward_t *fwd, const netadr_t *clientAddr,
	const char *name, const netchan_t *seed, unsigned char *data, int len)
{
	if (*(uint32 *)data != 0xFFFFFFFF)
		return; // netchan traffic from the pending destination is useless until the player switches over

	const char *body = (const char *)(data + 4);
	char c = body[0];

	if (c == S2C_CHALLENGE && fwd->pending == REDIRECT_HS_CHALLENGE)
	{
		const char *p = body;
		while (*p && *p != ' ')
			p++;
		while (*p == ' ')
			p++;
		int ci = 0;
		while (*p && *p != ' ' && *p != '\n' && ci < (int)sizeof(fwd->penChallenge) - 1)
			fwd->penChallenge[ci++] = *p++;
		fwd->penChallenge[ci] = '\0';

		fwd->pending = REDIRECT_HS_CONNECTING;
		fwd->penNextRetransmit = realtime + REDIRECT_HANDSHAKE_RETRANSMIT_SECONDS;
		SV_Redirect_SendConnect(fwd);
	}
	else if (c == S2C_CONNECTION && fwd->pending == REDIRECT_HS_CONNECTING)
	{
		SV_Redirect_BeginHandover(fwd, clientAddr, name, seed);
	}
	else if (c == REDIRECT_S2C_REJECT || c == REDIRECT_S2C_BADPASSWORD)
	{
		SV_Redirect_AbortPending(fwd, "destination rejected the connection");
	}
}

// A destination asked this origin (via the forward socket) to re-point the player to a new destination.
static void SV_Redirect_HandleRedirectBack(redirect_forward_t *fwd, const char *name, const char *destStr)
{
	netadr_t dest;
	if (!NET_StringToAdr((char *)destStr, &dest))
		return;

	if (!SV_Redirect_ListMatch(g_redirectWhitelist, g_redirectWhitelistCount, &dest))
	{
		Con_Printf("sv_redirect: routed request to %s refused (not in this origin's whitelist); %s stays put\n",
			NET_AdrToString(dest), name);
		return;
	}

	Con_Printf("sv_redirect: routed request -> re-pointing %s to %s\n", name, NET_AdrToString(dest));
	SV_Redirect_StartOrRepoint(fwd, name, &dest);
}

// Drains the single forward socket: completes a pending handshake, relays destination->client datagrams, and
// handles a destination's "redirectback" re-point request. clientAddr is the real client (where
// destination->client packets go); seed is the client's netchan on a first-hop slot, nullptr otherwise.
static void SV_Redirect_PumpSocket(redirect_forward_t *fwd, const netadr_t *clientAddr, const char *name,
	const netchan_t *seed)
{
	if (fwd->sock == REDIRECT_INVALID_SOCKET)
		return;

	for (;;)
	{
		unsigned char buf[MAX_UDP_PACKET];
		struct sockaddr from;
		socklen_t fromLen = sizeof(from);
		int ret = recvfrom(fwd->sock, (char *)buf, sizeof(buf), 0, &from, &fromLen);
		if (ret <= 0)
			break;

		netadr_t src;
		SockadrToNetadr(&from, &src);

		bool connectionless = (ret >= 4 && *(uint32 *)buf == 0xFFFFFFFF);

		if (fwd->pending != REDIRECT_HS_NONE && NET_CompareAdr(src, fwd->penDest))
		{
			if (connectionless)
				SV_Redirect_HandlePendingDatagram(fwd, clientAddr, name, seed, buf, ret);
			continue;
		}

		if (fwd->state == REDIRECT_FORWARDING && NET_CompareAdr(src, fwd->curDest))
		{
			if (connectionless)
			{
				const char *body = (const char *)(buf + 4);
				int blen = ret - 4;
				int cmdLen = (int)Q_strlen(REDIRECT_BACK_COMMAND);
				if (blen > cmdLen && !Q_strncmp(body, REDIRECT_BACK_COMMAND, cmdLen))
				{
					char destStr[64];
					int k = 0;
					const char *d = body + cmdLen;
					while (*d && *d != '\n' && *d != '\0' && k < (int)sizeof(destStr) - 1 && (d - body) < blen)
						destStr[k++] = *d++;
					destStr[k] = '\0';
					SV_Redirect_HandleRedirectBack(fwd, name, destStr);
				}
				continue;
			}

			// Destination -> client: forward verbatim and keep the tracker live.
			if (ret >= REDIRECT_NETCHAN_HEADER_SIZE)
			{
				int seq = SV_Redirect_PeekSequence(buf);
				if (seq > fwd->seqToClient)
					fwd->seqToClient = seq;
				fwd->reliableBitToClient = SV_Redirect_PeekReliableAckBit(buf);
			}
			netadr_t to = *clientAddr;
			NET_SendPacket(NS_SERVER, ret, buf, to);
		}
	}
}

// ---------------------------------------------------------------------------------------------------------
// Commands and the /server say-command
// ---------------------------------------------------------------------------------------------------------

static bool SV_Redirect_EntryToAdr(const redirect_whitelist_entry_t *entry, netadr_t *out)
{
	if (!entry->concrete)
		return false;
	Q_memset(out, 0, sizeof(*out));
	out->type = NA_IP;
	for (int i = 0; i < REDIRECT_IP_OCTETS; i++)
		out->ip[i] = entry->octet[i];
	out->port = htons(entry->port);
	return true;
}

// Collects the whitelist entries that are usable "/server" menu options (concrete address + friendly name),
// in file order, into out (capped at max). Returns how many there are in total.
static int SV_Redirect_CollectMenuOptions(redirect_whitelist_entry_t **out, int max)
{
	int n = 0;
	for (int i = 0; i < g_redirectWhitelistCount; i++)
	{
		if (!SV_Redirect_EntryIsMenuOption(&g_redirectWhitelist[i]))
			continue;
		if (n < max)
			out[n] = &g_redirectWhitelist[i];
		n++;
	}
	return n;
}

// Sends one GoldSrc "ShowMenu" user message, split into <=REDIRECT_MENU_PART_MAX-byte parts (more=1 on all
// but the last), exactly as the classic AMXModX text menus do. The retail client renders it with no mod.
static void SV_Redirect_SendShowMenu(client_t *cl, int keys, const char *text)
{
	int msgId = SV_RegUserMsg("ShowMenu", -1);
	if (!msgId)
		return;

	edict_t *ed = &g_psv.edicts[SV_Redirect_SlotOf(cl) + 1];
	int total = (int)Q_strlen(text);
	int offset = 0;
	do
	{
		int chunk = total - offset;
		if (chunk > REDIRECT_MENU_PART_MAX)
			chunk = REDIRECT_MENU_PART_MAX;
		bool more = (offset + chunk) < total;

		char part[REDIRECT_MENU_PART_MAX + 1];
		Q_memcpy(part, text + offset, chunk);
		part[chunk] = '\0';

		PF_MessageBegin_I(MSG_ONE, msgId, nullptr, ed);
		PF_WriteShort_I(keys);
		PF_WriteChar_I(REDIRECT_MENU_DISPLAY_TIME);
		PF_WriteByte_I(more ? 1 : 0);
		PF_WriteString_I(part);
		PF_MessageEnd_I();

		offset += chunk;
	} while (offset < total);
}

// Builds and shows the redirect menu for this player's current page. Keys 1..8 are destinations, key 9 is
// "Next" when more pages follow, key 0 is "Exit". Does nothing (keeps chat flowing) if there are no options.
static void SV_Redirect_ShowMenu(client_t *cl)
{
	redirect_client_t *st = &g_redirect[SV_Redirect_SlotOf(cl)];

	redirect_whitelist_entry_t *options[REDIRECT_MAX_WHITELIST_ENTRIES];
	int total = SV_Redirect_CollectMenuOptions(options, REDIRECT_MAX_WHITELIST_ENTRIES);
	if (total == 0)
		return;

	int pages = (total + REDIRECT_MENU_ITEMS_PER_PAGE - 1) / REDIRECT_MENU_ITEMS_PER_PAGE;
	if (st->menuPage < 0 || st->menuPage >= pages)
		st->menuPage = 0;

	int start = st->menuPage * REDIRECT_MENU_ITEMS_PER_PAGE;
	int keys = 0;
	char text[REDIRECT_MENU_TEXT_MAX];
	int len = Q_snprintf(text, sizeof(text), "Redirect to a server:\n\n");

	for (int i = 0; i < REDIRECT_MENU_ITEMS_PER_PAGE; i++)
	{
		int idx = start + i;
		if (idx >= total)
			break;
		keys |= (1 << i); // key (i+1)
		// Show the destination address (ip:port), not the friendly name: operators asked players to see
		// exactly where a choice sends them. Prefer the cosmetic display address when the line set one (e.g.
		// a public IP while the forward target is loopback). The name column still curates menu inclusion.
		netadr_t adr;
		SV_Redirect_EntryToAdr(options[idx], &adr);
		const char *shown = options[idx]->display[0] ? options[idx]->display : NET_AdrToString(adr);
		len += Q_snprintf(text + len, sizeof(text) - len, "%d. %s\n", i + 1, shown);
	}

	bool hasNext = (st->menuPage + 1) < pages;
	if (hasNext)
	{
		keys |= (1 << (REDIRECT_MENU_NEXT_KEY - 1)); // key 9
		len += Q_snprintf(text + len, sizeof(text) - len, "\n%d. Next\n", REDIRECT_MENU_NEXT_KEY);
	}
	keys |= (1 << (REDIRECT_MENU_EXIT_SLOT - 1)); // key 0 (slot 10)
	Q_snprintf(text + len, sizeof(text) - len, "0. Exit\n");

	host_client = cl;
	SV_Redirect_SendShowMenu(cl, keys, text);
	st->menuOpen = true;
}

// Handles one "menuselect <slot>" from a player with an open redirect menu (slot 1..8 pick a destination,
// 9 pages forward, 10 exits). Returns true when consumed.
static bool SV_Redirect_MenuSelect(client_t *cl, int slot)
{
	redirect_client_t *st = &g_redirect[SV_Redirect_SlotOf(cl)];
	if (!st->menuOpen)
		return false;

	redirect_whitelist_entry_t *options[REDIRECT_MAX_WHITELIST_ENTRIES];
	int total = SV_Redirect_CollectMenuOptions(options, REDIRECT_MAX_WHITELIST_ENTRIES);
	int pages = total == 0 ? 0 : (total + REDIRECT_MENU_ITEMS_PER_PAGE - 1) / REDIRECT_MENU_ITEMS_PER_PAGE;

	if (slot == REDIRECT_MENU_NEXT_KEY && (st->menuPage + 1) < pages)
	{
		st->menuPage++;
		SV_Redirect_ShowMenu(cl);
		return true;
	}
	if (slot == REDIRECT_MENU_EXIT_SLOT)
	{
		st->menuOpen = false;
		return true;
	}
	if (slot >= 1 && slot <= REDIRECT_MENU_ITEMS_PER_PAGE)
	{
		int idx = st->menuPage * REDIRECT_MENU_ITEMS_PER_PAGE + (slot - 1);
		if (idx < total)
		{
			st->menuOpen = false;
			netadr_t dest;
			SV_Redirect_EntryToAdr(options[idx], &dest);
			host_client = cl;
			// Forward/validate against the forward address; show the cosmetic display address if present.
			const char *shown = options[idx]->display[0] ? options[idx]->display : NET_AdrToString(dest);
			SV_ClientPrintf("Redirecting you to %s...\n", shown);
			SV_Redirect_RequestForClient(cl, &dest, false);
			return true;
		}
	}
	return true; // an invalid key on an open menu is still ours to swallow
}

// Reads the chat text out of a "say"/"say_team" stringcmd into out (de-quoted). Returns false if cmd is not
// a chat command.
static bool SV_Redirect_ParseSayText(const char *cmd, char *out, int outSize)
{
	const char *p = cmd;
	while (*p == ' ' || *p == '\t')
		p++;
	const char *verbEnd = p;
	while (*verbEnd && *verbEnd != ' ' && *verbEnd != '\t')
		verbEnd++;
	int verbLen = (int)(verbEnd - p);
	bool isSay = (verbLen == 3 && !Q_strnicmp(p, "say", 3)) ||
	             (verbLen == 8 && !Q_strnicmp(p, "say_team", 8));
	if (!isSay)
		return false;

	p = verbEnd;
	while (*p == ' ' || *p == '\t')
		p++;
	int ci = 0;
	if (*p == '"')
		p++;
	while (*p && ci < outSize - 1)
		out[ci++] = *p++;
	while (ci > 0 && (out[ci - 1] == '"' || out[ci - 1] == '\n' || out[ci - 1] == ' '))
		ci--;
	out[ci] = '\0';
	return true;
}

// cmd is the raw client stringcmd. Returns true only when it is a "/server" chat command (opens the menu) or
// a "menuselect" for an open redirect menu, both of which this function has handled (the caller then
// suppresses the command); ordinary chat and every other command fall through with false.
bool SV_Redirect_SayCommand(client_t *cl, const char *cmd)
{
	if (!SV_Redirect_Enabled() || !cmd || !cl || cl->fakeclient)
		return false;

	// "menuselect <n>" from a player with our menu open.
	if (!Q_strnicmp(cmd, "menuselect", 10) && (cmd[10] == ' ' || cmd[10] == '\t'))
		return SV_Redirect_MenuSelect(cl, Q_atoi(cmd + 11));

	char chat[128];
	if (!SV_Redirect_ParseSayText(cmd, chat, sizeof(chat)))
		return false;

	int prefixLen = (int)Q_strlen(REDIRECT_SAY_PREFIX);
	if (Q_strnicmp(chat, REDIRECT_SAY_PREFIX, prefixLen))
		return false;

	// Accept "/server" and the alias "/servers"; the char after the prefix must end it or be a space (so
	// "/serverfoo" is not ours). Any trailing text is ignored: selection is via the interactive menu only.
	const char *rest = chat + prefixLen;
	if (*rest == 's' || *rest == 'S') // "/servers"
		rest++;
	if (*rest != '\0' && *rest != ' ' && *rest != '\t')
		return false;

	redirect_client_t *st = &g_redirect[SV_Redirect_SlotOf(cl)];
	st->menuPage = 0;
	SV_Redirect_ShowMenu(cl);
	Con_DPrintf("sv_redirect: showing /server menu to %s\n", cl->name);
	return true;
}

static void SV_Redirect_f(void)
{
	if (cmd_source == src_command)
	{
		if (!g_psv.active)
		{
			Cmd_ForwardToServer();
			return;
		}
	}
	else if (host_client->netchan.remote_address.type != NA_LOOPBACK)
	{
		SV_ClientPrintf("You can't 'sv_redirect' because you are not a server operator\n");
		return;
	}

	if (!SV_Redirect_Enabled())
	{
		Con_Printf("sv_redirect is disabled. Set sv_redirect_enable 1 to use it.\n");
		return;
	}

	if (Cmd_Argc() < 3)
	{
		Con_Printf("usage: sv_redirect <#userid | name | all> <ip:port>\n");
		return;
	}

	// The engine tokenizer (COM_Parse) splits on ':', so "ip:port" arrives as several tokens; rebuild the
	// destination by concatenating everything after the target token.
	char destStr[128];
	destStr[0] = '\0';
	for (int i = 2; i < Cmd_Argc(); i++)
	{
		int have = Q_strlen(destStr);
		int add = Q_strlen(Cmd_Argv(i));
		if (have + add >= (int)sizeof(destStr))
			break;
		Q_memcpy(destStr + have, Cmd_Argv(i), add + 1);
	}

	netadr_t dest;
	if (!NET_StringToAdr(destStr, &dest))
	{
		Con_Printf("sv_redirect: could not resolve destination \"%s\"\n", destStr);
		return;
	}

	if (!SV_Redirect_ListMatch(g_redirectWhitelist, g_redirectWhitelistCount, &dest))
	{
		Con_Printf("sv_redirect: destination %s is not in the whitelist (%s); redirect rejected, client untouched\n",
			NET_AdrToString(dest), sv_redirect_whitelist.string);
		return;
	}

	const char *target = Cmd_Argv(1);
	bool all = !Q_stricmp(target, "all");
	bool byUserid = (target[0] == '#');
	int userid = byUserid ? Q_atoi(target + 1) : 0;

	int matched = 0;
	for (int i = 0; i < g_psvs.maxclients; i++)
	{
		client_t *cl = &g_psvs.clients[i];
		if (!cl->connected && !cl->active && !cl->spawned)
			continue;
		if (cl->fakeclient || cl->netchan.remote_address.type == NA_LOOPBACK)
			continue;

		bool hit = all || (byUserid && cl->userid == userid) || (!byUserid && !Q_stricmp(cl->name, target));
		if (!hit)
			continue;

		SV_Redirect_RequestForClient(cl, &dest, true);
		matched++;
	}

	if (matched == 0)
		Con_Printf("sv_redirect: no connected client matched \"%s\"\n", target);
}

static void SV_Redirect_Reload_f(void)
{
	if (!SV_Redirect_Enabled())
	{
		Con_Printf("sv_redirect is disabled. Set sv_redirect_enable 1 to use it.\n");
		return;
	}
	SV_Redirect_LoadWhitelist();
}

// ---------------------------------------------------------------------------------------------------------
// Engine integration
// ---------------------------------------------------------------------------------------------------------

void SV_Redirect_RegisterCvars(void)
{
	Cvar_RegisterVariable(&sv_redirect_enable);
	Cvar_RegisterVariable(&sv_redirect_whitelist);
	Cvar_RegisterVariable(&sv_redirect_timeout);
	Cvar_RegisterVariable(&sv_redirect_release);
	Cvar_RegisterVariable(&sv_redirect_offload_anchor);
	Cvar_RegisterVariable(&sv_redirect_max_sessions);
	Cvar_RegisterVariable(&sv_redirect_session_timeout);
}

void SV_Redirect_RegisterCommands(void)
{
	Cmd_AddCommand("sv_redirect", SV_Redirect_f);
	Cmd_AddCommand("sv_redirect_reload", SV_Redirect_Reload_f);

	for (int i = 0; i < MAX_CLIENTS; i++)
		g_redirect[i].fwd.sock = REDIRECT_INVALID_SOCKET;
	for (int i = 0; i < REDIRECT_SESSION_POOL_MAX; i++)
		g_redirectSessions[i].fwd.sock = REDIRECT_INVALID_SOCKET;
}

static void SV_Redirect_ResetForward(redirect_forward_t *fwd)
{
	SV_Redirect_CloseSocket(&fwd->sock);
	Q_memset(fwd, 0, sizeof(*fwd));
	fwd->sock = REDIRECT_INVALID_SOCKET;
	fwd->state = REDIRECT_IDLE;
	fwd->pending = REDIRECT_HS_NONE;
}

static void SV_Redirect_ResetSlot(redirect_client_t *st)
{
	SV_Redirect_ResetForward(&st->fwd);
	st->adoptedIn = false;
	Q_memset(&st->originControl, 0, sizeof(st->originControl));
	st->menuOpen = false;
	st->menuPage = 0;
}

// ---------------------------------------------------------------------------------------------------------
// Relay sessions: the forward for a player the origin has offloaded off its player array (no client_t)
// ---------------------------------------------------------------------------------------------------------

static void SV_Redirect_ResetSession(redirect_session_t *se)
{
	SV_Redirect_ResetForward(&se->fwd);
	se->inUse = false;
	Q_memset(&se->clientAddr, 0, sizeof(se->clientAddr));
	se->name[0] = '\0';
	se->lastActivity = 0.0;
}

static redirect_session_t *SV_Redirect_FindSessionByClient(const netadr_t *from)
{
	for (int i = 0; i < REDIRECT_SESSION_POOL_MAX; i++)
	{
		redirect_session_t *se = &g_redirectSessions[i];
		if (se->inUse && SV_Redirect_SameAdr(se->clientAddr, *from))
			return se;
	}
	return nullptr;
}

static redirect_session_t *SV_Redirect_AllocSession(void)
{
	int limit = SV_Redirect_SessionLimit();
	for (int i = 0; i < limit; i++)
	{
		if (!g_redirectSessions[i].inUse)
			return &g_redirectSessions[i];
	}
	return nullptr;
}

// Tears a relay session down: releases the destination(s) it still holds, closes the forward socket, and
// returns the pool entry. The real client is assumed gone (vanished-timeout) or reconnecting; nothing is sent
// to it.
static void SV_Redirect_FreeSession(redirect_session_t *se)
{
	if (se->fwd.state == REDIRECT_FORWARDING || se->fwd.state == REDIRECT_AWAIT_RECONNECT)
		SV_Redirect_SendRelease(&se->fwd, &se->fwd.curDest);
	if (se->fwd.pendingRelease)
		SV_Redirect_SendRelease(&se->fwd, &se->fwd.oldDest);
	SV_Redirect_ResetSession(se);
}

// Migrates a confirmed-handover forward out of the origin's client_t slot into a standalone relay session,
// then frees the client_t slot WITHOUT closing the forward socket or disconnecting the player. Returns true on
// success; on a full session pool it returns false and the caller keeps the forward anchored in the slot.
static bool SV_Redirect_Offload(client_t *cl)
{
	redirect_client_t *st = &g_redirect[SV_Redirect_SlotOf(cl)];

	redirect_session_t *se = SV_Redirect_AllocSession();
	if (!se)
	{
		Con_Printf("sv_redirect: relay-session pool full (sv_redirect_max_sessions %d); %s stays anchored on this slot\n",
			SV_Redirect_SessionLimit(), cl->name);
		return false;
	}

	// Move the whole forward (socket, tracker, stored connect packet, destinations) into the session.
	se->fwd = st->fwd;
	se->clientAddr = cl->netchan.remote_address;
	Q_strncpy(se->name, cl->name, sizeof(se->name) - 1);
	se->name[sizeof(se->name) - 1] = '\0';
	se->lastActivity = realtime;
	se->inUse = true;

	// Neutralise the slot's forward so the upcoming client_t teardown (SV_Redirect_ClientCleanup) does not
	// close the now-session-owned socket nor release the destination the session is actively relaying to.
	st->fwd.sock = REDIRECT_INVALID_SOCKET;
	st->fwd.state = REDIRECT_IDLE;
	st->fwd.pending = REDIRECT_HS_NONE;
	st->fwd.pendingRelease = false;

	Con_Printf("sv_redirect: offloaded %s to a relay session; origin slot %d freed, still relaying to %s\n",
		se->name, SV_Redirect_SlotOf(cl), NET_AdrToString(se->fwd.curDest));

	SV_Redirect_FreeClientSlot(cl);
	return true;
}

// Shared inbound forwarder core: advances the AWAIT_RECONNECT->FORWARDING confirmation and relays one client
// datagram to the current destination. Returns true when the datagram was consumed (true for every datagram
// while AWAIT/FORWARDING). *confirmed is set true exactly on the AWAIT_RECONNECT->FORWARDING edge so a caller
// on a client slot can react (offload the anchor).
static bool SV_Redirect_ForwardInbound(redirect_forward_t *fwd, unsigned char *data, int cursize, bool *confirmed)
{
	if (confirmed)
		*confirmed = false;

	if (fwd->state == REDIRECT_AWAIT_RECONNECT)
	{
		if (*(uint32 *)data == 0xFFFFFFFF || cursize < REDIRECT_NETCHAN_HEADER_SIZE)
			return true; // drop; the player has not come back on the new server yet

		int ack = SV_Redirect_PeekAck(data);
		if (ack < fwd->firstInjectedSeq)
			return true; // still addressing the origin from before the reconnect; drop

		fwd->state = REDIRECT_FORWARDING;

		// The client has demonstrably moved onto the new destination (it is acking our reconnect injection).
		// Only now is it safe to free the slot on the destination we re-pointed away from.
		if (fwd->pendingRelease)
		{
			SV_Redirect_SendRelease(fwd, &fwd->oldDest);
			fwd->pendingRelease = false;
		}

		if (confirmed)
			*confirmed = true;
	}

	if (fwd->state != REDIRECT_FORWARDING)
		return false;

	if (cursize >= REDIRECT_NETCHAN_HEADER_SIZE && *(uint32 *)data != 0xFFFFFFFF)
	{
		int seq = SV_Redirect_PeekSequence(data);
		if (seq > fwd->clientSeq)
			fwd->clientSeq = seq;
		fwd->clientReliableAck = SV_Redirect_PeekReliableAckBit(data);
	}

	SV_Redirect_SendToDest(fwd->sock, &fwd->curDest, data, cursize);
	return true;
}

void SV_Redirect_StashConnectPacket(void)
{
	if (!SV_Redirect_Enabled())
		return;

	// Snapshot the raw connect datagram while net_message still holds it (the very top of SV_ConnectClient).
	// SV_ConnectClient later runs pfnClientDisconnect and Steam disconnect notifications on the reconnect
	// path, which can consume/overwrite net_message before SV_Redirect_CaptureConnect runs; reading it there
	// directly would miss the packet on a reconnect and leave the player non-redirectable.
	int len = net_message.cursize;
	if (len > 0 && len <= REDIRECT_CONNECT_PACKET_MAX)
	{
		Q_memcpy(g_stashedConnectPacket, net_message.data, len);
		g_stashedConnectPacketLen = len;
	}
	else
	{
		g_stashedConnectPacketLen = 0;
	}
}

void SV_Redirect_CaptureConnect(client_t *cl)
{
	if (!SV_Redirect_Enabled())
		return;

	redirect_client_t *st = &g_redirect[SV_Redirect_SlotOf(cl)];
	SV_Redirect_ResetSlot(st); // a fresh (re)connection ends any stale forward state for this slot

	// Store the packet snapshotted at the top of this connect, so a reconnect refreshes it just like a
	// first connect. Without a valid snapshot the slot keeps connectPacketLen 0 (not redirectable).
	if (g_stashedConnectPacketLen > 0)
	{
		Q_memcpy(st->fwd.connectPacket, g_stashedConnectPacket, g_stashedConnectPacketLen);
		st->fwd.connectPacketLen = g_stashedConnectPacketLen;
	}
}

void SV_Redirect_MarkAdopted(client_t *cl, const netadr_t *originControl)
{
	redirect_client_t *st = &g_redirect[SV_Redirect_SlotOf(cl)];
	st->adoptedIn = true;
	st->originControl = *originControl;
}

// A player's real origin, re-pointing its single forward elsewhere (or tearing it down), asked this server --
// which only had the player forwarded in -- to release the orphaned slot. The sender is the forward socket, so
// it matches the adopted client whose netchan peer is that address. Drops exactly that client, nobody else.
void SV_Redirect_HandleReleaseCommand(const netadr_t *from)
{
	if (!SV_Redirect_Enabled() || sv_redirect_release.value == 0.0f)
		return;

	for (int i = 0; i < g_psvs.maxclients; i++)
	{
		client_t *cl = &g_psvs.clients[i];
		if (!cl->connected && !cl->active && !cl->spawned)
			continue;

		redirect_client_t *st = &g_redirect[i];
		if (!st->adoptedIn || !SV_Redirect_SameAdr(cl->netchan.remote_address, *from))
			continue;

		Con_Printf("sv_redirect: origin %s released forwarded-in %s (slot %d); dropping\n",
			NET_AdrToString(*from), cl->name, i);
		SV_DropClient(cl, FALSE, REDIRECT_RELEASE_REASON);
		return;
	}
}

bool SV_Redirect_IsForwarding(const client_t *cl)
{
	if (!SV_Redirect_Enabled())
		return false;

	const redirect_client_t *st = &g_redirect[SV_Redirect_SlotOf(cl)];
	return st->fwd.state == REDIRECT_AWAIT_RECONNECT || st->fwd.state == REDIRECT_FORWARDING;
}

void SV_Redirect_ClientCleanup(const client_t *cl)
{
	redirect_client_t *st = &g_redirect[SV_Redirect_SlotOf(cl)];

	// The origin is tearing down this player's forward (disconnect, or a handover that never completed): free
	// the slot(s) we still hold on destination servers before the socket closes, so they do not linger until
	// their own sv_timeout. The real client is gone or being dropped here, so nothing is disturbed. Note: an
	// offload has already neutralised this slot's forward (socket moved to a relay session, state IDLE), so
	// freeing the client_t after an offload runs through here as a harmless reset.
	if (st->fwd.state == REDIRECT_FORWARDING || st->fwd.state == REDIRECT_AWAIT_RECONNECT)
		SV_Redirect_SendRelease(&st->fwd, &st->fwd.curDest);
	if (st->fwd.pendingRelease)
		SV_Redirect_SendRelease(&st->fwd, &st->fwd.oldDest);

	SV_Redirect_ResetSlot(st);
}

// From SV_ReadPackets for a client packet whose address matched this slot. Returns true when consumed by the
// forwarder (the caller then skips Netchan_Process). On the confirmed-handover edge, with anchor offload on,
// the player is migrated to a relay session and this client_t slot is freed before returning.
bool SV_Redirect_FilterClientPacket(client_t *cl)
{
	if (!SV_Redirect_Enabled())
		return false;

	redirect_client_t *st = &g_redirect[SV_Redirect_SlotOf(cl)];
	if (st->fwd.state != REDIRECT_AWAIT_RECONNECT && st->fwd.state != REDIRECT_FORWARDING)
		return false;

	bool confirmed = false;
	if (!SV_Redirect_ForwardInbound(&st->fwd, net_message.data, net_message.cursize, &confirmed))
		return false;

	// Keep the slot alive: forwarding bypasses Netchan_Process, so without this SV_CheckTimeouts would drop
	// the player (and free the slot, ending the forward) after sv_timeout while they are actively playing. When
	// we are about to offload the anchor the slot is freed anyway, so this is a harmless no-op in that case.
	cl->netchan.last_received = (float)realtime;

	// The handover is now confirmed: stop consuming a playable origin slot by moving the forward into a relay
	// session and freeing the client_t. Best-effort -- a full session pool leaves the player anchored here.
	if (confirmed && SV_Redirect_OffloadEnabled())
		SV_Redirect_Offload(cl);

	return true;
}

// Services one relay session's forward: pending handshake, destination->client relay, re-point handshake
// deadlines and the AWAIT/reconnect retransmit. seed is nullptr (a session has no client_t netchan to seed
// from); a re-point reuses the session's live tracker.
static void SV_Redirect_RunSessionFrame(redirect_session_t *se)
{
	redirect_forward_t *fwd = &se->fwd;

	SV_Redirect_PumpSocket(fwd, &se->clientAddr, se->name, nullptr);

	if (fwd->pending != REDIRECT_HS_NONE)
	{
		if (realtime >= fwd->penDeadline)
			SV_Redirect_AbortPending(fwd, "destination did not complete the handshake in time");
		else if (realtime >= fwd->penNextRetransmit)
		{
			if (fwd->pending == REDIRECT_HS_CHALLENGE)
				SV_Redirect_SendGetChallenge(fwd);
			else
				SV_Redirect_SendConnect(fwd);
			fwd->penNextRetransmit = realtime + REDIRECT_HANDSHAKE_RETRANSMIT_SECONDS;
		}
	}

	if (fwd->state == REDIRECT_AWAIT_RECONNECT)
	{
		if (realtime >= fwd->reconnectDeadline)
		{
			// A re-point the client never completed. There is no client_t to drop (and the player is still live
			// on the destination we were re-pointing away from), so revert to that destination and resume
			// relaying rather than tearing the session down and stranding a playing client.
			if (fwd->pendingRelease)
			{
				Con_Printf("sv_redirect: %s did not complete the re-point to %s; reverting to %s\n",
					se->name, NET_AdrToString(fwd->curDest), NET_AdrToString(fwd->oldDest));
				fwd->curDest = fwd->oldDest;
				fwd->pendingRelease = false;
			}
			else
			{
				Con_Printf("sv_redirect: %s did not complete the re-point to %s; resuming relay\n",
					se->name, NET_AdrToString(fwd->curDest));
			}
			fwd->state = REDIRECT_FORWARDING;
		}
		else if (realtime >= fwd->nextReconnect)
		{
			SV_Redirect_SendReconnect(fwd, &se->clientAddr);
			fwd->nextReconnect = realtime + REDIRECT_RECONNECT_RETRANSMIT_SECONDS;
		}
	}

	// Vanished-client timeout: if the real client has stopped sending entirely, the session is dead weight.
	// Free it (releasing the current destination) so the destination slot and the forward socket are reclaimed.
	if (se->inUse && realtime - se->lastActivity > sv_redirect_session_timeout.value)
	{
		Con_Printf("sv_redirect: relay session for %s timed out (no client traffic for %.0fs); tearing down\n",
			se->name, sv_redirect_session_timeout.value);
		SV_Redirect_FreeSession(se);
	}
}

bool SV_Redirect_FilterSessionPacket(const netadr_t *from, unsigned char *data, int len)
{
	if (!SV_Redirect_Enabled())
		return false;

	redirect_session_t *se = SV_Redirect_FindSessionByClient(from);
	if (!se)
		return false;

	// A connectionless datagram from a relay session's client means the real client is re-establishing a direct
	// connection to this origin (it left the destination): drop the session and let normal handling proceed.
	if (len >= 4 && *(uint32 *)data == 0xFFFFFFFF)
	{
		Con_Printf("sv_redirect: %s is reconnecting directly to the origin; dropping its relay session\n", se->name);
		SV_Redirect_FreeSession(se);
		return false;
	}

	se->lastActivity = realtime;
	bool confirmed = false;
	SV_Redirect_ForwardInbound(&se->fwd, data, len, &confirmed);
	return true;
}

void SV_Redirect_RunFrame(void)
{
	if (!SV_Redirect_Enabled())
		return;

	for (int i = 0; i < g_psvs.maxclients; i++)
	{
		client_t *cl = &g_psvs.clients[i];
		redirect_client_t *st = &g_redirect[i];
		redirect_forward_t *fwd = &st->fwd;

		if (fwd->pending == REDIRECT_HS_NONE && fwd->state == REDIRECT_IDLE)
			continue;

		SV_Redirect_PumpSocket(fwd, &cl->netchan.remote_address, cl->name, &cl->netchan);

		if (fwd->pending != REDIRECT_HS_NONE)
		{
			if (realtime >= fwd->penDeadline)
				SV_Redirect_AbortPending(fwd, "destination did not complete the handshake in time");
			else if (realtime >= fwd->penNextRetransmit)
			{
				if (fwd->pending == REDIRECT_HS_CHALLENGE)
					SV_Redirect_SendGetChallenge(fwd);
				else
					SV_Redirect_SendConnect(fwd);
				fwd->penNextRetransmit = realtime + REDIRECT_HANDSHAKE_RETRANSMIT_SECONDS;
			}
		}

		if (fwd->state == REDIRECT_AWAIT_RECONNECT)
		{
			if (realtime >= fwd->reconnectDeadline)
			{
				Con_Printf("sv_redirect: %s never came back on %s; dropping\n", cl->name, NET_AdrToString(fwd->curDest));
				SV_DropClient(cl, FALSE, "Redirect failed: client did not reconnect");
			}
			else if (realtime >= fwd->nextReconnect)
			{
				SV_Redirect_SendReconnect(fwd, &cl->netchan.remote_address);
				fwd->nextReconnect = realtime + REDIRECT_RECONNECT_RETRANSMIT_SECONDS;
			}
		}
	}

	for (int i = 0; i < REDIRECT_SESSION_POOL_MAX; i++)
	{
		redirect_session_t *se = &g_redirectSessions[i];
		if (se->inUse)
			SV_Redirect_RunSessionFrame(se);
	}
}
