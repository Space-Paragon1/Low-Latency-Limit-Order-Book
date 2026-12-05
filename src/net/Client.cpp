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

template <class M>
bool decodeInto(const unsigned char* p, std::size_t n, Report& out) {
    M m;
    if (!decode(p, n, m)) return false;
    out = m;
    return true;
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
        MsgType     type{};
        std::size_t size = 0;
        const Frame f    = peekFrame(in_.data(), in_.size(), type, size);
        if (f == Frame::BAD) throw std::runtime_error("order entry: malformed message from gateway");
        if (f == Frame::OK) {
            bool ok = false;
            switch (type) {
                case MsgType::LOGON_ACK:       ok = decodeInto<LogonAck>(in_.data(), size, out); break;
                case MsgType::LOGON_REJECTED:  ok = decodeInto<LogonRejected>(in_.data(), size, out); break;
                case MsgType::ADMIN_ACK:       ok = decodeInto<AdminAck>(in_.data(), size, out); break;
                case MsgType::ACCEPTED:        ok = decodeInto<Accepted>(in_.data(), size, out); break;
                case MsgType::REJECTED:        ok = decodeInto<Rejected>(in_.data(), size, out); break;
                case MsgType::EXECUTED:        ok = decodeInto<Executed>(in_.data(), size, out); break;
                case MsgType::CANCELLED:       ok = decodeInto<Cancelled>(in_.data(), size, out); break;
                case MsgType::REPLACED:        ok = decodeInto<Replaced>(in_.data(), size, out); break;
                case MsgType::CANCEL_REJECTED: ok = decodeInto<CancelRejected>(in_.data(), size, out); break;
                default: break;
            }
            if (!ok) throw std::runtime_error("order entry: unexpected message from gateway");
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
    const auto size = static_cast<std::size_t>(n);
    if (size < kMdPacketHeader) throw std::runtime_error("market data: short packet");
    const auto seq   = lob::detail::loadLE<std::uint64_t>(buf);
    const auto count = lob::detail::loadLE<std::uint16_t>(buf + 8);
    if (seq > next_seq_) {
        ++gaps_;
        lost_ += seq - next_seq_;
    }
    std::size_t off = kMdPacketHeader;
    for (std::uint16_t i = 0; i < count; ++i) {
        MsgType     type{};
        std::size_t msg = 0;
        if (peekFrame(buf + off, size - off, type, msg) != Frame::OK)
            throw std::runtime_error("market data: malformed message");
        if (type == MsgType::MD_TRADE) {
            MdTrade t;
            if (!decode(buf + off, msg, t)) throw std::runtime_error("market data: bad trade");
            out.emplace_back(t);
        } else if (type == MsgType::MD_TOB) {
            MdTob q;
            if (!decode(buf + off, msg, q)) throw std::runtime_error("market data: bad TOB");
            out.emplace_back(q);
        } else if (type == MsgType::MD_STATUS) {
            MdStatus st;
            if (!decode(buf + off, msg, st)) throw std::runtime_error("market data: bad status");
            out.emplace_back(st);
        } else {
            throw std::runtime_error("market data: unexpected message type");
        }
        off += msg;
    }
    if (off != size) throw std::runtime_error("market data: trailing bytes");
    next_seq_ = std::max(next_seq_, seq + count);
    return true;
}

}  // namespace lob::net
