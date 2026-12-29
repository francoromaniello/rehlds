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

#ifdef _WIN32
#include <winsock2.h>
#else
#include <sys/socket.h>
#include <netinet/in.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#endif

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

const int REDIRECT_MAX_WHITELIST_ENTRIES = 256;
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

static redirect_whitelist_entry_t g_redirectWhitelist[REDIRECT_MAX_WHITELIST_ENTRIES];
static int g_redirectWhitelistCount = 0;
static bool g_redirectWhitelistLoaded = false;

enum redirect_state_t
{
	REDIRECT_IDLE,            // not redirecting; the client is a normal local player
	REDIRECT_AWAIT_RECONNECT, // seqadopt + reconnect sent, waiting for the client to come back on the new server
	REDIRECT_FORWARDING,      // datagrams flow client <-> destination through the origin, byte-for-byte
};

enum redirect_handshake_t
{
	REDIRECT_HS_NONE,
	REDIRECT_HS_CHALLENGE,  // getchallenge sent to the (pending) destination
	REDIRECT_HS_CONNECTING, // connect sent to the (pending) destination
};

// Per-slot forward state, kept in a parallel array because client_t is ABI-locked (struct_offsets_tests).
struct redirect_client_t
{
	redirect_state_t state;

	// The active forward target (valid while FORWARDING) and its dedicated socket.
	redirect_socket_t curSock;
	netadr_t curDest;

	// A handshake in progress to a new destination (the first hop, or a re-point while already forwarding).
	redirect_handshake_t pending;
	redirect_socket_t penSock;
	netadr_t penDest;
	char penChallenge[64];
	double penDeadline;
	double penNextRetransmit;

	// Netchan tracker. Seeded from cl->netchan when a redirect begins on an IDLE client, then kept live from
	// the headers of every forwarded packet so a second (multi-hop) seqadopt is accurate even though the
	// origin's own netchan for this slot is frozen once forwarding starts.
	int clientSeq;           // highest sequence received from the client
	int seqToClient;         // highest sequence sent/forwarded to the client
	int reliableBitToClient; // reliable-ack toggle last echoed to the client
	int clientReliableAck;   // reliable-ack toggle the client last echoed

	int firstInjectedSeq;    // sequence of the first reconnect injection, for reconnect detection
	double nextReconnect;    // retransmit timer for the reconnect injection
	double reconnectDeadline;

	// The client's original connect packet, captured at connect time and replayed to each destination.
	unsigned char connectPacket[REDIRECT_CONNECT_PACKET_MAX];
	int connectPacketLen;
};

static redirect_client_t g_redirect[MAX_CLIENTS];

static bool SV_Redirect_Enabled(void)
{
	return sv_redirect_enable.value != 0.0f;
}

static int SV_Redirect_SlotOf(const client_t *cl)
{
	return (int)(cl - g_psvs.clients);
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
	char buf[128];
	int len = 0;

	// Copy while trimming leading whitespace and stopping at end of line or an inline comment.
	const char *p = line;
	while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
		p++;

	if (*p == '\0' || *p == REDIRECT_COMMENT_HASH || (p[0] == REDIRECT_COMMENT_SLASH && p[1] == REDIRECT_COMMENT_SLASH))
		return false;

	while (*p && *p != '\r' && *p != '\n' && *p != '\t' && *p != ' ' && *p != REDIRECT_COMMENT_HASH)
	{
		if (p[0] == REDIRECT_COMMENT_SLASH && p[1] == REDIRECT_COMMENT_SLASH)
			break;
		if (len >= (int)sizeof(buf) - 1)
			return false;
		buf[len++] = *p++;
	}
	buf[len] = '\0';

	if (len == 0)
		return false;

	// Split off an optional ":port".
	char *colon = Q_strrchr(buf, ':');
	bool anyPort = true;
	unsigned short port = 0;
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
		anyPort = false;
		port = (unsigned short)portNum;
	}

	// Split the IP into four octets.
	redirect_whitelist_entry_t entry;
	int octetIndex = 0;
	char *token = buf;
	for (char *q = buf;; q++)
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

	entry.anyPort = anyPort;
	entry.port = port;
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

