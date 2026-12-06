#include "lob/net/Gateway.h"

#include "lob/MessageParser.h"
#include "lob/Snapshot.h"
#include "lob/net/Auth.h"
#include "lob/net/Protocol.h"
#include "lob/net/RateLimiter.h"
#include "lob/net/Socket.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <filesystem>
#include <netinet/in.h>
#include <poll.h>
#include <stdexcept>
#include <string>
#include <sys/socket.h>
#include <unordered_map>
#include <vector>

namespace lob::net {

namespace {

std::uint64_t steadyNs() noexcept {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                          std::chrono::steady_clock::now().time_since_epoch())
                                          .count());
}

Timestamp wallClockNs() noexcept {
    return static_cast<Timestamp>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                      std::chrono::system_clock::now().time_since_epoch())
                                      .count());
}

}  // namespace

struct Gateway::Impl {
    // Who risk limits apply to: a user (shared by all of the user's
    // sessions) or, without a users file, a single session.
    struct Account {
        RiskLimits    limits;
        std::uint32_t open{0};   // resting orders (and, briefly, the order being entered)
    };
    struct Session {
        std::uint32_t                                id{0};
        OwnerId                                      owner{0};
        Role                                         role{Role::TRADER};
        bool                                         logged_on{false};
        std::chrono::steady_clock::time_point        opened;
        TokenBucket                                  bucket;
        std::uint32_t                                over_limit{0};   // over-limit requests in a row
        Account                                      own;             // without a users file
        Account*                                     account{&own};
        Fd                                           fd;
        std::vector<unsigned char>                   in;
        std::vector<unsigned char>                   out;
        std::size_t                                  out_sent{0};
        std::unordered_map<std::uint64_t, OrderId>   live;   // cl_ord_id → exchange id
        bool                                         ordered{false};
        bool                                         closing{false};
    };
    struct OrderRef {
        std::uint32_t session{0};
        std::uint64_t cl_ord_id{0};
        Qty           leaves{0};   // open quantity incl. iceberg reserve
        Symbol        symbol;
    };

    GatewayConfig  config;
    MatchingEngine engine;
    GatewayStats   stats;
    Fd             listener;
    std::uint16_t  bound_port{0};
    Fd             md_socket;
    sockaddr_in    md_dest{};
    std::unique_ptr<JournalWriter> journal;
    std::unique_ptr<UserDirectory> users;   // null: no authentication (development mode)

    std::unordered_map<std::uint32_t, std::unique_ptr<Session>> sessions;
    std::unordered_map<std::string, Account>                     accounts;   // by username
    std::unordered_map<OrderId, OrderRef>                        orders;
    std::vector<pollfd>                                          pfds;
    std::vector<Session*>                                        polled;
    std::uint32_t next_session{1};
    OrderId       next_order_id{1};
    std::uint64_t next_match_id{1};
    std::uint64_t match_base{1};   // first match id of the last apply()
    std::uint64_t md_seq{1};
    std::vector<unsigned char> md_buf;
    std::uint16_t              md_count{0};

    explicit Impl(GatewayConfig c) : config(std::move(c)), engine(config.expected_orders_per_book) {
        listener = listenTcp(config.bind_address, config.port, bound_port);
        if (config.md_port != 0) md_socket = udpSender(config.md_address, config.md_port, config.md_ttl, md_dest);
        md_buf.reserve(kMaxDatagramSize);
        if (!config.users_path.empty()) users = std::make_unique<UserDirectory>(UserDirectory::load(config.users_path));
        if (!config.instruments_path.empty()) loadInstruments();   // before replay: same rules
        if (!config.journal_path.empty()) recoverJournal();
    }

    void loadInstruments() {
        const auto parsed = MessageParser::parseInstrumentsFile(config.instruments_path);
        if (!parsed.errors.empty()) {
            const auto& e = parsed.errors.front();
            throw std::runtime_error("instruments file " + config.instruments_path + ":" +
                                     std::to_string(e.line) + ": " + e.message);
        }
        for (const auto& i : parsed.instruments) engine.setInstrument(i.symbol, i.rules);
        engine.setAllowUnknownSymbols(false);
    }

