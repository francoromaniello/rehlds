#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

// Wire constants of the GoldSrc (protocol 48) network layer, taken from the ReHLDS sources
// (rehlds/engine/net.h, net_chan.cpp, sv_main.cpp).
namespace goldsrc {

inline constexpr std::uint32_t kConnectionlessMarker = 0xFFFFFFFFu;
inline constexpr std::size_t kConnectionlessMarkerSize = 4;

inline constexpr char kS2CChallenge = 'A';
inline constexpr char kS2CConnection = 'B';
inline constexpr char kS2CRejectBadPassword = '8';
inline constexpr char kS2CReject = '9';

inline constexpr std::string_view kGetChallengeCommand = "getchallenge steam\n";
// Leading token of any getchallenge request ("getchallenge\n" or "getchallenge steam\n").
inline constexpr std::string_view kGetChallengeCommandName = "getchallenge";
inline constexpr std::string_view kConnectCommandName = "connect";

inline constexpr int kProtocolVersion = 48;

inline constexpr std::size_t kNetchanHeaderSize = 8;
inline constexpr std::uint32_t kSequenceReliableFlag = 1u << 31;
inline constexpr std::uint32_t kSequenceFragmentFlag = 1u << 30;
inline constexpr std::uint32_t kSequenceValueMask = ~(kSequenceReliableFlag | kSequenceFragmentFlag);

// A server->client sequence offset MUST be a multiple of this so the renumbering stays transparent to
// everything that reads the sequence below the netchan layer:
//   * The outer payload is munged with COM_(Un)Munge2 keyed by (sequence & 0xFF). A multiple of 256
//     leaves that low byte unchanged, so the payload crosses the relay byte-identical with no re-munge.
//   * Delta compression references a frame by (delta_sequence & SV_UPDATE_MASK). The CLIENT echoes its
//     own translated incoming_sequence back to the server as a byte (ReHLDS sv_user.cpp:1475), and the
//     server deltas from its OWN frame ring, stored by its untranslated outgoing_sequence
//     (sv_main.cpp:1287,4643). Unless the offset is 0 mod SV_UPDATE_BACKUP the server deltas from the
//     wrong (nearby) frame -> drifting entity modelindex -> "Decals must hit mod_brush!" -> OOB index ->
//     heap corruption. SV_UPDATE_BACKUP is 8 (single) or 64 (multiplayer), both of which divide 256.
// 256 is the width of the delta_sequence byte, so it covers both constraints at once.
inline constexpr std::uint32_t kSequenceAlignment = 256;

// Netchan_Transmit pads every packet to this size with nop bytes.
inline constexpr std::size_t kMinNetchanPacketSize = 16;
inline constexpr std::size_t kMaxUdpPacketSize = 4096;

inline constexpr int kFragmentStreamCount = 2;
inline constexpr int kNormalFragmentStream = 0;

inline constexpr std::uint8_t kSvcNop = 1;
inline constexpr std::uint8_t kSvcPrint = 8;
inline constexpr std::uint8_t kSvcStuffText = 9;
inline constexpr std::uint8_t kSvcServerInfo = 11;

inline constexpr std::uint8_t kClcNop = 1;
inline constexpr std::uint8_t kClcStringCmd = 3;

inline constexpr std::string_view kReconnectStuffText = "reconnect\n";
// Unlike "reconnect" (the engine's seamless same-netchan level-change path, which keeps cached precache
// tables, delta baselines and client.dll weapon/viewmodel prediction state), "retry" drives the client
// through CL_Disconnect -> full handshake to cls.servername (the relay address), i.e. a from-scratch
// CL_ClearState reset. Like "reconnect" it is not "connect", so it passes cl_filterstuffcmd 1.
inline constexpr std::string_view kRetryStuffText = "retry\n";
inline constexpr std::string_view kNewClientCommand = "new";
// Sent by the relay to a freshly connected server to make it emit its signon (changelevel handover). The
// trailing newline matches how the engine buffers the command for the server's command tokenizer.
inline constexpr std::string_view kNewCommandLine = "new\n";
inline constexpr std::string_view kSendResourcesClientCommand = "sendres";
inline constexpr std::string_view kDropClientCommand = "dropclient\n";

} // namespace goldsrc
