#include <gtest/gtest.h>

#include <vector>

#include "exchange/engine.h"
#include "exchange/fast_order_book.h"
#include "exchange/order_book.h"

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

// Records (symbol_index, trade) pairs delivered by the engine.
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

TEST(EngineTest, AssignsMonotonicOrderIds) {
    MatchingEngine<> engine;
    engine.submit(limit(Side::Buy, "AAPL", 100.0, 5));
    engine.submit(limit(Side::Sell, "AAPL", 101.0, 5));
    EXPECT_EQ(engine.last_order_id(), 2);
}

TEST(EngineTest, SymbolsHaveIsolatedBooks) {
    MatchingEngine<> engine;
    const AddResult a = engine.submit(limit(Side::Buy, "AAPL", 100.0, 5));
    const AddResult m = engine.submit(limit(Side::Sell, "MSFT", 100.0, 5));

    EXPECT_TRUE(a.accepted);
    EXPECT_TRUE(m.accepted);
    EXPECT_EQ(engine.book_count(), 2u);
    EXPECT_TRUE(engine.has_symbol("AAPL"));
    EXPECT_TRUE(engine.has_symbol("MSFT"));
    EXPECT_FALSE(engine.has_symbol("TSLA"));

    // Identical orders on different symbols must not cross.
    EXPECT_EQ(engine.book("AAPL").resting_order_count(), 1u);
    EXPECT_EQ(engine.book("MSFT").resting_order_count(), 1u);
    EXPECT_TRUE(a.trades.empty());
    EXPECT_TRUE(m.trades.empty());
}

TEST(EngineTest, CancelRoutesToCorrectSymbol) {
    MatchingEngine<> engine;
    const AddResult aapl = engine.submit(limit(Side::Buy, "AAPL", 100.0, 5));
    const AddResult msft = engine.submit(limit(Side::Buy, "MSFT", 100.0, 7));

    const CancelResult canceled = engine.cancel(msft.order_id);
    EXPECT_EQ(canceled.status, CancelStatus::Canceled);
    EXPECT_EQ(canceled.removed_qty, 7);

    EXPECT_TRUE(engine.book("MSFT").empty());
    EXPECT_EQ(engine.book("AAPL").resting_order_count(), 1u);

    // Canceling the same id again reports NotFound.
    EXPECT_EQ(engine.cancel(msft.order_id).status, CancelStatus::NotFound);

    // The AAPL order survives the MSFT cancellation untouched.
    EXPECT_EQ(engine.book("AAPL").resting_qty(Side::Buy), 5);
    (void)aapl;
}

TEST(EngineTest, TradeSinkReceivesSymbolIndexAndTrades) {
    RecordingSink sink;
    MatchingEngine<> engine(&sink);

    engine.submit(limit(Side::Sell, "AAPL", 100.0, 10));
    engine.submit(limit(Side::Sell, "MSFT", 200.0, 5));
    engine.submit(market(Side::Buy, "MSFT", 5)); // crosses only MSFT

    ASSERT_EQ(sink.entries.size(), 1u);
    EXPECT_EQ(sink.entries[0].symbol_index, engine.symbol_index("MSFT"));
    EXPECT_EQ(sink.entries[0].trade.price, Px(200.0));
    EXPECT_EQ(sink.entries[0].trade.qty, 5);

    // AAPL untouched.
    EXPECT_EQ(engine.book("AAPL").resting_qty(Side::Sell), 10);
}

