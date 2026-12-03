#ifndef EXCHANGE_SHARDED_ENGINE_H
#define EXCHANGE_SHARDED_ENGINE_H

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <stdexcept>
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

// Matching semantics identical to MatchingEngine, but with one mutex per
// symbol instead of one engine-wide mutex: submissions for different
// symbols proceed independently (docs/performance-analysis.md Experiment 6
// quantifies the comparison).
//
// Concurrency design (docs/design-decisions.md D13):
//  - **order ids embed the shard**: OrderId = (symbol_index << 32) |
//    per-symbol counter. Cancellation extracts the symbol from the id and
//    locks exactly one shard — no shared id index, no index mutex.
//    Consequence: ids are unique but NOT dense (use last_order_id() for a
//    dense diagnostic count). The 32-bit per-symbol counter wraps after
//    2^32 orders per symbol.
//  - **per-shard sequences** assigned UNDER the shard lock, so
//    book-insertion order and sequence order agree exactly — price-time
//    priority within a symbol stays deterministic (a global atomic
//    sequence would let a later-arriving order carry an earlier sequence).
//  - **bucketed symbol table**: 64 hash buckets, each with its own mutex
//    and map; lookups and creation lock only their bucket, so concurrent
//    submissions to different symbols share nothing except the fixed-size
//    atomic shard array (64 KiB of pointers, 65536 symbols max) for
//    lock-free shard lookup by cancel(). Submits DO take the symbol's own
//    bucket mutex — that is per-symbol work, not a shared hot line, but
//    the claim "no shared lock" would overstate it: symbols that hash
//    into the same bucket contend with each other.
//  - trades are delivered while the shard lock is held: order preserved
//    within a symbol, unspecified across symbols (see ITradeSink).
//
// History: v1 used a shared id -> symbol index mutex and a shared_mutex
// symbol table. Measured at 16 threads it did NOT scale (87 -> 309 ns/op):
// the "shared" index lock was a hidden global bottleneck. v2 moved to
// id-embedded routing and a bucketed symbol table but kept global atomic
// counters per submit (352 ns/op at 8 threads: cache-line ping-pong).
// v3 moved all counters per-shard; the submit path then touches only the
// symbol's own bucket and shard locks. The v1/v2 measurements are recorded
// in docs/design-decisions.md D13.
template <typename Book = OrderBook>
class ShardedMatchingEngine {
public:
    using BookType = Book;

    // 65536 symbols: the shard pointer array is fixed-size so lookups are
    // lock-free (see class comment; documented in known-limitations.md).
    static constexpr SymbolIndex kMaxSymbols = 1u << 16;

    explicit ShardedMatchingEngine(ITradeSink* trade_sink = nullptr)
        : trade_sink_(trade_sink), shards_(kMaxSymbols) {}

    // Shards are owned by the symbol buckets; shards_ holds non-owning
    // pointers for lock-free cancel routing.
    ~ShardedMatchingEngine() = default;
    ShardedMatchingEngine(const ShardedMatchingEngine&) = delete;
    ShardedMatchingEngine& operator=(const ShardedMatchingEngine&) = delete;

    // Submit an order. Thread-safe. Continuous matching; the book state is
    // already updated when this returns.
    AddResult submit(const OrderRequest& request) {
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
            result.reject_reason = RejectReason::InvalidTimeInForce;
            return result;
        }

        SymbolShard* shard_ptr = shard_of(request.symbol);
        if (shard_ptr == nullptr) {
            // Symbol limit exceeded (documented in known-limitations.md).
            result.reject_reason = RejectReason::SymbolLimitReached;
            return result;
        }
        SymbolShard& shard = *shard_ptr;
        std::lock_guard<std::mutex> lock(shard.mutex);

        // Per-shard sequence under the shard lock (time priority); id
        // embeds the shard index for O(1) cancel routing. All counters are
        // per-shard: the submit path performs NO atomic RMW on shared
        // cache lines (v2 fix — see class comment).
        const Sequence seq = ++shard.next_seq;
        const OrderId id = (static_cast<OrderId>(shard.index) << 32) |
                           ++shard.next_id;

