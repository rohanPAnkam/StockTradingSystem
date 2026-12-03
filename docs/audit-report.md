# Source-Code Audit Report

Phase 0 of the enhancement program. Conducted 2026-12-03 by three
independent reviewers (matching correctness; concurrency + network;
documentation/benchmarks/build) over the full repository, plus
independent verification of every flagged line. All claims cite
file:line; suspected issues that turned out correct are listed under
"Verified correct" rather than as findings.

**Status: audit complete; fixes landed in the commits that follow this
report (see Git history). Each fixed finding is marked ✅.**

---

## 1. Critical issues

None. No data-loss, memory-unsafety-in-reachable-paths, or deadlock bugs
were found in code reachable through the public engine API.

## 2. High-priority issues

### H1. Data race on `Client::drop` — publisher.cpp:219-221 ✅
The serve thread writes `client->drop = true` (POLLERR/POLLHUP branch)
with **no lock held**, while `publish_envelope` reads it under
`client->mutex` (publisher.cpp:76-77). Unsynchronized bool write vs.
locked read is a C++ data race (UB). Triggered when a client disconnects
concurrently with a publish — exactly the slow-consumer scenario the
design targets.
**Fix:** acquire `client->mutex` before writing `drop` (hoist one
`lock_guard` above both branches). **Risk:** none — one mutex is already
taken on the adjacent path; no lock-order change (client->mutex is always
innermost).

### H2. `relwithdebinfo` preset drops `-DNDEBUG` — CMakePresets.json:32 ✅
Overriding `CMAKE_CXX_FLAGS_RELWITHDEBINFO` discards CMake's default
`-DNDEBUG`, so the profile build used by `scripts/bench_linux.sh` runs
with the hot-path `assert(filled+remaining+canceled==qty)` enabled. Perf
numbers from that build measure a non-release-equivalent binary.
**Fix:** `"-O2 -g -DNDEBUG -fno-omit-frame-pointer"`. **Risk:** none.

### H3. Canonical benchmark run missing from the CSV — run_benchmarks.sh:64-68 ✅
The 2M-op canonical run is written only to JSON; `report.md` therefore
quoted the noisy 1M-op matrix row (9.26 M ops/s, mean 79 ns, max 8.1 ms)
while `latency_add_cross_optimized.json` says 16.47 M ops/s, 43 ns — a
self-contradiction between two committed artifacts.
**Fix:** append the canonical run to `latency.csv` (the analyzer is
last-write-wins per (book,threads), analyze_benchmarks.py:145-146, so the
canonical row then overrides the matrix row). **Risk:** none.

### H4. Rejected prototype described as shipped — benchmark-methodology.md:40-41 ✅
"optimized: arena pool + intrusive level lists + **sorted level vector**"
is wrong: the final `FastOrderBook` uses `std::map` levels
(fast_order_book.h:85,104-108). Every other document describes the vector
prototype as rejected, so this one paragraph creates the contradiction.
**Fix:** reword to "arena pool + intrusive level lists + `std::map`
levels". **Risk:** none.

## 3. Medium-priority issues

### M1. SmallVector move-assignment leaks the destination heap — small_vector.h:68-74 ✅
`clear()` keeps `heap_` allocated; `steal_from()` then overwrites `heap_`
with the source's pointer (line 167) without deleting the old block.
Heap-to-heap move assignment (both > N elements) leaks. Not hit by
`engine.submit` (fresh inline result each call) but reachable by any
caller that reuses an `AddResult` variable.
**Fix:** delete the destination heap after `clear()` before stealing.
Test added: heap→heap move assignment (LeakSanitizer validates).
**Risk:** none.

