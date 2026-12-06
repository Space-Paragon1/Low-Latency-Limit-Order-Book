#include "lob/Journal.h"

#include "lob/Crc32c.h"
#include "lob/detail/Endian.h"

#include <array>
#include <cstring>
#include <filesystem>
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

constexpr char          kMagic[8]      = {'L', 'O', 'B', 'J', 'R', 'N', 'L', '1'};
constexpr std::uint32_t kVersion       = 1;
constexpr std::size_t   kHeaderSize    = 32;
constexpr std::size_t   kRecordHeader  = 16;
constexpr std::size_t   kRecordSize    = kRecordHeader + kEncodedEventSize;

std::uint32_t recordCrc(std::uint64_t seq, const unsigned char* payload, std::size_t n) noexcept {
    unsigned char s[8];
    storeLE(s, seq);
    return crc32c(payload, n, crc32c(s, sizeof s));
}

[[noreturn]] void ioError(const std::string& what, const std::string& path) {
    throw std::runtime_error("journal: " + what + ": " + path + ": " +
                             std::generic_category().message(errno));
}

bool syncFile(std::FILE* f) noexcept {
#if defined(_WIN32)
    return _commit(_fileno(f)) == 0;
#else
    return ::fsync(fileno(f)) == 0;
#endif
}

}  // namespace

// ─── Codec ────────────────────────────────────────────────────────────────────

void encodeEvent(const OrderEvent& ev, unsigned char* p) noexcept {
    storeLE(p + 0, ev.timestamp);
    std::memset(p + 8, 0, Symbol::kMaxLength);
    const std::string_view sym = ev.symbol.view();
    std::memcpy(p + 8, sym.data(), sym.size());
    p[24] = static_cast<unsigned char>(ev.type);
    p[25] = static_cast<unsigned char>(ev.side);
    p[26] = static_cast<unsigned char>(ev.tif);
    p[27] = static_cast<unsigned char>(ev.stp);
    storeLE(p + 28, ev.owner);
    storeLE(p + 32, ev.order_id);
    storeLE(p + 40, ev.price);
    storeLE(p + 48, ev.qty);
    storeLE(p + 56, ev.limit_price);
    storeLE(p + 64, ev.display_qty);
    storeLE(p + 72, ev.new_order_id);
    storeLE(p + 80, ev.new_price);
    storeLE(p + 88, ev.new_qty);
    storeLE(p + 96, ev.expire_time);
}

bool decodeEvent(const unsigned char* p, OrderEvent& ev) noexcept {
    if (p[24] > static_cast<unsigned char>(kLastOrderType)) return false;
    if (p[25] > static_cast<unsigned char>(Side::SELL)) return false;
    if (p[26] > static_cast<unsigned char>(kLastTimeInForce)) return false;
    if (p[27] > static_cast<unsigned char>(StpMode::CANCEL_BOTH)) return false;
    std::size_t len = 0;
    while (len < Symbol::kMaxLength && p[8 + len] != 0) ++len;
    for (std::size_t i = len; i < Symbol::kMaxLength; ++i)
        if (p[8 + i] != 0) return false;   // non-canonical padding
    Symbol sym;
    if (!Symbol::tryParse(std::string_view(reinterpret_cast<const char*>(p + 8), len), sym)) return false;

    ev.timestamp    = loadLE<Timestamp>(p + 0);
    ev.symbol       = sym;
    ev.type         = static_cast<OrderType>(p[24]);
    ev.side         = static_cast<Side>(p[25]);
    ev.tif          = static_cast<TimeInForce>(p[26]);
    ev.stp          = static_cast<StpMode>(p[27]);
    ev.owner        = loadLE<OwnerId>(p + 28);
    ev.order_id     = loadLE<OrderId>(p + 32);
    ev.price        = loadLE<Price>(p + 40);
    ev.qty          = loadLE<Qty>(p + 48);
    ev.limit_price  = loadLE<Price>(p + 56);
    ev.display_qty  = loadLE<Qty>(p + 64);
    ev.new_order_id = loadLE<OrderId>(p + 72);
    ev.new_price    = loadLE<Price>(p + 80);
    ev.new_qty      = loadLE<Qty>(p + 88);
    ev.expire_time  = loadLE<Timestamp>(p + 96);
    return true;
}

