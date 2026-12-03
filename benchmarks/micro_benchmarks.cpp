// Micro-benchmarks for the matching engine (Phase 3/5).
//
// Every benchmark runs a steady-state workload (see workload.h) against a
// matching engine; each measured iteration performs exactly one operation
// (add/cancel/market/mixed) while refills happen outside the timing region.
//
// Instrumentation: the loop uses Google Benchmark's manual timing
// (UseManualTime + SetIterationTime) around exactly the engine call, with
// the same steady_clock as tools/latency_bench.cpp. This makes the ns/op
// here directly comparable to the latency harness instead of measuring
// PauseTiming()/ResumeTiming() harness overhead (see
// docs/audit-report.md section 5).
//
// Each workload is benchmarked against the reference book (std containers)
// and the optimized Phase 3 book (arena + intrusive lists), plus contention
// scaling from 1 to 8 threads on the shared engine lock.
//
// Run:
//   ./micro_benchmarks --benchmark_format=json --benchmark_out=results.json
// See scripts/run_benchmarks.sh for the full pipeline.
#include <benchmark/benchmark.h>

#include <chrono>
#include <string>

#include "exchange/engine.h"
#include "exchange/fast_order_book.h"
#include "exchange/order_book.h"

#include "workload.h"

namespace exchange::bench {
namespace {

using Clock = std::chrono::steady_clock;

// Shared steady-state driver: one measured engine call per iteration,
// manual timing, upkeep outside the timed region.
template <typename Book>
static void run_steady_state(benchmark::State& state,
                             MatchingEngine<Book>& engine,
                             Workload<Book>& workload,
                             const std::string& symbol) {
    for (auto _ : state) {
        state.PauseTiming();
        if (workload.upkeep_due()) {
            workload.upkeep(engine, symbol);
        }
        state.ResumeTiming();

        const auto before = Clock::now();
        workload.step(engine, symbol);
        const auto after = Clock::now();

        state.SetIterationTime(
            static_cast<double>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    after - before)
                    .count()) /
            1e9);
    }
    state.SetItemsProcessed(static_cast<std::int64_t>(state.iterations()));
}

// ---------------------------------------------------------------------------
// Steady-state single-threaded workloads, parameterized by depth.
// ---------------------------------------------------------------------------
template <typename Book>
static void BM_AddCross(benchmark::State& state) {
    const std::size_t depth = static_cast<std::size_t>(state.range(0));
    MatchingEngine<Book> engine;
    Workload<Book> workload(Workload<Book>::Mode::AddCross, depth, 0xADD);
    workload.build(engine, "SYM");
    run_steady_state(state, engine, workload, "SYM");
}

template <typename Book>
static void BM_AddResting(benchmark::State& state) {
    const std::size_t depth = static_cast<std::size_t>(state.range(0));
    MatchingEngine<Book> engine;
    Workload<Book> workload(Workload<Book>::Mode::AddResting, depth, 0xAD);
    workload.build(engine, "SYM");
    run_steady_state(state, engine, workload, "SYM");
}

template <typename Book>
static void BM_MarketSweep(benchmark::State& state) {
    const std::size_t depth = static_cast<std::size_t>(state.range(0));
    MatchingEngine<Book> engine;
    Workload<Book> workload(Workload<Book>::Mode::MarketSweep, depth, 0xAAA);
    workload.build(engine, "SYM");
    run_steady_state(state, engine, workload, "SYM");
}

template <typename Book>
static void BM_Cancel(benchmark::State& state) {
    const std::size_t depth = static_cast<std::size_t>(state.range(0));
    MatchingEngine<Book> engine;
    Workload<Book> workload(Workload<Book>::Mode::Cancel, depth, 0xC0FFEE);
    workload.build(engine, "SYM");
    run_steady_state(state, engine, workload, "SYM");
}

template <typename Book>
static void BM_Mixed(benchmark::State& state) {
    const std::size_t depth = static_cast<std::size_t>(state.range(0));
    MatchingEngine<Book> engine;
    Workload<Book> workload(Workload<Book>::Mode::Mixed, depth, 0xF00D);
    workload.build(engine, "SYM");
    run_steady_state(state, engine, workload, "SYM");
}

// ---------------------------------------------------------------------------
// Contention scaling: each thread drives its own symbol through the shared
// engine, so the only cross-thread interaction is the engine lock.
// ---------------------------------------------------------------------------
template <typename Book>
static void BM_ContentionAddCross(benchmark::State& state) {
    const std::size_t depth = static_cast<std::size_t>(state.range(0));
    const int thread = state.thread_index();
    MatchingEngine<Book> engine; // shared by all threads of this run
    const std::string symbol = "SYM" + std::to_string(thread);
    Workload<Book> workload(Workload<Book>::Mode::AddCross, depth,
                            0x5EED + static_cast<std::uint64_t>(thread));
    workload.build(engine, symbol);
    run_steady_state(state, engine, workload, symbol);
}

// ---------------------------------------------------------------------------
// Registration: reference vs optimized, at increasing depths.
// ---------------------------------------------------------------------------
#define BENCH_WORKLOAD(fn, book, label)                              \
    BENCHMARK_TEMPLATE(fn, book)                                     \
        ->UseManualTime()                                           \
        ->Arg(1)                                                     \
        ->Arg(10)                                                    \
        ->Arg(100)                                                   \
        ->Arg(1000)                                                  \
        ->Arg(10000)                                                 \
        ->Name(#fn "/" label)

BENCH_WORKLOAD(BM_AddCross, OrderBook, "reference");
BENCH_WORKLOAD(BM_AddCross, FastOrderBook, "optimized");
BENCH_WORKLOAD(BM_AddResting, OrderBook, "reference");
BENCH_WORKLOAD(BM_AddResting, FastOrderBook, "optimized");
BENCH_WORKLOAD(BM_MarketSweep, OrderBook, "reference");
BENCH_WORKLOAD(BM_MarketSweep, FastOrderBook, "optimized");
BENCH_WORKLOAD(BM_Cancel, OrderBook, "reference");
BENCH_WORKLOAD(BM_Cancel, FastOrderBook, "optimized");
BENCH_WORKLOAD(BM_Mixed, OrderBook, "reference");
BENCH_WORKLOAD(BM_Mixed, FastOrderBook, "optimized");

#undef BENCH_WORKLOAD

BENCHMARK_TEMPLATE(BM_ContentionAddCross, OrderBook)
    ->UseManualTime()
    ->Arg(100)
    ->Threads(1)
    ->Threads(2)
    ->Threads(4)
    ->Threads(8)
    ->Name("BM_ContentionAddCross_reference");

BENCHMARK_TEMPLATE(BM_ContentionAddCross, FastOrderBook)
    ->UseManualTime()
    ->Arg(100)
    ->Threads(1)
    ->Threads(2)
    ->Threads(4)
    ->Threads(8)
    ->Name("BM_ContentionAddCross_optimized");

} // namespace
} // namespace exchange::bench

BENCHMARK_MAIN();
