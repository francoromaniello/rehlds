// Headless stand-in for a GoldSrc client, used to verify the in-engine redirect forwarder end to end.
//
// It points at ONE server address (--server, the origin) and only ever talks to that address, exactly as a
// real client does under cl_filterstuffcmd 1. When the origin is told to redirect it (sv_redirect), the
// origin forwards its datagrams to the destination and injects a "reconnect"; from the client's point of
// view this is indistinguishable from talking to the external relay, so this probe is unchanged from the
// relay-era one (--relay stays as an alias).
//
// It implements only what the verification needs: the connectionless handshake, a minimal netchan
// (sequencing, the reliable toggle protocol, fragment reassembly) and the client's reaction to
// svc_stufftext "reconnect" (Netchan_Clear followed by the "new" command on the same netchan). It never
// spawns into the game; after each svc_serverinfo it requests the resource list to exercise a multi-fragment
// transfer. Every notable event is printed as one line on stdout.

#include "common/byte_buffer.h"
#include "common/goldsrc_protocol.h"
#include "common/munge.h"
#include "common/netchan_packet.h"
#include "common/udp_socket.h"

#include <bzlib.h>
#include <poll.h>
#include <sys/socket.h>

#include <array>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <format>
#include <iostream>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

constexpr auto kSendInterval = 20ms;
constexpr auto kMoveInterval = 50ms;
constexpr auto kHandshakeRetransmitInterval = 500ms;
// During the sustain window the probe keeps a reliable message in flight (stop-and-wait) in addition to
// the unreliable moves, to exercise the reliable channel's ack longevity across a long reused-netchan
// session. A benign unknown stringcmd the server simply ignores.
constexpr auto kReliableKeepaliveInterval = 500ms;
constexpr std::string_view kReliableKeepaliveCommand = "_relay_probe_keepalive";
// Most reliable messages that have been handed to the netchan may still be unconfirmed at the end (one
// in flight plus whatever is queued behind it); more than this backlog means the reliable channel stalled.
constexpr std::uint64_t kMaxReliableBacklog = 3;
constexpr int kPollTimeoutMilliseconds = 5;
constexpr std::size_t kMaxDecompressedMessageSize = 65536;
constexpr std::array<std::uint8_t, 4> kBzip2FragmentMagic = {'B', 'Z', '2', '\0'};
constexpr std::size_t kClientDllMd5Size = 16;
constexpr std::uint32_t kFragmentCountMask = 0xFFFF;
constexpr int kFragmentIdShift = 16;
// Stand-in for the Steam ticket: with sv_lan 1 the server tolerates a ticket Steam does not validate.
constexpr std::string_view kPlaceholderSteamTicket = "synthetic-client-ticket";
constexpr std::string_view kPlaceholderCdKeyHash = "0123456789abcdef0123456789abcdef";
constexpr std::string_view kDefaultPlayerName = "relay-probe";
constexpr int kDefaultExpectedServerInfos = 1;
constexpr int kDefaultTimeoutSeconds = 60;
constexpr int kDefaultSustainSeconds = 0;

// clc_move command. The move block ([packet loss][numbackup][numcmds][one no-change usercmd], 4 bytes) is
// COM_Munge'd and COM_BlockSequenceCRCByte'd with the full packet sequence, so it is the one client->server
// message that fails if the relay renumbers the client sequence (see SV_ParseMove in ReHLDS).
constexpr std::uint8_t kClcMove = 2;
constexpr std::uint8_t kSvcDisconnect = 2;
constexpr std::array<std::uint8_t, 4> kMoveBlock = {/*packet loss*/ 0, /*numbackup*/ 0, /*numcmds*/ 1,
                                                    /*one usercmd, all fields default*/ 0};
constexpr std::string_view kBadreadPrint = "Badread";

struct Options {
    std::string relay;
    std::string playerName{kDefaultPlayerName};
    int expectedServerInfos = kDefaultExpectedServerInfos;
    int timeoutSeconds = kDefaultTimeoutSeconds;
    // Seconds to keep sending clc_move after the last expected signon, to exercise sustained two-way flow.
    int sustainSeconds = kDefaultSustainSeconds;
    // Optional: once in-game, send this text as a "say" command (used to exercise the "/server" chat
    // command), after sayDelaySeconds.
    std::string sayText;
    int sayDelaySeconds = 3;
    // Optional: after the say (used to open the "/server" menu), send "menuselect <n>" to pick an option.
    int menuSelect = 0;
    int selectDelaySeconds = 2;
    // Optional: when this many serverinfos have been seen, fully drop and re-handshake to the origin (models
    // a client reconnecting after a drop/map kick). Used to prove a reconnect re-captures the connect packet.
    int reconnectAfterServerinfo = 0;
};

