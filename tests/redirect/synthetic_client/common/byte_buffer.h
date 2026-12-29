#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace goldsrc {

// Little-endian reader over a received message. Every read reports failure instead of running past the
// end of the buffer.
class ByteReader {
public:
    explicit ByteReader(std::span<const std::uint8_t> data) : data_(data) {}

    std::optional<std::uint8_t> readByte();
    std::optional<std::uint16_t> readShort();
    std::optional<std::uint32_t> readLong();
    std::optional<std::string> readString();
    bool skip(std::size_t count);

    std::size_t position() const { return position_; }
    std::size_t remaining() const { return data_.size() - position_; }

private:
    std::span<const std::uint8_t> data_;
    std::size_t position_ = 0;
};

class ByteWriter {
public:
    void writeByte(std::uint8_t value);
    void writeLong(std::uint32_t value);
    void writeBytes(std::span<const std::uint8_t> bytes);
    void writeText(std::string_view text);
    void writeString(std::string_view text);
    void padTo(std::size_t size, std::uint8_t fill);

    std::vector<std::uint8_t> &bytes() { return bytes_; }
    const std::vector<std::uint8_t> &bytes() const { return bytes_; }

private:
    std::vector<std::uint8_t> bytes_;
};

} // namespace goldsrc