    // ── Journal recovery ────────────────────────────────────────────────────

    void recoverJournal() {
        const std::string& path = config.journal_path;
        if (!std::filesystem::exists(path)) {
            journal = std::make_unique<JournalWriter>(JournalWriter::create(path, 1, config.journal_options));
            return;
        }
        // Order ids continue past everything ever journaled.
        {
            JournalReader r(path);
            std::uint64_t seq = 0;
            OrderEvent    ev;
            while (r.next(seq, ev))
                next_order_id = std::max({next_order_id, ev.order_id + 1, ev.new_order_id + 1});
        }
        const RecoveryReport rep = recover(engine, path);
        stats.recovered_events   = rep.replayed;
        journal = std::make_unique<JournalWriter>(
            JournalWriter::resume(path, rep.valid_bytes, rep.next_seq, config.journal_options));
        // No session survives a restart: cancel every recovered order.
        for (const BookState& book : engine.exportState())
            for (const OrderInfo& o : book.orders) {
                apply(OrderEvent::cancel(wallClockNs(), book.symbol, o.id));
                ++stats.recovered_cancels;
            }
        flushMd();
        journal->flush();
    }

    // ── Engine access ───────────────────────────────────────────────────────

    // Journal (write-ahead), match, and publish market data.  The event's
    // trades get match ids match_base, match_base + 1, ... which execution
    // reports reuse, so both feeds agree.
    MatchResult apply(const OrderEvent& ev) {
        if (journal) journal->append(ev);
        const MatchResult r = engine.processEvent(ev);
        match_base = next_match_id;
        next_match_id += r.trades.size();
        stats.trades += r.trades.size();
        reportExpired(r);   // expiry happened before the event itself
        publish(ev, r);
        return r;
    }

    // Feeds the engine an EXPIRE event for every book with a GTD expiry due.
    void expireDue() {
        const Timestamp next = engine.nextExpiry();
        if (next == 0) return;
        const Timestamp now = wallClockNs();
        if (next > now) return;
        for (const Symbol& sym : engine.booksWithExpiryDue(now)) apply(OrderEvent::expire(now, sym));
        flushMd();
    }

    // ── Market data ─────────────────────────────────────────────────────────

    template <class M>
    void mdAppend(const M& m) {
        if (!md_socket.valid()) return;
        if (md_buf.empty()) md_buf.resize(kMdPacketHeader);
        if (md_buf.size() + M::kSize > kMaxDatagramSize) {
            flushMd();
            md_buf.resize(kMdPacketHeader);
        }
        const std::size_t at = md_buf.size();
        md_buf.resize(at + M::kSize);
        encode(m, md_buf.data() + at);
        ++md_count;
    }

    void flushMd() {
        if (md_count == 0) return;
        lob::detail::storeLE(md_buf.data(), md_seq);
        lob::detail::storeLE(md_buf.data() + 8, md_count);
        std::fill(md_buf.begin() + 10, md_buf.begin() + kMdPacketHeader, static_cast<unsigned char>(0));
        // Best effort, like any UDP feed: a full socket buffer drops the packet
        // and receivers see the sequence gap.
        (void)::sendto(md_socket.get(), md_buf.data(), md_buf.size(), 0,
                       reinterpret_cast<const sockaddr*>(&md_dest), sizeof md_dest);
        md_seq += md_count;
        stats.md_messages += md_count;
        ++stats.md_packets;
        md_count = 0;
        md_buf.clear();
    }