void SV_Redirect_LoadWhitelist(void)
{
	g_redirectWhitelistCount = 0;
	g_redirectWhitelistLoaded = false;

	if (!SV_Redirect_Enabled())
		return;

	const char *fileName = sv_redirect_whitelist.string;
	if (!fileName || !fileName[0])
		return;

	int length = 0;
	unsigned char *data = COM_LoadFileForMe(fileName, &length);
	if (!data)
	{
		Con_Printf("sv_redirect: whitelist file \"%s\" not found in the gamedir; every destination will be rejected until it exists (use sv_redirect_reload after creating it)\n", fileName);
		return;
	}

	int lineStart = 0;
	for (int i = 0; i <= length; i++)
	{
		if (i == length || data[i] == '\n')
		{
			char line[128];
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
	g_redirectWhitelistLoaded = true;
	Con_Printf("sv_redirect: loaded %d destination(s) from \"%s\"\n", g_redirectWhitelistCount, fileName);
}

// ---------------------------------------------------------------------------------------------------------
// Dedicated per-client forward sockets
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
	if (fcntl(s, F_SETFL, O_NONBLOCK) < 0)
	{
		close(s);
		return REDIRECT_INVALID_SOCKET;
	}
#endif

	// Bind to any local address/port: the OS picks a routable source for a remote destination and a unique
	// ephemeral port so the destination sees each redirected client as a distinct peer. Never bound to
	// loopback, so the same path works same-host and cross-host.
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

static int SV_Redirect_PeekCarriesReliable(const unsigned char *d)
{
	return (int)(*(uint32 *)(d) >> 31);
}

// Builds and sends one svc_stufftext "reconnect" packet in the client's sequence space. The client, under
// cl_filterstuffcmd 1, honours only "reconnect": it runs Netchan_Clear (which preserves the sequence
// counters) and re-sends "new" over the SAME netchan, so there is no visible reconnect prompt.
static void SV_Redirect_SendReconnect(redirect_client_t *st, const netadr_t *clientAddr)
{
	unsigned char buf[64];
	int seq = ++st->seqToClient;

	uint32 w1 = (uint32)seq | (1u << 31); // reliable payload
	uint32 w2 = (uint32)st->clientSeq | ((uint32)(st->reliableBitToClient & 1) << 31);
	*(uint32 *)(buf) = w1;
	*(uint32 *)(buf + 4) = w2;

	int len = REDIRECT_NETCHAN_HEADER_SIZE;
	buf[len++] = svc_stufftext;
	const char *cmd = "reconnect\n";
	Q_memcpy(&buf[len], cmd, Q_strlen(cmd) + 1);
	len += Q_strlen(cmd) + 1;

	// Pad up to the engine's minimum packet size (as Netchan_Transmit does) before munging the payload.
	while (len < REDIRECT_MIN_PACKET_SIZE)
		buf[len++] = svc_nop;

	COM_Munge2(&buf[REDIRECT_NETCHAN_HEADER_SIZE], len - REDIRECT_NETCHAN_HEADER_SIZE, (unsigned char)seq);

	netadr_t to = *clientAddr;
	NET_SendPacket(NS_SERVER, len, buf, to);
}

// Tells the destination to adopt the client's current sequence/reliable state (see SV_SeqAdopt), so it
// continues the one sequence space the client keeps across the reconnect.
static void SV_Redirect_SendSeqAdopt(redirect_client_t *st, redirect_socket_t s, const netadr_t *dest)
{
	int incoming = st->clientSeq;
	int outgoing = st->seqToClient + REDIRECT_SEQ_MARGIN;
	int incomingReliable = st->reliableBitToClient & 1;
	int reliable = st->clientReliableAck & 1;

	char data[128];
	int n = Q_snprintf(data, sizeof(data), "\xFF\xFF\xFF\xFF" "seqadopt %d %d %d %d\n",
		incoming, outgoing, incomingReliable, reliable);
	SV_Redirect_SendToDest(s, dest, data, n);

	Con_Printf("sv_redirect: told %s to adopt in=%d out=%d ir=%d rs=%d\n",
		NET_AdrToString(*dest), incoming, outgoing, incomingReliable, reliable);
}

// ---------------------------------------------------------------------------------------------------------
// Handshake with a destination, on the client's behalf, using the stored connect packet
// ---------------------------------------------------------------------------------------------------------

static void SV_Redirect_SendGetChallenge(redirect_client_t *st)
{
	const char *msg = "\xFF\xFF\xFF\xFF" "getchallenge steam\n";
	SV_Redirect_SendToDest(st->penSock, &st->penDest, msg, Q_strlen(msg) + 1);
}

// Replays the stored connect packet to the pending destination with the challenge token (index 2 of the
// connectionless body) replaced by the one the destination just issued to our socket.
static void SV_Redirect_SendConnect(redirect_client_t *st)
{
	const int markerSize = 4;
	if (st->connectPacketLen <= markerSize)
		return;

	const unsigned char *body = st->connectPacket + markerSize;
	int bodyLen = st->connectPacketLen - markerSize;

	// Locate token index 2 (the challenge) in the space-separated body.
	int begin = 0, end = 0, tokenIndex = 0, i = 0;
	for (; i < bodyLen && tokenIndex < 2; i++)
	{
		if (body[i] == ' ')
			tokenIndex++;
	}
	begin = i;
	for (end = begin; end < bodyLen && body[end] != ' ' && body[end] != '\n' && body[end] != '\0'; end++)
		;

	if (begin >= bodyLen)
		return;

	unsigned char out[REDIRECT_CONNECT_PACKET_MAX + 64];
	int outLen = 0;
	Q_memcpy(out, st->connectPacket, markerSize + begin);
	outLen = markerSize + begin;

	int challengeLen = Q_strlen(st->penChallenge);
	Q_memcpy(out + outLen, st->penChallenge, challengeLen);
	outLen += challengeLen;

	int tailLen = bodyLen - end;
	Q_memcpy(out + outLen, body + end, tailLen);
	outLen += tailLen;

	SV_Redirect_SendToDest(st->penSock, &st->penDest, out, outLen);
}

static void SV_Redirect_AbortPending(redirect_client_t *st, const char *reason)
{
	Con_Printf("sv_redirect: handshake with %s aborted: %s\n", NET_AdrToString(st->penDest), reason);
	SV_Redirect_CloseSocket(&st->penSock);
	st->pending = REDIRECT_HS_NONE;
}

// The pending destination accepted the connection: begin the handover. Seeds the tracker from the origin's
// live netchan on a first hop (the client is still a local player), or keeps the already-live tracker on a
// multi-hop re-point.
static void SV_Redirect_BeginHandover(client_t *cl, redirect_client_t *st)
{
	if (st->state == REDIRECT_IDLE)
	{
		st->clientSeq = cl->netchan.incoming_sequence;
		st->seqToClient = cl->netchan.outgoing_sequence > 0 ? cl->netchan.outgoing_sequence - 1 : 0;
		st->reliableBitToClient = cl->netchan.incoming_reliable_sequence;
		st->clientReliableAck = cl->netchan.incoming_reliable_acknowledged;
	}

	// Re-point the active forward target to the pending one (A->C directly, never chaining A->B->C).
	SV_Redirect_CloseSocket(&st->curSock);
	st->curSock = st->penSock;
	st->curDest = st->penDest;
	st->penSock = REDIRECT_INVALID_SOCKET;
	st->pending = REDIRECT_HS_NONE;

	SV_Redirect_SendSeqAdopt(st, st->curSock, &st->curDest);

	st->firstInjectedSeq = st->seqToClient + 1;
	SV_Redirect_SendReconnect(st, &cl->netchan.remote_address);
	st->nextReconnect = realtime + REDIRECT_RECONNECT_RETRANSMIT_SECONDS;
	st->reconnectDeadline = realtime + sv_redirect_timeout.value;
	st->state = REDIRECT_AWAIT_RECONNECT;

	Con_Printf("sv_redirect: %s now redirected to %s (reconnect injected, forwarding)\n",
		cl->name, NET_AdrToString(st->curDest));
}

static void SV_Redirect_HandlePendingDatagram(client_t *cl, redirect_client_t *st, unsigned char *data, int len)
{
	if (*(uint32 *)data != 0xFFFFFFFF)
		return; // netchan traffic from the pending destination is useless until the client switches over

	const char *body = (const char *)(data + 4);
	char c = body[0];

	if (c == S2C_CHALLENGE && st->pending == REDIRECT_HS_CHALLENGE)
	{
		// "A00000000 <challenge> ..." -- the challenge is token index 1.
		const char *p = body;
		while (*p && *p != ' ')
			p++;
		while (*p == ' ')
			p++;
		int ci = 0;
		while (*p && *p != ' ' && *p != '\n' && ci < (int)sizeof(st->penChallenge) - 1)
			st->penChallenge[ci++] = *p++;
		st->penChallenge[ci] = '\0';

		st->pending = REDIRECT_HS_CONNECTING;
		st->penNextRetransmit = realtime + REDIRECT_HANDSHAKE_RETRANSMIT_SECONDS;
		SV_Redirect_SendConnect(st);
	}
	else if (c == S2C_CONNECTION && st->pending == REDIRECT_HS_CONNECTING)
	{
		SV_Redirect_BeginHandover(cl, st);
	}
	else if (c == REDIRECT_S2C_REJECT || c == REDIRECT_S2C_BADPASSWORD)
	{
		SV_Redirect_AbortPending(st, "destination rejected the connection");
	}
}

// ---------------------------------------------------------------------------------------------------------
// Command handlers
// ---------------------------------------------------------------------------------------------------------

// Starts (or re-points) the redirect of one connected client to dest. dest has already been validated.
static void SV_Redirect_StartForClient(client_t *cl, const netadr_t *dest)
{
	int slot = SV_Redirect_SlotOf(cl);
	redirect_client_t *st = &g_redirect[slot];

	if (st->connectPacketLen <= 0)
	{
		Con_Printf("sv_redirect: %s has no stored connect packet (connected before the feature was enabled); cannot redirect\n", cl->name);
		return;
	}

	if ((st->state == REDIRECT_FORWARDING || st->pending != REDIRECT_HS_NONE) &&
		NET_CompareAdr(st->curDest, *(netadr_t *)dest) && st->pending == REDIRECT_HS_NONE)
	{
		Con_Printf("sv_redirect: %s is already served by %s\n", cl->name, NET_AdrToString(*dest));
		return;
	}

	// Replace any pending handshake (operator re-points before the previous target accepted).
	if (st->pending != REDIRECT_HS_NONE)
		SV_Redirect_CloseSocket(&st->penSock);

	st->penSock = SV_Redirect_OpenSocket();
	if (st->penSock == REDIRECT_INVALID_SOCKET)
	{
		Con_Printf("sv_redirect: could not open a forward socket for %s\n", cl->name);
		st->pending = REDIRECT_HS_NONE;
		return;
	}

	st->penDest = *dest;
	st->pending = REDIRECT_HS_CHALLENGE;
	st->penDeadline = realtime + sv_redirect_timeout.value;
	st->penNextRetransmit = realtime + REDIRECT_HANDSHAKE_RETRANSMIT_SECONDS;
	SV_Redirect_SendGetChallenge(st);

	Con_Printf("sv_redirect: redirecting %s to %s (handshaking with destination)\n",
		cl->name, NET_AdrToString(*dest));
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

	if (Cmd_Argc() != 3)
	{
		Con_Printf("usage: sv_redirect <#userid | name | all> <ip:port>\n");
		return;
	}

	netadr_t dest;
	if (!NET_StringToAdr((char *)Cmd_Argv(2), &dest))
	{
		Con_Printf("sv_redirect: could not resolve destination \"%s\"\n", Cmd_Argv(2));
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

		SV_Redirect_StartForClient(cl, &dest);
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
}

void SV_Redirect_RegisterCommands(void)
{
	Cmd_AddCommand("sv_redirect", SV_Redirect_f);
	Cmd_AddCommand("sv_redirect_reload", SV_Redirect_Reload_f);

	for (int i = 0; i < MAX_CLIENTS; i++)
	{
		g_redirect[i].curSock = REDIRECT_INVALID_SOCKET;
		g_redirect[i].penSock = REDIRECT_INVALID_SOCKET;
	}
}

void SV_Redirect_CaptureConnect(client_t *cl)
{
	if (!SV_Redirect_Enabled())
		return;

	int slot = SV_Redirect_SlotOf(cl);
	redirect_client_t *st = &g_redirect[slot];

	// A fresh connection ends any stale forward state for this slot.
	SV_Redirect_CloseSocket(&st->curSock);
	SV_Redirect_CloseSocket(&st->penSock);
	Q_memset(st, 0, sizeof(*st));
	st->curSock = REDIRECT_INVALID_SOCKET;
	st->penSock = REDIRECT_INVALID_SOCKET;
	st->state = REDIRECT_IDLE;
	st->pending = REDIRECT_HS_NONE;

	int len = net_message.cursize;
	if (len > REDIRECT_CONNECT_PACKET_MAX)
		len = 0; // too large to replay; the slot simply cannot be redirected
	if (len > 0)
	{
		Q_memcpy(st->connectPacket, net_message.data, len);
		st->connectPacketLen = len;
	}
}

bool SV_Redirect_IsForwarding(const client_t *cl)
{
	if (!SV_Redirect_Enabled())
		return false;

	const redirect_client_t *st = &g_redirect[SV_Redirect_SlotOf(cl)];
	return st->state == REDIRECT_AWAIT_RECONNECT || st->state == REDIRECT_FORWARDING;
}

void SV_Redirect_ClientCleanup(const client_t *cl)
{
	redirect_client_t *st = &g_redirect[SV_Redirect_SlotOf(cl)];
	SV_Redirect_CloseSocket(&st->curSock);
	SV_Redirect_CloseSocket(&st->penSock);
	Q_memset(st, 0, sizeof(*st));
	st->curSock = REDIRECT_INVALID_SOCKET;
	st->penSock = REDIRECT_INVALID_SOCKET;
	st->state = REDIRECT_IDLE;
	st->pending = REDIRECT_HS_NONE;
}

// Called from SV_ReadPackets for a client packet whose address matched this slot. Returns true when the
// packet was consumed by the forwarder (the caller must then skip Netchan_Process).
bool SV_Redirect_FilterClientPacket(client_t *cl)
{
	if (!SV_Redirect_Enabled())
		return false;

	redirect_client_t *st = &g_redirect[SV_Redirect_SlotOf(cl)];

	if (st->state == REDIRECT_AWAIT_RECONNECT)
	{
		// Connectionless packets before the reconnect are a fresh handshake to the origin; ignore here and
		// let them fall through to normal processing is not wanted, so drop. Netchan packets: once the
		// client acknowledges our injection it has run the reconnect and switched to the new server's space.
		if (*(uint32 *)net_message.data == 0xFFFFFFFF || net_message.cursize < REDIRECT_NETCHAN_HEADER_SIZE)
			return true;

		int ack = SV_Redirect_PeekAck(net_message.data);
		if (ack < st->firstInjectedSeq)
			return true; // still addressing the origin from before the reconnect; drop

		st->state = REDIRECT_FORWARDING;
	}

	if (st->state != REDIRECT_FORWARDING)
		return false;

	// Keep the slot alive: forwarding bypasses Netchan_Process, so without this SV_CheckTimeouts would drop
	// the client (and free the slot, ending the forward) after sv_timeout even while it is actively playing.
	cl->netchan.last_received = (float)realtime;

	if (net_message.cursize >= REDIRECT_NETCHAN_HEADER_SIZE && *(uint32 *)net_message.data != 0xFFFFFFFF)
	{
		int seq = SV_Redirect_PeekSequence(net_message.data);
		if (seq > st->clientSeq)
			st->clientSeq = seq;
		st->clientReliableAck = SV_Redirect_PeekReliableAckBit(net_message.data);
	}

	SV_Redirect_SendToDest(st->curSock, &st->curDest, net_message.data, net_message.cursize);
	return true;
}

static void SV_Redirect_PumpSocket(client_t *cl, redirect_client_t *st, redirect_socket_t s, bool pending)
{
	if (s == REDIRECT_INVALID_SOCKET)
		return;

	for (;;)
	{
		unsigned char buf[MAX_UDP_PACKET];
		struct sockaddr from;
		socklen_t fromLen = sizeof(from);
		int ret = recvfrom(s, (char *)buf, sizeof(buf), 0, &from, &fromLen);
		if (ret <= 0)
			break;

		netadr_t src;
		SockadrToNetadr(&from, &src);
		netadr_t expected = pending ? st->penDest : st->curDest;
		if (!NET_CompareAdr(src, expected))
			continue;

		if (pending)
		{
			SV_Redirect_HandlePendingDatagram(cl, st, buf, ret);
			// BeginHandover may have promoted penSock to curSock; stop reading the old pending handle.
			if (st->pending == REDIRECT_HS_NONE)
				return;
			continue;
		}

		// Active destination -> client. Only forward once the client is back on the new server.
		if (st->state != REDIRECT_FORWARDING)
			continue;

		if (ret >= REDIRECT_NETCHAN_HEADER_SIZE && *(uint32 *)buf != 0xFFFFFFFF)
		{
			int seq = SV_Redirect_PeekSequence(buf);
			if (seq > st->seqToClient)
				st->seqToClient = seq;
			st->reliableBitToClient = SV_Redirect_PeekReliableAckBit(buf);
		}

		netadr_t to = cl->netchan.remote_address;
		NET_SendPacket(NS_SERVER, ret, buf, to);
	}
}

void SV_Redirect_RunFrame(void)
{
	if (!SV_Redirect_Enabled())
		return;

	for (int i = 0; i < g_psvs.maxclients; i++)
	{
		client_t *cl = &g_psvs.clients[i];
		redirect_client_t *st = &g_redirect[i];

		if (st->pending == REDIRECT_HS_NONE && st->state == REDIRECT_IDLE)
			continue;

		SV_Redirect_PumpSocket(cl, st, st->penSock, true);
		SV_Redirect_PumpSocket(cl, st, st->curSock, false);

		// Pending-handshake retransmit / timeout.
		if (st->pending != REDIRECT_HS_NONE)
		{
			if (realtime >= st->penDeadline)
			{
				SV_Redirect_AbortPending(st, "destination did not complete the handshake in time");
			}
			else if (realtime >= st->penNextRetransmit)
			{
				if (st->pending == REDIRECT_HS_CHALLENGE)
					SV_Redirect_SendGetChallenge(st);
				else
					SV_Redirect_SendConnect(st);
				st->penNextRetransmit = realtime + REDIRECT_HANDSHAKE_RETRANSMIT_SECONDS;
			}
		}

		// Reconnect-injection retransmit / timeout.
		if (st->state == REDIRECT_AWAIT_RECONNECT)
		{
			if (realtime >= st->reconnectDeadline)
			{
				Con_Printf("sv_redirect: %s never came back on %s; dropping\n", cl->name, NET_AdrToString(st->curDest));
				SV_DropClient(cl, FALSE, "Redirect failed: client did not reconnect");
				SV_Redirect_ClientCleanup(cl);
			}
			else if (realtime >= st->nextReconnect)
			{
				SV_Redirect_SendReconnect(st, &cl->netchan.remote_address);
				st->nextReconnect = realtime + REDIRECT_RECONNECT_RETRANSMIT_SECONDS;
			}
		}
	}
}
