#pragma once
// ─── LOB binary protocol ──────────────────────────────────────────────────────
//
// The full specification, with every message layout, the session rules and
// a worked example, is docs/PROTOCOL.md (a test checks it against this file's
// definitions).  In brief:
//
// Order entry runs over TCP; market data over UDP (unicast or multicast).
// Every message is a 4-byte header followed by fixed-size little-endian
// fields with no padding:
//
//   u16 length (whole message, header included) | u8 type | u8 reserved (0)
//
// Order entry, client → gateway            gateway → client
//   'L' Logon                                'l' LogonAck   'j' LogonRejected
//   'N' NewOrder                             'A' Accepted   'J' Rejected
//   'X' Cancel                               'E' Executed   'C' Cancelled
//   'R' Replace                              'U' Replaced   'K' CancelRejected
//   'H' Admin (halt / resume)                'h' AdminAck
//
// Logon: when the gateway has a users file, a session must log on with a
// username and token before anything else.  Any other first message, bad
// credentials, a second logon, or no logon within the timeout get
// LogonRejected and the connection is closed.  The participant (owner) id
// comes from the users file, never from the client.  Without a users file
// logon is optional and may choose the owner id (development mode).  Admin
// requests need a logged-on user with the admin role.
//
// Per order the gateway sends Accepted (or Rejected), then one Executed per
// fill, then Cancelled if the remainder did not rest (IOC/FOK/market, or
// self-trade prevention killed it).  A resting order later gets Executed
// messages as it is hit, and Cancelled when the client cancels it, when
// self-trade prevention removes it, or when its session disconnects
// (cancel-on-disconnect).  Clients name orders with their own cl_ord_id,
// unique among the session's live orders.
//
// Market data: each datagram is a 16-byte packet header
//   u64 sequence number of the first message | u16 message count | 6 reserved (0)
// followed by exactly `count` MdTrade / MdTob / MdStatus messages.  Sequence
// numbers are contiguous across packets, so receivers detect loss.
//
// Decoding is strict: every reserved byte must be zero, enums must hold a
// defined value, text fields must be zero-padded (credentials: printable
// ASCII; symbols: 1-16 bytes, never empty), so a message that decodes
// re-encodes to exactly the same bytes (the protocol fuzz tests check this).
//
// Each message type lists its fields once (fields()); encode and decode are
// generated from that list, so they cannot drift apart.

#include "lob/Types.h"
#include "lob/detail/Endian.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace lob::net {

inline constexpr std::size_t kHeaderSize       = 4;
inline constexpr std::size_t kMdPacketHeader   = 16;
inline constexpr std::size_t kMaxMessageSize   = 64;
inline constexpr std::size_t kMaxDatagramSize  = 1400;   // stays under a 1500-byte Ethernet MTU

enum class MsgType : std::uint8_t {
    LOGON           = 'L',
    NEW_ORDER       = 'N',
    CANCEL          = 'X',
    REPLACE         = 'R',
    ADMIN           = 'H',
    LOGON_ACK       = 'l',
    LOGON_REJECTED  = 'j',
    ADMIN_ACK       = 'h',
    ACCEPTED        = 'A',
    REJECTED        = 'J',
    EXECUTED        = 'E',
    CANCELLED       = 'C',
    REPLACED        = 'U',
    CANCEL_REJECTED = 'K',
    MD_TRADE        = 't',
    MD_TOB          = 'q',
    MD_STATUS       = 's',
};

enum class OrdType : std::uint8_t { LIMIT = 0, MARKET = 1 };
enum class Liquidity : std::uint8_t { ADDED = 'A', REMOVED = 'R' };
enum class CancelReason : std::uint8_t {
    USER       = 'U',   // client request
    NOT_RESTED = 'I',   // IOC/FOK/market remainder, or aggressor killed by STP
    SELF_TRADE = 'S',   // resting order removed by self-trade prevention
    DISCONNECT = 'D',   // cancel-on-disconnect (also gateway restart)
    EXPIRED    = 'E',   // GTD expiry reached
};
enum class LogonRejectReason : std::uint8_t {
    BAD_CREDENTIALS   = 'C',   // unknown user or wrong token (deliberately not told apart)
    NOT_LOGGED_IN     = 'N',   // another message before a successful logon
    ALREADY_LOGGED_IN = 'A',   // a second logon on the session
    TIMEOUT           = 'T',   // no logon within the gateway's logon timeout
};
enum class AdminAction : std::uint8_t { HALT = 'H', RESUME = 'R' };