    void publish(const OrderEvent& ev, const MatchResult& r) {
        if (!md_socket.valid()) return;
        std::uint64_t match = match_base;
        for (const Trade& t : r.trades)
            mdAppend(MdTrade{t.timestamp, t.symbol, t.price, t.qty, t.aggressor_side, match++});
        if (r.tob_changed) {
            if (const OrderBook* book = engine.getBook(ev.symbol)) {
                const TOBUpdate u = book->makeTOB(ev.timestamp);
                mdAppend(MdTob{u.timestamp, u.symbol, u.best_bid_price, u.best_bid_qty,
                               u.best_ask_price, u.best_ask_qty});
            }
        }
        if (r.status_changed) {
            if (const OrderBook* book = engine.getBook(ev.symbol)) {
                const StatusUpdate u = book->makeStatus(ev.timestamp);
                mdAppend(MdStatus{u.timestamp, u.symbol, u.status, u.reason});
                ++stats.status_changes;
            }
        }
    }

    // ── Session output ──────────────────────────────────────────────────────

    template <class M>
    void send(Session& s, const M& m) {
        if (s.closing) return;
        unsigned char buf[kMaxMessageSize];
        const std::size_t n = encode(m, buf);
        ++stats.messages_out;
        std::size_t done = 0;
        if (s.out.size() == s.out_sent) {   // nothing queued: try to write straight away
            const long w = sendNoSignal(s.fd.get(), buf, n);
            if (w < 0) {
                s.closing = true;
                return;
            }
            done = static_cast<std::size_t>(w);
        }
        if (done < n) {
            s.out.insert(s.out.end(), buf + done, buf + n);
            if (s.out.size() - s.out_sent > config.max_write_buffer) s.closing = true;   // slow consumer
        }
    }

    void flushSession(Session& s) {
        while (s.out_sent < s.out.size()) {
            const long w = sendNoSignal(s.fd.get(), s.out.data() + s.out_sent, s.out.size() - s.out_sent);
            if (w < 0) {
                s.closing = true;
                return;
            }
            if (w == 0) break;
            s.out_sent += static_cast<std::size_t>(w);
        }
        if (s.out_sent == s.out.size()) {
            s.out.clear();
            s.out_sent = 0;
        }
    }

    Session* sessionOf(std::uint32_t id) {
        const auto it = sessions.find(id);
        return it == sessions.end() ? nullptr : it->second.get();
    }

    // ── Execution routing ───────────────────────────────────────────────────

    // Starts routing reports for a new live order of session `s`.
    void track(Session& s, OrderId id, std::uint64_t cl_ord_id, Qty qty, const Symbol& symbol) {
        orders[id]         = OrderRef{s.id, cl_ord_id, qty, symbol};
        s.live[cl_ord_id]  = id;
        ++s.account->open;
    }

    void forget(OrderId id) {
        const auto it = orders.find(id);
        if (it == orders.end()) return;
        if (Session* s = sessionOf(it->second.session)) {
            s->live.erase(it->second.cl_ord_id);
            --s->account->open;
        }
        orders.erase(it);
    }

    void reportFill(OrderId id, const Trade& t, std::uint64_t match_id, Liquidity liq, bool erase_when_done) {
        const auto it = orders.find(id);
        if (it == orders.end()) return;
        OrderRef& ref = it->second;
        ref.leaves -= std::min(ref.leaves, t.qty);
        if (Session* s = sessionOf(ref.session))
            send(*s, Executed{ref.cl_ord_id, match_id, t.price, t.qty, ref.leaves, liq});
        if (erase_when_done && ref.leaves == 0) forget(id);
    }

    void routeTrades(const MatchResult& r) {
        std::uint64_t match_id = match_base;
        for (const Trade& t : r.trades) {
            reportFill(t.resting_order_id, t, match_id, Liquidity::ADDED, true);
            reportFill(t.aggressing_order_id, t, match_id, Liquidity::REMOVED, false);
            ++match_id;
        }
        for (const EngineCancel& c : r.stp_cancels) engineCancelled(c, CancelReason::SELF_TRADE);
    }

    void reportExpired(const MatchResult& r) {
        for (const EngineCancel& c : r.expired) {
            engineCancelled(c, CancelReason::EXPIRED);
            ++stats.expired;
        }
    }

