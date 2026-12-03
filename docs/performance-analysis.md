# Performance Analysis

Phase 3/5 deliverable: what was investigated, what was measured, what was
changed, and what the results mean. Methodology and reproduction:
`docs/benchmark-methodology.md`.

## Hardware and environment

| Item | Value |
|---|---|
| CPU | Apple M2 (8-core, 3.49 GHz) |
| OS | macOS 27 (Darwin), 8 GB RAM |
| Compiler | Apple clang 21.0.0 |
| Build | Release, `-O3 -DNDEBUG`, LTO |
| Clock | `std::chrono::steady_clock` (20-30 ns call overhead) |

Caveats: these numbers were collected on a laptop **while other load was
running** (load average ~10-16). They are indicative, not final; a few cells
show scheduler noise (e.g. occasional `max` in the millisecond range). The
full pipeline is reproducible with `./scripts/run_benchmarks.sh`, and
`scripts/bench_linux.sh` documents the perf workflow for clean Linux
numbers. Relative comparisons (same machine, same run) remain valid.

## Headline numbers

`add_cross` (limit buy crossing one resting level), depth 100, single
thread, optimized book, 2,000,000 ops:

| Metric | Value |
|---|---|
| Throughput | **16.5 M ops/s** |
| mean | 43 ns |
| p50 | 42 ns |
| p90 | 42 ns |
| p99 | 84 ns |
| p99.9 | 166 ns |
| max | 28 µs (OS noise) |

A single order (id assignment + book lookup + trade + book update) costs
~40-85 ns; the tail is cache/OS effects, not the matching path.

Latency values are quantized to the 41.7 ns `steady_clock` tick on Apple
Silicon: 42/84 ns are the one- and two-tick floors, and wall throughput
(16.5 M ops/s ⇒ ~61 ns/op) bounds the true per-op cost from above. See
the clock caveat in `docs/benchmark-methodology.md`.

## Experiment 1 — Memory allocations

**Hypothesis:** per-order heap allocations dominate the hot path.

The reference book allocates per order: a `std::list` node, a
`std::map` node for a new price level, an `unordered_map` node for the
locator, and a `std::vector<Trade>` for every crossing order.

**Changes:**

1. `AddResult::trades` uses `SmallVector<Trade, 4>` (inline storage): most
   orders execute 0-2 trades, so the common path allocates nothing.
2. `FastOrderBook` (see Experiment 2) removes the remaining per-order
   allocations: nodes come from a flat arena with a free list.

**Measured effect** (Google Benchmark, ns/op, depth 100, steady state):

| Workload | reference | optimized | speedup |
|---|---|---|---|
| AddCross | 608 | 586 | 1.04x |
| AddResting | 638 | 639 | 1.00x |
| MarketSweep | 619 | 619 | 1.00x |
| Cancel | 591 | 600 | 0.98x |
| Mixed | 640 | 610 | 1.05x |

Micro-benchmarks are within noise at depth 100 — macOS `malloc` is fast and
the L2/L3 caches are large. The arena pays off at scale: in the latency
harness, `add_resting` p99 at depth 1000 drops from 291 ns to 208 ns and
`market_sweep` mean from 84 ns to 69 ns, because removed nodes are recycled
instead of being freed to the allocator (less allocator churn, better
locality). The allocation win also shows up in tails: optimized `max`
latencies are consistently lower (e.g. add_resting@10000: 45 µs vs 93 µs).

## Experiment 2 — Data structures

**Hypothesis:** node-based containers (`std::map` + `std::list`) hurt cache
locality; a flat layout wins.

Three implementations were measured:

| Variant | Level storage | Order storage | Outcome |
|---|---|---|---|
| `OrderBook` (reference) | `std::map` | `std::list` nodes | baseline |
| sorted-vector prototype | sorted `std::vector` | arena pool + intrusive lists | rejected |
| `FastOrderBook` (final) | `std::map` | arena pool + intrusive lists | shipped |

**Sorted-vector prototype — rejected with data.** The flat vector made
sweeps cache-friendly, but a *new price level inserted mid-book* shifts the
whole vector tail. At 10,000 levels one insert moved ~80 KB (10k × 16-byte
level structs), collapsing throughput. The table below is a **historical
prototype run** (the sorted-vector variant no longer exists in the tree,
so the current pipeline cannot reproduce it — it is recorded here for the
record):

| Workload @ depth 10,000 | reference | vector prototype | |
|---|---|---|---|
| add_resting | 4.27 M ops/s | 1.42 M ops/s | **0.33x** |
| cancel (incl. refill) | 5.93 M ops/s | 0.45 M ops/s | **0.08x** |

