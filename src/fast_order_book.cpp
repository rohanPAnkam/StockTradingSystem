#include "exchange/fast_order_book.h"

#include <algorithm>
#include <cassert>

namespace exchange {
namespace {

bool prices_cross(OrderType type, Price price, Price resting_price,
                  Side aggressive_side) {
    if (type == OrderType::Market) return true;
    return aggressive_side == Side::Buy ? price >= resting_price
                                        : price <= resting_price;
}

} // namespace

std::uint32_t FastOrderBook::alloc_node(OrderId id, Sequence seq, Price price,
                                        Quantity qty, Side side) {
    std::uint32_t index;
    if (free_head_ != kNone) {
        index = free_head_;
        free_head_ = pool_[index].next;
        pool_[index] = Node{id, seq, price, qty, kNone, kNone, side};
    } else {
        assert(pool_.size() < kNone); // index must fit in uint32 (L2)
        index = static_cast<std::uint32_t>(pool_.size());
        pool_.push_back(Node{id, seq, price, qty, kNone, kNone, side});
    }
    return index;
}

void FastOrderBook::free_node(std::uint32_t index) {
    pool_[index].next = free_head_;
    free_head_ = index;
}

void FastOrderBook::unlink_node(Level& level, std::uint32_t index) {
    Node& node = pool_[index];
    if (node.prev != kNone) {
        pool_[node.prev].next = node.next;
    } else {
        level.head = node.next;
    }
    if (node.next != kNone) {
        pool_[node.next].prev = node.prev;
    } else {
        level.tail = node.prev;
    }
    free_node(index);
}

AddResult FastOrderBook::add(OrderId id, Sequence seq, Side side,
                             OrderType type, TimeInForce tif, Price price,
                             Quantity qty) {
    AddResult result;
    result.accepted = true;
    result.order_id = id;

    if (tif == TimeInForce::FOK && qty_fillable(type, price, qty, side) < qty) {
        result.accepted = false;
        result.reject_reason = RejectReason::FokNotFillable;
        result.canceled = qty;
        return result;
    }

    WorkingOrder order{id, seq, side, type, tif, price, qty, &result};
    match_aggressive(order);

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

void FastOrderBook::match_aggressive(WorkingOrder& order) {
    LevelMap& book = levels(opposite(order.side));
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
        while (order.remaining > 0 && level.head != kNone) {
            const std::uint32_t head = level.head;
            Node& node = pool_[head];
            const Quantity qty = std::min(order.remaining, node.remaining);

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
                level.head = node.next;
                if (level.head != kNone) {
                    pool_[level.head].prev = kNone;
                } else {
                    level.tail = kNone;
                }
                free_node(head);
            }
        }
        if (level.head == kNone) {
            book.erase(level_it);
        }
    }
}

void FastOrderBook::rest_limit(WorkingOrder& order) {
    LevelMap& book = levels(order.side);
    auto [level_it, inserted] = book.try_emplace(order.price);
    (void)inserted;
    Level& level = level_it->second;

    const std::uint32_t node_index =
        alloc_node(order.id, order.seq, order.price, order.remaining,
                   order.side);
    if (level.tail == kNone) {
        level.head = node_index;
        level.tail = node_index;
    } else {
        pool_[level.tail].next = node_index;
        pool_[node_index].prev = level.tail;
        level.tail = node_index;
    }
    // Precondition (guaranteed by MatchingEngine): `order.id` is unique.
    // See L3 in docs/audit-report.md.
    const auto [locator_it, locator_inserted] =
        locators_.emplace(order.id, node_index);
    assert(locator_inserted);
    (void)locator_it;
    resting_qty_[side_index(order.side)] += order.remaining;
}

Quantity FastOrderBook::qty_fillable(OrderType type, Price price, Quantity qty,
                                     Side side) const {
    const LevelMap& book = levels(opposite(side));
    Quantity covered = 0;

    if (side == Side::Buy) {
        for (const auto& [level_price, level] : book) {
            if (!prices_cross(type, price, level_price, side)) break;
            for (std::uint32_t i = level.head; i != kNone;
                 i = pool_[i].next) {
                // Saturating add (see L1 in docs/audit-report.md).
                if (pool_[i].remaining >= qty - covered) return qty;
                covered += pool_[i].remaining;
            }
        }
    } else {
        for (auto it = book.rbegin(); it != book.rend(); ++it) {
            if (!prices_cross(type, price, it->first, side)) break;
            for (std::uint32_t i = it->second.head; i != kNone;
                 i = pool_[i].next) {
                if (pool_[i].remaining >= qty - covered) return qty;
                covered += pool_[i].remaining;
            }
        }
    }
    return covered;
}

bool FastOrderBook::is_resting(OrderId id) const {
    return locators_.find(id) != locators_.end();
}

CancelResult FastOrderBook::cancel(OrderId id) {
    CancelResult result;
    result.order_id = id;

    const auto locator_it = locators_.find(id);
    if (locator_it == locators_.end()) {
        return result; // NotFound
    }

    const std::uint32_t node_index = locator_it->second;
    const Node& node = pool_[node_index]; // snapshot; pool entry freed below
    const Side side = node.side;
    const Price price = node.price;
    const Quantity removed = node.remaining;

    LevelMap& book = levels(side);
    const auto level_it = book.find(price);
    assert(level_it != book.end());
    Level& level = level_it->second;

    unlink_node(level, node_index);
    locators_.erase(locator_it);
    resting_qty_[side_index(side)] -= removed;

    if (level.head == kNone) {
        book.erase(level_it);
    }

    result.status = CancelStatus::Canceled;
    result.removed_qty = removed;
    return result;
}

std::optional<Price> FastOrderBook::best_bid() const {
    if (bids_.empty()) return std::nullopt;
    return bids_.rbegin()->first;
}

std::optional<Price> FastOrderBook::best_ask() const {
    if (asks_.empty()) return std::nullopt;
    return asks_.begin()->first;
}

void FastOrderBook::snapshot_orders(std::size_t max_orders,
                                    std::vector<OrderInfo>& out) const {
    out.clear();
    const auto emit = [&](Side side, const LevelMap& book) {
        for (const auto& [level_price, level] : book) {
            for (std::uint32_t i = level.head; i != kNone;
                 i = pool_[i].next) {
                if (out.size() >= max_orders) return;
                out.push_back(OrderInfo{pool_[i].id, side, level_price,
                                        pool_[i].remaining});
            }
        }
    };
    emit(Side::Buy, bids_);
    emit(Side::Sell, asks_);
}

Quantity FastOrderBook::resting_qty(Side side) const {
    return resting_qty_[side_index(side)];
}

std::size_t FastOrderBook::resting_order_count() const {
    return locators_.size();
}

std::size_t FastOrderBook::level_count(Side side) const {
    return levels(side).size();
}

bool FastOrderBook::empty() const { return locators_.empty(); }

} // namespace exchange
