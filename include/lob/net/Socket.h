#pragma once
// Thin RAII wrappers over POSIX sockets (Linux, macOS).  Errors throw
// std::system_error with the failing call in the message.

#include <cstddef>
#include <cstdint>
#include <string>

struct sockaddr_in;

namespace lob::net {

class Fd {
public:
    Fd() noexcept = default;
    explicit Fd(int fd) noexcept : fd_(fd) {}
    Fd(Fd&& o) noexcept : fd_(o.fd_) { o.fd_ = -1; }
    Fd& operator=(Fd&& o) noexcept;
    Fd(const Fd&)            = delete;
    Fd& operator=(const Fd&) = delete;
    ~Fd() { reset(); }

    [[nodiscard]] int  get() const noexcept { return fd_; }
    [[nodiscard]] bool valid() const noexcept { return fd_ >= 0; }
    void               reset() noexcept;

private:
    int fd_{-1};
};

void setNonBlocking(int fd);
void setNoDelay(int fd);   // TCP_NODELAY: never hold small writes back (Nagle)

// Listening TCP socket on addr:port (port 0 = ephemeral); returns the bound port.
Fd listenTcp(const std::string& address, std::uint16_t port, std::uint16_t& bound_port);
// Blocking connect with TCP_NODELAY set.
Fd connectTcp(const std::string& host, std::uint16_t port);

// UDP sender for `address:port`.  Multicast groups (224.0.0.0/4) get the TTL
// and loopback enabled so local subscribers receive them.
Fd udpSender(const std::string& address, std::uint16_t port, int ttl, sockaddr_in& dest);
// UDP receiver bound to `port` (0 = ephemeral); joins `group` if it is a
// multicast address.  Returns the bound port.
Fd udpReceiver(const std::string& group, std::uint16_t port, std::uint16_t& bound_port);

// send() that never raises SIGPIPE.  Returns bytes written, 0 if the socket
// would block, -1 on a dead connection.
long sendNoSignal(int fd, const void* data, std::size_t size) noexcept;

}  // namespace lob::net
