#include <gtest/gtest.h>

#include <atomic>
#include <random>
#include <thread>
#include <vector>

#include "exchange/engine.h"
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

struct Ledger : ITradeSink {
    std::vector<Trade> trades;
    void on_trade(SymbolIndex, const Trade& trade) override {
        trades.push_back(trade);
    }
};

// ---------------------------------------------------------------------------
// Golden scenario: a deterministic multi-trader, multi-symbol session with a
// hand-computed execution ledger.
//
// AAPL (symbol 0):
//   id 1: sell 100 x 10  (rests)
//   id 2: sell 101 x 5   (rests)
//   id 3: buy  101 x 8   -> fills id1 8 @100                 (1 trade)
//   id 4: buy  MKT x 5   -> fills id1 2 @100, id2 3 @101     (2 trades)
//   cancel id 2          -> removes remaining 2
// MSFT (symbol 1):
//   id 5: buy  200 x 10  (rests)
//   id 6: sell 201 x 10  (rests; 201 > 200, no cross)
//   id 7: buy  MKT x 15 FOK -> rejected (fillable 10 < 15, no trades);
//                              the id is still consumed (audit trail)
//   id 8: sell 200 x 12  -> fills id5 10 @200, rests 2 @200  (1 trade)
//   cancel id 8          -> removes remaining 2
//   cancel id 6          -> removes untouched 10 (never matched)
// ---------------------------------------------------------------------------
TEST(IntegrationTest, GoldenScenarioProducesExactLedger) {
    Ledger ledger;
    MatchingEngine<> engine(&ledger);

    // --- AAPL ---
    engine.submit(limit(Side::Sell, "AAPL", 100.0, 10)); // id 1
    engine.submit(limit(Side::Sell, "AAPL", 101.0, 5));  // id 2
    const AddResult buy8 = engine.submit(limit(Side::Buy, "AAPL", 101.0, 8));
    const AddResult buy5 = engine.submit(market(Side::Buy, "AAPL", 5));
    const CancelResult cancel2 = engine.cancel(2);

    EXPECT_EQ(buy8.filled, 8);    // best ask (100) first
    EXPECT_EQ(buy8.remaining, 0);
    EXPECT_EQ(buy5.filled, 5);    // sweeps 100 then 101
    EXPECT_EQ(cancel2.status, CancelStatus::Canceled);
    EXPECT_EQ(cancel2.removed_qty, 2);
    EXPECT_TRUE(engine.book("AAPL").empty());

    // --- MSFT ---
    engine.submit(limit(Side::Buy, "MSFT", 200.0, 10));  // id 5
    engine.submit(limit(Side::Sell, "MSFT", 201.0, 10)); // id 6
    const AddResult fok = engine.submit(
        market(Side::Buy, "MSFT", 15, TimeInForce::FOK)); // id 7
    EXPECT_FALSE(fok.accepted);
    EXPECT_EQ(fok.reject_reason, RejectReason::FokNotFillable);
    const AddResult sell12 =
        engine.submit(limit(Side::Sell, "MSFT", 200.0, 12)); // id 8
    const CancelResult cancel8 = engine.cancel(8);

    EXPECT_EQ(sell12.filled, 10);
    EXPECT_EQ(sell12.remaining, 2);
    EXPECT_EQ(cancel8.status, CancelStatus::Canceled);
    EXPECT_EQ(cancel8.removed_qty, 2);

    // The 201 ask was never matched; cancel it to drain the book.
    const CancelResult cancel6 = engine.cancel(6);
    EXPECT_EQ(cancel6.status, CancelStatus::Canceled);
    EXPECT_EQ(cancel6.removed_qty, 10);
    EXPECT_TRUE(engine.book("MSFT").empty());

    // --- Hand-computed ledger, in execution order ---
    const std::vector<Trade> expected = {
        // taker = id 3 (buy limit 101 x 8)
        Trade{/*maker*/ 1, /*taker*/ 3, Px(100.0), 8, Side::Buy},
        // taker = id 4 (market buy 5)
        Trade{/*maker*/ 1, /*taker*/ 4, Px(100.0), 2, Side::Buy},
        Trade{/*maker*/ 2, /*taker*/ 4, Px(101.0), 3, Side::Buy},
        // taker = id 8 (sell limit 200 x 12)
        Trade{/*maker*/ 5, /*taker*/ 8, Px(200.0), 10, Side::Sell},
    };

    ASSERT_EQ(ledger.trades.size(), expected.size());
    for (std::size_t i = 0; i < expected.size(); ++i) {
        EXPECT_EQ(ledger.trades[i].maker_id, expected[i].maker_id) << "i=" << i;
        EXPECT_EQ(ledger.trades[i].taker_id, expected[i].taker_id) << "i=" << i;
        EXPECT_EQ(ledger.trades[i].price, expected[i].price) << "i=" << i;
        EXPECT_EQ(ledger.trades[i].qty, expected[i].qty) << "i=" << i;
        EXPECT_EQ(ledger.trades[i].taker_side, expected[i].taker_side)
            << "i=" << i;
    }

    EXPECT_EQ(engine.last_order_id(), 8);
}

