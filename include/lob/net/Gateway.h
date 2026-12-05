#pragma once

#include "lob/Journal.h"
#include "lob/MatchingEngine.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>

namespace lob::net {

struct GatewayConfig {
    std::string    bind_address{"127.0.0.1"};
    std::uint16_t  port{0};                  // 0 = ephemeral (see Gateway::port())
    std::string    md_address{"127.0.0.1"};  // unicast host or multicast group
    std::uint16_t  md_port{0};               // 0 = market data disabled
    int            md_ttl{1};                // multicast hops
    std::size_t    expected_orders_per_book{1 << 16};
    std::string    journal_path;             // write-ahead journal; empty = none
    std::string    instruments_path;         // reference data; when set only these symbols trade
    JournalOptions journal_options{1 << 20, 1, 0};   // default: hand each record to the OS
    std::size_t    max_write_buffer{16 << 20};       // per session; slower clients are dropped
    bool           busy_poll{false};         // spin on poll(0) instead of sleeping in poll
};

struct GatewayStats {
    std::uint64_t sessions_accepted{0};
    std::uint64_t sessions_closed{0};
    std::uint64_t messages_in{0};
    std::uint64_t messages_out{0};
    std::uint64_t protocol_errors{0};
    std::uint64_t trades{0};
    std::uint64_t expired{0};            // GTD orders expired
    std::uint64_t status_changes{0};     // halts and resumes published
    std::uint64_t md_packets{0};
    std::uint64_t md_messages{0};
    std::uint64_t recovered_events{0};   // journal records replayed at start-up
    std::uint64_t recovered_cancels{0};  // orders cancelled after recovery (no owner session)
};

// ─── Order-entry gateway + market data publisher ──────────────────────────────
//
// One thread runs a poll() loop over the listening socket and every client
// session and owns the MatchingEngine, so there are no locks anywhere (the
// same single-writer design as the engine itself).  Per message:
//
//   decode → validate against the session's live orders → assign an exchange
//   order id and the session's owner id (for self-trade prevention) → append
//   to the journal (write-ahead) → match → route execution reports to every
//   affected session → publish trades/TOB as one UDP datagram.
//
// Sessions own their orders: cl_ord_ids are scoped to the session, and a
// session's resting orders are cancelled when it disconnects.  With a journal
// configured, start-up replays it and then cancels every recovered order (no
// session survives a restart), journaling those cancels too.
//
// POSIX only (Linux, macOS).
class Gateway {
public:
    explicit Gateway(GatewayConfig config);   // binds sockets, recovers the journal
    ~Gateway();
    Gateway(const Gateway&)            = delete;
    Gateway& operator=(const Gateway&) = delete;

    [[nodiscard]] std::uint16_t port() const noexcept;

    // One round: accept, read and process, write.  timeout_ms < 0 waits
    // indefinitely (ignored with busy_poll).
    void pollOnce(int timeout_ms);
    // Loops until `stop` is set (checked at least every 10 ms).
    void run(const std::atomic<bool>& stop);

    // Not synchronised: read only from the gateway's thread or after run() returns.
    [[nodiscard]] const GatewayStats&   stats()  const noexcept;
    [[nodiscard]] const MatchingEngine& engine() const noexcept;
    [[nodiscard]] std::size_t           sessionCount() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace lob::net
