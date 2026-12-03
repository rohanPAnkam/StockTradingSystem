#include <gtest/gtest.h>

#include <optional>

#include "exchange/order_book.h"

namespace exchange {
namespace {

using P = Price;
using Q = Quantity;

constexpr Price Px(double v) { return Price4::from_double(v); }

// Convenience: submit a GTC limit order with explicit id/sequence.
AddResult add(OrderBook& book, OrderId id, Sequence seq, Side side, Price price,
              Quantity qty) {
    return book.add(id, seq, side, OrderType::Limit, TimeInForce::GTC, price,
                    qty);
}

// ---------------------------------------------------------------------------
// Phase 1: order management (resting, partial fills, cancellation)
// ---------------------------------------------------------------------------

TEST(OrderBookTest, LimitOrdersRestWhenNotCrossing) {
    OrderBook book;
    const AddResult bid = add(book, 1, 1, Side::Buy, Px(100.0), 10);
    const AddResult ask = add(book, 2, 2, Side::Sell, Px(101.0), 5);

    EXPECT_TRUE(bid.accepted);
    EXPECT_EQ(bid.filled, 0);
    EXPECT_EQ(bid.remaining, 10);
    EXPECT_EQ(bid.trades.size(), 0u);

    EXPECT_TRUE(ask.accepted);
    EXPECT_EQ(ask.remaining, 5);

    EXPECT_EQ(book.best_bid(), std::optional<P>(Px(100.0)));
    EXPECT_EQ(book.best_ask(), std::optional<P>(Px(101.0)));
    EXPECT_EQ(book.resting_qty(Side::Buy), 10);
    EXPECT_EQ(book.resting_qty(Side::Sell), 5);
    EXPECT_EQ(book.resting_order_count(), 2u);
    EXPECT_EQ(book.level_count(Side::Buy), 1u);
    EXPECT_EQ(book.level_count(Side::Sell), 1u);
}

TEST(OrderBookTest, EqualPriceLimitFullyMatches) {
    OrderBook book;
    add(book, 1, 1, Side::Sell, Px(100.0), 10);
    const AddResult buy = add(book, 2, 2, Side::Buy, Px(100.0), 10);

    EXPECT_TRUE(buy.accepted);
    EXPECT_EQ(buy.filled, 10);
    EXPECT_EQ(buy.remaining, 0);
    ASSERT_EQ(buy.trades.size(), 1u);
    EXPECT_EQ(buy.trades[0].maker_id, 1);
    EXPECT_EQ(buy.trades[0].taker_id, 2);
    EXPECT_EQ(buy.trades[0].price, Px(100.0));
    EXPECT_EQ(buy.trades[0].qty, 10);
    EXPECT_EQ(buy.trades[0].taker_side, Side::Buy);

    EXPECT_TRUE(book.empty());
    EXPECT_EQ(book.best_bid(), std::nullopt);
    EXPECT_EQ(book.best_ask(), std::nullopt);
}

TEST(OrderBookTest, PartialFillRestsUnfilledRemainder) {
    OrderBook book;
    add(book, 1, 1, Side::Sell, Px(100.0), 10);
    const AddResult buy = add(book, 2, 2, Side::Buy, Px(100.0), 15);

    EXPECT_EQ(buy.filled, 10);
    EXPECT_EQ(buy.remaining, 5);
    ASSERT_EQ(buy.trades.size(), 1u);
    EXPECT_EQ(buy.trades[0].qty, 10);

    // The remainder rests as a bid; the sell order is fully consumed.
    EXPECT_EQ(book.best_bid(), std::optional<P>(Px(100.0)));
    EXPECT_EQ(book.best_ask(), std::nullopt);
    EXPECT_EQ(book.resting_qty(Side::Buy), 5);
    EXPECT_EQ(book.resting_qty(Side::Sell), 0);
    EXPECT_EQ(book.resting_order_count(), 1u);

    const CancelResult gone = book.cancel(1);
    EXPECT_EQ(gone.status, CancelStatus::NotFound);
}

TEST(OrderBookTest, CancelRestingOrderRemovesIt) {
    OrderBook book;
    add(book, 7, 1, Side::Buy, Px(100.0), 10);

    const CancelResult result = book.cancel(7);
    EXPECT_EQ(result.status, CancelStatus::Canceled);
    EXPECT_EQ(result.order_id, 7);
    EXPECT_EQ(result.removed_qty, 10);

    EXPECT_TRUE(book.empty());
    EXPECT_EQ(book.best_bid(), std::nullopt);
    EXPECT_EQ(book.resting_qty(Side::Buy), 0);

    // Second cancel finds nothing.
    EXPECT_EQ(book.cancel(7).status, CancelStatus::NotFound);
}

TEST(OrderBookTest, CancelAfterPartialFillRemovesRemainder) {
    OrderBook book;
    add(book, 1, 1, Side::Sell, Px(100.0), 10);
    add(book, 2, 2, Side::Buy, Px(100.0), 4); // sell 1 now rests 6

    const CancelResult result = book.cancel(1);
    EXPECT_EQ(result.status, CancelStatus::Canceled);
    EXPECT_EQ(result.removed_qty, 6);
    EXPECT_TRUE(book.empty());
}

TEST(OrderBookTest, CancelUnknownIdReportsNotFound) {
    OrderBook book;
    const CancelResult result = book.cancel(1234);
    EXPECT_EQ(result.status, CancelStatus::NotFound);
    EXPECT_EQ(result.removed_qty, 0);
}

TEST(OrderBookTest, TradeExecutesAtMakerPrice) {
    OrderBook book;
    // Sell aggresses against stacked bids: 101 then 100 (price-time).
    add(book, 1, 1, Side::Buy, Px(100.0), 10);
    add(book, 2, 2, Side::Buy, Px(101.0), 5);
    const AddResult sell = add(book, 3, 3, Side::Sell, Px(100.0), 20);

    ASSERT_EQ(sell.trades.size(), 2u);
    EXPECT_EQ(sell.trades[0].maker_id, 2); // best bid first
    EXPECT_EQ(sell.trades[0].price, Px(101.0));
    EXPECT_EQ(sell.trades[0].qty, 5);
    EXPECT_EQ(sell.trades[1].maker_id, 1);
    EXPECT_EQ(sell.trades[1].price, Px(100.0));
    EXPECT_EQ(sell.trades[1].qty, 10);

    EXPECT_EQ(sell.filled, 15);
    EXPECT_EQ(sell.remaining, 5); // rests at ask 100
    EXPECT_EQ(book.best_ask(), std::optional<P>(Px(100.0)));
}

// ---------------------------------------------------------------------------
// Phase 2: price-time priority
// ---------------------------------------------------------------------------

TEST(OrderBookTest, TimePriorityWithinSamePriceLevel) {
    OrderBook book;
    add(book, 1, 1, Side::Sell, Px(100.0), 10);
    add(book, 2, 2, Side::Sell, Px(100.0), 10);

    const AddResult buy = book.add(3, 3, Side::Buy, OrderType::Market,
                                   TimeInForce::IOC, P(0), 15);
    ASSERT_EQ(buy.trades.size(), 2u);
    EXPECT_EQ(buy.trades[0].maker_id, 1); // earlier sequence first
    EXPECT_EQ(buy.trades[0].qty, 10);
    EXPECT_EQ(buy.trades[1].maker_id, 2);
    EXPECT_EQ(buy.trades[1].qty, 5);

    EXPECT_EQ(buy.filled, 15);
    EXPECT_EQ(buy.remaining, 0);
    EXPECT_EQ(book.resting_qty(Side::Sell), 5); // second sell rests 5
    EXPECT_EQ(book.resting_order_count(), 1u);
}

TEST(OrderBookTest, PricePriorityBeatsTimePriority) {
    OrderBook book;
    add(book, 1, 1, Side::Sell, Px(101.0), 10); // earlier, worse price
    add(book, 2, 2, Side::Sell, Px(100.0), 10); // later, better price

    const AddResult buy = add(book, 3, 3, Side::Buy, Px(101.0), 15);
    ASSERT_EQ(buy.trades.size(), 2u);
    EXPECT_EQ(buy.trades[0].maker_id, 2); // better price wins
    EXPECT_EQ(buy.trades[0].price, Px(100.0));
    EXPECT_EQ(buy.trades[0].qty, 10);
    EXPECT_EQ(buy.trades[1].maker_id, 1);
    EXPECT_EQ(buy.trades[1].price, Px(101.0));
    EXPECT_EQ(buy.trades[1].qty, 5);

    // The 101 sell had 10 shares; only 5 were taken, so 5 still rest.
    EXPECT_EQ(book.resting_qty(Side::Sell), 5);
    EXPECT_EQ(book.best_ask(), std::optional<P>(Px(101.0)));
    EXPECT_EQ(book.resting_order_count(), 1u);
}

TEST(OrderBookTest, MarketOrderWalksAllLevels) {
    OrderBook book;
    add(book, 1, 1, Side::Sell, Px(100.0), 10);
    add(book, 2, 2, Side::Sell, Px(101.0), 10);
    add(book, 3, 3, Side::Sell, Px(102.5), 10);

    const AddResult buy = book.add(4, 4, Side::Buy, OrderType::Market,
                                   TimeInForce::IOC, P(0), 25);
    ASSERT_EQ(buy.trades.size(), 3u);
    EXPECT_EQ(buy.trades[0].price, Px(100.0));
    EXPECT_EQ(buy.trades[0].qty, 10);
    EXPECT_EQ(buy.trades[1].price, Px(101.0));
    EXPECT_EQ(buy.trades[1].qty, 10);
    EXPECT_EQ(buy.trades[2].price, Px(102.5));
    EXPECT_EQ(buy.trades[2].qty, 5);

    EXPECT_EQ(buy.filled, 25);
    EXPECT_EQ(book.resting_qty(Side::Sell), 5); // 102.5 level rests 5
    EXPECT_EQ(book.best_ask(), std::optional<P>(Px(102.5)));
}

TEST(OrderBookTest, MarketOrderIntoEmptyBookFillsNothing) {
    OrderBook book;
    const AddResult buy = book.add(1, 1, Side::Buy, OrderType::Market,
                                   TimeInForce::IOC, P(0), 10);
    EXPECT_TRUE(buy.accepted);
    EXPECT_EQ(buy.filled, 0);
    EXPECT_EQ(buy.canceled, 10);
    EXPECT_EQ(buy.remaining, 0);
    EXPECT_TRUE(buy.trades.empty());
    EXPECT_TRUE(book.empty());
}

TEST(OrderBookTest, MarketSellOrderConsumesBids) {
    OrderBook book;
    add(book, 1, 1, Side::Buy, Px(100.0), 10);
    const AddResult sell = book.add(2, 2, Side::Sell, OrderType::Market,
                                    TimeInForce::IOC, P(0), 6);
    ASSERT_EQ(sell.trades.size(), 1u);
    EXPECT_EQ(sell.trades[0].maker_id, 1);
    EXPECT_EQ(sell.trades[0].price, Px(100.0));
    EXPECT_EQ(sell.trades[0].qty, 6);
    EXPECT_EQ(sell.filled, 6);
    EXPECT_EQ(sell.canceled, 0);
    EXPECT_EQ(book.resting_qty(Side::Buy), 4);
}

// ---------------------------------------------------------------------------
// Time-in-force semantics
// ---------------------------------------------------------------------------

TEST(OrderBookTest, FokFillsAcrossLevelsAtomically) {
    OrderBook book;
    add(book, 1, 1, Side::Sell, Px(100.0), 5);
    add(book, 2, 2, Side::Sell, Px(101.0), 5);

    const AddResult buy = book.add(3, 3, Side::Buy, OrderType::Limit,
                                   TimeInForce::FOK, Px(101.0), 10);
    EXPECT_TRUE(buy.accepted);
    EXPECT_EQ(buy.filled, 10);
    EXPECT_EQ(buy.remaining, 0);
    EXPECT_EQ(buy.canceled, 0);
    ASSERT_EQ(buy.trades.size(), 2u);
    EXPECT_TRUE(book.empty());
}

TEST(OrderBookTest, FokRejectedLeavesBookUntouched) {
    OrderBook book;
    add(book, 1, 1, Side::Sell, Px(100.0), 5);

    const AddResult buy = book.add(2, 2, Side::Buy, OrderType::Limit,
                                   TimeInForce::FOK, Px(100.0), 10);
    EXPECT_FALSE(buy.accepted);
    EXPECT_EQ(buy.reject_reason, RejectReason::FokNotFillable);
    EXPECT_EQ(buy.canceled, 10);
    EXPECT_EQ(buy.filled, 0);
    EXPECT_TRUE(buy.trades.empty());

    // Book state is identical to before the FOK attempt.
    EXPECT_EQ(book.resting_qty(Side::Sell), 5);
    EXPECT_EQ(book.best_ask(), std::optional<P>(Px(100.0)));
    EXPECT_EQ(book.resting_order_count(), 1u);
}

TEST(OrderBookTest, FokMarketOrderAllOrNothing) {
    OrderBook book;
    add(book, 1, 1, Side::Sell, Px(100.0), 10);
    const AddResult ok = book.add(2, 2, Side::Buy, OrderType::Market,
                                  TimeInForce::FOK, P(0), 10);
    EXPECT_TRUE(ok.accepted);
    EXPECT_EQ(ok.filled, 10);
    EXPECT_TRUE(book.empty());

    const AddResult fail = book.add(3, 3, Side::Buy, OrderType::Market,
                                    TimeInForce::FOK, P(0), 1);
    EXPECT_FALSE(fail.accepted);
    EXPECT_EQ(fail.reject_reason, RejectReason::FokNotFillable);
    EXPECT_TRUE(fail.trades.empty());
}

TEST(OrderBookTest, IocPartialFillCancelsRemainder) {
    OrderBook book;
    add(book, 1, 1, Side::Sell, Px(100.0), 3);

    const AddResult buy = book.add(2, 2, Side::Buy, OrderType::Limit,
                                   TimeInForce::IOC, Px(100.0), 10);
    EXPECT_TRUE(buy.accepted);
    EXPECT_EQ(buy.filled, 3);
    EXPECT_EQ(buy.canceled, 7);
    EXPECT_EQ(buy.remaining, 0);
    ASSERT_EQ(buy.trades.size(), 1u);
    EXPECT_TRUE(book.empty()); // IOC leaves nothing behind
}

TEST(OrderBookTest, IocWithNoFillLeavesNothing) {
    OrderBook book;
    const AddResult buy = book.add(1, 1, Side::Buy, OrderType::Limit,
                                   TimeInForce::IOC, Px(100.0), 5);
    EXPECT_TRUE(buy.accepted);
    EXPECT_EQ(buy.filled, 0);
    EXPECT_EQ(buy.canceled, 5);
    EXPECT_TRUE(book.empty());
}

TEST(OrderBookTest, NoCrossWhenPricesDoNotOverlap) {
    OrderBook book;
    add(book, 1, 1, Side::Buy, Px(99.0), 10);
    add(book, 2, 2, Side::Sell, Px(101.0), 10);
    EXPECT_EQ(book.resting_order_count(), 2u);
    EXPECT_EQ(book.best_bid(), std::optional<P>(Px(99.0)));
    EXPECT_EQ(book.best_ask(), std::optional<P>(Px(101.0)));
}

TEST(OrderBookTest, MultipleLevelsBothSides) {
    OrderBook book;
    for (int i = 0; i < 5; ++i) {
        add(book, static_cast<OrderId>(10 + i), static_cast<Sequence>(10 + i),
            Side::Buy, Px(99.0 - i), 10);
        add(book, static_cast<OrderId>(20 + i), static_cast<Sequence>(20 + i),
            Side::Sell, Px(101.0 + i), 10);
    }
    EXPECT_EQ(book.level_count(Side::Buy), 5u);
    EXPECT_EQ(book.level_count(Side::Sell), 5u);
    EXPECT_EQ(book.best_bid(), std::optional<P>(Px(99.0)));
    EXPECT_EQ(book.best_ask(), std::optional<P>(Px(101.0)));
    EXPECT_EQ(book.resting_order_count(), 10u);
    EXPECT_EQ(book.resting_qty(Side::Buy), 50);
    EXPECT_EQ(book.resting_qty(Side::Sell), 50);
}

TEST(OrderBookTest, ResultInvariantHolds) {
    OrderBook book;
    add(book, 1, 1, Side::Sell, Px(100.0), 10);
    const AddResult buy = add(book, 2, 2, Side::Buy, Px(100.0), 15);
    EXPECT_EQ(buy.total_qty(), 15);
    EXPECT_EQ(buy.filled + buy.remaining + buy.canceled, 15);

    const AddResult ioc = book.add(3, 3, Side::Buy, OrderType::Limit,
                                   TimeInForce::IOC, Px(100.0), 7);
    EXPECT_EQ(ioc.total_qty(), 7);

    const AddResult fok = book.add(4, 4, Side::Buy, OrderType::Limit,
                                   TimeInForce::FOK, Px(100.0), 99);
    EXPECT_EQ(fok.total_qty(), 99);
}

} // namespace
} // namespace exchange
