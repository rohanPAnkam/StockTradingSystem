# Exchange Matching Engine

A simplified exchange matching engine in C++20: limit and market orders,
price-time priority matching, partial fills, cancellations, per-symbol
sharded execution, and a TCP market-data feed with snapshot/replay
recovery. Built to be correct, measured and explainable.

> **Educational project, not production-grade.** No authentication/TLS,
> no persistence, no risk controls. See
> [known limitations](docs/known-limitations.md).

## The two-minute tour

**What it does**

- Matches limit and market orders continuously: best price first, earliest
  arrival first, trades at the maker's price; GTC/IOC/FOK; partial fills;
  O(1) cancellation.
- Keeps per-symbol order books in two interchangeable implementations — a
  reference `std`-container book and an optimized arena + intrusive-list
  book — proven equivalent by randomized tests (identical trade ledgers
  over 5,000 interleaved orders).
- Ships two engines with identical semantics: a global-mutex reference
  engine and a per-symbol sharded engine.
- Streams market data over a binary TCP protocol with snapshots, bounded
  replay, reconnect-with-backoff, and a duplicate-safe feed handler that
  reconstructs the book from the stream.

**Evidence**

- **140 tests** pass under debug, release, ASan+UBSan and TSan — unit
  tests (each piece), a golden session with a hand-computed trade ledger,
  the randomized reference-vs-optimized equivalence test, multi-threaded
  conservation properties over all four engine×book combinations,
  snapshot/replay recovery over real sockets, and a scripted
  malformed-protocol suite.
- **Performance** (Apple M2, release, `add_cross` at book depth 100):
  **15.6 M orders/s single-threaded** (p50 42 ns, p99 84 ns, p99.9
  125 ns); the per-symbol sharded engine scales to **29.7–43.9 M
  orders/s at 4 threads across two recorded runs** (5.2–8.6× the
  global-lock engine, which is 5.1–5.7 M at 4 threads) — same run, same
  conditions; absolute scaling moves with host load, the direction does
  not.
- **Reproduce:** `./scripts/run_benchmarks.sh` (macOS/Linux) ·
  `./scripts/linux-validate.sh` (Linux: all suites + benchmarks + perf).
- **Linux validation:** all four suites pass on Ubuntu 24.04 **aarch64**
  (VM, gcc 13.3) — full report in
  [docs/linux-validation-results.md](docs/linux-validation-results.md).
  The relative sharding result reproduces there (≈6–7× at 4 threads);
  the VM has no PMU and virtualized clock reads, so its absolute numbers
  are a VM baseline only. **x86-64 bare-metal is the one remaining
  validation step** — the same one-command script closes it.
- **Audit trail:** independent reviews found real defects (a data race, a
  snapshot-consistency race, stale-snapshot handling); each was fixed and
  pinned with a test — see [audit](docs/audit-report.md) and
  [final review](docs/final-review.md).

## Start here

- New to matching engines? → [Beginner's guide](docs/beginners-guide.md)
- Preparing a talk or interviews? → [Technical walkthrough](docs/walkthrough.md)
- [Architecture](docs/architecture.md) ([diagram](docs/diagrams/architecture.svg))
- [Performance analysis](docs/performance-analysis.md) ·
  [Benchmark methodology](docs/benchmark-methodology.md)
- [Linux validation runbook](docs/linux-validation.md) ·
  [Design decisions](docs/design-decisions.md) ·
  [Known limitations](docs/known-limitations.md)

## Building

Requirements: CMake ≥ 3.21, Ninja, a C++20 compiler, POSIX sockets
(Linux/macOS). GoogleTest and Google Benchmark are pinned and fetched by
CMake automatically on first configure.

```bash
cmake --preset debug          # configure (Debug)
cmake --build --preset debug  # build
ctest --preset debug          # run the test suite
```

Presets: `debug`, `release`, `relwithdebinfo`, `asan` (ASan+UBSan),
`tsan` (ThreadSanitizer), `release-native` (Linux x86, `-march=native`,
`-fno-omit-frame-pointer` for perf).

## Quick start (market data demo)

```bash
# terminal 1 — the exchange; waits for a subscriber, then runs a session
./build/debug/md_publisher_demo --port=5555

# terminal 2 — connect and watch the feed + reconstructed top-of-book
./build/debug/md_feed_handler 127.0.0.1 5555
```

The subscriber prints each event and the top of book it rebuilt from the
stream, ending with `disconnected. messages=N seq_gaps=0`.

## Benchmarks

```bash
./scripts/run_benchmarks.sh
```

Produces `bench_results/` (git-ignored): Google Benchmark JSON, latency
CSV (throughput + p50/p90/p99/p99.9 per workload), and a Markdown report.
Linux: `./scripts/linux-validate.sh` runs everything (all suites, the
benchmark pipeline, `perf stat`) and writes
`bench_results/linux-validation.md`; `scripts/bench_linux.sh` runs perf
stat/record for one benchmark.

## Layout

```
include/exchange/      public headers: types, order, trade, order_book,
                       fast_order_book, engine, sharded_engine,
                       small_vector, md/
src/                   reference + optimized book, market data (protocol,
                       publisher, feed handler)
tests/unit/            GoogleTest unit tests (incl. typed tests over both
                       book implementations, wire protocol roundtrips)
tests/integration/     golden scenario, concurrency property tests,
                       randomized invariants, market data e2e + recovery
benchmarks/            Google Benchmark suite + shared workload driver
tools/                 latency harness (percentiles), publisher demo,
                       feed handler
scripts/               benchmark pipeline, Linux validation, Linux perf,
                       Python analyzer, diagram generator
docs/                  architecture, performance, methodology, audit,
                       walkthrough, beginner's guide, limitations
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
  see [performance analysis](docs/performance-analysis.md).
- Market data: binary length-delimited TCP protocol, bounded per-client
  queues with a slow-consumer policy, feed-side book reconstruction with
  sequence-gap detection, and **recovery**: per-symbol snapshots + bounded
  replay, engine-assigned stream sequences, a watermark-based
  duplicate-safe feed handler, and a reconnect-with-backoff demo client.
- Two engines with identical semantics: a global-lock reference engine and
  a **per-symbol sharded engine** (id-embedded cancel routing, bucketed
  symbol table, per-shard counters) that scales to 43.9 M ops/s at 4
  threads while the global engine is at 5.1 M (see
  [performance analysis](docs/performance-analysis.md)).

## Scope (documented simplifications)

No self-trade prevention, no order modification, no priority queues
beyond price-time, no risk controls, no market-data authentication. These
are called out where relevant — see
[known limitations](docs/known-limitations.md) and the deferred-feature
evaluation in [design decisions](docs/design-decisions.md).