// ─── Writer ───────────────────────────────────────────────────────────────────

JournalWriter::JournalWriter(std::FILE* f, std::string path, std::uint64_t next_seq, JournalOptions opt)
    : file_(f), path_(std::move(path)), next_seq_(next_seq), options_(opt) {
    if (options_.buffer_bytes < kRecordSize) options_.buffer_bytes = kRecordSize;
    buffer_.reserve(options_.buffer_bytes);
}

JournalWriter JournalWriter::create(const std::string& path, std::uint64_t first_seq,
                                    JournalOptions options) {
    std::FILE* f = std::fopen(path.c_str(), "wb");
    if (f == nullptr) ioError("cannot create", path);
    unsigned char h[kHeaderSize] = {};
    std::memcpy(h, kMagic, sizeof kMagic);
    storeLE(h + 8, kVersion);
    storeLE(h + 12, static_cast<std::uint32_t>(kHeaderSize));
    storeLE(h + 16, first_seq);
    storeLE(h + 28, crc32c(h, 28));
    if (std::fwrite(h, 1, sizeof h, f) != sizeof h || std::fflush(f) != 0) {
        std::fclose(f);
        ioError("cannot write header", path);
    }
    return JournalWriter(f, path, first_seq, options);
}

JournalWriter JournalWriter::resume(const std::string& path, std::uint64_t valid_bytes,
                                    std::uint64_t next_seq, JournalOptions options) {
    std::error_code ec;
    std::filesystem::resize_file(path, valid_bytes, ec);
    if (ec) throw std::runtime_error("journal: cannot truncate " + path + ": " + ec.message());
    std::FILE* f = std::fopen(path.c_str(), "ab");
    if (f == nullptr) ioError("cannot open for append", path);
    return JournalWriter(f, path, next_seq, options);
}

JournalWriter::JournalWriter(JournalWriter&& o) noexcept
    : file_(o.file_),
      path_(std::move(o.path_)),
      next_seq_(o.next_seq_),
      since_flush_(o.since_flush_),
      since_sync_(o.since_sync_),
      options_(o.options_),
      buffer_(std::move(o.buffer_)) {
    o.file_ = nullptr;
}

JournalWriter& JournalWriter::operator=(JournalWriter&& o) noexcept {
    if (this != &o) {
        try {
            close();
        } catch (...) {
            // A noexcept move must not throw; close() explicitly to observe errors.
        }
        file_        = o.file_;
        path_        = std::move(o.path_);
        next_seq_    = o.next_seq_;
        since_flush_ = o.since_flush_;
        since_sync_  = o.since_sync_;
        options_     = o.options_;
        buffer_      = std::move(o.buffer_);
        o.file_      = nullptr;
    }
    return *this;
}

JournalWriter::~JournalWriter() {
    try {
        close();
    } catch (...) {
        // Destructors must not throw; close() explicitly to observe errors.
    }
}

std::uint64_t JournalWriter::append(const OrderEvent& ev) {
    if (file_ == nullptr) throw std::logic_error("journal: append after close");
    if (buffer_.size() + kRecordSize > options_.buffer_bytes) flush();
    const std::size_t at = buffer_.size();
    buffer_.resize(at + kRecordSize);
    unsigned char*    r   = buffer_.data() + at;
    const std::uint64_t seq = next_seq_++;
    encodeEvent(ev, r + kRecordHeader);
    storeLE(r + 0, static_cast<std::uint32_t>(kEncodedEventSize));
    storeLE(r + 4, recordCrc(seq, r + kRecordHeader, kEncodedEventSize));
    storeLE(r + 8, seq);

    if (options_.sync_every != 0 && ++since_sync_ >= options_.sync_every) {
        sync();
    } else if (options_.flush_every != 0 && ++since_flush_ >= options_.flush_every) {
        flush();
    }
    return seq;
}

