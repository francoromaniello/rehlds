#pragma once

#include <netinet/in.h>

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace goldsrc {

// IPv4 "host:port" endpoint. GoldSrc is IPv4 only.
struct Endpoint {
    sockaddr_in address{};

    bool operator==(const Endpoint &other) const {
        return address.sin_addr.s_addr == other.address.sin_addr.s_addr &&
               address.sin_port == other.address.sin_port;
    }
    std::uint64_t key() const {
        return (static_cast<std::uint64_t>(address.sin_addr.s_addr) << 16) | address.sin_port;
    }
    std::string toString() const;
};

// Resolves "host:port". Returns nullopt and fills errorMessage on failure.
std::optional<Endpoint> parseEndpoint(std::string_view text, std::string &errorMessage);

// Owning, move-only file descriptor.
class FileDescriptor {
public:
    FileDescriptor() = default;
    explicit FileDescriptor(int fd) : fd_(fd) {}
    FileDescriptor(const FileDescriptor &) = delete;
    FileDescriptor &operator=(const FileDescriptor &) = delete;
    FileDescriptor(FileDescriptor &&other) noexcept : fd_(other.release()) {}
    FileDescriptor &operator=(FileDescriptor &&other) noexcept;
    ~FileDescriptor();

    int get() const { return fd_; }
    bool valid() const { return fd_ >= 0; }
    int release();
    void reset();

private:
    int fd_ = -1;
};

// Non-blocking UDP socket bound to bindEndpoint. Returns an invalid descriptor and fills errorMessage on
// failure.
FileDescriptor openBoundUdpSocket(const Endpoint &bindEndpoint, std::string &errorMessage);

// Local endpoint the socket is bound to.
std::optional<Endpoint> localEndpoint(int fd);

// Returns false and fills errorMessage when the datagram could not be handed to the kernel.
bool sendDatagram(int fd, const Endpoint &destination, std::span<const std::uint8_t> packet,
                  std::string &errorMessage);

} // namespace goldsrc