TEST(EngineTest, RejectsInvalidRequestsWithoutConsumingIds) {
    MatchingEngine<> engine;

    OrderRequest zero_qty = limit(Side::Buy, "AAPL", 100.0, 0);
    const AddResult r1 = engine.submit(zero_qty);
    EXPECT_FALSE(r1.accepted);
    EXPECT_EQ(r1.reject_reason, RejectReason::InvalidQuantity);

    OrderRequest bad_price = limit(Side::Buy, "AAPL", -3.0, 5);
    const AddResult r2 = engine.submit(bad_price);
    EXPECT_FALSE(r2.accepted);
    EXPECT_EQ(r2.reject_reason, RejectReason::InvalidPrice);

    OrderRequest market_gtc = market(Side::Buy, "AAPL", 5, TimeInForce::GTC);
    const AddResult r3 = engine.submit(market_gtc);
    EXPECT_FALSE(r3.accepted);
    EXPECT_EQ(r3.reject_reason, RejectReason::InvalidTimeInForce);

    EXPECT_EQ(engine.last_order_id(), 0);
    EXPECT_EQ(engine.last_sequence(), 0);
}

TEST(EngineTest, FokRejectionDoesNotEmitTrades) {
    RecordingSink sink;
    MatchingEngine<> engine(&sink);

    engine.submit(limit(Side::Sell, "AAPL", 100.0, 5));
    const AddResult result =
        engine.submit(limit(Side::Buy, "AAPL", 100.0, 10, TimeInForce::FOK));

    EXPECT_FALSE(result.accepted);
    EXPECT_EQ(result.reject_reason, RejectReason::FokNotFillable);
    EXPECT_TRUE(sink.entries.empty());
    EXPECT_EQ(engine.book("AAPL").resting_qty(Side::Sell), 5);
}

TEST(EngineTest, MultiLevelMarketOrderDeliversAllTrades) {
    RecordingSink sink;
    MatchingEngine<> engine(&sink);

    engine.submit(limit(Side::Sell, "AAPL", 100.0, 10));
    engine.submit(limit(Side::Sell, "AAPL", 101.0, 10));
    const AddResult buy = engine.submit(market(Side::Buy, "AAPL", 15));

    EXPECT_EQ(buy.filled, 15);
    ASSERT_EQ(sink.entries.size(), 2u);
    EXPECT_EQ(sink.entries[0].trade.price, Px(100.0)); // best price first
    EXPECT_EQ(sink.entries[1].trade.price, Px(101.0));
}

TEST(EngineTest, FullRoundTripThroughEngine) {
    MatchingEngine<> engine;
    const AddResult sell = engine.submit(limit(Side::Sell, "TSLA", 250.0, 10));
    const AddResult buy = engine.submit(limit(Side::Buy, "TSLA", 250.0, 10));

    ASSERT_EQ(buy.trades.size(), 1u);
    EXPECT_EQ(buy.trades[0].maker_id, sell.order_id);
    EXPECT_EQ(buy.trades[0].taker_id, buy.order_id);
    EXPECT_EQ(buy.trades[0].price, Px(250.0));
    EXPECT_TRUE(engine.book("TSLA").empty());
}

TEST(EngineTest, WorksWithOptimizedFastOrderBook) {
    MatchingEngine<FastOrderBook> engine;

    const AddResult sell = engine.submit(limit(Side::Sell, "TSLA", 250.0, 10));
    const AddResult buy = engine.submit(limit(Side::Buy, "TSLA", 250.0, 10));
    ASSERT_EQ(buy.trades.size(), 1u);
    EXPECT_EQ(buy.trades[0].maker_id, sell.order_id);
    EXPECT_EQ(buy.trades[0].price, Px(250.0));
    EXPECT_TRUE(engine.book("TSLA").empty());

    // Resting + cancel through the optimized book.
    const AddResult rest = engine.submit(limit(Side::Buy, "AAPL", 100.0, 5));
    EXPECT_EQ(rest.remaining, 5);
    EXPECT_EQ(engine.book("AAPL").best_bid(), std::optional<Price>(Px(100.0)));
    const CancelResult canceled = engine.cancel(rest.order_id);
    EXPECT_EQ(canceled.status, CancelStatus::Canceled);
    EXPECT_EQ(canceled.removed_qty, 5);
    EXPECT_TRUE(engine.book("AAPL").empty());
}

} // namespace
} // namespace exchange