void printEvent(const std::string &line) { std::cout << line << std::endl; }

class SyntheticClient {
public:
    SyntheticClient(Options options, goldsrc::FileDescriptor socket, goldsrc::Endpoint relay)
        : options_(std::move(options)), socket_(std::move(socket)), relay_(relay) {}

    int run() {
        const auto deadline = Clock::now() + std::chrono::seconds(options_.timeoutSeconds);
        while (Clock::now() < deadline) {
            if (!receivePending()) {
                return EXIT_FAILURE;
            }
            if (reconnectPending_) {
                // Models a client dropping and reconnecting to the origin (e.g. after a map kick): a full
                // fresh handshake to the same address. The origin must re-capture the connect packet so the
                // player stays redirectable.
                reconnectPending_ = false;
                reconnectDone_ = true;
                printEvent("RECONNECT fresh handshake to origin");
                beginInternalRetry();
                continue;
            }
            const auto now = Clock::now();
            if (signonsComplete() && sustainDeadline_ == Clock::time_point{}) {
                // Begin the sustained gameplay window once the last expected map has been loaded.
                sustainDeadline_ = now + std::chrono::seconds(options_.sustainSeconds);
            }
            if (finished(now)) {
                return report() ? EXIT_SUCCESS : EXIT_FAILURE;
            }
            if (!options_.sayText.empty() && !sayDone_ && saySendTime_ != Clock::time_point{} && now >= saySendTime_) {
                // Exercise the "/server" chat command: once in-game, say it like a real player would.
                queueStringCommand(std::format("say \"{}\"", options_.sayText));
                sayDone_ = true;
                printEvent(std::format("SAY \"{}\"", options_.sayText));
            }
            if (options_.menuSelect > 0 && sayDone_ && !selectDone_ &&
                now >= saySendTime_ + std::chrono::seconds(options_.selectDelaySeconds)) {
                // The player pressing a key on the ShowMenu: the retail client answers with "menuselect <n>".
                queueStringCommand(std::format("menuselect {}", options_.menuSelect));
                selectDone_ = true;
                printEvent(std::format("MENUSELECT {}", options_.menuSelect));
            }
            if (sustainDeadline_ != Clock::time_point{} && now >= nextReliableKeepalive_) {
                // Keep one reliable in flight throughout the sustain window. queueStringCommand appends; the
                // netchan sends it stop-and-wait as the previous one is acked, so a stall shows up as the
                // confirmed count falling behind the queued count.
                queueStringCommand(kReliableKeepaliveCommand);
                ++reliableQueued_;
                nextReliableKeepalive_ = now + kReliableKeepaliveInterval;
            }
            if (now >= nextSend_) {
                if (!sendPeriodic(now)) {
                    return EXIT_FAILURE;
                }
            }
        }
        printEvent(std::format("TIMEOUT serverinfos={} resource_lists={} expected={}", serverInfosSeen_,
                               resourceListsSeen_, options_.expectedServerInfos));
        return EXIT_FAILURE;
    }

private:
    enum class State { RequestingChallenge, Connecting, Connected };

    bool signonsComplete() const {
        // Reached the expected number of signons (hops) AND the LATEST one finished its resource list. We
        // do not require one resource list per hop: when redirects are driven back-to-back an intermediate
        // server's resource list is superseded by the next reconnect before it arrives, which is expected.
        // What matters is that the final destination signed the client on completely.
        return serverInfosSeen_ >= options_.expectedServerInfos && currentSignonHasResources_;
    }

    bool finished(Clock::time_point now) const {
        return signonsComplete() && sustainDeadline_ != Clock::time_point{} && now >= sustainDeadline_;
    }