        result = shard.book->add(id, seq, request.side, request.type,
                                 request.tif, request.price, request.qty);
        if (result.accepted) {
            // One shard-local stream sequence per event, contiguous per
            // symbol, assigned under the same lock the capture reads (see
            // MatchingEngine::submit — separate counter from the
            // price-time order sequence).
            const std::size_t event_count =
                result.trades.size() + (result.remaining > 0 ? 1u : 0u);
            if (event_count > 0) {
                result.seq = shard.next_event_seq + 1;
                shard.next_event_seq += event_count;
            }
            shard.resting += (result.remaining > 0 ? 1u : 0u);
            shard.resting -= result.depleted_makers.size();
            if (trade_sink_ != nullptr) {
                for (const Trade& trade : result.trades) {
                    trade_sink_->on_trade(shard.index, trade);
                }
            }
        }
        return result;
    }

    // Cancel the resting remainder of an order. Thread-safe, O(1): the
    // symbol is decoded from the order id; no shared index lookup.
    CancelResult cancel(OrderId id) {
        const SymbolIndex symbol =
            static_cast<SymbolIndex>(id >> 32);
        if (symbol >= shard_count_.load(std::memory_order_acquire)) {
            CancelResult result;
            result.order_id = id;
            return result; // NotFound (garbage id or wrap-around)
        }
        SymbolShard* shard_ptr = shards_[symbol].load(std::memory_order_acquire);
        if (shard_ptr == nullptr) {
            // Creation in flight on another thread: the order cannot exist
            // yet, so NotFound is correct.
            CancelResult result;
            result.order_id = id;
            return result;
        }
        SymbolShard& shard = *shard_ptr;
        std::lock_guard<std::mutex> lock(shard.mutex);
        CancelResult result = shard.book->cancel(id);
        // One shard-local stream event per successful cancel, under the
        // same lock the capture reads.
        if (result.status == CancelStatus::Canceled) {
            result.seq = ++shard.next_event_seq;
            --shard.resting;
        }
        return result;
    }

    // Get-or-create the shard for a symbol (thread-safe). Throws when the
    // 65536-symbol capacity is exhausted.
    SymbolIndex ensure_symbol(const std::string& symbol) {
        SymbolShard* shard = shard_of(symbol);
        if (shard == nullptr) {
            throw std::runtime_error("symbol capacity exhausted");
        }
        return shard->index;
    }

    // ---- introspection (NOT thread-safe: call when quiesced) ----------
    std::size_t book_count() const {
        return static_cast<std::size_t>(
            shard_count_.load(std::memory_order_relaxed));
    }

    bool has_symbol(std::string_view symbol) const {
        auto& bucket = bucket_of(symbol);
        std::lock_guard<std::mutex> lock(bucket.mutex);
        return bucket.map.find(std::string(symbol)) != bucket.map.end();
    }

    Book& book(std::string_view symbol) {
        SymbolShard* shard = find_shard(std::string(symbol));
        if (shard == nullptr) {
            throw std::out_of_range("unknown symbol: " + std::string(symbol));
        }
        return *shard->book;
    }

    const Book& book(std::string_view symbol) const {
        SymbolShard* shard = const_cast<ShardedMatchingEngine*>(this)
                                 ->find_shard(std::string(symbol));
        if (shard == nullptr) {
            throw std::out_of_range("unknown symbol: " + std::string(symbol));
        }
        return *shard->book;
    }

    SymbolIndex symbol_index(std::string_view symbol) const {
        SymbolShard* shard = const_cast<ShardedMatchingEngine*>(this)
                                 ->find_shard(std::string(symbol));
        if (shard == nullptr) {
            throw std::out_of_range("unknown symbol: " + std::string(symbol));
        }
        return shard->index;
    }

    // Dense diagnostic counters, aggregated across shards. Order ids
    // themselves embed the shard index (see class comment).
    OrderId last_order_id() const {
        OrderId total = 0;
        for_each_shard([&](SymbolShard& shard) { total += shard.next_id; });
        return total;
    }
    Sequence last_sequence() const {
        Sequence total = 0;
        for_each_shard([&](SymbolShard& shard) { total += shard.next_seq; });
        return total;
    }
    std::size_t order_index_size() const {
        std::size_t total = 0;
        for_each_shard([&](SymbolShard& shard) { total += shard.resting; });
        return total;
    }

    // A consistent snapshot of one symbol's book plus the shard-local
    // sequence it is consistent at, both under the shard lock. NOTE: the
    // sharded engine's sequences are per-symbol, not a global stream —
    // the market data pipeline (single global stream) is designed for the
    // global-lock engine or a single-producer setup; see
    // docs/known-limitations.md.
    SnapshotCapture snapshot_capture(std::string_view symbol) const {
        SymbolShard* shard_ptr =
            const_cast<ShardedMatchingEngine*>(this)->find_shard(
                std::string(symbol));
        if (shard_ptr == nullptr) {
            throw std::out_of_range("unknown symbol: " + std::string(symbol));
        }
        std::lock_guard<std::mutex> lock(shard_ptr->mutex);
        SnapshotCapture capture;
        capture.book.symbol = shard_ptr->index;
        capture.book.order_count = shard_ptr->book->resting_order_count();
        shard_ptr->book->snapshot_orders(kSnapshotMaxOrders,
                                         capture.book.orders);
        capture.seq = shard_ptr->next_event_seq;
        return capture;
    }

    // Convenience wrapper (book only) for tests and diagnostics.
    BookSnapshot snapshot(std::string_view symbol) const {
        return snapshot_capture(symbol).book;
    }

