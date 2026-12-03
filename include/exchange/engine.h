#ifndef EXCHANGE_ENGINE_H
#define EXCHANGE_ENGINE_H

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "exchange/order.h"
#include "exchange/order_book.h"
#include "exchange/trade.h"
#include "exchange/types.h"

namespace exchange {

// Owns one order book per symbol, assigns order ids and arrival sequences,
// and serializes all access with a single mutex. Books are created lazily
// on first contact with a symbol.
//
// `Book` must provide the OrderBook interface (add/cancel + introspection).
// The default reference book is exchange::OrderBook; an optimized
// implementation with the same interface can be swapped in for benchmarks
// (see benchmarks/micro_benchmarks.cpp and docs/performance-analysis.md).
//
// Simplifications (documented): no self-trade prevention, single-symbol
// market data is out of scope here (Phase 4), and cancellation is O(number
// of symbols) rather than O(1) — acceptable for a simplified engine.
template <typename Book = OrderBook>
class MatchingEngine {
public:
    explicit MatchingEngine(ITradeSink* trade_sink = nullptr)
        : trade_sink_(trade_sink) {}

    // Submit an order. Thread-safe. Returns immediately after matching
    // (continuous matching); the book state is already updated.
    AddResult submit(const OrderRequest& request) {
        std::lock_guard<std::mutex> lock(mutex_);

        AddResult result;
        if (request.qty == 0) {
            result.reject_reason = RejectReason::InvalidQuantity;
            return result;
        }
        if (request.type == OrderType::Limit && request.price <= 0) {
            result.reject_reason = RejectReason::InvalidPrice;
            return result;
        }
        if (request.type == OrderType::Market &&
            request.tif == TimeInForce::GTC) {
            // A market order cannot rest; GTC would be misleading, so it is
            // rejected rather than silently reinterpreted as IOC.
            result.reject_reason = RejectReason::InvalidTimeInForce;
            return result;
        }

        const SymbolIndex symbol_index = symbol_index_of(request.symbol);
        const OrderId id = ++next_order_id_;
        const Sequence seq = ++next_sequence_;

        result = books_[symbol_index]->add(id, seq, request.side, request.type,
                                           request.tif, request.price,
                                           request.qty);
        if (result.accepted && trade_sink_ != nullptr) {
            for (const Trade& trade : result.trades) {
                trade_sink_->on_trade(symbol_index, trade);
            }
        }
        return result;
    }

    // Cancel the resting remainder of an order. Thread-safe.
    // O(number of symbols): the book does not report maker depletion back to
    // the engine, so id -> symbol cannot be pruned safely here.
    CancelResult cancel(OrderId id) {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& book : books_) {
            CancelResult result = book->cancel(id);
            if (result.status == CancelStatus::Canceled) {
                return result;
            }
        }
        CancelResult result;
        result.order_id = id;
        return result; // NotFound
    }

    // ---- introspection (NOT thread-safe: call when quiesced) ----------
    std::size_t book_count() const { return books_.size(); }

    bool has_symbol(std::string_view symbol) const {
        return symbol_map_.find(std::string(symbol)) != symbol_map_.end();
    }

    Book& book(std::string_view symbol) {
        return *books_[symbol_map_.at(std::string(symbol))];
    }

    const Book& book(std::string_view symbol) const {
        return *books_[symbol_map_.at(std::string(symbol))];
    }

    SymbolIndex symbol_index(std::string_view symbol) const {
        return symbol_map_.at(std::string(symbol));
    }

    // Get-or-create the index for a symbol (thread-safe). Useful for
    // callers that need the index before/independently of submitting.
    SymbolIndex ensure_symbol(const std::string& symbol) {
        std::lock_guard<std::mutex> lock(mutex_);
        return symbol_index_of(symbol);
    }

    OrderId last_order_id() const { return next_order_id_; }
    Sequence last_sequence() const { return next_sequence_; }

private:
    SymbolIndex symbol_index_of(const std::string& symbol) {
        const auto it = symbol_map_.find(symbol);
        if (it != symbol_map_.end()) {
            return it->second;
        }
        const SymbolIndex index = static_cast<SymbolIndex>(books_.size());
        // Push the book first: if the allocation throws, the map must not
        // reference an out-of-bounds index (M5 in docs/audit-report.md).
        books_.push_back(std::make_unique<Book>());
        symbol_map_.emplace(symbol, index);
        return index;
    }

    std::mutex mutex_;
    std::vector<std::unique_ptr<Book>> books_;
    std::unordered_map<std::string, SymbolIndex> symbol_map_;
    ITradeSink* trade_sink_;
    OrderId next_order_id_{0};
    Sequence next_sequence_{0};
};

} // namespace exchange

#endif // EXCHANGE_ENGINE_H
