# Performance Analysis

Phase 3/5 deliverable: what was investigated, what was measured, what was
changed, and what the results mean. Methodology and reproduction:
`docs/benchmark-methodology.md`. Decisions behind every change:
`docs/design-decisions.md`. All numbers come from the reproducible
pipeline (`scripts/run_benchmarks.sh` → `bench_results/report.md`) using
identical instrumentation in both instruments (manual timing around one
engine call; see the audit reconciliation in `docs/audit-report.md` §5).

## Hardware and environment

| Item | Value |
|---|---|
| CPU | Apple M2 (8-core) |
| OS | macOS 27 (Darwin) |
| Compiler | Apple clang 21.0.0 |
| Build | Release, `-O3 -DNDEBUG`, LTO |
| Clock | `std::chrono::steady_clock`, 24 MHz tick (41.7 ns granularity) |

Caveats: numbers were collected on a laptop **while other load was
running** (load average ~10-16); a few cells show scheduler noise. All
latency values are quantized to the 41.7 ns tick (42/84/125 ns are
1/2/3-tick floors; `min=0` is a same-tick read), so treat sub-100 ns
values as floors and use wall throughput (~62 ns/op at 16 M ops/s) as
the upper bound. Run `scripts/bench_linux.sh` on an idle Linux box for
publication-quality numbers. Only same-machine, same-run comparisons are
claimed.

## Headline numbers

`add_cross` (limit buy crossing one resting level), depth 100, single
thread, optimized book, 2,000,000 ops (canonical run,
`bench_results/latency_add_cross_optimized.json`):

| Metric | Value |
|---|---|
| Throughput | **12.9–16.1 M ops/s across recorded runs** (latest canonical: 12.9 M; 1M-op matrix runs: 15.6 M) |
| mean | 45–56 ns |
| p50 | 42 ns |
| p90 | 42 ns |
| p99 | 84 ns |
| p99.9 | 125 ns |
| max | 7.4 µs (OS noise) |

A single order (id assignment + book lookup + trade + book update) costs
one to two clock ticks (~40-85 ns). Percentiles are stable across runs
(42/84/125 ns); absolute throughput moves a few M ops/s with host load.

## Experiment 1 — Memory allocations

**Hypothesis:** per-order heap allocations dominate the hot path.

The reference book allocates per order: a `std::list` node, a
`std::map` node for a new price level, an `unordered_map` node for the
locator, and a `std::vector<Trade>` for every crossing order.

**Changes:**

1. `AddResult::trades` (and `depleted_makers`) use `SmallVector<T, 4>`
   inline storage: most orders execute 0-2 trades, so the common path
   allocates nothing.
2. `FastOrderBook` removes the remaining per-order allocations: nodes
   come from a flat arena with a free list (see Experiment 2).

**Measured effect** (Google Benchmark, manual-time ns/op, depth 100,
steady state):

| Workload | reference | optimized | speedup |
|---|---|---|---|
| AddCross | 56 | 52 | 1.08x |
| AddResting | 135 | 125 | 1.08x |
| MarketSweep | 112 | 105 | 1.07x |
| Cancel | 82 | 81 | 1.01x |
| Mixed | 127 | 117 | 1.09x |

The arena's recycling benefit shows most in the latency *tails*: the
optimized book's maxima are consistently lower (e.g. add_resting@10000:
45 µs vs 93 µs in the depth-10k rows of `bench_results/report.md`).

## Experiment 2 — Data structures

**Hypothesis:** node-based containers (`std::map` + `std::list`) hurt
cache locality; a flat layout wins.

Three implementations were measured:

| Variant | Level storage | Order storage | Outcome |
|---|---|---|---|
| `OrderBook` (reference) | `std::map` | `std::list` nodes | baseline |
| sorted-vector prototype | sorted `std::vector` | arena pool + intrusive lists | rejected |
| `FastOrderBook` (final) | `std::map` | arena pool + intrusive lists | shipped |

**Sorted-vector prototype — rejected with data.** The flat vector made
sweeps cache-friendly, but a *new price level inserted mid-book* shifts
the whole vector tail. At 10,000 levels one insert moved ~80 KB (10k ×
16-byte level structs), collapsing throughput. The table below is a
**historical prototype run** (the variant no longer exists in the tree,
so the current pipeline cannot reproduce it — recorded for the record):

