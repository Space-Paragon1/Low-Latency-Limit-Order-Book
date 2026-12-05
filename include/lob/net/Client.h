#pragma once

#include "lob/net/Protocol.h"
#include "lob/net/Socket.h"

#include <array>
#include <cstdint>
#include <string>
#include <variant>
#include <vector>

namespace lob::net {

// One decoded gateway → client message.
using Report = std::variant<LogonAck, LogonRejected, Accepted, Rejected, Executed, Cancelled, Replaced,
                            CancelRejected, AdminAck>;

// Blocking order-entry client (tests, tools, the RTT benchmark).
class OrderEntryClient {
public:
    OrderEntryClient(const std::string& host, std::uint16_t port);

    void send(const Logon& m) { write(m); }
    void send(const NewOrder& m) { write(m); }
    void send(const Cancel& m) { write(m); }
    void send(const Replace& m) { write(m); }
    void send(const Admin& m) { write(m); }
    // Raw bytes, for protocol-error tests.
    void sendRaw(const unsigned char* data, std::size_t size);

    // Waits up to timeout_ms (-1: forever) for the next report.  Returns
    // false on timeout; throws std::runtime_error if the gateway closed the
    // connection or sent something malformed.
    bool receive(Report& out, int timeout_ms);
    // True if the gateway has closed the connection (waits up to timeout_ms).
    bool waitClosed(int timeout_ms);

    void close() noexcept { fd_.reset(); }

private:
    template <class M>
    void write(const M& m) {
        unsigned char buf[kMaxMessageSize];
        sendRaw(buf, encode(m, buf));
    }

    Fd                         fd_;
    std::vector<unsigned char> in_;
};

using MdMessage = std::variant<MdTrade, MdTob, MdStatus>;

// UDP market data subscriber with gap detection.
class MarketDataReceiver {
public:
    // Binds `port` (0 = ephemeral) and joins `group` if it is multicast.
    explicit MarketDataReceiver(const std::string& group = "127.0.0.1", std::uint16_t port = 0);

    [[nodiscard]] std::uint16_t port() const noexcept { return port_; }

    // Waits up to timeout_ms for one datagram and appends its messages.
    // Returns false on timeout.  Throws on a malformed packet.
    bool receive(std::vector<MdMessage>& out, int timeout_ms);

    [[nodiscard]] std::uint64_t nextSeq()      const noexcept { return next_seq_; }
    [[nodiscard]] std::uint64_t gaps()         const noexcept { return gaps_; }
    [[nodiscard]] std::uint64_t lostMessages() const noexcept { return lost_; }

private:
    Fd            fd_;
    std::uint16_t port_{0};
    std::uint64_t next_seq_{1};
    std::uint64_t gaps_{0};
    std::uint64_t lost_{0};
};

}  // namespace lob::net
