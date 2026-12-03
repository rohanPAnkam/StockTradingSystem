# Exchange Matching Engine

A simplified exchange matching engine in C++20: limit/market orders,
cancellations, partial fills, price-time priority matching — with unit and
integration tests, reproducible benchmarks, latency percentile analysis, a
Linux perf workflow, and a socket-based market data interface.

## Status

| Phase | Scope | Status |
|---|---|---|
| 1 | Order management (limit, market, cancel, partial fills, GTC/IOC/FOK) | ✅ |
| 2 | Matching engine (price-time priority, bid/ask books, trades) | ✅ |
| 3 | Performance optimization (allocations, cache, data structures, contention) | ✅ |
| 4 | Market data publisher + feed handler (TCP, snapshot + replay recovery) | ✅ |
| 5 | Benchmarks (throughput, p50/p99/p99.9), perf scripts, documentation | ✅ |

Enhancement program: source audit ([audit-report.md](docs/audit-report.md)),
O(1) order-id index, per-symbol sharded engine, market data recovery —
all complete; the Linux validation run is documented in
[linux-validation.md](docs/linux-validation.md) and pending the target
hardware.

Headline numbers (Apple M2, release build, `add_cross` @ depth 100):
**16.1 M ops/s single-threaded (p50 42 ns, p99 84 ns, p99.9 125 ns)**;
the sharded engine scales to **47.9 M ops/s at 4 threads** (p99.9 84 ns)
where the global-lock engine collapses to 5.1 M. Full analysis:
[docs/performance-analysis.md](docs/performance-analysis.md).

## Building

Requirements: CMake ≥ 3.21, Ninja, a C++20 compiler, POSIX sockets
(Linux/macOS). GoogleTest and Google Benchmark are pinned and fetched by
CMake automatically.

```bash
cmake --preset debug          # configure (Debug)
cmake --build --preset debug  # build
ctest --preset debug          # run tests
```

Presets: `debug`, `release`, `relwithdebinfo`, `asan` (ASan+UBSan),
`tsan` (ThreadSanitizer), `release-native` (Linux x86, `-march=native`,
`-fno-omit-frame-pointer` for perf).

## Quick start (market data demo)

```bash
# terminal 1 — publisher waits for a subscriber, then runs a session
./build/debug/md_publisher_demo --port=5555

# terminal 2 — connect and watch the feed + reconstructed top-of-book
./build/debug/md_feed_handler 127.0.0.1 5555
```

## Benchmarks

```bash
./scripts/run_benchmarks.sh
```

Produces `bench_results/` (git-ignored): Google Benchmark JSON, latency CSV
(throughput + p50/p90/p99/p99.9 per workload), and a Markdown report.
Linux perf workflow: `scripts/bench_linux.sh` (see
[docs/benchmark-methodology.md](docs/benchmark-methodology.md)).

## Layout

```
include/exchange/      public headers: types, order, trade, order_book,
                       fast_order_book, engine, small_vector, md/
src/                   reference + optimized book, market data (protocol,
                       publisher, feed handler)
tests/unit/            GoogleTest unit tests (incl. typed tests over both
                       book implementations, wire protocol roundtrips)
tests/integration/     golden scenario, concurrency property test,
                       market data end-to-end over real sockets
benchmarks/            Google Benchmark suite + shared workload driver
tools/                 latency harness (percentiles), publisher demo,
                       feed handler
scripts/               benchmark pipeline, Linux perf, Python analyzer,
                       diagram generator
docs/                  architecture (+ diagram), performance analysis,
                       benchmark methodology
legacy/                earlier simulator code, kept for reference
```

## Design highlights

- Fixed-point prices (int64, 4 decimals); engine-assigned ids and arrival
  sequences make "time priority" exact — no wall-clock comparisons.
- Continuous matching: best price first, earliest sequence first, trades at
  the maker's price. Market orders sweep; FOK is atomic; IOC discards the
  remainder.
- Two book implementations behind one interface, both covered by the same
  typed test suite: a reference `std::map`/`std::list` book and an optimized
  arena + intrusive-list book (`FastOrderBook`) with no per-order
  allocation. A sorted-level-vector prototype was measured and rejected —
  see [docs/performance-analysis.md](docs/performance-analysis.md).
- Market data: binary length-delimited TCP protocol, bounded per-client
  queues with a slow-consumer policy, feed-side book reconstruction with
  sequence-gap detection, and **recovery**: per-symbol snapshots + bounded
  replay with a watermark-based duplicate-safe feed handler and
  reconnect-with-backoff demo client.
- Two engines with identical semantics: a global-lock reference engine and
  a **per-symbol sharded engine** (id-embedded cancel routing, bucketed
  symbol table, zero shared cache lines in the submit path) that scales to
  47.9 M ops/s at 4 threads while the global engine collapses to 5.1 M
  (see [docs/performance-analysis.md](docs/performance-analysis.md)).

## Documentation

- [Architecture](docs/architecture.md)
  ([diagram](docs/diagrams/architecture.svg),
  [mermaid source](docs/diagrams/architecture.mmd))
- [Performance analysis](docs/performance-analysis.md)
- [Benchmark methodology](docs/benchmark-methodology.md)
- [Beginner's guide (start here)](docs/beginners-guide.md)
- [Linux validation runbook](docs/linux-validation.md)
- [Source-code audit](docs/audit-report.md)
- [Final pre-publication review](docs/final-review.md)
- [Design decisions](docs/design-decisions.md)
- [Known limitations](docs/known-limitations.md)

## Scope (documented simplifications)

No self-trade prevention, no order modification, no priority queues
beyond price-time, and no market data authentication. These are called out
in the docs where relevant (see
[docs/known-limitations.md](docs/known-limitations.md)).
