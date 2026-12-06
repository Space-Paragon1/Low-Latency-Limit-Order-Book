#pragma once
// Protocol fuzzing: the properties every input must satisfy, and a generator
// of random, mostly malformed, byte streams.  Shared by the libFuzzer target
// (fuzz/protocol_fuzzer.cpp), the randomized unit test and the corpus replay
// test (tests/test_protocol_fuzz.cpp).
//
// For any input the decoders must not crash or read out of bounds (run under
// ASan + UBSan), and:
//   * a message that decodes has a valid length for its type, fits in the
//     input, holds only defined enum values, and re-encodes to exactly the
//     input bytes (decoding is strict and canonical, so nothing is silently
//     normalised);
//   * a stream is only INCOMPLETE while less than a maximum-size message is
//     buffered (a decoder never stalls on garbage);
//   * a market data packet that decodes re-encodes to the same datagram.

#include "lob/net/Protocol.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <random>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace lob::net::fuzz {

// Outcome counts, so tests can check that random inputs reach every path.
struct Coverage {
    std::uint64_t ok{0};
    std::uint64_t bad{0};
    std::uint64_t incomplete{0};
    std::uint64_t packets_ok{0};
    std::uint64_t packets_bad{0};
    std::uint64_t by_type[256]{};
};

namespace detail {

template <class Variant>
std::size_t encodeAny(const Variant& v, unsigned char* out) {
    return std::visit([&](const auto& m) { return encode(m, out); }, v);
}

// True if every enum field of the decoded message holds a defined value.
struct EnumsValid {
    bool ok{true};
    template <class T>
    void operator()(const T& v) noexcept {
        if constexpr (std::is_enum_v<T>) ok = ok && lob::net::detail::valid(v);
    }
};
template <class Variant>
bool enumsValid(const Variant& v) {
    return std::visit(
        [](const auto& m) {
            EnumsValid check;
            std::decay_t<decltype(m)>::fields(m, check);
            return check.ok;
        },
        v);
}

// Walks a stream with `decode` until it ends, stalls or goes bad.
template <class Variant, class Decode>
std::string checkStream(const unsigned char* data, std::size_t size, Decode decode, const char* what,
                        Coverage& cov) {
    std::size_t off = 0;
    while (off < size) {
        Variant     msg;
        std::size_t n = 0;
        const Frame f = decode(data + off, size - off, msg, n);
        if (f == Frame::BAD) {
            ++cov.bad;
            return {};
        }
        if (f == Frame::INCOMPLETE) {
            ++cov.incomplete;
            if (size - off >= kMaxMessageSize) return std::string(what) + ": INCOMPLETE with a whole message buffered";
            return {};
        }
        ++cov.ok;
        ++cov.by_type[data[off + 2]];
        if (n < kHeaderSize || n > kMaxMessageSize || n > size - off)
            return std::string(what) + ": decoded message has an impossible length";
        if (!enumsValid(msg)) return std::string(what) + ": decoded message holds an undefined enum value";
        unsigned char again[kMaxMessageSize];
        if (encodeAny(msg, again) != n || std::memcmp(again, data + off, n) != 0)
            return std::string(what) + ": message does not re-encode to the same bytes";
        off += n;
    }
    return {};
}

inline std::string checkPacket(const unsigned char* data, std::size_t size, Coverage& cov) {
    std::uint64_t          seq = 0;
    std::vector<MdMessage> msgs;
    if (!decodeMdPacket(data, size, seq, msgs)) {
        ++cov.packets_bad;
        return msgs.empty() ? std::string() : "market data: a rejected packet left messages behind";
    }
    ++cov.packets_ok;
    for (const MdMessage& m : msgs)
        if (!enumsValid(m)) return "market data: decoded message holds an undefined enum value";
    for (const MdMessage& m : msgs)
        ++cov.by_type[static_cast<unsigned char>(
            std::visit([](const auto& x) { return std::decay_t<decltype(x)>::kType; }, m))];
    std::vector<unsigned char> again(kMdPacketHeader, 0);
    lob::detail::storeLE(again.data(), seq);
    lob::detail::storeLE(again.data() + 8, static_cast<std::uint16_t>(msgs.size()));
    for (const MdMessage& m : msgs) {
        unsigned char buf[kMaxMessageSize];
        const std::size_t n = encodeAny(m, buf);
        again.insert(again.end(), buf, buf + n);
    }
    if (again.size() != size || std::memcmp(again.data(), data, size) != 0)
        return "market data: packet does not re-encode to the same bytes";
    return {};
}

}  // namespace detail

