#pragma once

#include "lob/OrderBook.h"
#include "lob/OrderEvent.h"
#include "lob/Types.h"

#include <cstddef>
#include <functional>
#include <memory>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace lob {

// ─── Multi-symbol matching engine ─────────────────────────────────────────────
// Routes each event to its symbol's OrderBook (created on first order) and
// fires the registered callbacks synchronously, in order, before returning:
// every trade first, then at most one TOB update if the top of book changed,
// then a status update if the book halted or resumed.
class MatchingEngine {
public:
    using TradeHandler = std::function<void(const Trade&)>;
    using TOBHandler    = std::function<void(const TOBUpdate&)>;
    using StatusHandler = std::function<void(const StatusUpdate&)>;

    // `expected_orders_per_book` pre-sizes each new book's pools and id map so
    // the hot path never grows them.
    explicit MatchingEngine(std::size_t expected_orders_per_book = 1024)
        : expected_orders_(expected_orders_per_book) {}

    void setTradeHandler(TradeHandler h) { trade_handler_ = std::move(h); }
    void setTOBHandler  (TOBHandler   h) { tob_handler_   = std::move(h); }
    void setStatusHandler(StatusHandler h) { status_handler_ = std::move(h); }

    // ── Reference data ────────────────────────────────────────────────────────
    // Rules for one symbol (applied to its book now or when it is created),
    // and for any symbol without its own.  Throw std::invalid_argument if the
    // rules are not valid().
    void setInstrument(const Symbol& symbol, const InstrumentRules& rules);
    void setDefaultRules(const InstrumentRules& rules);
    // With false, events for a symbol that has neither a book nor its own
    // rules are rejected with UNKNOWN_SYMBOL instead of creating a book.
    void setAllowUnknownSymbols(bool allow) noexcept { allow_unknown_ = allow; }
    [[nodiscard]] const InstrumentRules& rulesFor(const Symbol& symbol) const noexcept;
    [[nodiscard]] bool                   isConfigured(const Symbol& symbol) const noexcept {
        return instruments_.count(symbol) != 0;
    }

    // Processes one event.  A CANCEL or REPLACE for a symbol with no book is
    // rejected with UNKNOWN_ORDER; EXPIRE and RESUME for one are no-ops, and a
    // HALT creates the book halted (a pre-open halt).  The returned
    // trades view is valid until the next event for the same symbol.
    MatchResult processEvent(const OrderEvent& event);

    [[nodiscard]] OrderBook*       getBook(const Symbol& symbol) noexcept;
    [[nodiscard]] const OrderBook* getBook(const Symbol& symbol) const noexcept;
    [[nodiscard]] OrderBook*       getBook(std::string_view symbol) noexcept;   // nullptr if over-long
    [[nodiscard]] OrderBook*       getBook(const char* symbol) noexcept {
        return getBook(std::string_view(symbol));
    }
    OrderBook&                     getOrCreateBook(const Symbol& symbol);
    [[nodiscard]] std::size_t      bookCount() const noexcept { return books_.size(); }

    // Earliest scheduled GTD expiry across all books (0 if none), and the
    // books with an expiry due at `now`, sorted by symbol.  For timers that
    // feed EXPIRE events; see OrderBook::nextExpiry().
    [[nodiscard]] Timestamp           nextExpiry() const noexcept;
    [[nodiscard]] std::vector<Symbol> booksWithExpiryDue(Timestamp now) const;

    // Every book's full state, sorted by symbol (deterministic).
    [[nodiscard]] std::vector<BookState> exportState() const;
    // Installs a book rebuilt from `state`.  Throws std::invalid_argument if
    // a book for that symbol already exists or the state is inconsistent.
    void restoreBook(const BookState& state);
    // Drops every book.
    void clear() noexcept;

private:
    // unique_ptr keeps each book at a stable address across rehashes.
    std::unordered_map<Symbol, std::unique_ptr<OrderBook>, SymbolHash> books_;
    std::unordered_map<Symbol, InstrumentRules, SymbolHash>            instruments_;
    InstrumentRules default_rules_;
    bool            allow_unknown_{true};
    std::size_t  expected_orders_;
    Symbol       cached_symbol_;            // one-entry cache: consecutive events
    OrderBook*   cached_book_{nullptr};     // usually hit the same book
    TradeHandler trade_handler_;
    TOBHandler   tob_handler_;
    StatusHandler status_handler_;
};

}  // namespace lob
