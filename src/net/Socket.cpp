#include "lob/net/Socket.h"

#include <arpa/inet.h>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdexcept>
#include <sys/socket.h>
#include <system_error>
#include <unistd.h>

namespace lob::net {

namespace {

[[noreturn]] void fail(const std::string& what) {
    throw std::system_error(errno, std::generic_category(), what);
}

// An IPv4 address, or a host name resolved to its first IPv4 address (once,
// here: e.g. a container name in a docker compose network).
sockaddr_in makeAddr(const std::string& address, std::uint16_t port) {
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port   = htons(port);
    if (inet_pton(AF_INET, address.c_str(), &a.sin_addr) == 1) return a;
    addrinfo hints{};
    hints.ai_family   = AF_INET;
    addrinfo* found   = nullptr;
    const int rc      = ::getaddrinfo(address.c_str(), nullptr, &hints, &found);
    if (rc != 0 || found == nullptr)
        throw std::runtime_error("cannot resolve '" + address + "' to an IPv4 address: " +
                                 (rc != 0 ? gai_strerror(rc) : "no address"));
    a.sin_addr = reinterpret_cast<const sockaddr_in*>(found->ai_addr)->sin_addr;
    ::freeaddrinfo(found);
    return a;
}

bool isMulticast(const sockaddr_in& a) noexcept {
    return (ntohl(a.sin_addr.s_addr) >> 28) == 0xE;
}

void setInt(int fd, int level, int opt, int value, const char* what) {
    if (::setsockopt(fd, level, opt, &value, sizeof value) != 0) fail(what);
}

std::uint16_t boundPort(int fd) {
    sockaddr_in a{};
    socklen_t   len = sizeof a;
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(&a), &len) != 0) fail("getsockname");
    return ntohs(a.sin_port);
}

}  // namespace

Fd& Fd::operator=(Fd&& o) noexcept {
    if (this != &o) {
        reset();
        fd_   = o.fd_;
        o.fd_ = -1;
    }
    return *this;
}

void Fd::reset() noexcept {
    if (fd_ >= 0) ::close(fd_);
    fd_ = -1;
}

void setNonBlocking(int fd) {
    const int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags < 0 || ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0) fail("fcntl(O_NONBLOCK)");
}

void setNoDelay(int fd) { setInt(fd, IPPROTO_TCP, TCP_NODELAY, 1, "setsockopt(TCP_NODELAY)"); }

Fd listenTcp(const std::string& address, std::uint16_t port, std::uint16_t& bound_port) {
    Fd fd(::socket(AF_INET, SOCK_STREAM, 0));
    if (!fd.valid()) fail("socket");
    setInt(fd.get(), SOL_SOCKET, SO_REUSEADDR, 1, "setsockopt(SO_REUSEADDR)");
    const sockaddr_in a = makeAddr(address, port);
    if (::bind(fd.get(), reinterpret_cast<const sockaddr*>(&a), sizeof a) != 0)
        fail("bind " + address + ":" + std::to_string(port));
    if (::listen(fd.get(), 64) != 0) fail("listen");
    setNonBlocking(fd.get());
    bound_port = boundPort(fd.get());
    return fd;
}

Fd connectTcp(const std::string& host, std::uint16_t port) {
    Fd fd(::socket(AF_INET, SOCK_STREAM, 0));
    if (!fd.valid()) fail("socket");
    const sockaddr_in a = makeAddr(host, port);
    if (::connect(fd.get(), reinterpret_cast<const sockaddr*>(&a), sizeof a) != 0)
        fail("connect " + host + ":" + std::to_string(port));
    setNoDelay(fd.get());
#if defined(SO_NOSIGPIPE)
    setInt(fd.get(), SOL_SOCKET, SO_NOSIGPIPE, 1, "setsockopt(SO_NOSIGPIPE)");
#endif
    return fd;
}

Fd udpSender(const std::string& address, std::uint16_t port, int ttl, sockaddr_in& dest) {
    Fd fd(::socket(AF_INET, SOCK_DGRAM, 0));
    if (!fd.valid()) fail("socket(udp)");
    dest = makeAddr(address, port);
    if (isMulticast(dest)) {
        const auto t = static_cast<unsigned char>(ttl);
        if (::setsockopt(fd.get(), IPPROTO_IP, IP_MULTICAST_TTL, &t, sizeof t) != 0)
            fail("setsockopt(IP_MULTICAST_TTL)");
        const unsigned char loop = 1;
        if (::setsockopt(fd.get(), IPPROTO_IP, IP_MULTICAST_LOOP, &loop, sizeof loop) != 0)
            fail("setsockopt(IP_MULTICAST_LOOP)");
    }
    setNonBlocking(fd.get());
    return fd;
}

Fd udpReceiver(const std::string& group, std::uint16_t port, std::uint16_t& bound_port) {
    Fd fd(::socket(AF_INET, SOCK_DGRAM, 0));
    if (!fd.valid()) fail("socket(udp)");
    setInt(fd.get(), SOL_SOCKET, SO_REUSEADDR, 1, "setsockopt(SO_REUSEADDR)");
#if defined(SO_REUSEPORT)
    setInt(fd.get(), SOL_SOCKET, SO_REUSEPORT, 1, "setsockopt(SO_REUSEPORT)");
#endif
    setInt(fd.get(), SOL_SOCKET, SO_RCVBUF, 4 << 20, "setsockopt(SO_RCVBUF)");
    const sockaddr_in g = makeAddr(group, port);
    sockaddr_in       local{};
    local.sin_family      = AF_INET;
    local.sin_port        = htons(port);
    local.sin_addr.s_addr = isMulticast(g) ? htonl(INADDR_ANY) : g.sin_addr.s_addr;
    if (::bind(fd.get(), reinterpret_cast<const sockaddr*>(&local), sizeof local) != 0)
        fail("bind(udp) port " + std::to_string(port));
    if (isMulticast(g)) {
        ip_mreq m{};
        m.imr_multiaddr        = g.sin_addr;
        m.imr_interface.s_addr = htonl(INADDR_ANY);
        if (::setsockopt(fd.get(), IPPROTO_IP, IP_ADD_MEMBERSHIP, &m, sizeof m) != 0)
            fail("setsockopt(IP_ADD_MEMBERSHIP " + group + ")");
    }
    bound_port = boundPort(fd.get());
    return fd;
}

long sendNoSignal(int fd, const void* data, std::size_t size) noexcept {
#if defined(MSG_NOSIGNAL)
    constexpr int kFlags = MSG_NOSIGNAL;
#else
    constexpr int kFlags = 0;   // macOS: SO_NOSIGPIPE is set on the socket instead
#endif
    for (;;) {
        const ssize_t n = ::send(fd, data, size, kFlags);
        if (n >= 0) return static_cast<long>(n);
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) return 0;
        return -1;
    }
}

}  // namespace lob::net
