#ifndef EXCHANGE_FAST_ORDER_BOOK_H
#define EXCHANGE_FAST_ORDER_BOOK_H

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <unordered_map>
#include <vector>

#include "exchange/order.h"
#include "exchange/trade.h"
#include "exchange/types.h"

namespace exchange {

// Phase 3 optimized order book with the same interface and semantics as
// exchange::OrderBook, but a different memory layout:
//
//  - order nodes live in a flat arena (std::vector + free list): adding or
//    removing an order performs no per-order heap allocation;
//  - each price level is an intrusive doubly linked list threaded through
//    the arena via 32-bit pool indices (no per-node list containers);
//  - price levels live in a std::map (ascending; best bid via rbegin()):
//    O(log L) insert/erase without the O(L) mid-vector shifts of a sorted
//    level vector.
//
// A flat sorted level vector was prototyped first: sweeps were faster (cache
// friendly) but mid-book inserts shifted the whole tail of the vector — at
// 10k levels a single add moved ~80 KB, dropping add throughput to ~30% of
// the reference book. The measured comparison is documented in
// docs/performance-analysis.md.
//
// Trade-offs versus OrderBook: identical big-O behavior, fewer allocations.
// Not thread-safe; MatchingEngine serializes access.
class FastOrderBook {
public:
    FastOrderBook() = default;
    FastOrderBook(const FastOrderBook&) = delete;
    FastOrderBook& operator=(const FastOrderBook&) = delete;

    AddResult add(OrderId id, Sequence seq, Side side, OrderType type,
                  TimeInForce tif, Price price, Quantity qty);
    CancelResult cancel(OrderId id);
    bool is_resting(OrderId id) const;

    std::optional<Price> best_bid() const;
    std::optional<Price> best_ask() const;
    void snapshot_orders(std::size_t max_orders,
                         std::vector<OrderInfo>& out) const;
    Quantity resting_qty(Side side) const;
    std::size_t resting_order_count() const;
    std::size_t level_count(Side side) const;
    bool empty() const;

private:
    static constexpr std::uint32_t kNone = 0xFFFFFFFFu;

    // One arena node. prev/next are pool indices threading the intrusive
    // level list; freed nodes are chained through `next` as a free list.
    struct Node {
        OrderId id{0};
        Sequence seq{0};
        Price price{0}; // resting price; cancel() locates the level by it
        Quantity remaining{0};
        std::uint32_t prev{kNone};
        std::uint32_t next{kNone};
        Side side{Side::Buy};
    };

    // A price level: indices of the oldest/newest node in the arena.
    struct Level {
        std::uint32_t head{kNone};
        std::uint32_t tail{kNone};
    };

    struct WorkingOrder {
        OrderId id{0};
        Sequence seq{0};
        Side side{Side::Buy};
        OrderType type{OrderType::Limit};
        TimeInForce tif{TimeInForce::GTC};
        Price price{0};
        Quantity remaining{0};
        AddResult* result{nullptr};
    };

    using LevelMap = std::map<Price, Level>; // ascending price

    LevelMap& levels(Side side) {
        return side == Side::Buy ? bids_ : asks_;
    }
    const LevelMap& levels(Side side) const {
        return side == Side::Buy ? bids_ : asks_;
    }

    std::uint32_t alloc_node(OrderId id, Sequence seq, Price price,
                             Quantity qty, Side side);
    void free_node(std::uint32_t index);
    void unlink_node(Level& level, std::uint32_t index);

    void match_aggressive(WorkingOrder& order);
    void rest_limit(WorkingOrder& order);
    Quantity qty_fillable(OrderType type, Price price, Quantity qty,
                          Side side) const;

    std::vector<Node> pool_;
    std::uint32_t free_head_{kNone};
    LevelMap bids_;
    LevelMap asks_;
    std::unordered_map<OrderId, std::uint32_t> locators_;
    Quantity resting_qty_[2] = {0, 0};
};

} // namespace exchange

#endif // EXCHANGE_FAST_ORDER_BOOK_H