// Fixed-capacity text field, zero-padded on the wire: printable ASCII other
// than space (0x21-0x7e), at most N characters.  Used for logon credentials.
template <std::size_t N>
class FixedText {
public:
    static constexpr std::size_t kMaxLength = N;

    constexpr FixedText() noexcept = default;
    // Throws std::invalid_argument if `s` is too long or not printable.
    explicit FixedText(std::string_view s) {
        if (!tryParse(s, *this)) throw std::invalid_argument("lob::net::FixedText: too long or not printable");
    }

    [[nodiscard]] static bool tryParse(std::string_view s, FixedText& out) noexcept {
        if (s.size() > N) return false;
        for (const char c : s)
            if (c < 0x21 || c > 0x7e) return false;
        out = FixedText{};
        if (!s.empty()) std::memcpy(out.chars_.data(), s.data(), s.size());
        out.size_ = s.size();
        return true;
    }

    [[nodiscard]] std::string_view view() const noexcept { return {chars_.data(), size_}; }
    [[nodiscard]] bool             empty() const noexcept { return size_ == 0; }

    friend bool operator==(const FixedText& a, const FixedText& b) noexcept { return a.view() == b.view(); }
    friend bool operator!=(const FixedText& a, const FixedText& b) noexcept { return !(a == b); }

private:
    std::array<char, N> chars_{};
    std::size_t         size_{0};
};

// ── Client → gateway ──────────────────────────────────────────────────────────

struct Logon {
    static constexpr MsgType     kType = MsgType::LOGON;
    static constexpr std::size_t kSize = kHeaderSize + 16 + 32 + 4;
    FixedText<16> user;      // checked against the users file, if the gateway has one
    FixedText<32> token;
    OwnerId       owner{0};  // without a users file only: participant id for self-trade
                             // prevention (0 = the session id); ignored otherwise
    template <class S, class F> static void fields(S& s, F&& f) { f(s.user); f(s.token); f(s.owner); }

    // Throws std::invalid_argument if either is too long or not printable.
    static Logon credentials(std::string_view user, std::string_view token) {
        return Logon{FixedText<16>(user), FixedText<32>(token), 0};
    }
};

struct NewOrder {
    static constexpr MsgType     kType = MsgType::NEW_ORDER;
    static constexpr std::size_t kSize = kHeaderSize + 8 + 16 + 4 + 32;
    std::uint64_t cl_ord_id{0};
    Symbol        symbol;
    Side          side{Side::BUY};
    OrdType       ord_type{OrdType::LIMIT};
    TimeInForce   tif{TimeInForce::GTC};
    StpMode       stp{StpMode::NONE};
    Price         price{0};
    Qty           qty{0};
    Qty           display_qty{0};
    Timestamp     expire_time{0};   // GTD: ns since the Unix epoch (gateway clock)
    template <class S, class F> static void fields(S& s, F&& f) {
        f(s.cl_ord_id); f(s.symbol); f(s.side); f(s.ord_type); f(s.tif); f(s.stp);
        f(s.price); f(s.qty); f(s.display_qty); f(s.expire_time);
    }
};

struct Cancel {
    static constexpr MsgType     kType = MsgType::CANCEL;
    static constexpr std::size_t kSize = kHeaderSize + 8;
    std::uint64_t cl_ord_id{0};
    template <class S, class F> static void fields(S& s, F&& f) { f(s.cl_ord_id); }
};

struct Admin {
    static constexpr MsgType     kType = MsgType::ADMIN;
    static constexpr std::size_t kSize = kHeaderSize + 16 + 1;
    Symbol      symbol;
    AdminAction action{AdminAction::HALT};
    template <class S, class F> static void fields(S& s, F&& f) { f(s.symbol); f(s.action); }
};