    // Final summary plus the sustained-flow assertions, printed once at the end. Returns whether the run
    // counts as a success.
    bool report() {
        printEvent(std::format("DONE serverinfos={} resource_lists={} moves_sent={} moves_acked={} out_seq={} "
                               "reliable_queued={} reliable_confirmed={} fragment_stalls={} "
                               "server_badread_prints={} disconnected={}",
                               serverInfosSeen_, resourceListsSeen_, movesSent_, movesAcked_, outgoingSequence_,
                               reliableQueued_, reliableConfirmed_, fragmentStalls_, serverBadreadPrints_,
                               disconnected_ ? "yes" : "no"));
        // A fragment stall means the bridge mistranslated/dropped a signon fragment across the redirect --
        // the real-client crash/reconnect loop. Must be zero regardless of the sustain window.
        if (fragmentStalls_ != 0) {
            printEvent(std::format("ASSERT-FAIL fragment reassembly stalled {} time(s) across the session",
                                   fragmentStalls_));
            return false;
        }
        if (options_.sustainSeconds <= 0) {
            return true;
        }
        bool ok = true;
        if (movesSent_ == 0) {
            printEvent("ASSERT-FAIL no clc_move was ever sent");
            ok = false;
        }
        // Reliable-channel longevity: nearly every reliable the probe queued over the sustain window must
        // have been acknowledged by the server through the reused/bridged netchan. A persistent backlog
        // means the reliable ack stalled -- the suspected mechanism behind the delayed server-side message
        // overflow and the client timeout on a long session.
        if (reliableQueued_ > 0 && reliableConfirmed_ + kMaxReliableBacklog < reliableQueued_) {
            printEvent(std::format("ASSERT-FAIL reliable channel stalled: queued={} confirmed={} (backlog>{})",
                                   reliableQueued_, reliableConfirmed_, kMaxReliableBacklog));
            ok = false;
        } else if (reliableQueued_ > 0) {
            printEvent(std::format("ASSERT-OK reliable channel kept acking: queued={} confirmed={}",
                                   reliableQueued_, reliableConfirmed_));
        }
        // The server advances its ack as it accepts our moves; if it never does, our moves are rejected
        // (badread) or its acks never reach us (CMD_MAXBACKUP territory on a real client).
        if (movesAcked_ == 0) {
            printEvent("ASSERT-FAIL server never acknowledged a clc_move (acks did not advance)");
            ok = false;
        }
        if (disconnected_) {
            printEvent("ASSERT-FAIL server disconnected the client during sustained gameplay");
            ok = false;
        }
        if (serverBadreadPrints_ != 0) {
            printEvent("ASSERT-FAIL server reported badread back to the client");
            ok = false;
        }
        printEvent(ok ? "ASSERT-OK sustained two-way gameplay flowed with acks advancing and no badread"
                      : "ASSERT-FAIL sustained gameplay was not clean");
        return ok;
    }

    bool send(std::span<const std::uint8_t> packet) {
        std::string errorMessage;
        if (!goldsrc::sendDatagram(socket_.get(), relay_, packet, errorMessage)) {
            printEvent("ERROR " + errorMessage);
            return false;
        }
        return true;
    }

    bool sendPeriodic(Clock::time_point now) {
        switch (state_) {
        case State::RequestingChallenge:
            nextSend_ = now + kHandshakeRetransmitInterval;
            return send(goldsrc::buildConnectionless(goldsrc::kGetChallengeCommand));
        case State::Connecting:
            nextSend_ = now + kHandshakeRetransmitInterval;
            return send(buildConnectPacket());
        case State::Connected:
            nextSend_ = now + (sendMoves_ ? kMoveInterval : kSendInterval);
            return transmit();
        }
        return false;
    }

    std::vector<std::uint8_t> buildConnectPacket() const {
        goldsrc::ByteWriter writer;
        writer.writeLong(goldsrc::kConnectionlessMarker);
        writer.writeText(std::format("{} {} {} \"\\prot\\3\\unique\\-1\\raw\\steam\\cdkey\\{}\" "
                                     "\"\\name\\{}\\rate\\20000\\cl_updaterate\\20\\cl_lw\\1\\cl_lc\\1\"\n",
                                     goldsrc::kConnectCommandName, goldsrc::kProtocolVersion, challenge_,
                                     kPlaceholderCdKeyHash, options_.playerName));
        writer.writeText(kPlaceholderSteamTicket);
        return std::move(writer.bytes());
    }

