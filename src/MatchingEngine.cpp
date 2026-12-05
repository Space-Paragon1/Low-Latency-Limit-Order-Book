#include "lob/MatchingEngine.h"

#include <algorithm>
#include <stdexcept>

namespace lob {

OrderBook* MatchingEngine::getBook(const Symbol& symbol) noexcept {
    if (cached_book_ != nullptr && cached_symbol_ == symbol) return cached_book_;
    const auto it = books_.find(symbol);
    if (it == books_.end()) return nullptr;
    cached_symbol_ = symbol;
    cached_book_   = it->second.get();
    return cached_book_;
}

const OrderBook* MatchingEngine::getBook(const Symbol& symbol) const noexcept {
    const auto it = books_.find(symbol);
    return it == books_.end() ? nullptr : it->second.get();
}

OrderBook* MatchingEngine::getBook(std::string_view symbol) noexcept {
    Symbol s;
    return Symbol::tryParse(symbol, s) ? getBook(s) : nullptr;
}

const InstrumentRules& MatchingEngine::rulesFor(const Symbol& symbol) const noexcept {
    const auto it = instruments_.find(symbol);
    return it == instruments_.end() ? default_rules_ : it->second;
}

void MatchingEngine::setInstrument(const Symbol& symbol, const InstrumentRules& rules) {
    if (!rules.valid()) throw std::invalid_argument("MatchingEngine::setInstrument: invalid rules for " + symbol.str());
    instruments_[symbol] = rules;
    if (OrderBook* book = getBook(symbol)) book->setRules(rules);
}

void MatchingEngine::setDefaultRules(const InstrumentRules& rules) {
    if (!rules.valid()) throw std::invalid_argument("MatchingEngine::setDefaultRules: invalid rules");
    default_rules_ = rules;
    for (auto& [sym, book] : books_)
        if (instruments_.count(sym) == 0) book->setRules(rules);
}

OrderBook& MatchingEngine::getOrCreateBook(const Symbol& symbol) {
    if (OrderBook* book = getBook(symbol)) return *book;
    auto [it, inserted] = books_.emplace(
        symbol, std::make_unique<OrderBook>(symbol, expected_orders_, rulesFor(symbol)));
    (void)inserted;
    cached_symbol_ = symbol;
    cached_book_   = it->second.get();
    return *cached_book_;
}

std::vector<BookState> MatchingEngine::exportState() const {
    std::vector<BookState> out;
    out.reserve(books_.size());
    for (const auto& [sym, book] : books_) out.push_back(book->exportState());
    std::sort(out.begin(), out.end(), [](const BookState& a, const BookState& b) {
        return a.symbol.view() < b.symbol.view();
    });
    return out;
}

void MatchingEngine::restoreBook(const BookState& state) {
    if (books_.count(state.symbol) != 0)
        throw std::invalid_argument("MatchingEngine::restoreBook: book already exists for " +
                                    state.symbol.str());
    auto book = std::make_unique<OrderBook>(
        OrderBook::fromState(state, expected_orders_, rulesFor(state.symbol)));
    books_.emplace(state.symbol, std::move(book));
}

Timestamp MatchingEngine::nextExpiry() const noexcept {
    Timestamp next = 0;
    for (const auto& [sym, book] : books_) {
        const Timestamp t = book->nextExpiry();
        if (t != 0 && (next == 0 || t < next)) next = t;
    }
    return next;
}

std::vector<Symbol> MatchingEngine::booksWithExpiryDue(Timestamp now) const {
    std::vector<Symbol> out;
    for (const auto& [sym, book] : books_) {
        const Timestamp t = book->nextExpiry();
        if (t != 0 && t <= now) out.push_back(sym);
    }
    std::sort(out.begin(), out.end(),
              [](const Symbol& a, const Symbol& b) { return a.view() < b.view(); });
    return out;
}

void MatchingEngine::clear() noexcept {
    books_.clear();
    cached_book_   = nullptr;
    cached_symbol_ = Symbol();
}

MatchResult MatchingEngine::processEvent(const OrderEvent& event) {
    OrderBook* book = getBook(event.symbol);
    if (book == nullptr) {
        if (!allow_unknown_ && instruments_.count(event.symbol) == 0) {
            MatchResult r;
            r.status        = OrderStatus::REJECTED;
            r.reject_reason = RejectReason::UNKNOWN_SYMBOL;
            return r;
        }
        if (event.type == OrderType::EXPIRE || event.type == OrderType::RESUME)
            return MatchResult{};   // nothing to expire or resume
        if (event.type == OrderType::CANCEL || event.type == OrderType::REPLACE) {
            MatchResult r;
            r.status        = OrderStatus::REJECTED;
            r.reject_reason = RejectReason::UNKNOWN_ORDER;
            return r;
        }
        book = &getOrCreateBook(event.symbol);
    }

    const MatchResult result = book->apply(event);

    if (trade_handler_)
        for (const Trade& t : result.trades) trade_handler_(t);
    if (result.tob_changed && tob_handler_) tob_handler_(book->makeTOB(event.timestamp));
    if (result.status_changed && status_handler_) status_handler_(book->makeStatus(event.timestamp));
    return result;
}

}  // namespace lob