struct Replace {
    static constexpr MsgType     kType = MsgType::REPLACE;
    static constexpr std::size_t kSize = kHeaderSize + 32;
    std::uint64_t orig_cl_ord_id{0};
    std::uint64_t new_cl_ord_id{0};
    Price         price{0};
    Qty           qty{0};
    template <class S, class F> static void fields(S& s, F&& f) {
        f(s.orig_cl_ord_id); f(s.new_cl_ord_id); f(s.price); f(s.qty);
    }
};

// ── Gateway → client ──────────────────────────────────────────────────────────

struct LogonAck {
    static constexpr MsgType     kType = MsgType::LOGON_ACK;
    static constexpr std::size_t kSize = kHeaderSize + 8;
    std::uint32_t session_id{0};
    OwnerId       owner{0};
    template <class S, class F> static void fields(S& s, F&& f) { f(s.session_id); f(s.owner); }
};

struct LogonRejected {
    static constexpr MsgType     kType = MsgType::LOGON_REJECTED;
    static constexpr std::size_t kSize = kHeaderSize + 1;
    LogonRejectReason reason{LogonRejectReason::BAD_CREDENTIALS};
    template <class S, class F> static void fields(S& s, F&& f) { f(s.reason); }
};

// Reply to Admin.  reason NONE: done, and `status` is the symbol's status
// now (unchanged if it already was).  NOT_AUTHORIZED: the user is not an
// admin.  UNKNOWN_SYMBOL: not a configured instrument.
struct AdminAck {
    static constexpr MsgType     kType = MsgType::ADMIN_ACK;
    static constexpr std::size_t kSize = kHeaderSize + 16 + 3;
    Symbol        symbol;
    AdminAction   action{AdminAction::HALT};
    RejectReason  reason{RejectReason::NONE};
    TradingStatus status{TradingStatus::TRADING};
    template <class S, class F> static void fields(S& s, F&& f) {
        f(s.symbol); f(s.action); f(s.reason); f(s.status);
    }
};

struct Accepted {
    static constexpr MsgType     kType = MsgType::ACCEPTED;
    static constexpr std::size_t kSize = kHeaderSize + 32;
    std::uint64_t cl_ord_id{0};
    OrderId       order_id{0};    // exchange-assigned
    Qty           qty{0};
    Timestamp     timestamp{0};
    template <class S, class F> static void fields(S& s, F&& f) {
        f(s.cl_ord_id); f(s.order_id); f(s.qty); f(s.timestamp);
    }
};

struct Rejected {
    static constexpr MsgType     kType = MsgType::REJECTED;
    static constexpr std::size_t kSize = kHeaderSize + 9;
    std::uint64_t cl_ord_id{0};
    RejectReason  reason{RejectReason::NONE};
    template <class S, class F> static void fields(S& s, F&& f) { f(s.cl_ord_id); f(s.reason); }
};

struct Executed {
    static constexpr MsgType     kType = MsgType::EXECUTED;
    static constexpr std::size_t kSize = kHeaderSize + 41;
    std::uint64_t cl_ord_id{0};
    std::uint64_t match_id{0};
    Price         price{0};
    Qty           qty{0};
    Qty           leaves_qty{0};
    Liquidity     liquidity{Liquidity::ADDED};
    template <class S, class F> static void fields(S& s, F&& f) {
        f(s.cl_ord_id); f(s.match_id); f(s.price); f(s.qty); f(s.leaves_qty); f(s.liquidity);
    }
};

struct Cancelled {
    static constexpr MsgType     kType = MsgType::CANCELLED;
    static constexpr std::size_t kSize = kHeaderSize + 17;
    std::uint64_t cl_ord_id{0};
    Qty           qty{0};   // quantity removed
    CancelReason  reason{CancelReason::USER};
    template <class S, class F> static void fields(S& s, F&& f) { f(s.cl_ord_id); f(s.qty); f(s.reason); }
};

struct Replaced {
    static constexpr MsgType     kType = MsgType::REPLACED;
    static constexpr std::size_t kSize = kHeaderSize + 32;
    std::uint64_t orig_cl_ord_id{0};
    std::uint64_t new_cl_ord_id{0};
    OrderId       order_id{0};
    Qty           qty{0};
    template <class S, class F> static void fields(S& s, F&& f) {
        f(s.orig_cl_ord_id); f(s.new_cl_ord_id); f(s.order_id); f(s.qty);
    }
};

