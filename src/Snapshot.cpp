#include "lob/Snapshot.h"

#include "lob/Crc32c.h"
#include "lob/Journal.h"
#include "lob/detail/Endian.h"

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <system_error>

#if defined(_WIN32)
#include <io.h>
#else
#include <unistd.h>
#endif

namespace lob {

using detail::loadLE;
using detail::storeLE;

namespace {

constexpr char          kMagic[8]   = {'L', 'O', 'B', 'S', 'N', 'A', 'P', '1'};
constexpr std::uint32_t kVersion    = 1;
constexpr std::size_t   kHeaderSize = 24;
constexpr std::size_t   kBookHeader = 48;
constexpr std::size_t   kOrderSize  = 72;

template <class T>
void put(std::vector<unsigned char>& b, T v) {
    unsigned char tmp[sizeof(T)];
    storeLE(tmp, v);
    b.insert(b.end(), tmp, tmp + sizeof(T));
}

[[noreturn]] void corrupt(const std::string& path, const std::string& why) {
    throw std::runtime_error("snapshot: " + path + ": " + why);
}

}  // namespace

Snapshot takeSnapshot(const MatchingEngine& engine, std::uint64_t last_seq) {
    return Snapshot{last_seq, engine.exportState()};
}

void writeSnapshot(const Snapshot& snap, const std::string& path) {
    std::vector<unsigned char> b;
    b.insert(b.end(), kMagic, kMagic + sizeof kMagic);
    put(b, kVersion);
    put(b, static_cast<std::uint32_t>(snap.books.size()));
    put(b, snap.last_seq);
    for (const BookState& book : snap.books) {
        unsigned char sym[Symbol::kMaxLength] = {};
        std::memcpy(sym, book.symbol.view().data(), book.symbol.length());
        b.insert(b.end(), sym, sym + sizeof sym);
        put(b, book.last_trade_price);
        put(b, static_cast<std::uint64_t>(book.orders.size()));
        put(b, book.session_reference);
        b.push_back(static_cast<unsigned char>(book.status));
        b.push_back(static_cast<unsigned char>(book.halt_reason));
        b.insert(b.end(), 6, static_cast<unsigned char>(0));   // reserved
        for (const OrderInfo& o : book.orders) {
            put(b, o.id);
            b.push_back(static_cast<unsigned char>(o.side));
            b.push_back(static_cast<unsigned char>(o.type));
            b.push_back(static_cast<unsigned char>(o.tif));
            b.push_back(static_cast<unsigned char>(o.stp));
            put(b, o.owner);
            put(b, o.price);
            put(b, o.limit_price);
            put(b, o.qty);
            put(b, o.hidden_qty);
            put(b, o.display_qty);
            put(b, o.timestamp);
            put(b, o.expire_time);
        }
    }
    put(b, crc32c(b.data(), b.size()));

    const std::string tmp = path + ".tmp";
    std::FILE*        f   = std::fopen(tmp.c_str(), "wb");
    if (f == nullptr) throw std::runtime_error("snapshot: cannot create " + tmp);
    bool ok = std::fwrite(b.data(), 1, b.size(), f) == b.size() && std::fflush(f) == 0;
#if defined(_WIN32)
    ok = ok && _commit(_fileno(f)) == 0;
#else
    ok = ok && ::fsync(fileno(f)) == 0;
#endif
    ok = std::fclose(f) == 0 && ok;
    if (!ok) {
        std::remove(tmp.c_str());
        throw std::runtime_error("snapshot: write failed: " + tmp);
    }
    std::error_code ec;
    std::filesystem::rename(tmp, path, ec);   // atomic replace on POSIX
    if (ec) throw std::runtime_error("snapshot: cannot rename into place: " + ec.message());
}

Snapshot readSnapshot(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) corrupt(path, "cannot open");
    const std::vector<unsigned char> b((std::istreambuf_iterator<char>(in)),
                                       std::istreambuf_iterator<char>());
    if (b.size() < kHeaderSize + 4) corrupt(path, "truncated");
    const std::size_t body = b.size() - 4;
    if (loadLE<std::uint32_t>(b.data() + body) != crc32c(b.data(), body)) corrupt(path, "checksum mismatch");
    if (std::memcmp(b.data(), kMagic, sizeof kMagic) != 0) corrupt(path, "not a snapshot");
    if (loadLE<std::uint32_t>(b.data() + 8) != kVersion) corrupt(path, "unsupported version");