    void engineCancelled(const EngineCancel& c, CancelReason why) {
        const auto it = orders.find(c.order_id);
        if (it == orders.end()) return;
        if (Session* s = sessionOf(it->second.session)) send(*s, Cancelled{it->second.cl_ord_id, c.qty, why});
        forget(c.order_id);
    }

    // After routing: either the aggressor rests (sync its leaves) or it is done.
    void finishAggressor(OrderId id, const MatchResult& r) {
        const auto it = orders.find(id);
        if (it == orders.end()) return;
        if (r.leaves_qty > 0) {
            it->second.leaves = r.leaves_qty;
            return;
        }
        if (it->second.leaves > 0)
            if (Session* s = sessionOf(it->second.session))
                send(*s, Cancelled{it->second.cl_ord_id, it->second.leaves, CancelReason::NOT_RESTED});
        forget(id);
    }

    // ── Message handlers ────────────────────────────────────────────────────

    // Refuses the logon (or the unauthenticated request) and drops the session.
    void refuseLogon(Session& s, LogonRejectReason why) {
        send(s, LogonRejected{why});
        s.closing = true;
        ++stats.logon_rejects;
    }

    void onLogon(Session& s, const Logon& m) {
        if (!users) {   // development mode: credentials ignored, the client may pick its owner id
            if (!s.ordered && m.owner != 0) s.owner = m.owner;   // only before the first order
            s.logged_on = true;
            ++stats.logons;
            send(s, LogonAck{s.id, s.owner});
            return;
        }
        if (s.logged_on) return refuseLogon(s, LogonRejectReason::ALREADY_LOGGED_IN);
        const User* u = users->authenticate(m.user.view(), m.token.view());
        if (u == nullptr) return refuseLogon(s, LogonRejectReason::BAD_CREDENTIALS);
        s.logged_on = true;
        s.owner     = u->participant;   // from the users file, never from the client
        s.role      = u->role;
        const auto [acct, fresh] = accounts.try_emplace(u->name);
        if (fresh) acct->second.limits = u->risk.over(config.risk_limits);
        s.account = &acct->second;
        ++stats.logons;
        send(s, LogonAck{s.id, s.owner});
    }

    // The highest price a market order could trade at, so that qty times it
    // bounds the order's notional (0: nothing to trade against).  A sell
    // fills at or below the best bid.  A buy walks up the asks; iceberg
    // reserve only sits at visible levels, so it cannot go past the level
    // where the visible quantity covers it (or the last level).
    [[nodiscard]] Price marketPriceBound(const Symbol& sym, Side side, Qty qty) const {
        const OrderBook* book = engine.getBook(sym);
        if (book == nullptr) return 0;
        if (side == Side::SELL) return book->bestBidPrice();
        for (std::size_t n = 16;; n *= 4) {
            const std::vector<DepthLevel> asks = book->depth(Side::SELL, n);
            Qty seen = 0;
            for (const DepthLevel& l : asks) {
                seen += l.qty;
                if (seen >= qty) return l.price;
            }
            if (asks.size() < n) return asks.empty() ? 0 : asks.back().price;
        }
    }

    [[nodiscard]] TradingStatus statusOf(const Symbol& sym) const noexcept {
        const OrderBook* book = engine.getBook(sym);
        return book != nullptr ? book->status() : TradingStatus::TRADING;
    }

    void onAdmin(Session& s, const Admin& m) {
        ++stats.admin_requests;
        if (!admit(s)) {
            send(s, AdminAck{m.symbol, m.action, RejectReason::RATE_LIMITED, statusOf(m.symbol)});
            return;
        }
        if (s.role != Role::ADMIN) {
            send(s, AdminAck{m.symbol, m.action, RejectReason::NOT_AUTHORIZED, statusOf(m.symbol)});
            return;
        }
        const Timestamp   now = wallClockNs();
        const MatchResult r   = apply(m.action == AdminAction::HALT ? OrderEvent::halt(now, m.symbol)
                                                                     : OrderEvent::resume(now, m.symbol));
        send(s, AdminAck{m.symbol, m.action, r.accepted() ? RejectReason::NONE : r.reject_reason,
                         statusOf(m.symbol)});
    }