struct CancelRejected {
    static constexpr MsgType     kType = MsgType::CANCEL_REJECTED;
    static constexpr std::size_t kSize = kHeaderSize + 9;
    std::uint64_t cl_ord_id{0};
    RejectReason  reason{RejectReason::UNKNOWN_ORDER};
    template <class S, class F> static void fields(S& s, F&& f) { f(s.cl_ord_id); f(s.reason); }
};

// ── Market data ───────────────────────────────────────────────────────────────

struct MdTrade {
    static constexpr MsgType     kType = MsgType::MD_TRADE;
    static constexpr std::size_t kSize = kHeaderSize + 8 + 16 + 25;
    Timestamp     timestamp{0};
    Symbol        symbol;
    Price         price{0};
    Qty           qty{0};
    Side          aggressor{Side::BUY};
    std::uint64_t match_id{0};
    template <class S, class F> static void fields(S& s, F&& f) {
        f(s.timestamp); f(s.symbol); f(s.price); f(s.qty); f(s.aggressor); f(s.match_id);
    }
};

struct MdTob {
    static constexpr MsgType     kType = MsgType::MD_TOB;
    static constexpr std::size_t kSize = kHeaderSize + 8 + 16 + 32;
    Timestamp timestamp{0};
    Symbol    symbol;
    Price     bid_price{0};
    Qty       bid_qty{0};
    Price     ask_price{0};
    Qty       ask_qty{0};
    template <class S, class F> static void fields(S& s, F&& f) {
        f(s.timestamp); f(s.symbol); f(s.bid_price); f(s.bid_qty); f(s.ask_price); f(s.ask_qty);
    }
};

struct MdStatus {
    static constexpr MsgType     kType = MsgType::MD_STATUS;
    static constexpr std::size_t kSize = kHeaderSize + 8 + 16 + 2;
    Timestamp     timestamp{0};
    Symbol        symbol;
    TradingStatus status{TradingStatus::TRADING};
    HaltReason    reason{HaltReason::NONE};
    template <class S, class F> static void fields(S& s, F&& f) {
        f(s.timestamp); f(s.symbol); f(s.status); f(s.reason);
    }
};

// ── Codec ─────────────────────────────────────────────────────────────────────

namespace detail {

constexpr bool valid(Side v) noexcept { return static_cast<unsigned>(v) <= 1; }
constexpr bool valid(TimeInForce v) noexcept { return v <= kLastTimeInForce; }
constexpr bool valid(StpMode v) noexcept { return static_cast<unsigned>(v) <= 3; }
constexpr bool valid(OrdType v) noexcept { return static_cast<unsigned>(v) <= 1; }
constexpr bool valid(RejectReason v) noexcept { return static_cast<std::size_t>(v) < kRejectReasonCount; }
constexpr bool valid(Liquidity v) noexcept { return v == Liquidity::ADDED || v == Liquidity::REMOVED; }
constexpr bool valid(TradingStatus v) noexcept { return v <= TradingStatus::HALTED; }
constexpr bool valid(HaltReason v) noexcept { return v <= HaltReason::CIRCUIT_BREAKER; }
constexpr bool valid(LogonRejectReason v) noexcept {
    return v == LogonRejectReason::BAD_CREDENTIALS || v == LogonRejectReason::NOT_LOGGED_IN ||
           v == LogonRejectReason::ALREADY_LOGGED_IN || v == LogonRejectReason::TIMEOUT;
}
constexpr bool valid(AdminAction v) noexcept { return v == AdminAction::HALT || v == AdminAction::RESUME; }
constexpr bool valid(CancelReason v) noexcept {
    return v == CancelReason::USER || v == CancelReason::NOT_RESTED ||
           v == CancelReason::SELF_TRADE || v == CancelReason::DISCONNECT ||
           v == CancelReason::EXPIRED;
}

// Zero-padded text fields: Symbol and FixedText<N>.
template <class T> struct IsText : std::false_type {};
template <> struct IsText<Symbol> : std::true_type {};
template <std::size_t N> struct IsText<FixedText<N>> : std::true_type {};

struct Writer {
    unsigned char* p;
    template <class T>
    void operator()(const T& v) noexcept {
        if constexpr (IsText<T>::value) {
            std::memset(p, 0, T::kMaxLength);
            const auto s = v.view();
            if (!s.empty()) std::memcpy(p, s.data(), s.size());
            p += T::kMaxLength;
        } else if constexpr (std::is_enum_v<T>) {
            *p++ = static_cast<unsigned char>(v);
        } else {
            lob::detail::storeLE(p, v);
            p += sizeof(T);
        }
    }
};

struct Reader {
    const unsigned char* p;
    bool                 ok{true};
    template <class T>
    void operator()(T& v) noexcept {
        if constexpr (IsText<T>::value) {
            // Canonical form only: the text, then zeros to the end.
            std::size_t n = 0;
            while (n < T::kMaxLength && p[n] != 0) ++n;
            for (std::size_t i = n; i < T::kMaxLength; ++i) ok = ok && p[i] == 0;
            ok = ok && T::tryParse(std::string_view(reinterpret_cast<const char*>(p), n), v);
            if constexpr (std::is_same_v<T, Symbol>) ok = ok && n > 0;   // e.g. a client that forgot to set it
            p += T::kMaxLength;
        } else if constexpr (std::is_enum_v<T>) {
            v  = static_cast<T>(*p++);
            ok = ok && valid(v);
        } else {
            v = lob::detail::loadLE<T>(p);
            p += sizeof(T);
        }
    }
};

}  // namespace detail