Real books insert near the spread, but a simplified engine must not have a
pathological input, so the vector was rejected in favor of map levels.

**Final hybrid (`FastOrderBook`).** Arena pool + intrusive level lists +
`std::map` levels — identical big-O to the reference, but no per-order
allocation and tighter memory (32-byte arena nodes, 16-byte levels). The
latency harness across depths (full table in `bench_results/report.md`):

| Workload @ depth 1000 | reference mean | optimized mean | speedup |
|---|---|---|---|
| add_cross | 45 ns | 44 ns | 1.02x |
| add_resting | 136 ns | 110 ns | 1.24x |
| cancel | 53 ns | 48 ns | 1.10x |
| market_sweep | 84 ns | 69 ns | 1.22x |
| mixed | 112 ns | 95 ns | 1.18x |

Scope this honestly: in the latency harness the optimized mean improves
**1.02-1.24x at depth 1000**. In the steady-state Google Benchmark ns/op
tables the win is within noise at depth 100 (~0.98-1.05x) and
`add_resting` degrades at depth 10,000 (0.75x in one run) — the two
instruments disagree on direction at the extreme because they stress
different things (per-op wall time vs. sustained steady state under
load). The allocator-recycling benefit of the arena shows most reliably
in the latency *tails* (p99/max), where the optimized book's maxima are
consistently lower (e.g. add_resting@10000: 45 µs vs 93 µs). Both
directions are reported rather than cherry-picked.

## Experiment 3 — Contention

**Hypothesis:** a single engine-wide mutex serializes multi-threaded
submission; throughput must degrade as threads contend.

Measured with `add_cross`, depth 100, each thread driving its own symbol
through one shared engine (so all cross-thread interference is the lock):

| threads | total ops/s (optimized) | p50 | p99 | p99.9 |
|---|---|---|---|---|
| 1 | 16.5 M | 42 ns | 84 ns | 166 ns |
| 2 | 10.0 M | 42 ns | 3.5 µs | 8.3 µs |
| 4 | 6.3 M | 42 ns | 9.3 µs | 23.3 µs |
| 8 | 4.8 M | 42 ns | 32.1 µs | 76.5 µs |

Classic lock-contention signature: median latency is flat (work is tiny),
but total throughput *falls* with more threads and the tails explode as
threads queue on the mutex. Adding threads makes this engine **slower**:
the lock, not the matching, is the bottleneck. The same collapse appears in
the Google Benchmark contention runs (560 → 2,106 ns/op at 8 threads).

**Options (documented, not implemented — scope of the simplified engine):**

- **Per-symbol sharding**: one mutex per book instead of one per engine.
  Submits to different symbols stop contending; ids/sequences come from
  atomics. Cancellation needs either an id→symbol index (with maker-
  depletion callbacks from the book) or a lock-free scan.
- **SPSC queues + single matcher thread**: producers enqueue orders,
  one thread owns the books — trades latency for throughput; matches
  real-world gateways.
- **Lock-free books**: intrusive hazard-pointer structures; an order of
  magnitude more complexity and not justified for a simplified engine.

The conservation property test (`tests/integration/test_scenarios.cpp`)
guards any future locking changes under TSan.

## Experiment 4 — Data representation (Phases 1-2, carried into 3)

- **Fixed-point prices** (`int64_t`, 4 decimals): exact comparisons, no
  FP rounding in matching.
- **Sequence = time priority**: an arrival counter orders equal-priced
  resting orders; wall-clock timestamps are never compared in the hot path
  (the legacy simulator's `std::time(nullptr)` had 1-second resolution).
- **SmallVector** for result trades (Experiment 1).
- `AddResult` invariant (`filled + remaining + canceled == qty`) asserted
  on every submission and checked globally by the multi-threaded property
  test.

## Sanitizers

All tests pass under ASan + UBSan (`cmake --preset asan`). The sanitizer
build caught one real bug during development: a use-after-erase in
`OrderBook::cancel` (locator reference read after `unordered_map::erase`).
TSan preset is provided for the Linux run of the concurrency test.

## Next steps

1. Run `scripts/bench_linux.sh` on an idle Linux box for clean
   `perf stat`/`perf record` numbers; replace the indicative macOS figures.
2. Profile-guided tuning of `FastOrderBook` level-map operations
   (e.g. hot-level caching for the top of book).
3. Implement per-symbol sharding if the contention profile matters for the
   target workload.
