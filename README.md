# Exchange Matching Engine

A simplified exchange matching engine in C++20: limit/market orders,
cancellations, partial fills, and price-time priority matching — with unit
and integration tests, reproducible benchmarks, a latency analysis pipeline,
and a socket-based market data interface.

## Status

| Phase | Scope | Status |
|---|---|---|
| 1 | Order management (limit, market, cancel, partial fills) | ✅ |
| 2 | Matching engine (price-time priority, bid/ask books, trades) | ✅ |
| 3 | Performance optimization (allocations, cache, data structures, contention) | 🔨 |
| 4 | Market data publisher + feed handler (sockets) | 🔜 |
| 5 | Benchmarks, latency percentiles, perf scripts, documentation | 🔨 |

## Building

Requirements: CMake ≥ 3.21, Ninja, a C++20 compiler. GoogleTest and Google
Benchmark are fetched automatically by CMake.

```bash
cmake --preset debug          # configure (Debug)
cmake --build --preset debug  # build
ctest --preset debug          # run tests
```

Other presets: `release`, `relwithdebinfo`, `asan`, `tsan`,
`release-native` (Linux only, `-march=native`).

## Layout

```
include/exchange/   public headers (types, order, trade, order_book, engine)
src/                order book implementation
tests/unit/         GoogleTest unit tests
tests/integration/  end-to-end scenarios + concurrency property test
benchmarks/         Google Benchmark micro-benchmarks
tools/              latency harness
scripts/            benchmark + perf scripts, Python analysis
docs/               architecture, performance analysis, methodology
legacy/             previous simulator code (kept for reference)
```

## Documentation

- [Architecture](docs/architecture.md)
- [Performance analysis](docs/performance-analysis.md)
- [Benchmark methodology](docs/benchmark-methodology.md)
