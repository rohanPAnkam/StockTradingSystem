#include <gtest/gtest.h>

#include <vector>

#include "exchange/engine.h"
#include "exchange/fast_order_book.h"
#include "exchange/order_book.h"
#include "exchange/sharded_engine.h"

namespace exchange {
namespace {

constexpr Price Px(double v) { return Price4::from_double(v); }

OrderRequest limit(Side side, const char* symbol, double price,
                   std::uint64_t qty, TimeInForce tif = TimeInForce::GTC) {
    OrderRequest request;
    request.side = side;
    request.type = OrderType::Limit;
    request.tif = tif;
    request.symbol = symbol;
    request.price = Px(price);
    request.qty = qty;
    return request;
}

OrderRequest market(Side side, const char* symbol, std::uint64_t qty,
                    TimeInForce tif = TimeInForce::IOC) {
    OrderRequest request;
    request.side = side;
    request.type = OrderType::Market;
    request.tif = tif;
    request.symbol = symbol;
    request.qty = qty;
    return request;
}

struct RecordingSink : ITradeSink {
    struct Entry {
        SymbolIndex symbol_index{};
        Trade trade{};
    };
    std::vector<Entry> entries;
    void on_trade(SymbolIndex symbol_index, const Trade& trade) override {
        entries.push_back(Entry{symbol_index, trade});
    }
};

// ---------------------------------------------------------------------------
// The same behavioral contract must hold for every engine/book combination:
// the global-lock engine and the sharded engine, each over the reference
// book and the optimized book.
// ---------------------------------------------------------------------------
template <typename Engine>
class EngineBehaviorTest : public ::testing::Test {};
using EngineTypes = ::testing::Types<MatchingEngine<OrderBook>,
                                     ShardedMatchingEngine<OrderBook>,
                                     MatchingEngine<FastOrderBook>,
                                     ShardedMatchingEngine<FastOrderBook>>;
TYPED_TEST_SUITE(EngineBehaviorTest, EngineTypes);

TYPED_TEST(EngineBehaviorTest, AssignsMonotonicOrderIds) {
    TypeParam engine;
    engine.submit(limit(Side::Buy, "AAPL", 100.0, 5));
    engine.submit(limit(Side::Sell, "AAPL", 101.0, 5));
    EXPECT_EQ(engine.last_order_id(), 2);
}

TYPED_TEST(EngineBehaviorTest, SymbolsHaveIsolatedBooks) {
    TypeParam engine;
    const AddResult a = engine.submit(limit(Side::Buy, "AAPL", 100.0, 5));
    const AddResult m = engine.submit(limit(Side::Sell, "MSFT", 100.0, 5));
    EXPECT_TRUE(a.accepted);
    EXPECT_TRUE(m.accepted);
    EXPECT_EQ(engine.book_count(), 2u);
    EXPECT_EQ(engine.book("AAPL").resting_order_count(), 1u);
    EXPECT_EQ(engine.book("MSFT").resting_order_count(), 1u);
    EXPECT_TRUE(a.trades.empty());
    EXPECT_TRUE(m.trades.empty());
}

TYPED_TEST(EngineBehaviorTest, CancelRoutesToCorrectSymbol) {
    TypeParam engine;
    const AddResult aapl = engine.submit(limit(Side::Buy, "AAPL", 100.0, 5));
    const AddResult msft = engine.submit(limit(Side::Buy, "MSFT", 100.0, 7));

    const CancelResult canceled = engine.cancel(msft.order_id);
    EXPECT_EQ(canceled.status, CancelStatus::Canceled);
    EXPECT_EQ(canceled.removed_qty, 7u);
    EXPECT_TRUE(engine.book("MSFT").empty());
    EXPECT_EQ(engine.book("AAPL").resting_order_count(), 1u);
    EXPECT_EQ(engine.cancel(msft.order_id).status, CancelStatus::NotFound);
    EXPECT_EQ(engine.book("AAPL").resting_qty(Side::Buy), 5u);
    (void)aapl;
}

TYPED_TEST(EngineBehaviorTest, TradeSinkReceivesSymbolIndexAndTrades) {
    RecordingSink sink;
    TypeParam engine(&sink);

    engine.submit(limit(Side::Sell, "AAPL", 100.0, 10));
    engine.submit(limit(Side::Sell, "MSFT", 200.0, 5));
    engine.submit(market(Side::Buy, "MSFT", 5));

    ASSERT_EQ(sink.entries.size(), 1u);
    EXPECT_EQ(sink.entries[0].symbol_index, engine.symbol_index("MSFT"));
    EXPECT_EQ(sink.entries[0].trade.price, Px(200.0));
    EXPECT_EQ(sink.entries[0].trade.qty, 5u);
    EXPECT_EQ(engine.book("AAPL").resting_qty(Side::Sell), 10u);
}

TYPED_TEST(EngineBehaviorTest, RejectsInvalidRequestsWithoutConsumingIds) {
    TypeParam engine;
    EXPECT_FALSE(engine.submit(limit(Side::Buy, "AAPL", 100.0, 0)).accepted);
    EXPECT_FALSE(engine.submit(limit(Side::Buy, "AAPL", -3.0, 5)).accepted);
    EXPECT_FALSE(
        engine.submit(market(Side::Buy, "AAPL", 5, TimeInForce::GTC)).accepted);
    EXPECT_EQ(engine.last_order_id(), 0);
}

TYPED_TEST(EngineBehaviorTest, FokRejectionDoesNotEmitTrades) {
    RecordingSink sink;
    TypeParam engine(&sink);
    engine.submit(limit(Side::Sell, "AAPL", 100.0, 5));
    const AddResult result =
        engine.submit(limit(Side::Buy, "AAPL", 100.0, 10, TimeInForce::FOK));
    EXPECT_FALSE(result.accepted);
    EXPECT_EQ(result.reject_reason, RejectReason::FokNotFillable);
    EXPECT_TRUE(sink.entries.empty());
    EXPECT_EQ(engine.book("AAPL").resting_qty(Side::Sell), 5u);
}

TYPED_TEST(EngineBehaviorTest, MultiLevelMarketOrderDeliversAllTrades) {
    RecordingSink sink;
    TypeParam engine(&sink);
    engine.submit(limit(Side::Sell, "AAPL", 100.0, 10));
    engine.submit(limit(Side::Sell, "AAPL", 101.0, 10));
    const AddResult buy = engine.submit(market(Side::Buy, "AAPL", 15));
    EXPECT_EQ(buy.filled, 15u);
    ASSERT_EQ(sink.entries.size(), 2u);
    EXPECT_EQ(sink.entries[0].trade.price, Px(100.0)); // best price first
    EXPECT_EQ(sink.entries[1].trade.price, Px(101.0));
}

TYPED_TEST(EngineBehaviorTest, FullRoundTrip) {
    TypeParam engine;
    const AddResult sell = engine.submit(limit(Side::Sell, "TSLA", 250.0, 10));
    const AddResult buy = engine.submit(limit(Side::Buy, "TSLA", 250.0, 10));
    ASSERT_EQ(buy.trades.size(), 1u);
    EXPECT_EQ(buy.trades[0].maker_id, sell.order_id);
    EXPECT_EQ(buy.trades[0].taker_id, buy.order_id);
    EXPECT_EQ(buy.trades[0].price, Px(250.0));
    EXPECT_TRUE(engine.book("TSLA").empty());
}

TYPED_TEST(EngineBehaviorTest, OrderIndexLifecycle) {
    TypeParam engine;

    // Rest -> index -> cancel removes entry.
    const AddResult rest = engine.submit(limit(Side::Buy, "AAPL", 100.0, 5));
    EXPECT_EQ(engine.order_index_size(), 1u);
    EXPECT_EQ(engine.cancel(rest.order_id).status, CancelStatus::Canceled);
    EXPECT_EQ(engine.order_index_size(), 0u);

    // Maker fully consumed -> entry pruned via depleted_makers.
    const AddResult maker =
        engine.submit(limit(Side::Sell, "AAPL", 100.0, 10));
    EXPECT_EQ(engine.order_index_size(), 1u);
    const AddResult taker = engine.submit(limit(Side::Buy, "AAPL", 100.0, 10));
    ASSERT_EQ(taker.depleted_makers.size(), 1u);
    EXPECT_EQ(taker.depleted_makers[0], maker.order_id);
    EXPECT_EQ(engine.order_index_size(), 0u);
    EXPECT_EQ(engine.cancel(maker.order_id).status, CancelStatus::NotFound);

    // Partial fill keeps the entry until cancel.
    const AddResult maker2 =
        engine.submit(limit(Side::Sell, "AAPL", 100.0, 10));
    engine.submit(limit(Side::Buy, "AAPL", 100.0, 4));
    EXPECT_EQ(engine.order_index_size(), 1u);
    const CancelResult canceled = engine.cancel(maker2.order_id);
    EXPECT_EQ(canceled.status, CancelStatus::Canceled);
    EXPECT_EQ(canceled.removed_qty, 6u);
    EXPECT_EQ(engine.order_index_size(), 0u);

    // IOC/market orders never rest and are never indexed.
    engine.submit(limit(Side::Sell, "MSFT", 200.0, 5));
    engine.submit(limit(Side::Buy, "MSFT", 200.0, 9, TimeInForce::IOC));
    EXPECT_EQ(engine.order_index_size(), 0u);
}

// The sharded engine must also route ensure_symbol correctly.
TYPED_TEST(EngineBehaviorTest, EnsureSymbolIsStable) {
    TypeParam engine;
    const SymbolIndex first = engine.ensure_symbol("AAPL");
    EXPECT_EQ(engine.ensure_symbol("AAPL"), first);
    EXPECT_TRUE(engine.has_symbol("AAPL"));
    EXPECT_EQ(engine.symbol_index("AAPL"), first);
}

} // namespace
} // namespace exchange
