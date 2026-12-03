// Micro-benchmarks for the matching engine (Phase 3/5).
// Full workload suite is added in Phase 3; see scripts/run_benchmarks.sh.
#include <benchmark/benchmark.h>

#include "exchange/engine.h"
#include "exchange/order_book.h"

namespace exchange {
namespace {

OrderRequest limit(Side side, const char* symbol, Price price, Quantity qty) {
    OrderRequest request;
    request.side = side;
    request.type = OrderType::Limit;
    request.tif = TimeInForce::GTC;
    request.symbol = symbol;
    request.price = price;
    request.qty = qty;
    return request;
}

static void BM_AddRestingLimit(benchmark::State& state) {
    MatchingEngine<> engine;
    const Price base = Price4::from_double(100.0);
    Price price = base;
    for (auto _ : state) {
        price = (price == base) ? base + 1 : base; // do not cross
        benchmark::DoNotOptimize(
            engine.submit(limit(Side::Buy, "AAPL", price, 1)));
    }
    state.SetItemsProcessed(static_cast<std::int64_t>(state.iterations()));
}
BENCHMARK(BM_AddRestingLimit);

} // namespace
} // namespace exchange

BENCHMARK_MAIN();
