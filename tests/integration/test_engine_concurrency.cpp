#include <gtest/gtest.h>

#include <atomic>
#include <random>
#include <thread>
#include <vector>

#include "exchange/engine.h"
#include "exchange/fast_order_book.h"
#include "exchange/order_book.h"
#include "exchange/sharded_engine.h"

namespace exchange {
namespace {

constexpr Price Px(double v) { return Price4::from_double(v); }

OrderRequest limit(Side side, const char* symbol, double price,
                   std::uint64_t qty) {
    OrderRequest request;
    request.side = side;
    request.type = OrderType::Limit;
    request.tif = TimeInForce::GTC;
    request.symbol = symbol;
    request.price = Px(price);
    request.qty = qty;
    return request;
}

OrderRequest market(Side side, const char* symbol, std::uint64_t qty) {
    OrderRequest request;
    request.side = side;
    request.type = OrderType::Market;
    request.tif = TimeInForce::IOC;
    request.symbol = symbol;
    request.qty = qty;
    return request;
}

// ---------------------------------------------------------------------------
// Multi-threaded conservation property, parameterized over all four
// engine/book combinations (also run under TSan):
//   submitted == 2 * sum(trade qty) + canceled + resting
// (each trade moves qty from the maker and qty from the taker; see
// test_scenarios.cpp for the derivation). Four threads share three
// symbols, so same-symbol races and cross-symbol parallelism are both
// exercised.
// ---------------------------------------------------------------------------
template <typename Engine>
class EngineConcurrencyTest : public ::testing::Test {};
using EngineTypes = ::testing::Types<MatchingEngine<OrderBook>,
                                     ShardedMatchingEngine<OrderBook>,
                                     MatchingEngine<FastOrderBook>,
                                     ShardedMatchingEngine<FastOrderBook>>;
TYPED_TEST_SUITE(EngineConcurrencyTest, EngineTypes);

TYPED_TEST(EngineConcurrencyTest, ConcurrentSubmissionsPreserveConservation) {
    constexpr int kThreads = 4;
    constexpr int kOpsPerThread = 10'000;
    constexpr std::uint64_t kSeed = 0xBADC0DE;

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

    TypeParam engine(&sink);
    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&, t] {
            std::mt19937_64 rng(kSeed + static_cast<std::uint64_t>(t));
            std::vector<OrderId> mine;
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

    std::uint64_t resting = 0;
    for (const char* symbol : {"AAA", "BBB", "CCC"}) {
        const auto& book = engine.book(symbol);
        const Quantity bid_qty = book.resting_qty(Side::Buy);
        const Quantity ask_qty = book.resting_qty(Side::Sell);
        resting += bid_qty + ask_qty;
        EXPECT_LE(book.resting_order_count(), bid_qty + ask_qty);
    }
    EXPECT_EQ(submitted.load(),
              2 * trade_qty.load() + canceled.load() + resting);
    EXPECT_GT(trade_qty.load(), 0u);
    EXPECT_EQ(engine.order_index_size(),
              engine.book("AAA").resting_order_count() +
                  engine.book("BBB").resting_order_count() +
                  engine.book("CCC").resting_order_count());
}

} // namespace
} // namespace exchange
