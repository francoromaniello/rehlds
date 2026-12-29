#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

namespace goldsrc {

// COM_Munge2 / COM_UnMunge2: the obfuscation applied to every netchan payload (bytes after the 8 byte
// header). The key is the low byte of the packet sequence number, so a packet whose sequence number is
// rewritten has to be unmunged with the old sequence and munged again with the new one.
void munge2(std::span<std::uint8_t> payload, std::uint8_t sequenceLowByte);
void unmunge2(std::span<std::uint8_t> payload, std::uint8_t sequenceLowByte);

// COM_Munge / COM_UnMunge (the original variant, mungify_table): the inner obfuscation of the clc_move
// command block. Unlike munge2 the key is the FULL sequence number, not just its low byte (ReHLDS
// common.cpp COM_Munge, sv_user.cpp SV_ParseMove). Processes only complete 4 byte words.
void munge(std::span<std::uint8_t> block, std::uint32_t sequence);
void unmunge(std::span<std::uint8_t> block, std::uint32_t sequence);

// COM_BlockSequenceCRCByte: the one byte checksum the client puts in front of the (clear text) clc_move
// block, seeded by the full sequence number (ReHLDS crc.cpp / sv_user.cpp). The server recomputes it from
// its netchan.incoming_sequence, so it only validates when both ends agree on the sequence number.
std::uint8_t blockSequenceCrcByte(std::span<const std::uint8_t> block, std::uint32_t sequence);

} // namespace goldsrc