    Snapshot          snap;
    const auto        books = loadLE<std::uint32_t>(b.data() + 12);
    snap.last_seq           = loadLE<std::uint64_t>(b.data() + 16);
    std::size_t       pos   = kHeaderSize;
    for (std::uint32_t i = 0; i < books; ++i) {
        if (body - pos < kBookHeader) corrupt(path, "truncated book header");
        BookState   st;
        std::size_t len = 0;
        while (len < Symbol::kMaxLength && b[pos + len] != 0) ++len;
        if (len == 0 || !Symbol::tryParse(
                            std::string_view(reinterpret_cast<const char*>(b.data() + pos), len), st.symbol))
            corrupt(path, "bad symbol");
        st.last_trade_price = loadLE<Price>(b.data() + pos + 16);
        const auto n        = loadLE<std::uint64_t>(b.data() + pos + 24);
        st.session_reference = loadLE<Price>(b.data() + pos + 32);
        if (b[pos + 40] > static_cast<unsigned char>(TradingStatus::HALTED) ||
            b[pos + 41] > static_cast<unsigned char>(HaltReason::CIRCUIT_BREAKER))
            corrupt(path, "bad trading status");
        st.status      = static_cast<TradingStatus>(b[pos + 40]);
        st.halt_reason = static_cast<HaltReason>(b[pos + 41]);
        pos += kBookHeader;
        if (n > (body - pos) / kOrderSize) corrupt(path, "truncated order list");
        st.orders.reserve(static_cast<std::size_t>(n));
        for (std::uint64_t k = 0; k < n; ++k, pos += kOrderSize) {
            const unsigned char* p = b.data() + pos;
            if (p[8] > 1 || p[9] > static_cast<unsigned char>(OrderType::STOP_LIMIT) ||
                p[10] > static_cast<unsigned char>(kLastTimeInForce) ||
                p[11] > static_cast<unsigned char>(StpMode::CANCEL_BOTH))
                corrupt(path, "bad enum in order record");
            OrderInfo o;
            o.id          = loadLE<OrderId>(p);
            o.side        = static_cast<Side>(p[8]);
            o.type        = static_cast<OrderType>(p[9]);
            o.tif         = static_cast<TimeInForce>(p[10]);
            o.stp         = static_cast<StpMode>(p[11]);
            o.owner       = loadLE<OwnerId>(p + 12);
            o.price       = loadLE<Price>(p + 16);
            o.limit_price = loadLE<Price>(p + 24);
            o.qty         = loadLE<Qty>(p + 32);
            o.hidden_qty  = loadLE<Qty>(p + 40);
            o.display_qty = loadLE<Qty>(p + 48);
            o.timestamp   = loadLE<Timestamp>(p + 56);
            o.expire_time = loadLE<Timestamp>(p + 64);
            st.orders.push_back(o);
        }
        snap.books.push_back(std::move(st));
    }
    if (pos != body) corrupt(path, "trailing bytes");
    return snap;
}

void loadSnapshot(const Snapshot& snap, MatchingEngine& engine) {
    if (engine.bookCount() != 0) throw std::logic_error("loadSnapshot: engine is not empty");
    for (const BookState& st : snap.books) engine.restoreBook(st);
}

RecoveryReport recover(MatchingEngine& engine, const std::string& journal_path,
                       const std::string& snapshot_path) {
    if (engine.bookCount() != 0) throw std::logic_error("recover: engine is not empty");
    RecoveryReport rep;

    if (!snapshot_path.empty() && std::filesystem::exists(snapshot_path)) {
        const Snapshot snap = readSnapshot(snapshot_path);
        loadSnapshot(snap, engine);
        rep.snapshot_loaded = true;
        rep.snapshot_seq    = snap.last_seq;
        rep.next_seq        = snap.last_seq + 1;
    }

    if (!std::filesystem::exists(journal_path)) return rep;
    rep.journal_found = true;

    JournalReader reader(journal_path);
    if (reader.firstSeq() > rep.next_seq)
        throw std::runtime_error("recover: journal starts at " + std::to_string(reader.firstSeq()) +
                                 " but the snapshot ends at " + std::to_string(rep.snapshot_seq) +
                                 " (records are missing)");
    std::uint64_t seq = 0;
    OrderEvent    ev;
    while (reader.next(seq, ev)) {
        if (seq <= rep.snapshot_seq && rep.snapshot_loaded) {
            ++rep.skipped;
            continue;
        }
        engine.processEvent(ev);
        ++rep.replayed;
    }
    if (rep.snapshot_loaded && reader.nextSeq() <= rep.snapshot_seq)
        throw std::runtime_error("recover: journal ends at " + std::to_string(reader.nextSeq() - 1) +
                                 ", before the snapshot (" + std::to_string(rep.snapshot_seq) + ")");
    rep.next_seq    = reader.nextSeq();
    rep.valid_bytes = reader.validBytes();
    rep.torn_bytes  = reader.fileBytes() - reader.validBytes();
    rep.tail_error  = reader.tailError();
    return rep;
}

}  // namespace lob