    void queueStringCommand(std::string_view command) {
        goldsrc::ByteWriter writer;
        writer.writeByte(goldsrc::kClcStringCmd);
        writer.writeString(command);
        reliableQueue_.push_back(std::move(writer.bytes()));
    }

    // Netchan_Transmit: a reliable payload (when one is pending) followed, once in the move phase, by an
    // unreliable clc_move, exactly as a real client packs a move onto its netchan.
    bool transmit() {
        bool sendReliable = incomingAcknowledged_ > lastReliableSequence_ &&
                            incomingReliableAcknowledged_ != reliableSequence_ && !pendingReliable_.empty();
        if (pendingReliable_.empty() && !reliableQueue_.empty()) {
            pendingReliable_ = std::move(reliableQueue_.front());
            reliableQueue_.pop_front();
            reliableSequence_ = !reliableSequence_;
            sendReliable = true;
        }
        const std::uint32_t sequence = outgoingSequence_;
        goldsrc::NetchanHeader header;
        header.sequence = sequence;
        header.carriesReliable = sendReliable;
        header.acknowledgedSequence = incomingSequence_;
        header.reliableAcknowledgeBit = incomingReliableSequence_;
        if (sendReliable) {
            lastReliableSequence_ = sequence;
        }
        ++outgoingSequence_;

        goldsrc::ByteWriter payload;
        if (sendReliable) {
            payload.writeBytes(pendingReliable_);
        }
        if (sendMoves_) {
            appendMove(payload, sequence);
            unackedMoves_.push_back(sequence);
            ++movesSent_;
        }
        return send(goldsrc::buildNetchanPacket(header, payload.bytes(), goldsrc::kClcNop));
    }

    // Builds one clc_move: [opcode][len][checksum][move block]. The block is checksummed and then munged
    // with the full packet sequence number, the way a real client does; the server un-munges and re-checks
    // with its netchan.incoming_sequence, so this only parses if the relay left the sequence untouched.
    static void appendMove(goldsrc::ByteWriter &payload, std::uint32_t sequence) {
        std::array<std::uint8_t, kMoveBlock.size()> block = kMoveBlock;
        const std::uint8_t checksum = goldsrc::blockSequenceCrcByte(block, sequence);
        goldsrc::munge(std::span<std::uint8_t>(block), sequence);
        payload.writeByte(kClcMove);
        payload.writeByte(static_cast<std::uint8_t>(block.size()));
        payload.writeByte(checksum);
        payload.writeBytes(block);
    }

    // Netchan_Clear: an unacknowledged reliable message is abandoned and its toggle undone.
    void clearNetchan() {
        if (!pendingReliable_.empty()) {
            reliableSequence_ = !reliableSequence_;
            pendingReliable_.clear();
        }
        reliableQueue_.clear();
        incomingFragments_.clear();
        unackedMoves_.clear();
    }

    // Models the engine's internal response to a fragment stall (Cbuf_AddText("retry")): tear the
    // connection down and re-handshake to the relay address from scratch. This is NOT a stuffed command, so
    // it is unaffected by cl_filterstuffcmd; it is the loop the real client exhibited.
    void beginInternalRetry() {
        incomingFragments_.clear();
        fragmentsExpected_ = 0;
        resetNetchan();
        challenge_.clear();
        sendMoves_ = false;
        state_ = State::RequestingChallenge;
        nextSend_ = Clock::now();
    }

    void resetNetchan() {
        outgoingSequence_ = 1;
        incomingSequence_ = 0;
        incomingAcknowledged_ = 0;
        incomingReliableAcknowledged_ = false;
        incomingReliableSequence_ = false;
        reliableSequence_ = false;
        lastReliableSequence_ = 0;
        pendingReliable_.clear();
        reliableQueue_.clear();
        incomingFragments_.clear();
        unackedMoves_.clear();
    }

