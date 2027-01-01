#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace goldsrc {

// The two header words of a netchan packet (Netchan_Transmit / Netchan_Process).
struct NetchanHeader {
    std::uint32_t sequence = 0;
    bool carriesReliable = false;
    bool carriesFragments = false;
    std::uint32_t acknowledgedSequence = 0;
    // Value of the sender's incoming_reliable_sequence toggle bit.
    bool reliableAcknowledgeBit = false;
};

bool isConnectionless(std::span<const std::uint8_t> packet);

// Text that follows the 0xFFFFFFFF marker of a connectionless packet.
std::string_view connectionlessBody(std::span<const std::uint8_t> packet);

std::vector<std::uint8_t> buildConnectionless(std::string_view body);

std::optional<NetchanHeader> readNetchanHeader(std::span<const std::uint8_t> packet);
void writeNetchanHeader(std::span<std::uint8_t> packet, const NetchanHeader &header);

// Builds a complete, munged netchan packet around a clear-text payload, padded with nop bytes the way
// Netchan_Transmit does.
std::vector<std::uint8_t> buildNetchanPacket(const NetchanHeader &header, std::span<const std::uint8_t> payload,
                                             std::uint8_t padByte);

} // namespace goldsrc
