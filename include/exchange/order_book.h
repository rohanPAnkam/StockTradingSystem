#ifndef EXCHANGE_ORDER_BOOK_H
#define EXCHANGE_ORDER_BOOK_H

#include <cstddef>
#include <list>
#include <map>
#include <optional>
#include <unordered_map>
#include <vector>

#include "exchange/order.h"
#include "exchange/trade.h"
#include "exchange/types.h"

namespace exchange {

// A price-time priority limit order book for a single symbol.
//
// Storage (reference implementation, optimized in Phase 3):
//  - one price -> level map per side; a level is a doubly linked list of
//    resting orders in ascending arrival-sequence order (oldest first).
//  - O(1) cancellation via an order-id -> {level, node} locator table.
//
// Matching rules:
//  - a resting order that crosses the book trades immediately
//    (continuous matching, no auction);
//  - best price first, earliest sequence (time) first within a price level;
//  - trades execute at the resting (maker) order's price;
//  - market orders never rest: IOC remainder is canceled, FOK is all-or-
//    nothing, GTC is rejected upstream by MatchingEngine;
//  - limit orders rest their unfilled remainder unless IOC/FOK.
//
// The book is NOT thread-safe; MatchingEngine serializes all access.
class OrderBook {
public:
    OrderBook() = default;
    OrderBook(const OrderBook&) = delete;
    OrderBook& operator=(const OrderBook&) = delete;

    // Submit an incoming order with engine-assigned id/sequence.
    AddResult add(OrderId id, Sequence seq, Side side, OrderType type,
                  TimeInForce tif, Price price, Quantity qty);

    // Cancel the resting remainder of an order (O(1)).
    CancelResult cancel(OrderId id);

    // True while the order still rests (O(1)).
    bool is_resting(OrderId id) const;

    // ---- introspection -------------------------------------------------
    std::optional<Price> best_bid() const;
    std::optional<Price> best_ask() const;

    // Resting orders (any side order), capped at max_orders. Used by
    // market data snapshots.
    void snapshot_orders(std::size_t max_orders,
                         std::vector<OrderInfo>& out) const;

    Quantity resting_qty(Side side) const;
    std::size_t resting_order_count() const;
    std::size_t level_count(Side side) const;
    bool empty() const;

private:
    using Level = std::list<OrderNode>;
    // Ascending price order; bids are read in reverse (rbegin = best bid).
    using LevelMap = std::map<Price, Level>;

    struct Locator {
        Side side{Side::Buy};
        LevelMap::iterator level{};
        Level::iterator node{};
    };

    // Mutable state of the aggressive order while it walks the book.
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

    void match_aggressive(WorkingOrder& order);
    void rest_limit(WorkingOrder& order);
    Quantity qty_fillable(OrderType type, Price price, Quantity qty,
                          Side side) const;

    LevelMap bids_;
    LevelMap asks_;
    std::unordered_map<OrderId, Locator> locators_;
    Quantity resting_qty_[2] = {0, 0};
};

} // namespace exchange

#endif // EXCHANGE_ORDER_BOOK_H
