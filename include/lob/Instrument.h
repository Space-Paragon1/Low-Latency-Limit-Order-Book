#pragma once

#include "lob/Types.h"

#include <cstdint>

namespace lob {

// ─── Per-instrument trading rules (reference data) ───────────────────────────
//
// Static configuration loaded at start-up (see MessageParser::parseInstrumentsFile).
// Rules apply to orders as they enter; orders already resting are never
// re-validated.  Recovery assumes the same rules as the original run.
struct InstrumentRules {
    Price tick_size{1};   // prices (and stop/limit prices) must be multiples, in 0.01 ticks
    Qty   lot_size{1};    // quantities (and iceberg display sizes) must be multiples
    Qty   min_qty{0};     // smallest order quantity; 0 = no minimum beyond > 0
    Qty   max_qty{0};     // largest order quantity;  0 = no maximum

    friend bool operator==(const InstrumentRules& a, const InstrumentRules& b) noexcept {
        return a.tick_size == b.tick_size && a.lot_size == b.lot_size && a.min_qty == b.min_qty &&
               a.max_qty == b.max_qty;
    }
    friend bool operator!=(const InstrumentRules& a, const InstrumentRules& b) noexcept { return !(a == b); }

    // Self-consistency: positive tick and lot, min <= max, both lot multiples.
    [[nodiscard]] bool valid() const noexcept {
        if (tick_size <= 0 || lot_size == 0) return false;
        if (min_qty % lot_size != 0 || max_qty % lot_size != 0) return false;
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
};

}  // namespace lob
