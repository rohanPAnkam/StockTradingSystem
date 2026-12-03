#include <gtest/gtest.h>

#include <optional>

#include "exchange/fast_order_book.h"
#include "exchange/order_book.h"

namespace exchange {
namespace {

using P = Price;
using Q = Quantity;

constexpr Price Px(double v) { return Price4::from_double(v); }

// The full order book test suite runs against both book implementations:
// the reference book (std containers) and the Phase 3 optimized book
// (arena + intrusive lists). They must be behaviorally identical.
template <typename Book>
class OrderBookTest : public ::testing::Test {};

using BookTypes = ::testing::Types<OrderBook, FastOrderBook>;
TYPED_TEST_SUITE(OrderBookTest, BookTypes);

// Convenience: submit a GTC limit order with explicit id/sequence.
template <typename Book>
AddResult add(Book& book, OrderId id, Sequence seq, Side side, Price price,
              Quantity qty) {
    return book.add(id, seq, side, OrderType::Limit, TimeInForce::GTC, price,
                    qty);
}

// ---------------------------------------------------------------------------
// Phase 1: order management (resting, partial fills, cancellation)
// ---------------------------------------------------------------------------

TYPED_TEST(OrderBookTest, LimitOrdersRestWhenNotCrossing) {
    TypeParam book;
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

TYPED_TEST(OrderBookTest, EqualPriceLimitFullyMatches) {
    TypeParam book;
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

TYPED_TEST(OrderBookTest, PartialFillRestsUnfilledRemainder) {
    TypeParam book;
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

TYPED_TEST(OrderBookTest, CancelRestingOrderRemovesIt) {
    TypeParam book;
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

TYPED_TEST(OrderBookTest, CancelAfterPartialFillRemovesRemainder) {
    TypeParam book;
    add(book, 1, 1, Side::Sell, Px(100.0), 10);
    add(book, 2, 2, Side::Buy, Px(100.0), 4); // sell 1 now rests 6

    const CancelResult result = book.cancel(1);
    EXPECT_EQ(result.status, CancelStatus::Canceled);
    EXPECT_EQ(result.removed_qty, 6);
    EXPECT_TRUE(book.empty());
}

TYPED_TEST(OrderBookTest, CancelUnknownIdReportsNotFound) {
    TypeParam book;
    const CancelResult result = book.cancel(1234);
    EXPECT_EQ(result.status, CancelStatus::NotFound);
    EXPECT_EQ(result.removed_qty, 0);
}

TYPED_TEST(OrderBookTest, TradeExecutesAtMakerPrice) {
    TypeParam book;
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

TYPED_TEST(OrderBookTest, TimePriorityWithinSamePriceLevel) {
    TypeParam book;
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

TYPED_TEST(OrderBookTest, PricePriorityBeatsTimePriority) {
    TypeParam book;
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

TYPED_TEST(OrderBookTest, MarketOrderWalksAllLevels) {
    TypeParam book;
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

TYPED_TEST(OrderBookTest, MarketOrderIntoEmptyBookFillsNothing) {
    TypeParam book;
    const AddResult buy = book.add(1, 1, Side::Buy, OrderType::Market,
                                   TimeInForce::IOC, P(0), 10);
    EXPECT_TRUE(buy.accepted);
    EXPECT_EQ(buy.filled, 0);
    EXPECT_EQ(buy.canceled, 10);
    EXPECT_EQ(buy.remaining, 0);
    EXPECT_TRUE(buy.trades.empty());
    EXPECT_TRUE(book.empty());
}

TYPED_TEST(OrderBookTest, MarketSellOrderConsumesBids) {
    TypeParam book;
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

TYPED_TEST(OrderBookTest, FokFillsAcrossLevelsAtomically) {
    TypeParam book;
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

TYPED_TEST(OrderBookTest, FokRejectedLeavesBookUntouched) {
    TypeParam book;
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

TYPED_TEST(OrderBookTest, FokMarketOrderAllOrNothing) {
    TypeParam book;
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

TYPED_TEST(OrderBookTest, IocPartialFillCancelsRemainder) {
    TypeParam book;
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

TYPED_TEST(OrderBookTest, IocWithNoFillLeavesNothing) {
    TypeParam book;
    const AddResult buy = book.add(1, 1, Side::Buy, OrderType::Limit,
                                   TimeInForce::IOC, Px(100.0), 5);
    EXPECT_TRUE(buy.accepted);
    EXPECT_EQ(buy.filled, 0);
    EXPECT_EQ(buy.canceled, 5);
    EXPECT_TRUE(book.empty());
}

TYPED_TEST(OrderBookTest, NoCrossWhenPricesDoNotOverlap) {
    TypeParam book;
    add(book, 1, 1, Side::Buy, Px(99.0), 10);
    add(book, 2, 2, Side::Sell, Px(101.0), 10);
    EXPECT_EQ(book.resting_order_count(), 2u);
    EXPECT_EQ(book.best_bid(), std::optional<P>(Px(99.0)));
    EXPECT_EQ(book.best_ask(), std::optional<P>(Px(101.0)));
}

TYPED_TEST(OrderBookTest, MultipleLevelsBothSides) {
    TypeParam book;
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

TYPED_TEST(OrderBookTest, ResultInvariantHolds) {
    TypeParam book;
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
