#pragma once

#include "lob/Journal.h"
#include "lob/MatchingEngine.h"
#include "lob/net/Risk.h"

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
    std::string    users_path;               // users file (see Auth.h); when set, logon is required
    int            logon_timeout_ms{5000};   // with a users file: drop sessions not logged on by then
    // Per-session request rate (new orders, cancels, replaces, admin), as a
    // token bucket.  Over the limit, requests are rejected with RATE_LIMITED,
    // except cancels, which always go through (they still count).  After
    // rate_drop_after over-limit requests in a row the session is dropped.
    std::uint32_t  max_msgs_per_sec{0};      // 0 = no limit
    std::uint32_t  msg_burst{0};             // bucket size; 0 = one second's worth
    std::uint32_t  rate_drop_after{100};     // 0 = never drop
    // Pre-trade risk limits for every user (users file entries may override
    // them) and, without a users file, for every session.
    RiskLimits     risk_limits;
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
    std::uint64_t logons{0};             // successful logons
    std::uint64_t logon_rejects{0};      // bad credentials, no logon, second logon, timeout
    std::uint64_t admin_requests{0};     // halt / resume requests (including refused ones)
    std::uint64_t rate_limited{0};       // requests over the session's rate
    std::uint64_t rate_limit_drops{0};   // sessions dropped for staying over it
    std::uint64_t risk_rejects{0};       // orders and replaces refused by pre-trade risk checks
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
//   decode → check the session is logged on → validate against the
//   session's live orders → assign an exchange order id and the session's
//   owner id (for self-trade prevention) → append to the journal
//   (write-ahead) → match → route execution reports to every affected
//   session → publish trades/TOB/status as one UDP datagram.
//
// With a users file every session must log on first; the owner id and role
// come from the file (see Auth.h and Protocol.h).  Admin users may halt and
// resume symbols; those events are journaled like orders, so a halt survives
// a restart.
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
    // Open client sessions.  Safe to read from any thread.
    [[nodiscard]] std::size_t           sessionCount() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace lob::net
