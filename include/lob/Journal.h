#pragma once

#include "lob/OrderEvent.h"
#include "lob/Types.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace lob {

// ─── Binary event codec ───────────────────────────────────────────────────────
//
// Fixed-size little-endian encoding of an OrderEvent, used by the journal.
// Every field is written explicitly (no struct memcpy), so files are portable
// across compilers and architectures.
inline constexpr std::size_t kEncodedEventSize = 104;

void encodeEvent(const OrderEvent& ev, unsigned char* out) noexcept;   // writes kEncodedEventSize bytes
// False if any enum field is out of range or the symbol is malformed.
[[nodiscard]] bool decodeEvent(const unsigned char* in, OrderEvent& ev) noexcept;

// ─── Write-ahead journal ──────────────────────────────────────────────────────
//
// File layout (all integers little-endian):
//
//   header  32 bytes   "LOBJRNL1" | u32 version | u32 header size |
//                      u64 first sequence number | u32 reserved | u32 crc32c(previous 28 bytes)
//   record  16 + N     u32 payload length N | u32 crc32c(seq || payload) |
//                      u64 sequence number | payload (an encoded OrderEvent)
//
// Sequence numbers are consecutive.  A process can die mid-write, so a reader
// accepts the longest prefix of complete, checksummed, in-sequence records
// and reports anything after it as a torn tail (which recovery truncates).
//
// Durability: append() buffers in user space; flush() hands the bytes to the
// OS (survives a process crash); sync() also fsyncs (survives power loss).
// JournalOptions picks how often append() does either on its own.
struct JournalOptions {
    std::size_t   buffer_bytes = 1 << 20;   // user-space buffer
    std::uint64_t flush_every  = 0;         // flush() after every N appends (0 = when buffer fills)
    std::uint64_t sync_every   = 0;         // sync() after every N appends (0 = only on request)
};

class JournalWriter {
public:
    // Creates (or truncates) `path`; the first record gets `first_seq`.
    static JournalWriter create(const std::string& path, std::uint64_t first_seq = 1,
                                JournalOptions options = {});
    // Reopens an existing journal for appending after recovery: truncates it
    // to `valid_bytes` (dropping a torn tail) and continues at `next_seq`.
    static JournalWriter resume(const std::string& path, std::uint64_t valid_bytes,
                                std::uint64_t next_seq, JournalOptions options = {});

    JournalWriter(JournalWriter&& other) noexcept;
    JournalWriter& operator=(JournalWriter&& other) noexcept;
    JournalWriter(const JournalWriter&)            = delete;
    JournalWriter& operator=(const JournalWriter&) = delete;
    ~JournalWriter();   // flushes; errors are swallowed (call close() to see them)

    // Appends one event and returns its sequence number.
    std::uint64_t append(const OrderEvent& ev);
    void          flush();   // throws std::runtime_error on I/O failure
    void          sync();
    void          close();

    [[nodiscard]] std::uint64_t nextSeq() const noexcept { return next_seq_; }
    [[nodiscard]] const std::string& path() const noexcept { return path_; }

private:
    JournalWriter(std::FILE* f, std::string path, std::uint64_t next_seq, JournalOptions opt);

    std::FILE*                 file_{nullptr};
    std::string                path_;
    std::uint64_t              next_seq_{1};
    std::uint64_t              since_flush_{0};
    std::uint64_t              since_sync_{0};
    JournalOptions             options_;
    std::vector<unsigned char> buffer_;
};

class JournalReader {
public:
    // Throws std::runtime_error if the file cannot be opened or its header is
    // invalid.
    explicit JournalReader(const std::string& path);
    ~JournalReader();
    JournalReader(const JournalReader&)            = delete;
    JournalReader& operator=(const JournalReader&) = delete;

    // Reads the next valid record.  Returns false at the clean end of the file
    // or at the first damaged record (see tailError()).
    bool next(std::uint64_t& seq, OrderEvent& ev);

    [[nodiscard]] std::uint64_t firstSeq()   const noexcept { return first_seq_; }
    [[nodiscard]] std::uint64_t nextSeq()    const noexcept { return expected_seq_; }
    [[nodiscard]] std::uint64_t records()    const noexcept { return expected_seq_ - first_seq_; }
    // Bytes up to and including the last valid record.
    [[nodiscard]] std::uint64_t validBytes() const noexcept { return valid_bytes_; }
    [[nodiscard]] std::uint64_t fileBytes()  const noexcept { return file_bytes_; }
    // Empty after a clean end; otherwise why reading stopped early.
    [[nodiscard]] const std::string& tailError() const noexcept { return tail_error_; }

private:
    std::FILE*    file_{nullptr};
    std::uint64_t first_seq_{1};
    std::uint64_t expected_seq_{1};
    std::uint64_t valid_bytes_{0};
    std::uint64_t file_bytes_{0};
    std::string   tail_error_;
    bool          done_{false};
};

}  // namespace lob