    bool receivePending() {
        pollfd descriptor{.fd = socket_.get(), .events = POLLIN, .revents = 0};
        const int ready = ::poll(&descriptor, 1, kPollTimeoutMilliseconds);
        if (ready < 0 && errno != EINTR) {
            printEvent(std::string("ERROR poll: ") + std::strerror(errno));
            return false;
        }
        std::array<std::uint8_t, goldsrc::kMaxUdpPacketSize> buffer;
        for (;;) {
            const ssize_t received = ::recv(socket_.get(), buffer.data(), buffer.size(), 0);
            if (received < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
                    return true;
                }
                printEvent(std::string("ERROR recv: ") + std::strerror(errno));
                return false;
            }
            const std::span<std::uint8_t> packet(buffer.data(), static_cast<std::size_t>(received));
            const bool keepRunning = goldsrc::isConnectionless(packet) ? handleConnectionless(packet)
                                                                       : handleNetchanPacket(packet);
            if (!keepRunning) {
                return false;
            }
        }
    }

    bool handleConnectionless(std::span<const std::uint8_t> packet) {
        const std::string_view body = goldsrc::connectionlessBody(packet);
        if (body.empty()) {
            return true;
        }
        const std::string text(body.substr(0, body.find_first_of(std::string_view("\n\0", 2))));
        if (body.front() == goldsrc::kS2CChallenge && state_ == State::RequestingChallenge) {
            const std::size_t begin = body.find(' ');
            const std::size_t end = body.find(' ', begin + 1);
            if (begin == std::string_view::npos || end == std::string_view::npos) {
                printEvent("ERROR malformed challenge: " + text);
                return false;
            }
            challenge_ = std::string(body.substr(begin + 1, end - begin - 1));
            printEvent("CHALLENGE " + challenge_);
            state_ = State::Connecting;
            nextSend_ = Clock::now();
        } else if (body.front() == goldsrc::kS2CConnection && state_ == State::Connecting) {
            printEvent("CONNECTED " + text);
            state_ = State::Connected;
            resetNetchan();
            queueStringCommand(goldsrc::kNewClientCommand);
            nextSend_ = Clock::now();
        } else if (body.front() == goldsrc::kS2CReject || body.front() == goldsrc::kS2CRejectBadPassword) {
            printEvent("REJECTED " + text);
            return false;
        }
        return true;
    }

    // Netchan_Process.
    bool handleNetchanPacket(std::span<std::uint8_t> packet) {
        const auto header = goldsrc::readNetchanHeader(packet);
        if (!header || state_ != State::Connected) {
            return true;
        }
        if (header->sequence <= incomingSequence_) {
            return true;
        }
        std::span<std::uint8_t> payload = packet.subspan(goldsrc::kNetchanHeaderSize);
        goldsrc::unmunge2(payload, static_cast<std::uint8_t>(header->sequence));

        if (header->reliableAcknowledgeBit == reliableSequence_ &&
            header->acknowledgedSequence + 1 >= lastReliableSequence_) {
            if (!pendingReliable_.empty()) {
                ++reliableConfirmed_;
            }
            pendingReliable_.clear();
        }
        incomingSequence_ = header->sequence;
        incomingAcknowledged_ = header->acknowledgedSequence;
        incomingReliableAcknowledged_ = header->reliableAcknowledgeBit;
        if (header->carriesReliable) {
            incomingReliableSequence_ = !incomingReliableSequence_;
        }
        // Count the moves the server has acknowledged. If this stops advancing while we keep sending, the
        // server is rejecting our moves (badread) or its acks are not reaching us (CMD_MAXBACKUP on a real
        // client). On a real client this ack is what bounds the move backup buffer.
        while (!unackedMoves_.empty() && unackedMoves_.front() <= incomingAcknowledged_) {
            unackedMoves_.pop_front();
            ++movesAcked_;
        }

        std::vector<std::uint8_t> regularPayload(payload.begin(), payload.end());
        if (header->carriesFragments && !extractFragments(regularPayload)) {
            return false;
        }
        return handleRegularPayload(regularPayload);
    }

    // Strips the fragment headers and fragment data out of the payload and feeds the reassembly.
    bool extractFragments(std::vector<std::uint8_t> &payload) {
        struct FragmentHeader {
            bool present = false;
            std::uint32_t id = 0;
            std::size_t offset = 0;
            std::size_t length = 0;
        };
        std::array<FragmentHeader, goldsrc::kFragmentStreamCount> fragments;
        goldsrc::ByteReader reader(payload);
        for (FragmentHeader &fragment : fragments) {
            const auto present = reader.readByte();
            if (!present) {
                printEvent("ERROR truncated fragment header");
                return false;
            }
            if (*present == 0) {
                continue;
            }
            const auto id = reader.readLong();
            const auto offset = reader.readShort();
            const auto length = reader.readShort();
            if (!id || !offset || !length) {
                printEvent("ERROR truncated fragment header");
                return false;
            }
            fragment = {true, *id, *offset, *length};
        }
        const std::size_t dataStart = reader.position();
        std::size_t removed = 0;
        std::vector<std::uint8_t> remaining(payload.begin() + static_cast<std::ptrdiff_t>(dataStart), payload.end());
        for (int stream = 0; stream < goldsrc::kFragmentStreamCount; ++stream) {
            const FragmentHeader &fragment = fragments[static_cast<std::size_t>(stream)];
            if (!fragment.present) {
                continue;
            }
            const std::size_t begin = fragment.offset - removed;
            if (fragment.offset < removed || begin + fragment.length > remaining.size()) {
                printEvent("ERROR fragment outside of packet");
                return false;
            }
            const auto first = remaining.begin() + static_cast<std::ptrdiff_t>(begin);
            const auto last = first + static_cast<std::ptrdiff_t>(fragment.length);
            if (stream == goldsrc::kNormalFragmentStream) {
                incomingFragments_[fragment.id >> kFragmentIdShift].assign(first, last);
                fragmentsExpected_ = fragment.id & kFragmentCountMask;
            }
            remaining.erase(first, last);
            removed += fragment.length;
        }
        payload = std::move(remaining);
        // Model Netchan_CheckForCompletion (ReHLDS net_chan.cpp:598-639): the engine keeps incoming
        // fragments sorted by id and, walking them, stalls the instant the c-th stored fragment's
        // FRAG_GETID != c -- i.e. a lower-id fragment is missing (dropped or arrived after a higher one). It
        // then forces an internal "retry" (Cbuf_AddText, NOT a stufftext, so cl_filterstuffcmd never sees
        // it), which is the 7-8x reconnect loop the real client showed across the redirect. Without this
        // check an idealized probe silently tolerates the bridge mistranslating/ dropping a signon fragment.
        if (fragmentsExpected_ != 0) {
            std::size_t position = 0;
            for (const auto &[id, bytes] : incomingFragments_) {
                ++position;
                if (id != position) {
                    printEvent(std::format("FRAGMENT_STALL Netchan_CheckForCompletion: lost/dropped fragment "
                                           "(id {} sits at position {} of {}), retrying connection",
                                           id, position, fragmentsExpected_));
                    ++fragmentStalls_;
                    beginInternalRetry();
                    return true;
                }
            }
        }
        if (fragmentsExpected_ != 0 && incomingFragments_.size() == fragmentsExpected_) {
            std::vector<std::uint8_t> message;
            for (const auto &[id, bytes] : incomingFragments_) {
                message.insert(message.end(), bytes.begin(), bytes.end());
            }
            const std::size_t fragmentCount = incomingFragments_.size();
            incomingFragments_.clear();
            fragmentsExpected_ = 0;
            return handleFragmentedMessage(std::move(message), fragmentCount);
        }
        return true;
    }

    bool handleFragmentedMessage(std::vector<std::uint8_t> message, std::size_t fragmentCount) {
        if (message.size() > kBzip2FragmentMagic.size() &&
            std::equal(kBzip2FragmentMagic.begin(), kBzip2FragmentMagic.end(), message.begin())) {
            std::vector<std::uint8_t> decompressed(kMaxDecompressedMessageSize);
            unsigned int decompressedSize = static_cast<unsigned int>(decompressed.size());
            const int status = BZ2_bzBuffToBuffDecompress(
                reinterpret_cast<char *>(decompressed.data()), &decompressedSize,
                reinterpret_cast<char *>(message.data() + kBzip2FragmentMagic.size()),
                static_cast<unsigned int>(message.size() - kBzip2FragmentMagic.size()), 1, 0);
            if (status != BZ_OK) {
                printEvent(std::format("ERROR bzip2 decompression failed with status {}", status));
                return false;
            }
            decompressed.resize(decompressedSize);
            message = std::move(decompressed);
        }

        goldsrc::ByteReader reader(message);
        auto command = reader.readByte();
        if (command == goldsrc::kSvcPrint) {
            if (!reader.readString()) {
                printEvent("ERROR truncated svc_print");
                return false;
            }
            command = reader.readByte();
        }
        if (command != goldsrc::kSvcServerInfo) {
            // The only other fragmented message this client provokes is the answer to "sendres".
            ++resourceListsSeen_;
            currentSignonHasResources_ = true;
            printEvent(std::format("RESOURCE_LIST bytes={} fragments={} first_svc={}", message.size(), fragmentCount,
                                   command ? static_cast<int>(*command) : -1));
            return true;
        }
        const auto protocol = reader.readLong();
        const auto spawnCount = reader.readLong();
        const bool fixedPart = reader.skip(sizeof(std::uint32_t) + kClientDllMd5Size);
        const auto maxClients = reader.readByte();
        const auto playerNumber = reader.readByte();
        const auto deathmatch = reader.readByte();
        const auto gameDirectory = reader.readString();
        const auto hostName = reader.readString();
        const auto mapName = reader.readString();
        if (!protocol || !spawnCount || !fixedPart || !maxClients || !playerNumber || !deathmatch ||
            !gameDirectory || !hostName || !mapName) {
            printEvent("ERROR truncated svc_serverinfo");
            return false;
        }
        ++serverInfosSeen_;
        currentSignonHasResources_ = false; // a new signon started; wait for its resource list
        if (options_.reconnectAfterServerinfo > 0 && serverInfosSeen_ == options_.reconnectAfterServerinfo &&
            !reconnectDone_) {
            reconnectPending_ = true; // handled in the run loop, not mid-parse
        }
        if (serverInfosSeen_ == 1 && !options_.sayText.empty()) {
            saySendTime_ = Clock::now() + std::chrono::seconds(options_.sayDelaySeconds);
        }
        printEvent(std::format("SERVERINFO protocol={} spawncount={} playernum={} gamedir={} hostname=\"{}\" map={} "
                               "bytes={} fragments={}",
                               *protocol, *spawnCount, *playerNumber, *gameDirectory, *hostName, *mapName,
                               message.size(), fragmentCount));
        queueStringCommand(goldsrc::kSendResourcesClientCommand);
        // Once a server has told us the map, behave like an in-game client and start sending moves. Keeping
        // this on across the redirects exercises clc_move translation on every destination.
        if (options_.sustainSeconds > 0) {
            sendMoves_ = true;
        }
        return true;
    }

    bool handleRegularPayload(std::span<const std::uint8_t> payload) {
        goldsrc::ByteReader reader(payload);
        std::optional<std::uint8_t> command;
        do {
            command = reader.readByte();
        } while (command == goldsrc::kSvcNop);
        // Best-effort detection on the leading opcode: a full svc parser is out of scope, but a dropped
        // session or a badread bounced back to us usually leads with one of these. The server log is the
        // authoritative oracle for the upstream direction.
        if (command == kSvcDisconnect) {
            disconnected_ = true;
            printEvent("SERVER_DISCONNECT");
            return true;
        }
        if (command == goldsrc::kSvcPrint) {
            const auto text = reader.readString();
            if (text) {
                if (text->find(kBadreadPrint) != std::string::npos) {
                    ++serverBadreadPrints_;
                }
                // Log the server print so tests can assert server-to-client text (e.g. the redirect notice
                // that must show the cosmetic display address). Newlines trimmed to keep one event per line.
                std::string line = *text;
                for (auto &c : line) if (c == '\n' || c == '\r') c = ' ';
                printEvent(std::format("SERVER_PRINT {}", line));
            }
            return true;
        }
        if (command != goldsrc::kSvcStuffText) {
            return true;
        }
        const auto text = reader.readString();
        if (text && *text == goldsrc::kReconnectStuffText) {
            // CL_Reconnect_f: keep the netchan, drop its pending state, ask the server for a new signon.
            printEvent(std::format("STUFFTEXT reconnect (packet sequence {}), sending \"new\" on the existing netchan",
                                   incomingSequence_));
            clearNetchan();
            queueStringCommand(goldsrc::kNewClientCommand);
        } else if (text && *text == goldsrc::kRetryStuffText) {
            // Models cl_filterstuffcmd 1: the retail client REJECTS a stuffed "retry" (confirmed on the real
            // client -- console prints `Server tried to send invalid command: "retry"`). Only "reconnect"
            // survives the whitelist, so the retry handover is non-viable; the probe mirrors that by
            // refusing it, which makes the retry mode visibly time out headlessly too.
            printEvent(std::format("STUFFTEXT retry REJECTED by cl_filterstuffcmd 1 (not whitelisted, seq {})",
                                   incomingSequence_));
        }
        return true;
    }

    Options options_;
    goldsrc::FileDescriptor socket_;
    goldsrc::Endpoint relay_;

    State state_ = State::RequestingChallenge;
    std::string challenge_;
    Clock::time_point nextSend_{};

    std::uint32_t outgoingSequence_ = 1;
    std::uint32_t incomingSequence_ = 0;
    std::uint32_t incomingAcknowledged_ = 0;
    bool incomingReliableAcknowledged_ = false;
    bool incomingReliableSequence_ = false;
    bool reliableSequence_ = false;
    std::uint32_t lastReliableSequence_ = 0;
    std::vector<std::uint8_t> pendingReliable_;
    std::deque<std::vector<std::uint8_t>> reliableQueue_;

    std::map<std::uint32_t, std::vector<std::uint8_t>> incomingFragments_;
    std::size_t fragmentsExpected_ = 0;

    int serverInfosSeen_ = 0;
    int resourceListsSeen_ = 0;
    bool currentSignonHasResources_ = false;

    bool sendMoves_ = false;
    bool sayDone_ = false;
    bool selectDone_ = false;
    bool reconnectPending_ = false;
    bool reconnectDone_ = false;
    Clock::time_point saySendTime_{};
    Clock::time_point sustainDeadline_{};
    Clock::time_point nextReliableKeepalive_{};
    std::uint64_t reliableQueued_ = 0;
    std::uint64_t reliableConfirmed_ = 0;
    std::uint64_t fragmentStalls_ = 0;
    std::deque<std::uint32_t> unackedMoves_;
    std::uint64_t movesSent_ = 0;
    std::uint64_t movesAcked_ = 0;
    std::uint64_t serverBadreadPrints_ = 0;
    bool disconnected_ = false;
};

