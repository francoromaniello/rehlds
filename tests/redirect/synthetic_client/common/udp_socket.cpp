#include "common/udp_socket.h"

#include <arpa/inet.h>
#include <netdb.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <utility>

namespace goldsrc {

std::string Endpoint::toString() const {
    char host[INET_ADDRSTRLEN] = {};
    if (inet_ntop(AF_INET, &address.sin_addr, host, sizeof(host)) == nullptr) {
        return "<invalid>";
    }
    return std::string(host) + ":" + std::to_string(ntohs(address.sin_port));
}

std::optional<Endpoint> parseEndpoint(std::string_view text, std::string &errorMessage) {
    const std::size_t separator = text.rfind(':');
    if (separator == std::string_view::npos || separator == 0 || separator + 1 == text.size()) {
        errorMessage = "expected host:port, got '" + std::string(text) + "'";
        return std::nullopt;
    }
    const std::string host(text.substr(0, separator));
    const std::string port(text.substr(separator + 1));

    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    addrinfo *results = nullptr;
    const int status = getaddrinfo(host.c_str(), port.c_str(), &hints, &results);
    if (status != 0 || results == nullptr) {
        errorMessage = "cannot resolve '" + std::string(text) + "': " + gai_strerror(status);
        return std::nullopt;
    }
    Endpoint endpoint;
    std::memcpy(&endpoint.address, results->ai_addr, sizeof(endpoint.address));
    freeaddrinfo(results);
    return endpoint;
}

FileDescriptor &FileDescriptor::operator=(FileDescriptor &&other) noexcept {
    if (this != &other) {
        reset();
        fd_ = other.release();
    }
    return *this;
}

FileDescriptor::~FileDescriptor() { reset(); }

int FileDescriptor::release() { return std::exchange(fd_, -1); }

void FileDescriptor::reset() {
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
}

FileDescriptor openBoundUdpSocket(const Endpoint &bindEndpoint, std::string &errorMessage) {
    FileDescriptor socketFd(::socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
    if (!socketFd.valid()) {
        errorMessage = std::string("socket: ") + std::strerror(errno);
        return {};
    }
    if (::bind(socketFd.get(), reinterpret_cast<const sockaddr *>(&bindEndpoint.address),
               sizeof(bindEndpoint.address)) != 0) {
        errorMessage = "bind " + bindEndpoint.toString() + ": " + std::strerror(errno);
        return {};
    }
    return socketFd;
}

std::optional<Endpoint> localEndpoint(int fd) {
    Endpoint endpoint;
    socklen_t length = sizeof(endpoint.address);
    if (::getsockname(fd, reinterpret_cast<sockaddr *>(&endpoint.address), &length) != 0) {
        return std::nullopt;
    }
    return endpoint;
}

bool sendDatagram(int fd, const Endpoint &destination, std::span<const std::uint8_t> packet,
                  std::string &errorMessage) {
    const ssize_t sent = ::sendto(fd, packet.data(), packet.size(), 0,
                                  reinterpret_cast<const sockaddr *>(&destination.address),
                                  sizeof(destination.address));
    if (sent < 0) {
        errorMessage = "sendto " + destination.toString() + ": " + std::strerror(errno);
        return false;
    }
    return true;
}

} // namespace goldsrc