| Workload @ depth 10,000 | reference | vector prototype | |
|---|---|---|---|
| add_resting | 4.27 M ops/s | 1.42 M ops/s | **0.33x** |
| cancel (incl. refill) | 5.93 M ops/s | 0.45 M ops/s | **0.08x** |

Real books insert near the spread, but a simplified engine must not have
a pathological input, so the vector was rejected in favor of map levels.

**Final hybrid (`FastOrderBook`).** Arena pool + intrusive level lists +
`std::map` levels — identical big-O to the reference, but no per-order
allocation and tighter memory (32-byte arena nodes, 16-byte levels).
Latency harness, depth 1000 (full tables in `bench_results/report.md`):

| Workload @ depth 1000 | reference mean | optimized mean | speedup |
|---|---|---|---|
| add_cross | 46 ns | 45 ns | 1.02x |
| add_resting | 134 ns | 129 ns | 1.04x |
| cancel | 63 ns | 60 ns | 1.05x |
| market_sweep | 100 ns | 86 ns | 1.16x |
| mixed | 134 ns | 118 ns | 1.14x |

Scope this honestly: the optimized mean improves **1.02-1.16x** in the
latency harness at depth 1000 and ~1.0-1.1x in the micro-benchmark
ns/op tables; at extreme depths the picture is mixed (e.g. add_resting
at 10,000 levels: 0.94-1.05x across runs). The reliable, consistent win
is the latency *tail* — the arena avoids allocator churn on the
cancel/remove paths. Both directions are reported rather than
cherry-picked.

## Experiment 3 — Cost of O(1) cancellation (order-id index)

**Hypothesis:** an exactly-maintained `OrderId -> SymbolIndex` engine
index makes cancellation O(1) at a small constant cost on the submit
path.

**Change:** books report fully-depleted maker ids via
`AddResult::depleted_makers`; the engine prunes its index exactly (no
stale entries — see `docs/design-decisions.md` D8).

**Measured (add_cross, depth 100, same session):**

