#include "lob/net/Client.h"

#include <algorithm>
#include <cerrno>
#include <poll.h>
#include <stdexcept>
#include <sys/socket.h>
#include <system_error>

namespace lob::net {

namespace {

bool waitReadable(int fd, int timeout_ms) {
    pollfd p{fd, POLLIN, 0};
    for (;;) {
        const int n = ::poll(&p, 1, timeout_ms);
        if (n >= 0) return n > 0;
        if (errno != EINTR) throw std::system_error(errno, std::generic_category(), "poll");
    }
}


}  // namespace

OrderEntryClient::OrderEntryClient(const std::string& host, std::uint16_t port)
    : fd_(connectTcp(host, port)) {}

void OrderEntryClient::sendRaw(const unsigned char* data, std::size_t size) {
    std::size_t done = 0;
    while (done < size) {
        const long n = sendNoSignal(fd_.get(), data + done, size - done);
        if (n < 0) throw std::runtime_error("order entry: connection lost while sending");
        done += static_cast<std::size_t>(n);   // blocking socket: 0 only transiently
    }
}

bool OrderEntryClient::receive(Report& out, int timeout_ms) {
    for (;;) {
        std::size_t size = 0;
        const Frame f    = decodeServerMessage(in_.data(), in_.size(), out, size);
        if (f == Frame::BAD) throw std::runtime_error("order entry: malformed or unexpected message from gateway");
        if (f == Frame::OK) {
            in_.erase(in_.begin(), in_.begin() + static_cast<std::ptrdiff_t>(size));
            return true;
        }
        if (!waitReadable(fd_.get(), timeout_ms)) return false;
        unsigned char buf[16 * 1024];
        const ssize_t n = ::recv(fd_.get(), buf, sizeof buf, 0);
        if (n == 0) throw std::runtime_error("order entry: gateway closed the connection");
        if (n < 0) {
            if (errno == EINTR) continue;
            throw std::system_error(errno, std::generic_category(), "recv");
        }
        in_.insert(in_.end(), buf, buf + n);
    }
}

bool OrderEntryClient::waitClosed(int timeout_ms) {
    for (;;) {
        if (!waitReadable(fd_.get(), timeout_ms)) return false;
        unsigned char buf[4096];
        const ssize_t n = ::recv(fd_.get(), buf, sizeof buf, 0);
        if (n == 0) return true;
        if (n < 0) return errno != EINTR && errno != EAGAIN;
    }
}

MarketDataReceiver::MarketDataReceiver(const std::string& group, std::uint16_t port) {
    // Not in the init list: port_ is declared after fd_, so its initializer
    // would overwrite the port udpReceiver reports.
    std::uint16_t bound = 0;
    fd_   = udpReceiver(group, port, bound);
    port_ = bound;
}

bool MarketDataReceiver::receive(std::vector<MdMessage>& out, int timeout_ms) {
    if (!waitReadable(fd_.get(), timeout_ms)) return false;
    unsigned char buf[kMaxDatagramSize + 64];
    const ssize_t n = ::recv(fd_.get(), buf, sizeof buf, 0);
    if (n < 0) throw std::system_error(errno, std::generic_category(), "recv(udp)");
    std::uint64_t seq   = 0;
    const auto    first = out.size();
    if (!decodeMdPacket(buf, static_cast<std::size_t>(n), seq, out))
        throw std::runtime_error("market data: malformed packet");
    const auto count = static_cast<std::uint64_t>(out.size() - first);
    if (seq > next_seq_) {
        ++gaps_;
        lost_ += seq - next_seq_;
    }
    next_seq_ = std::max(next_seq_, seq + count);
    return true;
}

}  // namespace lob::net
