# Benchmark Methodology

This document describes how measurements are produced and how to reproduce
them. It is the Phase 5 deliverable that accompanies the performance
analysis.

## Artifacts

| Artifact | Purpose |
|---|---|
| `benchmarks/micro_benchmarks.cpp` | Google Benchmark suite: steady-state workloads, reference vs optimized book, contention scaling |
| `benchmarks/workload.h` | Shared deterministic workload driver (build/step/upkeep) |
| `tools/latency_bench.cpp` | Per-operation latency harness with percentile reporting |
| `scripts/run_benchmarks.sh` | Reproducible end-to-end pipeline |
| `scripts/analyze_benchmarks.py` | Report generator (Markdown + optional plots) |
| `scripts/bench_linux.sh` | Linux `perf` wrapper (stat + record + report) |

## Workloads (controlled, steady-state)

Every workload drives a book held at a target *depth* (number of price
levels). Each measured operation performs exactly one engine call; refills
and rebalancing run **outside** the timed region, so every iteration does
constant work:

- `add_cross` — resting asks with large quantity; each op is a limit buy
  that crosses exactly one level (one trade per op, book never drains).
- `add_resting` — resting limit adds on both sides; the oldest orders are
  trimmed during upkeep so the book oscillates around its target depth.
- `market_sweep` — each op is a market buy consuming one level; upkeep
  refills drained levels.
- `cancel` — each op cancels the oldest resting order; upkeep re-adds it.
- `mixed` — ~10% market buys, ~20% cancels, ~70% resting limit adds,
  rebalanced every 500 ops: an approximation of a retail order flow.
  (In this mix the limit adds never cross: buys are priced at the
  spread, sells one tick above — see `benchmarks/workload.h`.)

Two book implementations are measured with identical workloads:

- `reference`: `std::map` levels + `std::list` nodes + `unordered_map`
  locators (`exchange::OrderBook`).
- `optimized`: arena node pool + intrusive level lists + `std::map`
  levels (`exchange::FastOrderBook`). A sorted-level-*vector* variant was
  prototyped and rejected (O(L) mid-insert shifts at high depth); it is
  not part of the shipped code — see `docs/performance-analysis.md`.

## Measurement boundaries

The two instruments measure the **same boundary** with the **same clock**
(after the Phase-0 audit fix; see `docs/audit-report.md` section 5):

| Instrument | Timed region |
|---|---|
| `latency_bench` | `now(); engine_op(); now()` — one engine call, upkeep excluded, 100k-op warmup |
| `micro_benchmarks` | `UseManualTime()` + `SetIterationTime()` around exactly one engine call with `steady_clock` — identical instrumentation |

Before the fix, the Google Benchmark loop left `PauseTiming()`/
`ResumeTiming()` (~575 ns of framework overhead) inside the timed region,
reporting ~586 ns/op for a call the harness measured at ~42 ns. Today
both instruments agree at roughly 42-50 ns/op for `add_cross` at depth
100, and `items_per_second` reflects the manual time.

Throughput (`ops/s`) in the harness is wall time of the whole measured
loop (including the untimed upkeep work amortized across iterations), so
it is an end-to-end rate; mean latency is the per-call cost. The two are
related by `throughput ≈ 1 / (mean + upkeep_amortization)`.

## Latency harness

`latency_bench` measures per-operation latency with `std::chrono::
steady_clock` around a single engine call:

- 100,000 warmup operations (untimed) before each measurement run;
- per-op timestamps collected into pre-reserved vectors (no per-op
  allocation in the timing path);
- percentiles computed after a full sort: min, p50, p90, p99, p99.9, max,
  mean;
- multi-threaded runs use one symbol per thread, so cross-thread
  interference is limited to the engine lock (contention measurement);
- output as CSV (one row per run) and JSON (single canonical run).

Clock caveat: `steady_clock` on Apple Silicon ticks at 24 MHz (~41.7 ns),
so every reported latency is an exact multiple of that tick and sub-tick
differences are quantized away (this is why p50 sits at the one-tick
"42 ns" floor and `min` can be 0 on same-tick reads). Treat sub-100 ns
values as floors, not exact costs: the true per-op cost is ≤ one tick,
and wall throughput bounds it from above (16.5 M ops/s ⇒ ~61 ns/op).
Use Linux `perf` cycles for precise attribution. Percentile *tails*
(p99.9+) are also sensitive to OS scheduling noise; the macOS numbers
below were taken with other load on the machine and are indicative, not
final. For publication-quality numbers run `scripts/bench_linux.sh` on
an idle Linux box (see below).

## Build configuration

Measurements are taken with the `release` preset:

```
CMAKE_BUILD_TYPE=Release, -O3 -DNDEBUG, LTO enabled
```

Use `release-native` on Linux x86 to add `-march=native`
(`-fno-omit-frame-pointer` included for perf).

## Reproducing

```bash
./scripts/run_benchmarks.sh
```

Outputs (git-ignored): `bench_results/micro_benchmarks.json`,
`bench_results/latency.csv`, `bench_results/report.md`.

## Linux perf (Phase 5)

```bash
# one-time setup
sudo apt install linux-tools-common linux-tools-generic
sudo sysctl kernel.perf_event_paranoid=1

cmake --preset relwithdebinfo && cmake --build --preset relwithdebinfo
./scripts/bench_linux.sh BM_AddCross
```

This prints whole-run counters (`perf stat -d -d`: cycles, instructions,
IPC, cache misses, branch misses) and the top call-graph hotspots
(`perf record` + `perf report`).

## Interpreting results

- **Throughput** (`ops/s`): capacity of the matching path under a fixed
  workload.
- **Latency percentiles**: p50 = typical single op; p99/p99.9 = tail under
  cache/OS effects; a wide p50→p99.9 gap on a quiet machine indicates
  allocation stalls, branchy code, or contention.
- **Contention scaling**: total ops/s vs threads on the shared engine lock;
  a plateau identifies the serialization bottleneck.
