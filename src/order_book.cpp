#include "exchange/order_book.h"

#include <algorithm>
#include <cassert>

namespace exchange {
namespace {

// True when the aggressive order may trade against a resting order at
// `resting_price` on the opposite side. Market orders cross anything.
bool prices_cross(OrderType type, Price price, Price resting_price,
                  Side aggressive_side) {
    if (type == OrderType::Market) return true;
    return aggressive_side == Side::Buy ? price >= resting_price
                                        : price <= resting_price;
}

} // namespace

AddResult OrderBook::add(OrderId id, Sequence seq, Side side, OrderType type,
                         TimeInForce tif, Price price, Quantity qty) {
    AddResult result;
    result.accepted = true;
    result.order_id = id;

    // FOK pre-check: either the order can be fully filled, or it is
    // rejected without touching the book and without producing trades.
    if (tif == TimeInForce::FOK && qty_fillable(type, price, qty, side) < qty) {
        result.accepted = false;
        result.reject_reason = RejectReason::FokNotFillable;
        result.canceled = qty;
        return result;
    }

    WorkingOrder order{id, seq, side, type, tif, price, qty, &result};
    match_aggressive(order);

    // Rest the unfilled remainder: only limit orders rest, and only with
    // GTC. Everything else (market remainder, IOC remainder) is canceled.
    if (order.remaining > 0 && type == OrderType::Limit &&
        tif == TimeInForce::GTC) {
        rest_limit(order);
        result.remaining = order.remaining;
    } else {
        result.canceled = order.remaining;
    }

    assert(result.filled + result.remaining + result.canceled == qty);
    return result;
}

void OrderBook::match_aggressive(WorkingOrder& order) {
    // A buy trades against the ask book (ascending: begin() = best ask);
    // a sell trades against the bid book (descending: rbegin() = best bid).
    LevelMap& book = order.side == Side::Buy ? asks_ : bids_;
    const Side maker_side = opposite(order.side);

    while (order.remaining > 0 && !book.empty()) {
        const auto level_it =
            order.side == Side::Buy ? book.begin() : std::prev(book.end());
        const Price resting_price = level_it->first;
        if (!prices_cross(order.type, order.price, resting_price,
                          order.side)) {
            break;
        }

        Level& level = level_it->second;
        while (order.remaining > 0 && !level.empty()) {
            const auto node_it = level.begin();
            OrderNode& node = *node_it;
            const Quantity qty = std::min(order.remaining, node.remaining);

            // Trade price is the resting (maker) order's price.
            order.result->trades.push_back(
                Trade{node.id, order.id, resting_price, qty, order.side});
            order.result->filled += qty;
            order.remaining -= qty;
            node.remaining -= qty;
            resting_qty_[side_index(maker_side)] -= qty;

            if (node.remaining == 0) {
                // Report full maker depletion so the engine can prune its
                // order-id index exactly.
                order.result->depleted_makers.push_back(node.id);
                locators_.erase(node.id);
                level.erase(node_it);
            }
        }
        if (level.empty()) {
            book.erase(level_it);
        }
    }
}

void OrderBook::rest_limit(WorkingOrder& order) {
    LevelMap& book = order.side == Side::Buy ? bids_ : asks_;
    const OrderNode node{order.id, order.seq, order.price, order.remaining};

    // Newer resting orders are appended, so a level stays in ascending
    // sequence order (oldest first) as required for time priority.
    auto [level_it, inserted] = book.try_emplace(order.price);
    (void)inserted;
    Level& level = level_it->second;
    level.push_back(node);
    const auto node_it = std::prev(level.end());

    // Precondition (guaranteed by MatchingEngine): `order.id` is unique.
    // A duplicate would rest a node that locators_ does not track,
    // making it uncancellable (L3 in docs/audit-report.md).
    const auto [locator_it, locator_inserted] =
        locators_.emplace(order.id, Locator{order.side, level_it, node_it});
    assert(locator_inserted);
    (void)locator_it;
    resting_qty_[side_index(order.side)] += order.remaining;
}

Quantity OrderBook::qty_fillable(OrderType type, Price price, Quantity qty,
                                 Side side) const {
    Quantity covered = 0;
    if (side == Side::Buy) {
        // Ask book, ascending: begin() is the best (lowest) ask.
        for (const auto& [level_price, level] : asks_) {
            if (!prices_cross(type, price, level_price, side)) break;
            for (const auto& node : level) {
                // Saturating add: covered < qty holds here, and the book
                // could legally hold more total qty than uint64 can sum.
                if (node.remaining >= qty - covered) return qty;
                covered += node.remaining;
            }
        }
    } else {
        // Bid book, descending: rbegin() is the best (highest) bid.
        for (auto it = bids_.rbegin(); it != bids_.rend(); ++it) {
            if (!prices_cross(type, price, it->first, side)) break;
            for (const auto& node : it->second) {
                if (node.remaining >= qty - covered) return qty;
                covered += node.remaining;
            }
        }
    }
    return covered;
}

bool OrderBook::is_resting(OrderId id) const {
    return locators_.find(id) != locators_.end();
}

CancelResult OrderBook::cancel(OrderId id) {
    CancelResult result;
    result.order_id = id;

    const auto locator_it = locators_.find(id);
    if (locator_it == locators_.end()) {
        return result; // NotFound
    }

    const Locator& locator = locator_it->second;
    const Quantity removed = locator.node->remaining;

    // Copy everything we need out of the locator before erasing it:
    // `locator` is a reference into locators_, which is modified below.
    const Side side = locator.side;
    const LevelMap::iterator level = locator.level;
    const Level::iterator node = locator.node;

    LevelMap& book = side == Side::Buy ? bids_ : asks_;
    level->second.erase(node);
    if (level->second.empty()) {
        book.erase(level);
    }
    locators_.erase(locator_it);
    resting_qty_[side_index(side)] -= removed;

    result.status = CancelStatus::Canceled;
    result.removed_qty = removed;
    return result;
}

std::optional<Price> OrderBook::best_bid() const {
    if (bids_.empty()) return std::nullopt;
    return bids_.rbegin()->first;
}

std::optional<Price> OrderBook::best_ask() const {
    if (asks_.empty()) return std::nullopt;
    return asks_.begin()->first;
}

void OrderBook::snapshot_orders(std::size_t max_orders,
                                std::vector<OrderInfo>& out) const {
    out.clear();
    for (const auto& [level_price, level] : bids_) {
        for (const auto& node : level) {
            if (out.size() >= max_orders) return;
            out.push_back(OrderInfo{node.id, Side::Buy, level_price,
                                    node.remaining});
        }
    }
    for (const auto& [level_price, level] : asks_) {
        for (const auto& node : level) {
            if (out.size() >= max_orders) return;
            out.push_back(OrderInfo{node.id, Side::Sell, level_price,
                                    node.remaining});
        }
    }
}

Quantity OrderBook::resting_qty(Side side) const {
    return resting_qty_[side_index(side)];
}

std::size_t OrderBook::resting_order_count() const { return locators_.size(); }

std::size_t OrderBook::level_count(Side side) const {
    return side == Side::Buy ? bids_.size() : asks_.size();
}

bool OrderBook::empty() const { return locators_.empty(); }

} // namespace exchange
