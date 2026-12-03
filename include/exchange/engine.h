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
// Simplifications (documented): no self-trade prevention, no order
// modification, and market data is handled by the Phase 4 components.
// Cancellation is O(1) via the id -> symbol index (maintained exactly by
// resting inserts, maker-depletion reports, and cancel attempts).
template <typename Book = OrderBook>
class MatchingEngine {
public:
    using BookType = Book;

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
        if (result.accepted) {
            // One CONTIGUOUS stream sequence per event (each trade plus
            // the resting remainder), stamped under the same lock the
            // snapshot capture reads. A separate counter from the
            // price-time order sequence keeps the stream gap-free: the
            // order counter is consumed by every submission, but only
            // events reach the wire.
            const std::size_t event_count =
                result.trades.size() + (result.remaining > 0 ? 1u : 0u);
            if (event_count > 0) {
                result.seq = next_event_seq_ + 1;
                next_event_seq_ += event_count;
            }
            // Keep the order-id index exact: makers fully consumed by this
            // order are pruned, and the taker is indexed only if it rests.
            for (OrderId maker : result.depleted_makers) {
                id_to_symbol_.erase(maker);
            }
            if (result.remaining > 0) {
                id_to_symbol_.emplace(id, symbol_index);
            }
            if (trade_sink_ != nullptr) {
                for (const Trade& trade : result.trades) {
                    trade_sink_->on_trade(symbol_index, trade);
                }
            }
        }
        return result;
    }

    // Cancel the resting remainder of an order. Thread-safe. O(1): the
    // id -> symbol index is pruned exactly (resting inserts, maker
    // depletion, and cancel attempts all maintain it).
    CancelResult cancel(OrderId id) {
        std::lock_guard<std::mutex> lock(mutex_);

        const auto it = id_to_symbol_.find(id);
        if (it == id_to_symbol_.end()) {
            CancelResult result;
            result.order_id = id;
            return result; // NotFound
        }
        CancelResult result = books_[it->second]->cancel(id);
        // One contiguous stream event per successful cancel, stamped under
        // the same lock the snapshot capture reads (D14).
        if (result.status == CancelStatus::Canceled) {
            result.seq = ++next_event_seq_;
        }
        // Whatever the book answered, this id is no longer resting:
        // Canceled removed its remainder, NotFound means a concurrent
        // path already consumed it (the entry cannot survive otherwise,
        // because depletion is reported back via depleted_makers).
        id_to_symbol_.erase(it);
        return result;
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

    // Number of resting orders currently indexed for O(1) cancellation.
    // Diagnostic; equals the sum of resting_order_count() across books.
    std::size_t order_index_size() const { return id_to_symbol_.size(); }

    // A consistent snapshot of one symbol's book plus the stream sequence
    // it is consistent at, both read under the engine lock (the same lock
    // under which event sequences are assigned — see SnapshotCapture).
    // Thread-safe; used by market data snapshots.
    SnapshotCapture snapshot_capture(std::string_view symbol) const {
        std::lock_guard<std::mutex> lock(mutex_);
        SnapshotCapture capture;
        capture.book.symbol = symbol_map_.at(std::string(symbol));
        const Book& book = *books_[capture.book.symbol];
        capture.book.order_count = book.resting_order_count();
        book.snapshot_orders(kSnapshotMaxOrders, capture.book.orders);
        capture.seq = next_event_seq_;
        return capture;
    }

    // Convenience wrapper (book only) for tests and diagnostics.
    BookSnapshot snapshot(std::string_view symbol) const {
        return snapshot_capture(symbol).book;
    }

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

    // mutable: locked by the const snapshot() accessor.
    mutable std::mutex mutex_;
    std::vector<std::unique_ptr<Book>> books_;
    std::unordered_map<std::string, SymbolIndex> symbol_map_;
    std::unordered_map<OrderId, SymbolIndex> id_to_symbol_;
    ITradeSink* trade_sink_;
    OrderId next_order_id_{0};
    Sequence next_sequence_{0};     // price-time priority (order arrivals)
    Sequence next_event_seq_{0};    // contiguous stream events (market data)
};

} // namespace exchange

#endif // EXCHANGE_ENGINE_H