// Writes `m` (header included) to `out`, which must hold M::kSize bytes.
template <class M>
std::size_t encode(const M& m, unsigned char* out) noexcept {
    lob::detail::storeLE(out, static_cast<std::uint16_t>(M::kSize));
    out[2] = static_cast<unsigned char>(M::kType);
    out[3] = 0;
    detail::Writer w{out + kHeaderSize};
    M::fields(m, w);
    return static_cast<std::size_t>(w.p - out);
}

// Decodes a complete message whose header says it is an M.  False if the
// length or type do not match or any field is invalid.
template <class M>
[[nodiscard]] bool decode(const unsigned char* in, std::size_t size, M& out) noexcept {
    if (size != M::kSize || lob::detail::loadLE<std::uint16_t>(in) != M::kSize ||
        in[2] != static_cast<unsigned char>(M::kType))
        return false;
    detail::Reader r{in + kHeaderSize};
    M::fields(out, r);
    return r.ok && static_cast<std::size_t>(r.p - in) == M::kSize;
}

// Expected size of a message type, or 0 if the type is unknown.
constexpr std::size_t messageSize(MsgType t) noexcept {
    switch (t) {
        case MsgType::LOGON:           return Logon::kSize;
        case MsgType::NEW_ORDER:       return NewOrder::kSize;
        case MsgType::CANCEL:          return Cancel::kSize;
        case MsgType::REPLACE:         return Replace::kSize;
        case MsgType::ADMIN:           return Admin::kSize;
        case MsgType::LOGON_ACK:       return LogonAck::kSize;
        case MsgType::LOGON_REJECTED:  return LogonRejected::kSize;
        case MsgType::ADMIN_ACK:       return AdminAck::kSize;
        case MsgType::ACCEPTED:        return Accepted::kSize;
        case MsgType::REJECTED:        return Rejected::kSize;
        case MsgType::EXECUTED:        return Executed::kSize;
        case MsgType::CANCELLED:       return Cancelled::kSize;
        case MsgType::REPLACED:        return Replaced::kSize;
        case MsgType::CANCEL_REJECTED: return CancelRejected::kSize;
        case MsgType::MD_TRADE:        return MdTrade::kSize;
        case MsgType::MD_TOB:          return MdTob::kSize;
        case MsgType::MD_STATUS:       return MdStatus::kSize;
    }
    return 0;
}

enum class Frame : std::uint8_t { INCOMPLETE, OK, BAD };