// Runs `data` through every decoder; returns "" or the property it broke.
inline std::string checkInput(const unsigned char* data, std::size_t size, Coverage& cov) {
    if (auto e = detail::checkStream<ClientMessage>(data, size, decodeClientMessage, "client stream", cov); !e.empty())
        return e;
    if (auto e = detail::checkStream<ServerMessage>(data, size, decodeServerMessage, "server stream", cov); !e.empty())
        return e;
    return detail::checkPacket(data, size, cov);
}
inline std::string checkInput(const unsigned char* data, std::size_t size) {
    Coverage cov;
    return checkInput(data, size, cov);
}

// ── Random inputs ─────────────────────────────────────────────────────────────

namespace detail {

// Fills a message's fields: random integers and text, valid enum values
// (the corruption step breaks some of them).
struct Filler {
    std::mt19937_64& rng;

    template <class T>
    void operator()(T& v) {
        if constexpr (std::is_same_v<T, Symbol>) {
            v = Symbol(text(1, Symbol::kMaxLength));
        } else if constexpr (lob::net::detail::IsText<T>::value) {
            (void)T::tryParse(text(0, T::kMaxLength), v);
        } else if constexpr (std::is_enum_v<T>) {
            // keep the default, which is valid
        } else {
            v = static_cast<T>(rng() >> (rng() % 64));   // spread across magnitudes
        }
    }

    std::string text(std::size_t lo, std::size_t hi) {
        std::string s(lo + rng() % (hi - lo + 1), 'A');
        for (char& c : s) c = static_cast<char>(0x21 + rng() % 94);
        return s;
    }
};

template <class Variant, std::size_t... I>
void appendRandomMessage(std::mt19937_64& rng, std::vector<unsigned char>& out, std::index_sequence<I...>) {
    const std::size_t pick = rng() % sizeof...(I);
    auto one = [&](auto tag) {
        using M = typename decltype(tag)::type;
        M m;
        Filler f{rng};
        M::fields(m, f);
        unsigned char buf[kMaxMessageSize];
        out.insert(out.end(), buf, buf + encode(m, buf));
    };
    std::size_t i = 0;
    ((i++ == pick ? one(std::common_type<std::variant_alternative_t<I, Variant>>{}) : void()), ...);
}

template <class Variant>
void appendRandomMessage(std::mt19937_64& rng, std::vector<unsigned char>& out) {
    appendRandomMessage<Variant>(rng, out, std::make_index_sequence<std::variant_size_v<Variant>>{});
}

inline void corrupt(std::mt19937_64& rng, std::vector<unsigned char>& b) {
    if (b.empty()) return;
    switch (rng() % 7) {
        case 0: b[rng() % b.size()] ^= static_cast<unsigned char>(1u << (rng() % 8)); break;   // flip a bit
        case 1: b[rng() % b.size()] = static_cast<unsigned char>(rng()); break;              // any byte
        case 2: b.resize(rng() % b.size()); break;                                           // truncate
        case 3: b.insert(b.begin() + static_cast<std::ptrdiff_t>(rng() % b.size()),
                         static_cast<unsigned char>(rng()));
                break;                                                                       // insert
        case 4: b[0] = static_cast<unsigned char>(rng()); break;                             // length
        case 5: if (b.size() > 2) b[2] = static_cast<unsigned char>(rng()); break;           // type
        default: if (b.size() > 3) b[3] = static_cast<unsigned char>(1 + rng() % 255); break; // reserved
    }
}

}  // namespace detail

// A random stream of 1-8 messages of one direction (client → gateway when
// `client`), each corrupted with probability `bad_pct` percent.
inline std::vector<unsigned char> randomStream(std::mt19937_64& rng, bool client, unsigned bad_pct) {
    std::vector<unsigned char> out;
    const std::size_t          n = 1 + rng() % 8;
    for (std::size_t i = 0; i < n; ++i) {
        std::vector<unsigned char> m;
        if (client) detail::appendRandomMessage<ClientMessage>(rng, m);
        else        detail::appendRandomMessage<ServerMessage>(rng, m);
        if (rng() % 100 < bad_pct) detail::corrupt(rng, m);
        out.insert(out.end(), m.begin(), m.end());
    }
    return out;
}

// A random market data datagram, corrupted with probability `bad_pct` percent.
inline std::vector<unsigned char> randomPacket(std::mt19937_64& rng, unsigned bad_pct) {
    std::vector<unsigned char> out(kMdPacketHeader, 0);
    const auto                 count = static_cast<std::uint16_t>(rng() % 6);
    lob::detail::storeLE(out.data(), static_cast<std::uint64_t>(rng()));
    lob::detail::storeLE(out.data() + 8, count);
    for (std::uint16_t i = 0; i < count; ++i) detail::appendRandomMessage<MdMessage>(rng, out);
    if (rng() % 100 < bad_pct) detail::corrupt(rng, out);
    return out;
}

}  // namespace lob::net::fuzz
