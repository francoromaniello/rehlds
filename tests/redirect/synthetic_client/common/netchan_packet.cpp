#include "common/netchan_packet.h"

#include "common/byte_buffer.h"
#include "common/goldsrc_protocol.h"
#include "common/munge.h"

namespace goldsrc {
namespace {

std::uint32_t readLittleEndian32(std::span<const std::uint8_t> bytes) {
    return static_cast<std::uint32_t>(bytes[0]) | (static_cast<std::uint32_t>(bytes[1]) << 8) |
           (static_cast<std::uint32_t>(bytes[2]) << 16) | (static_cast<std::uint32_t>(bytes[3]) << 24);
}

void writeLittleEndian32(std::span<std::uint8_t> bytes, std::uint32_t value) {
    for (std::size_t index = 0; index < 4; ++index) {
        bytes[index] = static_cast<std::uint8_t>(value >> (8 * index));
    }
}

} // namespace

bool isConnectionless(std::span<const std::uint8_t> packet) {
    return packet.size() >= kConnectionlessMarkerSize && readLittleEndian32(packet) == kConnectionlessMarker;
}

std::string_view connectionlessBody(std::span<const std::uint8_t> packet) {
    if (!isConnectionless(packet)) {
        return {};
    }
    return {reinterpret_cast<const char *>(packet.data()) + kConnectionlessMarkerSize,
            packet.size() - kConnectionlessMarkerSize};
}

std::vector<std::uint8_t> buildConnectionless(std::string_view body) {
    ByteWriter writer;
    writer.writeLong(kConnectionlessMarker);
    writer.writeText(body);
    return std::move(writer.bytes());
}

std::optional<NetchanHeader> readNetchanHeader(std::span<const std::uint8_t> packet) {
    if (packet.size() < kNetchanHeaderSize) {
        return std::nullopt;
    }
    const std::uint32_t sequenceWord = readLittleEndian32(packet.subspan(0, 4));
    const std::uint32_t acknowledgeWord = readLittleEndian32(packet.subspan(4, 4));
    NetchanHeader header;
    header.sequence = sequenceWord & kSequenceValueMask;
    header.carriesReliable = (sequenceWord & kSequenceReliableFlag) != 0;
    header.carriesFragments = (sequenceWord & kSequenceFragmentFlag) != 0;
    header.acknowledgedSequence = acknowledgeWord & kSequenceValueMask;
    header.reliableAcknowledgeBit = (acknowledgeWord & kSequenceReliableFlag) != 0;
    return header;
}

void writeNetchanHeader(std::span<std::uint8_t> packet, const NetchanHeader &header) {
    std::uint32_t sequenceWord = header.sequence & kSequenceValueMask;
    if (header.carriesReliable) {
        sequenceWord |= kSequenceReliableFlag;
    }
    if (header.carriesFragments) {
        sequenceWord |= kSequenceFragmentFlag;
    }
    std::uint32_t acknowledgeWord = header.acknowledgedSequence & kSequenceValueMask;
    if (header.reliableAcknowledgeBit) {
        acknowledgeWord |= kSequenceReliableFlag;
    }
    writeLittleEndian32(packet.subspan(0, 4), sequenceWord);
    writeLittleEndian32(packet.subspan(4, 4), acknowledgeWord);
}

std::vector<std::uint8_t> buildNetchanPacket(const NetchanHeader &header, std::span<const std::uint8_t> payload,
                                             std::uint8_t padByte) {
    ByteWriter writer;
    writer.bytes().resize(kNetchanHeaderSize);
    writer.writeBytes(payload);
    writer.padTo(kMinNetchanPacketSize, padByte);
    std::vector<std::uint8_t> packet = std::move(writer.bytes());
    writeNetchanHeader(packet, header);
    munge2(std::span(packet).subspan(kNetchanHeaderSize), static_cast<std::uint8_t>(header.sequence));
    return packet;
}

} // namespace goldsrc