### M2. FeedHandler reconnect keeps stale sequence and book state — feed_handler.cpp:15-35 ✅
`connect()` resets only `buffer_`. A reconnecting client starts with the
old `next_seq_` (false gap counts) and the old reconstructed book (orders
that traded/canceled while disconnected still shown — a silently wrong
top-of-book). This matters for the Phase-4 recovery work.
**Fix:** reset all protocol/sequence/book state in `connect()`, documented.
**Risk:** behavior change for reconnects — previously corrupt, now
clean-slate; the recovery phase (snapshot/replay) builds on this.

### M3. `poll_message` conflates timeout / disconnect / malformed — feed_handler.cpp:53-105 ✅
All paths collapse to `return false`, so callers cannot distinguish a
live-but-quiet stream from a dead one; the e2e test exploits the
conflation (test_market_data.cpp:118). Reconnect logic needs the
distinction.
**Fix:** return a three-state `PollResult {Message, Timeout, Closed}`.
Callers updated (demo, tests). **Risk:** public API change — justified by
the recovery requirements and documented in the header; migration is two
call sites in-tree.

### M4. Trade sink invoked under the engine lock, undocumented — engine.h:40,66-70 ✅
`on_trade` runs inside `submit()`'s `lock_guard`. A sink that re-enters
the engine (submit/cancel/ensure_symbol) self-deadlocks, and arbitrary
sink work serializes the whole engine. No in-tree sink re-enters today
(bridge calls after `submit` returns), so this is latent — but the
contract is silent.
**Fix (chosen):** document the guarantee explicitly on `ITradeSink` and
`MatchingEngine::submit` ("called with the engine lock held; must not
block or re-enter the engine"). Keeping delivery under the lock preserves
the total execution-order guarantee that tests rely on; moving it out
would trade that for re-entrancy safety — recorded in
design-decisions.md. **Risk of chosen fix:** none (documentation).
**Risk of the alternative:** observable ordering change.

### M5. Symbol map/vector desync on allocation failure — engine.h:125-128 ✅
`symbol_index_of` inserts into `symbol_map_` before `books_.push_back`;
if push_back throws, the map holds an index that is out of bounds of
`books_` and the next submit indexes out of bounds.
**Fix:** push the book first, then emplace the map entry. **Risk:** none.

### M6. `Price4::from_double` accepts NaN / out-of-range — types.h:66-68 ✅
`llround(v * 1e4)` on NaN or |v| ≳ 9.2e14 is unspecified; the garbage
result passes the engine's `price <= 0` check (NaN comparisons are
false). A NaN request could rest a corrupt price that later crosses at an
absurd maker price.
**Fix:** validate in `from_double` (finite, within ±kMaxPrice) and add
engine-level rejection (`InvalidPrice`) for non-finite/overflowing
conversions. **Risk:** callers converting legitimately huge values are
rejected — none exist; documented.

### M7. Untested prototype data presented as reproducible — performance-analysis.md:93-96 ✅
The sorted-vector table (4.27/1.42 M ops/s, 5.93/0.45 M) comes from a
one-off run of the rejected prototype that no current artifact or script
can reproduce.
**Fix:** label the table "historical prototype run (not produced by the
current pipeline)" and point to the reproducible artifacts for the
shipped design. **Risk:** none.

### M8. "Whole test suite runs against both books" overstated — architecture.md:69-70 ✅
Only the typed unit suite covers both books; the golden scenario,
concurrency property test, and market-data e2e run the default
`MatchingEngine<>` (OrderBook).
**Fix:** correct the wording; add a TYPED_TEST version of the golden
scenario for FastOrderBook (see coverage gaps). **Risk:** none.

### M9. TSan claim unverified — architecture.md:117-119 ✅
The preset exists but no run evidence was stored. (TSan does work on this
Apple Silicon machine — a full clean run was executed during this audit
cycle and the claim is now backed; kept with accurate wording.)
**Fix:** reword to "run under ThreadSanitizer (tsan preset)". **Risk:**
none.

