#include "common/byte_buffer.h"

#include <algorithm>

namespace goldsrc {

std::optional<std::uint8_t> ByteReader::readByte() {
    if (remaining() < 1) {
        return std::nullopt;
    }
    return data_[position_++];
}

std::optional<std::uint16_t> ByteReader::readShort() {
    if (remaining() < 2) {
        return std::nullopt;
    }
    const auto value = static_cast<std::uint16_t>(data_[position_] | (data_[position_ + 1] << 8));
    position_ += 2;
    return value;
}

std::optional<std::uint32_t> ByteReader::readLong() {
    if (remaining() < 4) {
        return std::nullopt;
    }
    std::uint32_t value = 0;
    for (std::size_t index = 0; index < 4; ++index) {
        value |= static_cast<std::uint32_t>(data_[position_ + index]) << (8 * index);
    }
    position_ += 4;
    return value;
}

std::optional<std::string> ByteReader::readString() {
    const auto begin = data_.begin() + static_cast<std::ptrdiff_t>(position_);
    const auto terminator = std::find(begin, data_.end(), std::uint8_t{0});
    if (terminator == data_.end()) {
        return std::nullopt;
    }
    std::string text(begin, terminator);
    position_ += text.size() + 1;
    return text;
}

bool ByteReader::skip(std::size_t count) {
    if (remaining() < count) {
        return false;
    }
    position_ += count;
    return true;
}

void ByteWriter::writeByte(std::uint8_t value) { bytes_.push_back(value); }

void ByteWriter::writeLong(std::uint32_t value) {
    for (std::size_t index = 0; index < 4; ++index) {
        bytes_.push_back(static_cast<std::uint8_t>(value >> (8 * index)));
    }
}

void ByteWriter::writeBytes(std::span<const std::uint8_t> bytes) {
    bytes_.insert(bytes_.end(), bytes.begin(), bytes.end());
}

void ByteWriter::writeText(std::string_view text) { bytes_.insert(bytes_.end(), text.begin(), text.end()); }

void ByteWriter::writeString(std::string_view text) {
    writeText(text);
    bytes_.push_back(0);
}

void ByteWriter::padTo(std::size_t size, std::uint8_t fill) {
    if (bytes_.size() < size) {
        bytes_.resize(size, fill);
    }
}

} // namespace goldsrc