    // Takes a token for one request; false if the session is over its rate.
    // After config.rate_drop_after over-limit requests in a row the session is
    // dropped (and cancel-on-disconnect pulls its orders).
    bool admit(Session& s) {
        if (!s.bucket.enabled()) return true;
        if (s.bucket.tryTake(steadyNs())) {
            s.over_limit = 0;
            return true;
        }
        ++stats.rate_limited;
        if (config.rate_drop_after != 0 && ++s.over_limit >= config.rate_drop_after) {
            s.closing = true;
            ++stats.rate_limit_drops;
        }
        return false;
    }

    void onNewOrder(Session& s, const NewOrder& m) {
        if (!admit(s)) {
            send(s, Rejected{m.cl_ord_id, RejectReason::RATE_LIMITED});
            return;
        }
        s.ordered = true;
        if (s.live.count(m.cl_ord_id) != 0) {
            send(s, Rejected{m.cl_ord_id, RejectReason::DUPLICATE_ORDER_ID});
            return;
        }
        const bool  rests = m.ord_type == OrdType::LIMIT && m.tif != TimeInForce::IOC && m.tif != TimeInForce::FOK;
        const Price bound = m.ord_type == OrdType::MARKET ? marketPriceBound(m.symbol, m.side, m.qty) : m.price;
        if (const RejectReason why = checkOrder(s.account->limits, bound, m.qty, rests, s.account->open);
            why != RejectReason::NONE) {
            ++stats.risk_rejects;
            send(s, Rejected{m.cl_ord_id, why});
            return;
        }
        const OrderId id = next_order_id++;
        OrderEvent    ev = m.ord_type == OrdType::MARKET
                               ? OrderEvent::market(wallClockNs(), m.symbol, id, m.side, m.qty, m.tif)
                               : OrderEvent::limit(wallClockNs(), m.symbol, id, m.side, m.price, m.qty, m.tif);
        ev.display_qty = m.display_qty;
        ev.expire_time = m.expire_time;
        ev.owner       = s.owner;
        ev.stp         = m.stp;

        const MatchResult r = apply(ev);
        if (!r.accepted()) {
            send(s, Rejected{m.cl_ord_id, r.reject_reason});
            return;
        }
        send(s, Accepted{m.cl_ord_id, id, m.qty, ev.timestamp});
        track(s, id, m.cl_ord_id, m.qty, m.symbol);
        routeTrades(r);
        finishAggressor(id, r);
    }

    void onCancel(Session& s, const Cancel& m) {
        (void)admit(s);   // counted, but never refused: a throttled client can always cut its risk
        const auto it = s.live.find(m.cl_ord_id);
        if (it == s.live.end()) {
            send(s, CancelRejected{m.cl_ord_id, RejectReason::UNKNOWN_ORDER});
            return;
        }
        const OrderId  id  = it->second;
        const OrderRef ref = orders.at(id);
        const MatchResult r = apply(OrderEvent::cancel(wallClockNs(), ref.symbol, id));
        if (!r.accepted()) {
            send(s, CancelRejected{m.cl_ord_id, r.reject_reason});
            return;
        }
        send(s, Cancelled{m.cl_ord_id, ref.leaves, CancelReason::USER});
        forget(id);
    }