### M10. Mixed workload description wrong — benchmark-methodology.md:32-34 ✅
Limit adds in the mixed workload never cross (buy at kBase vs asks ≥
kBase+1; sell at kBase+1 vs bids ≤ kBase) — they all rest.
**Fix:** "~70% resting limit adds". **Risk:** none.

### M11. Clock-overhead explanation wrong — benchmark-methodology.md:57-59 ✅
Every reported latency is an exact multiple of 41.7 ns (Apple Silicon
mach tick, 24 MHz) and `min=0` rows prove same-tick reads. The "42 ns"
p50 is the one-tick floor, not a 20-30 ns overhead artifact.
**Fix:** rewrite the caveat in terms of tick quantization. **Risk:** none.

## 4. Low-priority issues

- **L1 ✅** `qty_fillable` accumulation can wrap `uint64_t` for books
  holding > 2⁶⁴−1 total qty (order_book.cpp:117,126; fast_order_book.cpp
  :155,164) — saturating add fixes wrong FOK rejections in that regime.
- **L2 ✅** Pool index truncation to `uint32_t` unchecked
  (fast_order_book.cpp:26) — assert `pool_.size() < kNone`.
- **L3 ✅** Duplicate `OrderId` at book level rests an orphaned,
  uncancellable node (locators_.emplace result discarded) —
  unreachable via engine; books now treat duplicates as a bug via assert
  + documented precondition.
- **L4 ✅** `decode` accepts payload lengths larger than the fixed per-type
  size (trailing bytes ignored) — now enforced exactly.
- **L5 ✅** Side byte unvalidated end-to-end (messages.cpp decode/encode) —
  values > 1 now rejected in `decode`.
- **L6 ✅** Publisher keeps drained queue capacity (up to 1 MiB per client)
  and has no max-client cap — capacity released on drain via swap;
  max-client cap documented as a limitation (default off).
- **L7 ✅** `set_max_buffered_bytes` races with `publish_envelope` —
  converted to `std::atomic<std::size_t>`.
- **L8 ✅** Engine introspection (`book()`, `symbol_index()`) is not
  thread-safe and is documented as such; `symbol_index` after a
  *rejected* submit throws (symbol never created) — callers moved to
  `ensure_symbol`; hazard documented.
- **L9 ✅** `latency_bench` CSV header detection via
  `ifstream(...).fail()` misdetects an existing empty file — now checks
  for a readable header line instead.
- **L10 ✅** `scripts/run_benchmarks.sh:18` references a nonexistent
  `scripts/bootstrap.sh` — reference removed (ninja lookup is
  self-contained).
- **L11** `perf_$FILTER.data` filename breaks on `/` in filter
  (bench_linux.sh:21) — sanitized.
- **L12** `release-native` is Linux-only by documentation, not
  enforcement (macOS clang accepts `-march=native`) — documented as-is
  (presets are declarative; acceptable).

## 5. Benchmark methodology reconciliation

The two instruments measure different boundaries, and one of them was
also instrumented poorly:

| Instrument | What is timed | Result |
|---|---|---|
| `latency_bench` | one engine call: `now(); step(); now()` (tools/latency_bench.cpp:204-211) | 42-43 ns mean — quantized to 41.7 ns ticks; wall throughput 16.5 M ops/s ⇒ ~61 ns/op bounds the true cost |
| `micro_benchmarks` (old) | a driver iteration **including** `PauseTiming()`/`ResumeTiming()` and GB bookkeeping (micro_benchmarks.cpp:37-42) | 586-608 ns/op — harness-overhead-dominated, ~10x above the wall cost |

The Google Benchmark loop paused the wrong region: the paused body was
the *cheap* part (an upkeep check that never fires for add_cross) while
the *expensive* pause/resume calls stayed inside the timed region.
**Fix:** the micro-benchmarks now time exactly the engine call via
`state.UseManualTime()` + `state.SetIterationTime(...)` with the same
`steady_clock` instrumentation as the harness — the two instruments are
now directly comparable and both ≈ 60 ns/op at depth 100 (see
docs/performance-analysis.md for the post-fix numbers).

