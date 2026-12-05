// CRC32C, event codec, journal, snapshots and crash recovery.

#include "flow.h"
#include "helpers.h"
#include "lob/Crc32c.h"
#include "lob/Journal.h"
#include "lob/MatchingEngine.h"
#include "lob/MessageParser.h"
#include "lob/Snapshot.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <vector>

using namespace lob;
namespace fs = std::filesystem;

namespace {

// Unique-enough per process for temp names (pid is not portable).
std::uint64_t tempSeed() {
    static const auto seed = static_cast<std::uint64_t>(
        std::chrono::steady_clock::now().time_since_epoch().count());
    return seed;
}

// A scratch directory removed at scope exit.
struct TempDir {
    fs::path path;
    TempDir() {
        static int counter = 0;
        path = fs::temp_directory_path() /
               ("lob_journal_test_" + std::to_string(tempSeed()) + "_" + std::to_string(counter++));
        fs::remove_all(path);
        fs::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
    [[nodiscard]] std::string file(const char* name) const { return (path / name).string(); }
};

// Everything observable about an engine run, flattened to text.
struct Recorder {
    std::vector<std::string> lines;
    void attach(MatchingEngine& e) {
        e.setTradeHandler([this](const Trade& t) { lines.push_back("T " + MessageParser::tradeToCsv(t)); });
        e.setTOBHandler([this](const TOBUpdate& u) { lines.push_back("Q " + MessageParser::tobToCsv(u)); });
    }
};

void corruptByte(const std::string& path, std::uint64_t offset) {
    std::fstream f(path, std::ios::in | std::ios::out | std::ios::binary);
    f.seekg(static_cast<std::streamoff>(offset));
    char c = 0;
    f.read(&c, 1);
    c = static_cast<char>(c ^ 0x5A);
    f.seekp(static_cast<std::streamoff>(offset));
    f.write(&c, 1);
}

}  // namespace

// ─── CRC32C ───────────────────────────────────────────────────────────────────

TEST(crc32c_known_vectors) {
    const std::string digits = "123456789";
    ASSERT_EQ(crc32c(digits.data(), digits.size()), 0xE3069283u);
    ASSERT_EQ(crc32cSoftware(digits.data(), digits.size()), 0xE3069283u);
    ASSERT_EQ(crc32c("", 0), 0u);
    const std::vector<unsigned char> zeros(32, 0);
    ASSERT_EQ(crc32c(zeros.data(), zeros.size()), 0x8A9136AAu);   // RFC 3720 B.4
    const std::vector<unsigned char> ones(32, 0xFF);
    ASSERT_EQ(crc32c(ones.data(), ones.size()), 0x62A8AB43u);
}

TEST(crc32c_hardware_matches_software_and_chains) {
    std::mt19937_64            rng(1);
    std::vector<unsigned char> buf(4096);
    for (auto& b : buf) b = static_cast<unsigned char>(rng());
    for (std::size_t off = 0; off < 9; ++off)
        for (std::size_t len : {0u, 1u, 7u, 8u, 9u, 63u, 64u, 1000u, 4000u}) {
            ASSERT_EQ(crc32c(buf.data() + off, len), crc32cSoftware(buf.data() + off, len));
            const std::size_t cut = len / 3;
            ASSERT_EQ(crc32c(buf.data() + off + cut, len - cut, crc32c(buf.data() + off, cut)),
                      crc32c(buf.data() + off, len));
        }
}

// ─── Codec ────────────────────────────────────────────────────────────────────

TEST(event_codec_round_trips_every_field) {
    auto events = th::randomFlow(2000, 3);
    OrderEvent extreme = OrderEvent::stopLimit(~Timestamp{0}, Symbol("ABCDEFGHIJKLMNOP"),
                                               ~OrderId{0}, Side::SELL, INT64_MAX, INT64_MIN, ~Qty{0})
                             .withOwner(~OwnerId{0}, StpMode::CANCEL_BOTH)
                             .withDisplay(12345);
    extreme.tif          = TimeInForce::POST_ONLY;
    extreme.new_order_id = 77;
    extreme.new_price    = -5;
    extreme.new_qty      = 88;
    extreme.expire_time  = ~Timestamp{0} - 1;
    events.push_back(extreme);
    events.push_back(OrderEvent::expire(99, Symbol("AAA")));
    events.push_back(OrderEvent::halt(100, Symbol("AAA")));
    events.push_back(OrderEvent::resume(101, Symbol("AAA")));
    unsigned char buf[kEncodedEventSize];
    for (const OrderEvent& ev : events) {
        encodeEvent(ev, buf);
        OrderEvent back;
        ASSERT_TRUE(decodeEvent(buf, back));
        unsigned char again[kEncodedEventSize];
        encodeEvent(back, again);
        ASSERT_TRUE(std::equal(buf, buf + kEncodedEventSize, again));
        ASSERT_EQ(back.symbol, ev.symbol);
        ASSERT_EQ(back.owner, ev.owner);
        ASSERT_EQ(back.display_qty, ev.display_qty);
        ASSERT_EQ(back.expire_time, ev.expire_time);
        ASSERT_EQ(back.type, ev.type);
    }
}

TEST(event_codec_rejects_out_of_range_enums) {
    unsigned char buf[kEncodedEventSize];
    encodeEvent(th::buy(1, 100, 1), buf);
    OrderEvent ev;
    for (std::size_t field : {24u, 25u, 26u, 27u}) {
        unsigned char bad[kEncodedEventSize];
        std::copy(buf, buf + kEncodedEventSize, bad);
        bad[field] = 0xEE;
        ASSERT_FALSE(decodeEvent(bad, ev));
    }
    unsigned char padded[kEncodedEventSize];
    std::copy(buf, buf + kEncodedEventSize, padded);
    padded[8 + 10] = 'X';   // junk after the symbol's terminator
    ASSERT_FALSE(decodeEvent(padded, ev));
}

// ─── Journal ──────────────────────────────────────────────────────────────────

TEST(journal_round_trip_with_sequence_numbers) {
    TempDir    dir;
    const auto path   = dir.file("j.log");
    const auto events = th::randomFlow(5000, 11);
    {
        auto w = JournalWriter::create(path, 100, JournalOptions{4096, 0, 0});   // small buffer: many flushes
        for (std::size_t i = 0; i < events.size(); ++i) ASSERT_EQ(w.append(events[i]), 100 + i);
        w.close();
    }
    JournalReader r(path);
    ASSERT_EQ(r.firstSeq(), 100u);
    std::uint64_t seq = 0;
    OrderEvent    ev;
    std::size_t   i = 0;
    while (r.next(seq, ev)) {
        ASSERT_EQ(seq, 100 + i);
        ASSERT_EQ(ev.order_id, events[i].order_id);
        ASSERT_EQ(ev.type, events[i].type);
        ++i;
    }
    ASSERT_EQ(i, events.size());
    ASSERT_TRUE(r.tailError().empty());
    ASSERT_EQ(r.validBytes(), r.fileBytes());
}

TEST(journal_every_torn_tail_length_is_recovered) {
    // Cut the file at every byte offset inside the last two records: the
    // reader must return exactly the complete records and report the rest.
    TempDir    dir;
    const auto path   = dir.file("j.log");
    const auto events = th::randomFlow(10, 5);
    {
        auto w = JournalWriter::create(path);
        for (const auto& e : events) w.append(e);
    }
    const auto full   = fs::file_size(path);
    const auto record = (full - 32) / events.size();
    for (std::uint64_t cut = full - 2 * record; cut < full; ++cut) {
        const auto copy = dir.file("cut.log");
        fs::copy_file(path, copy, fs::copy_options::overwrite_existing);
        fs::resize_file(copy, cut);
        JournalReader r(copy);
        std::uint64_t seq = 0;
        OrderEvent    ev;
        std::uint64_t n = 0;
        while (r.next(seq, ev)) ++n;
        ASSERT_EQ(n, (cut - 32) / record);
        ASSERT_EQ(r.validBytes(), 32 + n * record);
        ASSERT_EQ(r.tailError().empty(), cut == r.validBytes());
    }
}

TEST(journal_stops_at_corruption) {
    TempDir    dir;
    const auto path   = dir.file("j.log");
    const auto events = th::randomFlow(20, 9);
    {
        auto w = JournalWriter::create(path);
        for (const auto& e : events) w.append(e);
    }
    const std::uint64_t record = (fs::file_size(path) - 32) / events.size();
    corruptByte(path, 32 + 7 * record + 40);   // inside record #8's payload
    JournalReader r(path);
    std::uint64_t seq = 0;
    OrderEvent    ev;
    int           n = 0;
    while (r.next(seq, ev)) ++n;
    ASSERT_EQ(n, 7);
    ASSERT_TRUE(r.tailError().find("checksum mismatch") != std::string::npos);
}

TEST(journal_rejects_foreign_files) {
    TempDir dir;
    const auto path = dir.file("not_a_journal.log");
    { std::ofstream(path) << "hello, this is not a journal at all........"; }
    bool threw = false;
    try {
        JournalReader r(path);
    } catch (const std::runtime_error&) {
        threw = true;
    }
    ASSERT_TRUE(threw);
}

TEST(journal_resume_truncates_torn_tail_and_continues) {
    TempDir    dir;
    const auto path   = dir.file("j.log");
    const auto events = th::randomFlow(30, 2);
    {
        auto w = JournalWriter::create(path);
        for (std::size_t i = 0; i < 20; ++i) w.append(events[i]);
    }
    fs::resize_file(path, fs::file_size(path) - 50);   // crash mid-record #20

    MatchingEngine scratch;
    const auto     rep = recover(scratch, path);
    ASSERT_EQ(rep.replayed, 19u);
    ASSERT_EQ(rep.next_seq, 20u);
    ASSERT_GT(rep.torn_bytes, 0u);
    {
        auto w = JournalWriter::resume(path, rep.valid_bytes, rep.next_seq);
        for (std::size_t i = 19; i < 30; ++i) ASSERT_EQ(w.append(events[i]), i + 1);
    }
    JournalReader r(path);
    std::uint64_t seq = 0, n = 0;
    OrderEvent    ev;
    while (r.next(seq, ev)) ASSERT_EQ(ev.order_id, events[n++].order_id);
    ASSERT_EQ(n, 30u);
    ASSERT_TRUE(r.tailError().empty());
}

// ─── Snapshots and recovery ───────────────────────────────────────────────────

TEST(book_state_round_trip_preserves_priority_icebergs_and_stops) {
    OrderBook book(th::kSym);
    book.addLimit(th::sell(1, 10100, 100).withDisplay(10).withOwner(3, StpMode::CANCEL_RESTING));
    book.addLimit(th::sell(2, 10100, 5));
    book.addLimit(th::buy(3, 9900, 7, TimeInForce::POST_ONLY));
    book.addLimit(th::buy(4, 9900, 8));
    book.addLimit(th::sell(9, 10000, 1));
    book.addLimit(th::buy(10, 10000, 1));   // last trade 10000
    book.addStop(th::stopLmt(5, Side::BUY, 10200, 10250, 4));
    book.addStop(th::stopMkt(6, Side::SELL, 9800, 3));
    book.addLimit(th::buy(7, 9700, 2).withExpiry(500));
    const BookState st   = book.exportState();
    OrderBook       copy = OrderBook::fromState(st);
    ASSERT_VALID(copy);
    ASSERT_TRUE(copy.exportState() == st);
    ASSERT_EQ(copy.lastTradePrice(), 10000);
    ASSERT_EQ(copy.pendingStopCount(), 2u);
    ASSERT_EQ(copy.hiddenQty(Side::SELL), 90u);
    ASSERT_EQ(copy.gtdCount(), 1u);
    ASSERT_EQ(copy.nextExpiry(), 500u);
    // Identical behaviour afterwards, including queue position.
    const auto a = book.addLimit(th::buy(20, 10100, 30));
    const auto b = copy.addLimit(th::buy(20, 10100, 30));
    ASSERT_EQ(a.trades.size(), b.trades.size());
    for (std::size_t i = 0; i < a.trades.size(); ++i) ASSERT_TRUE(a.trades[i] == b.trades[i]);
    ASSERT_TRUE(book.exportState() == copy.exportState());
}

TEST(book_state_import_rejects_inconsistent_state) {
    auto bad = [](auto mutate) {
        OrderBook book(th::kSym);
        book.addLimit(th::buy(1, 9900, 10));
        book.addLimit(th::sell(2, 10100, 50).withDisplay(5));
        BookState st = book.exportState();
        mutate(st);
        try {
            (void)OrderBook::fromState(st);
        } catch (const std::invalid_argument&) {
            return true;
        }
        return false;
    };
    ASSERT_TRUE(bad([](BookState& s) { s.orders[1].id = s.orders[0].id; }));         // duplicate id
    ASSERT_TRUE(bad([](BookState& s) { s.orders[0].qty = 0; }));                     // zero qty
    ASSERT_TRUE(bad([](BookState& s) { s.orders[0].price = 10200; }));               // crossed
    ASSERT_TRUE(bad([](BookState& s) { s.orders[1].display_qty = 1; }));             // slice > peak
    ASSERT_TRUE(bad([](BookState& s) { s.orders[0].type = OrderType::MARKET; }));    // cannot rest
    ASSERT_TRUE(bad([](BookState& s) { s.orders[0].display_qty = 3; }));             // peak w/o reserve
    ASSERT_TRUE(bad([](BookState& s) { s.orders[0].tif = TimeInForce::GTD; }));      // GTD w/o expiry
    ASSERT_TRUE(bad([](BookState& s) { s.orders[0].expire_time = 9; }));             // expiry w/o GTD
    ASSERT_TRUE(bad([](BookState& s) { s.status = TradingStatus::HALTED; }));         // halt w/o reason
    ASSERT_TRUE(bad([](BookState& s) { s.halt_reason = HaltReason::ADMIN; }));        // reason w/o halt
    ASSERT_TRUE(bad([](BookState& s) { s.session_reference = -1; }));                // negative reference
    ASSERT_FALSE(bad([](BookState&) {}));
}

TEST(snapshot_file_round_trip_and_corruption_detection) {
    TempDir        dir;
    MatchingEngine engine(1024);
    for (const auto& ev : th::randomFlow(3000, 21)) engine.processEvent(ev);
    engine.processEvent(OrderEvent::halt(3001, Symbol("BBB")));
    const Snapshot snap = takeSnapshot(engine, 3001);
    ASSERT_GT(snap.books.size(), 1u);
    const bool any_halted = std::any_of(snap.books.begin(), snap.books.end(), [](const BookState& b) {
        return b.status == TradingStatus::HALTED && b.halt_reason == HaltReason::ADMIN;
    });
    ASSERT_TRUE(any_halted);
    const auto path = dir.file("snap.bin");
    writeSnapshot(snap, path);
    ASSERT_FALSE(fs::exists(path + ".tmp"));
    ASSERT_TRUE(readSnapshot(path) == snap);

    corruptByte(path, fs::file_size(path) / 2);
    bool threw = false;
    try {
        (void)readSnapshot(path);
    } catch (const std::runtime_error& e) {
        threw = std::string(e.what()).find("checksum") != std::string::npos;
    }
    ASSERT_TRUE(threw);
}

TEST(crash_recovery_reproduces_state_and_future_output_exactly) {
    // Engine A journals every event (write-ahead) and snapshots part-way.
    // The process "dies" in the middle of writing a record.  Engine B is
    // rebuilt from snapshot + journal suffix, must match A's state as of the
    // last complete record, and must then produce byte-identical output to A
    // for the rest of the session.
    TempDir    dir;
    const auto journal  = dir.file("engine.journal");
    const auto snapshot = dir.file("engine.snap");
    const auto flow     = th::randomFlow(30'000, 1234);
    constexpr std::size_t kSnapshotAt = 9'000, kCrashAt = 20'000;

    MatchingEngine a(4096);
    {
        auto w = JournalWriter::create(journal, 1, JournalOptions{1 << 16, 0, 0});
        for (std::size_t i = 0; i < kCrashAt; ++i) {
            w.append(flow[i]);
            a.processEvent(flow[i]);
            if (i + 1 == kSnapshotAt) {
                w.sync();
                writeSnapshot(takeSnapshot(a, i + 1), snapshot);
            }
        }
        w.append(flow[kCrashAt]);   // the record being written when we crash
        w.close();
    }
    fs::resize_file(journal, fs::file_size(journal) - 37);   // torn write

    MatchingEngine b(4096);
    const auto     rep = recover(b, journal, snapshot);
    ASSERT_TRUE(rep.snapshot_loaded);
    ASSERT_EQ(rep.snapshot_seq, kSnapshotAt);
    ASSERT_EQ(rep.skipped, kSnapshotAt);
    ASSERT_EQ(rep.replayed, kCrashAt - kSnapshotAt);
    ASSERT_EQ(rep.next_seq, kCrashAt + 1);
    ASSERT_GT(rep.torn_bytes, 0u);

    const auto sa = a.exportState();
    const auto sb = b.exportState();
    ASSERT_EQ(sa.size(), sb.size());
    for (std::size_t i = 0; i < sa.size(); ++i)
        if (sa[i] != sb[i]) FAIL("book " << sa[i].symbol << " differs after recovery");

    // Resume journaling on B and continue both engines with the same events.
    Recorder ra, rb;
    ra.attach(a);
    rb.attach(b);
    {
        auto w = JournalWriter::resume(journal, rep.valid_bytes, rep.next_seq);
        for (std::size_t i = kCrashAt; i < flow.size(); ++i) {
            w.append(flow[i]);
            const auto x = a.processEvent(flow[i]);
            const auto y = b.processEvent(flow[i]);
            if (x.status != y.status || x.filled_qty != y.filled_qty || x.leaves_qty != y.leaves_qty)
                FAIL("result differs at event " << i);
        }
    }
    ASSERT_GT(ra.lines.size(), 1000u);
    ASSERT_EQ(ra.lines.size(), rb.lines.size());
    for (std::size_t i = 0; i < ra.lines.size(); ++i)
        if (ra.lines[i] != rb.lines[i]) FAIL("output line " << i << " differs");

    // And the resumed journal alone (no snapshot) replays to the final state.
    MatchingEngine c(4096);
    const auto     full = recover(c, journal);
    ASSERT_EQ(full.replayed, flow.size());
    ASSERT_TRUE(full.tail_error.empty());
    ASSERT_TRUE(c.exportState() == a.exportState());
}

TEST(recovery_detects_a_journal_that_does_not_reach_the_snapshot) {
    TempDir    dir;
    const auto journal  = dir.file("j.log");
    const auto snapshot = dir.file("s.bin");
    const auto flow     = th::randomFlow(100, 4);
    MatchingEngine a;
    {
        auto w = JournalWriter::create(journal);
        for (std::size_t i = 0; i < 50; ++i) { w.append(flow[i]); a.processEvent(flow[i]); }
    }
    writeSnapshot(takeSnapshot(a, 80), snapshot);   // claims more than the journal holds
    MatchingEngine b;
    bool threw = false;
    try {
        (void)recover(b, journal, snapshot);
    } catch (const std::runtime_error&) {
        threw = true;
    }
    ASSERT_TRUE(threw);
}

TEST(recovery_from_nothing_is_a_fresh_start) {
    TempDir        dir;
    MatchingEngine e;
    const auto     rep = recover(e, dir.file("missing.journal"), dir.file("missing.snap"));
    ASSERT_FALSE(rep.snapshot_loaded);
    ASSERT_FALSE(rep.journal_found);
    ASSERT_EQ(rep.next_seq, 1u);
    ASSERT_EQ(e.bookCount(), 0u);
}