    void onReplace(Session& s, const Replace& m) {
        if (!admit(s)) {
            send(s, CancelRejected{m.orig_cl_ord_id, RejectReason::RATE_LIMITED});
            return;
        }
        const auto it = s.live.find(m.orig_cl_ord_id);
        if (it == s.live.end()) {
            send(s, CancelRejected{m.orig_cl_ord_id, RejectReason::UNKNOWN_ORDER});
            return;
        }
        if (m.new_cl_ord_id != m.orig_cl_ord_id && s.live.count(m.new_cl_ord_id) != 0) {
            send(s, CancelRejected{m.orig_cl_ord_id, RejectReason::DUPLICATE_ORDER_ID});
            return;
        }
        // Quantity and notional limits apply to the new terms; the order count
        // does not change.
        if (const RejectReason why = checkOrder(s.account->limits, m.price, m.qty, false, 0);
            why != RejectReason::NONE) {
            ++stats.risk_rejects;
            send(s, CancelRejected{m.orig_cl_ord_id, why});
            return;
        }
        const OrderId  old_id = it->second;
        const OrderRef ref    = orders.at(old_id);
        const OrderId  new_id = next_order_id++;
        const MatchResult r =
            apply(OrderEvent::replace(wallClockNs(), ref.symbol, old_id, new_id, m.price, m.qty));
        if (!r.accepted()) {
            send(s, CancelRejected{m.orig_cl_ord_id, r.reject_reason});
            return;
        }
        forget(old_id);
        send(s, Replaced{m.orig_cl_ord_id, m.new_cl_ord_id, new_id, m.qty});
        track(s, new_id, m.new_cl_ord_id, m.qty, ref.symbol);
        routeTrades(r);
        finishAggressor(new_id, r);
    }

    template <class M, class H>
    bool dispatch(Session& s, const unsigned char* p, std::size_t n, H handler) {
        M m;
        if (!decode(p, n, m)) return false;
        (this->*handler)(s, m);
        return true;
    }

    // Processes every complete message in the session's input buffer.
    void processInput(Session& s) {
        std::size_t off = 0;
        while (!s.closing) {
            MsgType     type{};
            std::size_t size = 0;
            const Frame f    = peekFrame(s.in.data() + off, s.in.size() - off, type, size);
            if (f == Frame::INCOMPLETE) break;
            bool ok = false;
            if (f == Frame::OK) {
                const unsigned char* p = s.in.data() + off;
                ++stats.messages_in;
                if (users && !s.logged_on && type != MsgType::LOGON) {
                    refuseLogon(s, LogonRejectReason::NOT_LOGGED_IN);
                    break;
                }
                switch (type) {
                    case MsgType::LOGON:     ok = dispatch<Logon>(s, p, size, &Impl::onLogon); break;
                    case MsgType::NEW_ORDER: ok = dispatch<NewOrder>(s, p, size, &Impl::onNewOrder); break;
                    case MsgType::CANCEL:    ok = dispatch<Cancel>(s, p, size, &Impl::onCancel); break;
                    case MsgType::REPLACE:   ok = dispatch<Replace>(s, p, size, &Impl::onReplace); break;
                    case MsgType::ADMIN:     ok = dispatch<Admin>(s, p, size, &Impl::onAdmin); break;
                    default:                 ok = false; break;   // server-to-client type
                }
            }
            if (!ok) {   // corrupt stream or invalid field: drop the session
                ++stats.protocol_errors;
                s.closing = true;
                break;
            }
            off += size;
        }
        s.in.erase(s.in.begin(), s.in.begin() + static_cast<std::ptrdiff_t>(off));
        flushMd();
    }

    void readSession(Session& s) {
        unsigned char buf[64 * 1024];
        for (;;) {
            const ssize_t n = ::recv(s.fd.get(), buf, sizeof buf, 0);
            if (n > 0) {
                s.in.insert(s.in.end(), buf, buf + n);
                if (static_cast<std::size_t>(n) < sizeof buf) break;
                continue;
            }
            if (n == 0) {
                s.closing = true;   // orderly shutdown by the client
            } else if (errno == EINTR) {
                continue;
            } else if (errno != EAGAIN && errno != EWOULDBLOCK) {
                s.closing = true;
            }
            break;
        }
        processInput(s);
    }

    void closeSession(Session& s) {
        if (s.out_sent < s.out.size()) flushSession(s);   // best effort: e.g. a LogonRejected
        // Cancel-on-disconnect.
        std::vector<OrderId> ids;
        ids.reserve(s.live.size());
        for (const auto& [cl, id] : s.live) ids.push_back(id);
        std::sort(ids.begin(), ids.end());   // deterministic journal order
        for (const OrderId id : ids) {
            const auto it = orders.find(id);
            if (it == orders.end()) continue;
            apply(OrderEvent::cancel(wallClockNs(), it->second.symbol, id));
            orders.erase(it);
        }
        s.account->open -= static_cast<std::uint32_t>(s.live.size());
        s.live.clear();
        flushMd();
        ++stats.sessions_closed;
    }

