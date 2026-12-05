#pragma once

#include "lob/Types.h"

#include <cstdint>

namespace lob {

// ─── Per-instrument trading rules (reference data) ───────────────────────────
//
// Static configuration loaded at start-up (see MessageParser::parseInstrumentsFile).
// Rules apply to orders as they enter; orders already resting are never
// re-validated.  Recovery assumes the same rules as the original run.
//
// Price band: with band_bps > 0, the band is reference ± reference * band_bps /
// 10000 (rounded down), where the reference is the last trade price, or
// reference_price before the first trade (no band if both are 0).  A buy
// limit priced above the band or a sell limit below it is rejected
// (PRICE_OUT_OF_BAND); passive prices outside it are fine.  Market orders and
// released stop-market orders are protected: they execute only up to the
// band edge and the rest is cancelled.  Stop-limit orders carry their own
// protection (the limit) and are not banded.
//
// Circuit breaker: with halt_bps > 0, a trade printing more than halt_bps
// away from the session reference price halts the book (after the event that
// caused it completes).  The session reference is reference_price, or the
// first trade if that is 0, and is reset to the last trade on RESUME.
struct InstrumentRules {
    static constexpr std::uint32_t kMaxBandBps = 100'000;   // 1000%

    Price         tick_size{1};        // prices (and stop/limit prices) must be multiples, in 0.01 ticks
    Qty           lot_size{1};         // quantities (and iceberg display sizes) must be multiples
    Qty           min_qty{0};          // smallest order quantity; 0 = no minimum beyond > 0
    Qty           max_qty{0};          // largest order quantity;  0 = no maximum
    std::uint32_t band_bps{0};         // price band half-width in basis points; 0 = off
    Price         reference_price{0};  // band reference before the first trade; 0 = none
    std::uint32_t halt_bps{0};         // circuit breaker distance in basis points; 0 = off

    friend bool operator==(const InstrumentRules& a, const InstrumentRules& b) noexcept {
        return a.tick_size == b.tick_size && a.lot_size == b.lot_size && a.min_qty == b.min_qty &&
               a.max_qty == b.max_qty && a.band_bps == b.band_bps &&
               a.reference_price == b.reference_price && a.halt_bps == b.halt_bps;
    }
    friend bool operator!=(const InstrumentRules& a, const InstrumentRules& b) noexcept { return !(a == b); }

    // Self-consistency: positive tick and lot, min <= max, both lot multiples.
    [[nodiscard]] bool valid() const noexcept {
        if (tick_size <= 0 || lot_size == 0) return false;
        if (min_qty % lot_size != 0 || max_qty % lot_size != 0) return false;
        if (band_bps > kMaxBandBps || halt_bps > kMaxBandBps || reference_price < 0) return false;
        return max_qty == 0 || min_qty <= max_qty;
    }

    // INVALID_QUANTITY (0 or outside min/max), INVALID_LOT_SIZE, or NONE.
    [[nodiscard]] RejectReason checkQty(Qty q) const noexcept {
        if (q == 0 || q < min_qty || (max_qty != 0 && q > max_qty)) return RejectReason::INVALID_QUANTITY;
        if (lot_size != 1 && q % lot_size != 0) return RejectReason::INVALID_LOT_SIZE;   // skip the divide
        return RejectReason::NONE;
    }
    // INVALID_PRICE (<= 0), INVALID_TICK_SIZE, or NONE.
    [[nodiscard]] RejectReason checkPrice(Price p) const noexcept {
        if (p <= 0) return RejectReason::INVALID_PRICE;
        if (tick_size != 1 && p % tick_size != 0) return RejectReason::INVALID_TICK_SIZE;
        return RejectReason::NONE;
    }

    // floor(ref * bps / 10000) for ref > 0, without overflow.
    [[nodiscard]] static constexpr Price bpsOf(Price ref, std::uint32_t bps) noexcept {
        const auto b = static_cast<Price>(bps);
        return ref / 10'000 * b + ref % 10'000 * b / 10'000;
    }
    [[nodiscard]] Price bandWidth(Price ref) const noexcept { return bpsOf(ref, band_bps); }
    [[nodiscard]] Price haltWidth(Price ref) const noexcept { return bpsOf(ref, halt_bps); }
};

}  // namespace lob