void JournalWriter::flush() {
    since_flush_ = 0;
    if (file_ == nullptr || buffer_.empty()) return;
    const std::size_t want = buffer_.size();
    const std::size_t n    = std::fwrite(buffer_.data(), 1, want, file_);
    buffer_.clear();
    if (n != want) ioError("write failed", path_);
    if (std::fflush(file_) != 0) ioError("flush failed", path_);
}

void JournalWriter::sync() {
    flush();
    since_sync_ = 0;
    if (file_ != nullptr && !syncFile(file_)) ioError("fsync failed", path_);
}

void JournalWriter::close() {
    if (file_ == nullptr) return;
    std::FILE* f = file_;
    try {
        flush();
    } catch (...) {
        file_ = nullptr;
        std::fclose(f);
        throw;
    }
    file_ = nullptr;
    if (std::fclose(f) != 0) ioError("close failed", path_);
}

// ─── Reader ───────────────────────────────────────────────────────────────────

JournalReader::JournalReader(const std::string& path) {
    file_ = std::fopen(path.c_str(), "rb");
    if (file_ == nullptr) ioError("cannot open", path);
    std::error_code ec;
    file_bytes_ = std::filesystem::file_size(path, ec);
    if (ec) file_bytes_ = 0;

    unsigned char h[kHeaderSize];
    if (std::fread(h, 1, sizeof h, file_) != sizeof h) {
        std::fclose(file_);
        file_ = nullptr;
        throw std::runtime_error("journal: truncated header: " + path);
    }
    if (std::memcmp(h, kMagic, sizeof kMagic) != 0 || loadLE<std::uint32_t>(h + 28) != crc32c(h, 28) ||
        loadLE<std::uint32_t>(h + 8) != kVersion || loadLE<std::uint32_t>(h + 12) != kHeaderSize) {
        std::fclose(file_);
        file_ = nullptr;
        throw std::runtime_error("journal: bad header (not a journal, or unsupported version): " + path);
    }
    first_seq_    = loadLE<std::uint64_t>(h + 16);
    expected_seq_ = first_seq_;
    valid_bytes_  = kHeaderSize;
}

JournalReader::~JournalReader() {
    if (file_ != nullptr) std::fclose(file_);
}

bool JournalReader::next(std::uint64_t& seq, OrderEvent& ev) {
    if (done_) return false;
    auto stop = [&](const char* why) {
        done_ = true;
        if (why != nullptr)
            tail_error_ = std::string(why) + " at byte " + std::to_string(valid_bytes_);
        return false;
    };

    unsigned char r[kRecordSize];
    const std::size_t got = std::fread(r, 1, kRecordHeader, file_);
    if (got == 0 && std::feof(file_)) return stop(nullptr);   // clean end
    if (got != kRecordHeader) return stop("truncated record header");

    const auto len = loadLE<std::uint32_t>(r + 0);
    if (len != kEncodedEventSize) return stop("bad record length");
    if (std::fread(r + kRecordHeader, 1, len, file_) != len) return stop("truncated record payload");

    const auto crc = loadLE<std::uint32_t>(r + 4);
    const auto s   = loadLE<std::uint64_t>(r + 8);
    if (crc != recordCrc(s, r + kRecordHeader, len)) return stop("checksum mismatch");
    if (s != expected_seq_) return stop("sequence gap");
    if (!decodeEvent(r + kRecordHeader, ev)) return stop("undecodable event");

    seq = s;
    ++expected_seq_;
    valid_bytes_ += kRecordSize;
    return true;
}

}  // namespace lob