void printUsage() {
    std::cerr << "usage: synthetic-client --server <host:port> [--name <player>] [--expect-serverinfos <n>] "
                 "[--timeout <seconds>] [--sustain <seconds>] [--say <text>] [--say-delay <seconds>] "
                 "[--select <n>] [--select-delay <seconds>]\n";
}

} // namespace

int main(int argc, char **argv) {
    Options options;
    for (int index = 1; index + 1 < argc; index += 2) {
        const std::string_view option = argv[index];
        const char *value = argv[index + 1];
        if (option == "--relay" || option == "--server") {
            options.relay = value;
        } else if (option == "--name") {
            options.playerName = value;
        } else if (option == "--expect-serverinfos") {
            options.expectedServerInfos = std::atoi(value);
        } else if (option == "--timeout") {
            options.timeoutSeconds = std::atoi(value);
        } else if (option == "--sustain") {
            options.sustainSeconds = std::atoi(value);
        } else if (option == "--say") {
            options.sayText = value;
        } else if (option == "--say-delay") {
            options.sayDelaySeconds = std::atoi(value);
        } else if (option == "--select") {
            options.menuSelect = std::atoi(value);
        } else if (option == "--select-delay") {
            options.selectDelaySeconds = std::atoi(value);
        } else if (option == "--reconnect-after-serverinfo") {
            options.reconnectAfterServerinfo = std::atoi(value);
        } else {
            printUsage();
            return EXIT_FAILURE;
        }
    }
    if (options.relay.empty() || options.expectedServerInfos <= 0 || options.timeoutSeconds <= 0) {
        printUsage();
        return EXIT_FAILURE;
    }
    std::string errorMessage;
    const auto relay = goldsrc::parseEndpoint(options.relay, errorMessage);
    if (!relay) {
        std::cerr << errorMessage << "\n";
        return EXIT_FAILURE;
    }
    goldsrc::Endpoint anyLocal;
    anyLocal.address.sin_family = AF_INET;
    goldsrc::FileDescriptor socket = goldsrc::openBoundUdpSocket(anyLocal, errorMessage);
    if (!socket.valid()) {
        std::cerr << errorMessage << "\n";
        return EXIT_FAILURE;
    }
    if (const auto local = goldsrc::localEndpoint(socket.get())) {
        printEvent("LOCAL " + local->toString());
    }
    return SyntheticClient(options, std::move(socket), *relay).run();
}