private:
    static constexpr std::size_t kSymbolBuckets = 64;

    struct SymbolShard {
        explicit SymbolShard(SymbolIndex i) : index(i) {}
        SymbolIndex index;
        std::mutex mutex;
        Sequence next_seq{0};        // price-time priority (order arrivals)
        Sequence next_event_seq{0};  // contiguous stream events (market data)
        OrderId next_id{0};
        std::size_t resting{0}; // resting order count (guarded by mutex)
        std::unique_ptr<Book> book = std::make_unique<Book>();
    };

    struct SymbolBucket {
        std::mutex mutex;
        // Owns the shards; SymbolShard* references elsewhere are non-owning
        // and stay valid because shards are never removed.
        std::unordered_map<std::string, std::unique_ptr<SymbolShard>> map;
    };

    SymbolBucket& bucket_of(std::string_view symbol) const {
        const std::size_t hash = std::hash<std::string_view>{}(symbol);
        return const_cast<ShardedMatchingEngine*>(this)
            ->buckets_[hash % kSymbolBuckets];
    }

    // Look up the shard for an existing symbol; nullptr when unknown.
    // Locks only the symbol's bucket.
    SymbolShard* find_shard(const std::string& symbol) {
        SymbolBucket& bucket = bucket_of(symbol);
        std::lock_guard<std::mutex> lock(bucket.mutex);
        const auto it = bucket.map.find(symbol);
        return it == bucket.map.end() ? nullptr : it->second.get();
    }

    // Look up or create the shard for a symbol. Creation locks only the
    // symbol's bucket; the fixed-size atomic shard array makes existing
    // lookups lock-free.
    SymbolShard* shard_of(const std::string& symbol) {
        SymbolBucket& bucket = bucket_of(symbol);
        std::lock_guard<std::mutex> lock(bucket.mutex);

        const auto it = bucket.map.find(symbol);
        if (it != bucket.map.end()) {
            return it->second.get();
        }

        const SymbolIndex index =
            shard_count_.fetch_add(1, std::memory_order_relaxed);
        if (index >= kMaxSymbols) {
            // Symbol limit exceeded (documented). Roll back and fail the
            // lookup; submit will treat the null shard as a hard error.
            shard_count_.fetch_sub(1, std::memory_order_relaxed);
            return nullptr;
        }
        auto shard = std::make_unique<SymbolShard>(index);
        SymbolShard* ptr = shard.get();
        shards_[index].store(ptr, std::memory_order_release);
        bucket.map.emplace(symbol, std::move(shard));
        return ptr;
    }

    // Visit every live shard with its mutex held (diagnostics only).
    template <typename Fn>
    void for_each_shard(Fn&& fn) const {
        const SymbolIndex count =
            shard_count_.load(std::memory_order_relaxed);
        for (SymbolIndex i = 0; i < count; ++i) {
            SymbolShard* shard =
                shards_[i].load(std::memory_order_relaxed);
            if (shard == nullptr) continue; // creation in flight
            std::lock_guard<std::mutex> lock(shard->mutex);
            fn(*shard);
        }
    }

    ITradeSink* trade_sink_;
    std::array<SymbolBucket, kSymbolBuckets> buckets_;
    // Non-owning shard pointers indexed by symbol id; written once at
    // creation, read lock-free by cancel().
    std::vector<std::atomic<SymbolShard*>> shards_;
    std::atomic<SymbolIndex> shard_count_{0};
};

} // namespace exchange

#endif // EXCHANGE_SHARDED_ENGINE_H
