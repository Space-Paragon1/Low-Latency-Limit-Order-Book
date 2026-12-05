#pragma once

#include "lob/MatchingEngine.h"
#include "lob/OrderBook.h"

#include <cstdint>
#include <string>
#include <vector>

namespace lob {

// ─── Snapshots ────────────────────────────────────────────────────────────────
//
// A snapshot is the full state of every book after journal record
// `last_seq`.  Recovery loads the newest snapshot and replays only the
// journal suffix after it, so restart time is bounded by the snapshot
// interval rather than the length of the day.
//
// File layout (little-endian): "LOBSNAP1" | u32 version | u32 book count |
// u64 last_seq | books... | u32 crc32c(everything before it).  Each book is
// symbol[16] | i64 last trade price | u64 order count |
// i64 session reference | u8 status | u8 halt reason | 6 reserved | orders, each a fixed
// 72-byte record in priority order.  Files are written to a temporary name,
// fsynced and renamed into place, so a crash never leaves a half-written
// snapshot under the real name.
//
// Take a snapshot only after the journal has been synced through last_seq;
// recovery refuses a journal that ends before its snapshot.
struct Snapshot {
    std::uint64_t          last_seq{0};
    std::vector<BookState> books;   // sorted by symbol

    friend bool operator==(const Snapshot& a, const Snapshot& b) {
        return a.last_seq == b.last_seq && a.books == b.books;
    }
};

[[nodiscard]] Snapshot takeSnapshot(const MatchingEngine& engine, std::uint64_t last_seq);
void                   writeSnapshot(const Snapshot& snap, const std::string& path);
// Throws std::runtime_error on a missing, truncated or corrupt file.
[[nodiscard]] Snapshot readSnapshot(const std::string& path);
// Installs every book; `engine` must have no books.
void                   loadSnapshot(const Snapshot& snap, MatchingEngine& engine);

// ─── Recovery ─────────────────────────────────────────────────────────────────

struct RecoveryReport {
    bool          snapshot_loaded{false};
    std::uint64_t snapshot_seq{0};
    bool          journal_found{false};
    std::uint64_t replayed{0};       // journal records applied to the engine
    std::uint64_t skipped{0};        // records already reflected in the snapshot
    std::uint64_t next_seq{1};       // sequence number for the next append
    std::uint64_t valid_bytes{0};    // journal bytes to keep: pass to JournalWriter::resume
    std::uint64_t torn_bytes{0};     // damaged tail ignored (a crash mid-write)
    std::string   tail_error;        // why the journal scan stopped early, if it did
};

// Rebuilds `engine` (which must be empty) from an optional snapshot plus the
// journal.  Missing files are fine (fresh start); a journal that does not
// connect to the snapshot is an error (std::runtime_error).  Replayed events
// go through MatchingEngine::processEvent, so any handlers set on `engine`
// see the replayed trades and TOB updates.
RecoveryReport recover(MatchingEngine& engine, const std::string& journal_path,
                       const std::string& snapshot_path = {});

}  // namespace lob