| | throughput | mean |
|---|---|---|
| before (O(#symbols) cancel) | 17.0 M ops/s | 42 ns |
| after (O(1) cancel) | 16.1-16.2 M ops/s | 45 ns |

The index costs ~3-5 ns (~5%) on the crossing path — one
`unordered_map` erase plus one inline push per fully-consumed maker —
and buys O(1) cancellation and bounded memory for any workload.
Cancellation is a first-class order type on real venues, so the trade is
accepted and recorded rather than hidden.

## Experiment 4 — Contention

**Hypothesis:** a single engine-wide mutex serializes multi-threaded
submission; throughput must degrade as threads contend.

Measured with `add_cross`, depth 100, each thread driving its own symbol
through one shared engine (so all cross-thread interference is the lock):

| threads | total ops/s (optimized) | p50 | p99 | p99.9 |
|---|---|---|---|---|
| 1 | 16.1 M | 42 ns | 84 ns | 125 ns |
| 2 | 9.5 M | 42 ns | 3.8 µs | 6.7 µs |
| 4 | 6.2 M | 42 ns | 8.9 µs | 16.5 µs |
| 8 | 4.1 M | 83 ns | 33.5 µs | 79.5 µs |

Classic lock-contention signature: median latency is flat (work is
tiny), but total throughput *falls* with more threads and the tails
explode as threads queue on the mutex. Adding threads makes this engine
**slower**: the lock, not the matching, is the bottleneck. The Google
Benchmark contention runs agree: per-op time doubles at 8 threads
(52-59 ns at 1-4 threads → ~122 ns at 8).

**Options:**

- **Per-symbol sharding**: one mutex per book instead of one per engine
  — next phase, benchmarked against this baseline before adoption.
- **SPSC queues + single matcher thread**: producers enqueue, one thread
  owns the books — trades latency for throughput; a separate
  experimental architecture.
- **Lock-free books**: intrusive hazard-pointer structures; an order of
  magnitude more complexity, not justified for a simplified engine.

The conservation property test (`tests/integration/test_scenarios.cpp`)
and the randomized invariant suite guard any future locking changes
under TSan.

## Experiment 5 — Per-symbol sharding (Phase 3 of the enhancement program)

**Hypothesis:** the engine-wide mutex is the scaling bottleneck; one
mutex per symbol lets different symbols proceed independently.

**Implementation** (`ShardedMatchingEngine`, docs/design-decisions.md
D13) went through three measured iterations:

| Version | Design | Measured at 8 threads |
|---|---|---|
| v1 | per-shard mutex + shared id-index mutex + shared_mutex symbol table | 309 ns/op — did NOT scale (the "shared" index lock was a hidden global bottleneck) |
| v2 | v1 + id-embedded routing, bucketed symbol table — but global atomic counters per submit | 352 ns/op — cache-line ping-pong on shared counter atomics |
| v3 | v2 + all counters per-shard: **zero shared cache lines in the submit path** | 115 ns/op, scales |

**Final comparison** (latency harness, add_cross depth 100, per-thread
symbols; this machine is 4 P-cores + 4 E-cores with background load).
Two recorded runs on the same host — the absolute sharded numbers are
host-load sensitive, the direction is not:

| threads | global ops/s (run A / run B) | sharded ops/s (run A / run B) | sharded p99.9 (run B) |
|---|---|---|---|
| 1 | 15.6 M / 15.58 M | 15.3 M / 12.04 M | 125 ns |
| 2 | 9.8 M / 8.59 M | 28.8 M / 23.61 M | 167 ns |
| 4 | 5.1 M / 5.72 M | **43.9 M / 29.68 M** | 583 ns |
| 8 | 4.2 M / 3.80 M | 40.5 M / 28.62 M | 709 ns |
| 16 | 3.5 M / 3.63 M | 36.4 M / 29.77 M | 2.5 µs |

Run A is the earlier pipeline run; run B is the post-review pipeline run
(`scripts/run_benchmarks.sh`, same CSV/conditions). At 4 threads the
sharded engine is **8.6× (run A) and 5.2× (run B)** the global engine; a
manual best run reached 47.9 M ops/s. Quote the range (≈5–9×) and always
a same-run comparison — the ratio moves with scheduler/background load,
while the pattern (global collapses with threads, sharded scales then
flattens) is stable across runs and reproduces on the Linux VM.

The global engine collapses under contention (its p99.9 reaches 713 µs
at 16 threads) while the sharded engine scales on the four performance
cores and holds p99.9 in the sub-microsecond range at 4 threads. At 8+
threads the machine is oversubscribed (4 P-cores + background load), so
scaling flattens — clean 8/16-thread numbers require a quiet machine.

**Same-symbol contention does not benefit from sharding** (one hot
symbol serializes on its shard mutex; measured ~equal to the global
engine, plus ~10 ns/op of shard overhead). That is expected and honest:
sharding trades per-op overhead (~+10-15 ns: bucket lookup + one more
mutex) for cross-symbol parallelism.

**Rejected:** a global atomic sequence (breaks price-time priority),
lock-free books (complexity), SPSC+single-owner (separate architecture,
not mainline).

## Experiment 6 — Data representation (Phases 1-2, carried into 3)

- **Fixed-point prices** (`int64_t`, 4 decimals): exact comparisons, no
  FP rounding in matching (`design-decisions.md` D1).
- **Sequence = time priority**: an arrival counter orders equal-priced
  resting orders; wall-clock timestamps are never compared in the hot
  path (the legacy simulator's `std::time(nullptr)` had 1-second
  resolution).
- **SmallVector** for result trades (Experiment 1).
- `AddResult` conservation (`filled + remaining + canceled == qty`)
  asserted on every submission and checked globally by the multi-threaded
  property test and the randomized invariant suite
  (`tests/integration/test_invariants.cpp`).

## Sanitizers

All tests pass under ASan + UBSan (`cmake --preset asan`) and TSan
(`cmake --preset tsan`, verified on this macOS arm64 machine). Sanitizers
caught one real bug during development (use-after-erase in
`OrderBook::cancel`) and validated the SmallVector move-assignment leak
fix via LeakSanitizer.

## Next steps

1. Run `scripts/bench_linux.sh` on an idle Linux x86-64 box for clean
   `perf stat`/`perf record` numbers; keep the macOS numbers as a
   separate platform baseline.
2. Per-symbol mutex sharding, benchmarked against the global-mutex
   baseline (1/2/4/8/16 threads).
3. Market data snapshot + bounded replay + reconnect recovery.
4. Order modification, self-trade prevention, basic risk controls
   (documented as current limitations).