// ---------------------------------------------------------------------------
// Concurrency smoke test: threads submit and cancel against a shared engine
// while global conservation holds. Also run under ThreadSanitizer
// (CMakePresets.json "tsan").
//
// Conservation invariant: every accepted share ends up exactly once as
//   - executed from the submitting order's perspective (its own filled qty),
//   - executed as a resting maker (its remaining qty matched away later),
//   - canceled (IOC remainder or explicit cancel), or
//   - still resting.
// Each trade moves `qty` from the maker and `qty` from the taker, so
// executed shares total 2 * sum(trade qty):
//
//   submitted == 2 * sum(trade qty) + canceled + resting
// ---------------------------------------------------------------------------
TEST(IntegrationTest, ConcurrentSubmissionsPreserveBookInvariants) {
    constexpr int kThreads = 4;
    constexpr int kOpsPerThread = 20'000;
    constexpr std::uint64_t kSeed = 0xC0FFEE;

    std::atomic<std::uint64_t> submitted{0};
    std::atomic<std::uint64_t> trade_qty{0};
    std::atomic<std::uint64_t> canceled{0};

    struct CountingSink : ITradeSink {
        std::atomic<std::uint64_t>& total;
        explicit CountingSink(std::atomic<std::uint64_t>& t) : total(t) {}
        void on_trade(SymbolIndex, const Trade& trade) override {
            total.fetch_add(trade.qty, std::memory_order_relaxed);
        }
    } sink{trade_qty};

    MatchingEngine<> engine(&sink);

    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&, t] {
            std::mt19937_64 rng(kSeed + static_cast<std::uint64_t>(t));
            std::vector<OrderId> mine; // resting orders owned by this thread
            const char* symbols[3] = {"AAA", "BBB", "CCC"};

            for (int i = 0; i < kOpsPerThread; ++i) {
                const bool is_cancel = (rng() % 10) < 2 && !mine.empty();
                if (is_cancel) {
                    const std::size_t pick =
                        static_cast<std::size_t>(rng() % mine.size());
                    const CancelResult result = engine.cancel(mine[pick]);
                    if (result.status == CancelStatus::Canceled) {
                        canceled.fetch_add(result.removed_qty,
                                           std::memory_order_relaxed);
                        mine[pick] = mine.back();
                        mine.pop_back();
                    }
                    continue;
                }

                const char* symbol = symbols[rng() % 3];
                const Side side = (rng() & 1u) != 0 ? Side::Sell : Side::Buy;
                const double price = 100.0 + static_cast<double>(rng() % 100);
                const std::uint64_t qty = 1 + rng() % 50;
                const bool is_market = (rng() % 10) < 1;

                const AddResult result =
                    is_market
                        ? engine.submit(market(side, symbol, qty))
                        : engine.submit(limit(side, symbol, price, qty));

                if (result.accepted) {
                    submitted.fetch_add(qty, std::memory_order_relaxed);
                    canceled.fetch_add(result.canceled,
                                       std::memory_order_relaxed);
                    if (result.remaining > 0) {
                        mine.push_back(result.order_id);
                    }
                }
            }

            // Clean up: cancel whatever this thread still has resting.
            for (OrderId id : mine) {
                const CancelResult result = engine.cancel(id);
                if (result.status == CancelStatus::Canceled) {
                    canceled.fetch_add(result.removed_qty,
                                       std::memory_order_relaxed);
                }
            }
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }

    // Conservation: submitted == 2 * trade qty + canceled + resting.
    std::uint64_t resting = 0;
    for (const char* symbol : {"AAA", "BBB", "CCC"}) {
        const auto& book = engine.book(symbol);
        const Quantity bid_qty = book.resting_qty(Side::Buy);
        const Quantity ask_qty = book.resting_qty(Side::Sell);
        resting += bid_qty + ask_qty;
        // Every resting order carries at least one share.
        EXPECT_LE(book.resting_order_count(), bid_qty + ask_qty);
    }
    EXPECT_EQ(submitted.load(),
              2 * trade_qty.load() + canceled.load() + resting);
    EXPECT_GT(trade_qty.load(), 0u); // the workload must actually cross
}

} // namespace
} // namespace exchange