// Inspects the front of a byte stream.  OK: a whole, well-formed-length
// message of `type` and `size` is available.  BAD: the stream is corrupt
// (unknown type or a length that does not match it) and must be dropped.
inline Frame peekFrame(const unsigned char* p, std::size_t avail, MsgType& type, std::size_t& size) noexcept {
    if (avail < kHeaderSize) return Frame::INCOMPLETE;
    size = lob::detail::loadLE<std::uint16_t>(p);
    type = static_cast<MsgType>(p[2]);
    if (messageSize(type) == 0 || messageSize(type) != size || p[3] != 0) return Frame::BAD;
    return avail >= size ? Frame::OK : Frame::INCOMPLETE;
}

// ── Stream decoding ───────────────────────────────────────────────────────────

using ClientMessage = std::variant<Logon, NewOrder, Cancel, Replace, Admin>;
using ServerMessage = std::variant<LogonAck, LogonRejected, Accepted, Rejected, Executed, Cancelled, Replaced,
                                   CancelRejected, AdminAck>;
using MdMessage     = std::variant<MdTrade, MdTob, MdStatus>;

namespace detail {

template <class M, class Variant>
bool decodeAs(const unsigned char* p, std::size_t size, Variant& out) {
    M m;
    if (!decode(p, size, m)) return false;
    out = m;
    return true;
}

// Decodes the message at the front of a stream if its type is one of
// Variant's alternatives.
template <class Variant, std::size_t... I>
Frame decodeOneOf(const unsigned char* p, std::size_t avail, Variant& out, std::size_t& size,
                  std::index_sequence<I...>) {
    MsgType     type = MsgType::LOGON;   // set by peekFrame
    const Frame f    = peekFrame(p, avail, type, size);
    if (f != Frame::OK) return f;
    // Exactly one alternative has this type, if any does.
    const bool ok = ((type == std::variant_alternative_t<I, Variant>::kType
                          ? decodeAs<std::variant_alternative_t<I, Variant>>(p, size, out)
                          : false) ||
                     ...);
    return ok ? Frame::OK : Frame::BAD;
}

}  // namespace detail

// Decode the message at the front of a byte stream.  OK: `out` holds it and
// `size` is its length.  INCOMPLETE: more bytes are needed.  BAD: the stream
// is corrupt (unknown type, a type for the other direction, a length that
// does not match the type, or an invalid field) and must be dropped.
inline Frame decodeClientMessage(const unsigned char* p, std::size_t avail, ClientMessage& out, std::size_t& size) {
    return detail::decodeOneOf(p, avail, out, size, std::make_index_sequence<std::variant_size_v<ClientMessage>>{});
}
inline Frame decodeServerMessage(const unsigned char* p, std::size_t avail, ServerMessage& out, std::size_t& size) {
    return detail::decodeOneOf(p, avail, out, size, std::make_index_sequence<std::variant_size_v<ServerMessage>>{});
}
inline Frame decodeMdMessage(const unsigned char* p, std::size_t avail, MdMessage& out, std::size_t& size) {
    return detail::decodeOneOf(p, avail, out, size, std::make_index_sequence<std::variant_size_v<MdMessage>>{});
}

// Decodes a whole market data datagram: the packet header, then exactly
// `count` messages filling the rest.  Appends the messages to `out` and
// returns true, or returns false (leaving `out` as it was) if malformed.
inline bool decodeMdPacket(const unsigned char* p, std::size_t size, std::uint64_t& seq, std::vector<MdMessage>& out) {
    if (size < kMdPacketHeader) return false;
    for (std::size_t i = 10; i < kMdPacketHeader; ++i)
        if (p[i] != 0) return false;
    const auto  count = lob::detail::loadLE<std::uint16_t>(p + 8);
    const auto  first = out.size();
    std::size_t off   = kMdPacketHeader;
    for (std::uint16_t i = 0; i < count; ++i) {
        MdMessage   m;
        std::size_t n = 0;
        if (decodeMdMessage(p + off, size - off, m, n) != Frame::OK) {
            out.resize(first);
            return false;
        }
        out.push_back(m);
        off += n;
    }
    if (off != size) {
        out.resize(first);
        return false;
    }
    seq = lob::detail::loadLE<std::uint64_t>(p);
    return true;
}

}  // namespace lob::net