    void acceptAll() {
        for (;;) {
            const int fd = ::accept(listener.get(), nullptr, nullptr);
            if (fd < 0) return;   // EAGAIN: drained
            auto s = std::make_unique<Session>();
            s->fd  = Fd(fd);
            setNonBlocking(fd);
            setNoDelay(fd);
#if defined(SO_NOSIGPIPE)
            const int one = 1;
            ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
            s->id     = next_session++;
            s->owner  = s->id;
            s->opened = std::chrono::steady_clock::now();
            s->own.limits = config.risk_limits;
            if (config.max_msgs_per_sec != 0)
                s->bucket = TokenBucket(config.max_msgs_per_sec,
                                        config.msg_burst != 0 ? config.msg_burst : config.max_msgs_per_sec,
                                        steadyNs());
            ++stats.sessions_accepted;
            sessions.emplace(s->id, std::move(s));
        }
    }

    void dropLogonTimeouts() {
        if (!users || config.logon_timeout_ms <= 0) return;
        const auto deadline = std::chrono::steady_clock::now() - std::chrono::milliseconds(config.logon_timeout_ms);
        for (auto& [id, s] : sessions)
            if (!s->logged_on && !s->closing && s->opened < deadline)
                refuseLogon(*s, LogonRejectReason::TIMEOUT);
    }

    void pollOnce(int timeout_ms) {
        pfds.clear();
        polled.clear();
        pfds.push_back(pollfd{listener.get(), POLLIN, 0});
        for (auto& [id, s] : sessions) {
            const short ev = static_cast<short>(POLLIN | (s->out.size() > s->out_sent ? POLLOUT : 0));
            pfds.push_back(pollfd{s->fd.get(), ev, 0});
            polled.push_back(s.get());
        }
        const int n = ::poll(pfds.data(), static_cast<nfds_t>(pfds.size()), config.busy_poll ? 0 : timeout_ms);
        if (n > 0) {
            for (std::size_t i = 0; i < polled.size(); ++i) {
                Session&    s  = *polled[i];
                const short re = pfds[i + 1].revents;
                if (re & (POLLIN | POLLHUP | POLLERR)) readSession(s);
                if (re & POLLNVAL) s.closing = true;
                if (!s.closing && (re & POLLOUT)) flushSession(s);
            }
            if (pfds[0].revents & POLLIN) acceptAll();
        }
        expireDue();
        dropLogonTimeouts();
        for (auto it = sessions.begin(); it != sessions.end();) {
            if (it->second->closing) {
                closeSession(*it->second);
                it = sessions.erase(it);
            } else {
                ++it;
            }
        }
    }
};

Gateway::Gateway(GatewayConfig config) : impl_(std::make_unique<Impl>(std::move(config))) {}

Gateway::~Gateway() {
    if (!impl_) return;
    for (auto& [id, s] : impl_->sessions) impl_->closeSession(*s);
    impl_->sessions.clear();
    if (impl_->journal) {
        try {
            impl_->journal->close();
        } catch (...) {
        }
    }
}

std::uint16_t Gateway::port() const noexcept { return impl_->bound_port; }

void Gateway::pollOnce(int timeout_ms) { impl_->pollOnce(timeout_ms); }

void Gateway::run(const std::atomic<bool>& stop) {
    while (!stop.load(std::memory_order_relaxed)) impl_->pollOnce(10);
}

const GatewayStats&   Gateway::stats() const noexcept { return impl_->stats; }
const MatchingEngine& Gateway::engine() const noexcept { return impl_->engine; }
std::size_t           Gateway::sessionCount() const noexcept { return impl_->sessions.size(); }

}  // namespace lob::net