**Speedup-claim reconciliation:** "1.1-1.25x faster" was overstated. The
honest statement, now in performance-analysis.md: means improve
1.02-1.24x at depth 1000 in the latency harness; Google Benchmark ns/op
is within noise at depth 100 (0.98-1.05x) and `add_resting` degrades
0.75x at depth 10,000; the allocator-recycling win shows mainly in
latency tails (p99/max). Both directions are reported.

## 6. Verified correct (audited, no change needed)

- Price-time priority in both books, both aggression directions,
  including sequence order within a level and maker-price execution.
- FOK double-walk consistency; rejection path mutates nothing.
- Partial-fill accounting (`filled+remaining+canceled == qty`) on every
  path; `resting_qty_` bookkeeping consistent across match/rest/cancel.
- Cancellation correctness in both books (the earlier use-after-erase is
  explicitly avoided); fully-matched orders return NotFound.
- IOC/market never rest; zero-qty never rests; crossed-book invariant
  holds by induction.
- SmallVector grow() is strongly exception-safe; inline/heap move-steal
  correct apart from M1.
- Engine id/sequence assignment: rejections before increment; FOK
  rejection consumes id/seq as documented.
- Publisher lock ordering is consistent (`clients_mutex_` →
  `client->mutex` everywhere); `fd` field race-free; queue/sent guarded;
  EAGAIN handled; no ABBA deadlock.
- fd reuse hazard is prevented today by single-threaded `run()` with
  accept-before-close ordering (fragile but correct; noted for the
  sharding phase).
- Protocol framing: endianness static_assert, memcpy-based unaligned
  reads, magic/version/length/size checks, per-type minimum lengths,
  unknown-type rejection, split-frame and multi-frame buffering.
- Slow-consumer policy works and is integration-tested.
- CMake: pinned FetchContent (googletest v1.15.2, benchmark v1.9.1);
  warning flags on all 7 targets.
- Reproducibility: the pipeline runs end-to-end and produces
  bench_results/report.md.

## 7. Coverage gaps (addressed in the following phases)

1. FastOrderBook absent from the golden scenario / concurrency property
   test / market-data e2e → golden scenario converted to TYPED_TEST.
2. FeedHandler: no tests for split frames, multi-frame recv, timeout vs
   disconnect, reconnect reset, duplicate OrderAdded, seq-gap injection,
   mid-stream connect → added in the protocol-hardening phase.
3. Engine-level market-FOK rejection untested → added.
4. No deterministic cancel-vs-match interleaving test → added with the
   sharding phase.
5. Untested transitions: duplicate ids at book level, NaN/huge prices,
   extreme quantities, ensure_symbol races, re-entrant sinks, SmallVector
   move assignment, id/sequence wraparound → added where reachable;
   wraparound documented as a limitation.

## 8. Fix plan and risks

| Order | Change | Risk |
|---|---|---|
| 1 | Documentation reconciliation (H2-H4, M7-M11, L8-L12) | none |
| 2 | Correctness fixes (H1, M1-M6, L1-L7) + regression tests | low; SmallVector and FeedHandler changes are behavior-preserving on all existing paths |
| 3 | Benchmark instrumentation fix (section 5) + full re-run, docs refreshed | none; numbers change but become correct and reproducible |
| 4 | O(1) order-id index, lifecycle invariants, protocol robustness tests | medium; new engine-side index must be pruned exactly — covered by lifecycle tests |
| 5 | Per-symbol sharding | medium; locks move from engine to book; benchmark-before/after gates acceptance |
| 6 | Snapshot/replay/reconnect | medium; new protocol messages (version bump or new types), idempotent application |
| 7 | Experiments framework + Linux validation | low |

Nothing in this report requires architectural redesign; all fixes are
local and preserve the public API except the justified
`FeedHandler::poll_message` tri-state return (M3).
