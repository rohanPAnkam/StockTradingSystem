# Design Decisions

Every significant design choice, why it was made, and what was rejected.
Decisions are ordered chronologically; each references its evidence.

## D1. Fixed-point prices (`int64_t`, scale 10⁴)

**Decision:** prices are integer ticks, never floating point, in the
matching path.

**Why:** exact comparisons and arithmetic (a FP cross-check that returns
the wrong answer at the tick boundary is a trading bug), branch-free
comparisons, half the cache footprint of a `double`.

**Rejected:** `double` prices (legacy simulator used them) — rounding
ambiguity at equality (`price >= best_ask` on floats invites off-by-one
crossing errors).

## D2. Sequence numbers as time priority

**Decision:** an engine-wide monotonically increasing `Sequence` assigned
under lock orders equal-priced resting orders.

**Why:** exact, total, and reproducible — no clock resolution problems
(the legacy simulator's `std::time(nullptr)` had 1-second granularity,
which makes same-second price-time priority undefined).

## D3. Continuous matching, trades at maker price

**Decision:** orders cross immediately; the resting (maker) order's price
is the trade price.

**Why:** standard exchange semantics; the maker-price rule rewards
liquidity provision and is what real venues do.

## D4. Two book implementations behind one interface

**Decision:** keep the reference `OrderBook` (std containers) as the
specification, and a `FastOrderBook` (arena + intrusive lists) as the
optimization, both under the same typed test suite; `MatchingEngine` is
templated on the book.

**Why:** the reference book is the correctness oracle; the optimized book
is validated against it by a 5000-op randomized equivalence test
(`tests/integration/test_invariants.cpp`), not by trusting its own tests.

**Rejected:** replacing the reference book with the optimized one —
removes the oracle and the experiment baseline.

## D5. Sorted level vector — rejected with data

**Decision:** `FastOrderBook` stores price levels in a `std::map`, not a
sorted vector.

**Why rejected:** the flat vector made sweeps cache-friendly but O(L)
mid-vector inserts shifted the whole tail: at 10,000 levels one add
moved ~80 KB and throughput collapsed to 0.33x (add_resting) and 0.08x
(cancel) of the reference book. Measured during Phase 3, recorded in
`docs/performance-analysis.md` as a historical prototype run. Real books
insert near the spread, but a simplified engine must not have a
pathological input.

**Accepted cost:** O(log L) level insert/erase via the map — identical
big-O to the reference book.

## D6. SmallVector for trade results

**Decision:** `AddResult::trades` (and `depleted_makers`) use inline
storage for up to 4 elements.

**Why:** most orders execute 0-2 trades; the common path performs zero
heap allocations in the result. Beyond 4 (multi-level sweeps) it spills
to the heap — bounded, rare, and correct.

**Rejected:** `std::vector<Trade>` — one allocation per crossing order.

## D7. Trade sink invoked under the engine lock

**Decision:** `ITradeSink::on_trade` is called synchronously from
`submit()` while the engine lock is held; the contract documents that
sinks must not block or re-enter the engine.

**Why:** preserves the total execution-order guarantee across threads
(observable ordering of trades matches matching order exactly), which
tests and the market-data pipeline rely on. Moving delivery out of the
lock would make cross-thread trade ordering racy.

**Rejected:** post-unlock delivery — trades the ordering guarantee for
re-entrancy safety; no in-tree sink needs re-entrancy. If one ever does,
the fix is a per-engine delivery queue, not per-call deferral.

## D8. O(1) cancellation via an exactly-maintained id index

**Decision:** the engine keeps `OrderId -> SymbolIndex`; books report
fully-depleted maker ids in `AddResult::depleted_makers`, so the index
is pruned exactly and never accumulates stale entries.

**Why:** O(1) cancel vs the previous O(#symbols) scan; exact pruning
means no unbounded memory growth for cancel-free workloads (a stale
entry per fully-matched order would otherwise accumulate forever).

**Rejected:** (a) scan all books per cancel (simple but O(S));
(b) lazy pruning on cancel attempts only (stale entries for orders that
are never canceled — unbounded growth);
(c) id → {symbol, order-node} index shared with the book (couples engine
and book lifetimes; the depleted-makers report keeps them decoupled).

## D9. Market data: binary length-delimited protocol

**Decision:** 20-byte header (magic/version/type/length/seq) + payloads,
little-endian, explicit byte-wise serialization; bounded per-client queues
and a slow-consumer disconnect policy. (Initially streaming-only; snapshot
and replay were added later — see D14.)

**Why:** explicit serialization avoids struct-padding/ABI coupling;
bounded queues prevent one slow subscriber from stalling the feed.

**Rejected:** raw `struct` memcpy on the wire (padding, endianness,
layout coupling); unbounded queues or blocking writes (one slow client
stalls everyone).

## D10. Benchmark instrumentation: manual timing around one engine call

**Decision:** Google Benchmark loops use `UseManualTime()` +
`SetIterationTime()` around exactly one engine call, with the same
`steady_clock` as the latency harness.

**Why:** the original loop timed `PauseTiming()`/`ResumeTiming()` +
framework bookkeeping (~575 ns of harness overhead), so Google Benchmark
reported ~586 ns/op for an engine call the harness measured at ~42 ns —
a 10x self-contradiction. After the fix both instruments agree at
~42-50 ns/op. See `docs/audit-report.md` section 5.

**Rejected:** keeping the automatic timer and hoisting upkeep differently
— the paused region would still be the cheap part while pause/resume
stays timed.

## D11. Single engine-wide mutex (MatchingEngine) — kept as the reference

**Decision:** the original `MatchingEngine` keeps one engine-wide mutex;
it is the correctness reference and the contention baseline.

## D13. Per-symbol sharding (ShardedMatchingEngine) — three measured iterations

**Decision:** a second engine with one mutex per symbol. The design went
through three versions, each motivated by measurement:

- **v1**: per-shard mutexes + a shared id→symbol index mutex + a
  `shared_mutex` symbol table. Measured: 309 ns/op at 8 threads — the
  "shared" index lock was a hidden global bottleneck; the design did not
  scale. **Rejected with data.**
- **v2**: replaced the index with id-embedded routing (`OrderId =
  (symbol << 32) | counter`) and the symbol table with 64 hash buckets —
  but kept global atomic counters updated per submit. Measured: 352
  ns/op at 8 threads — cache-line ping-pong on the shared counter
  atomics. **Rejected with data.**
- **v3 (shipped)**: all counters per-shard; the submit path touches **no
  shared cache line** except the bucket mutex (different symbols hash to
  different buckets) and the shard mutex. Measured: 29.7-43.9 M ops/s at 4
  threads across recorded runs (~2.5-3.1x scaling), p99.9 in the
  sub-microsecond range, versus 5.1-5.7 M ops/s for the global engine at
  the same thread count (the ratio moves with host load; direction
  stable).

**Why id-embedded routing:** cancellation decodes the symbol from the
order id — O(1) routing with no shared index at all. Consequence: ids
are unique but not dense (documented; `last_order_id()` provides the
dense diagnostic count).

**Why per-shard sequences:** a global atomic sequence would let a
later-arriving order carry an earlier sequence (two threads racing on
the same symbol), breaking price-time priority. Assigning sequences
under the shard lock makes insertion order and sequence order agree
exactly.

**Why 64 hash buckets + a fixed 65536-symbol atomic array:** existing
symbol lookups become lock-free (atomic load), creation locks only one
bucket, and the fixed array keeps memory bounded and ownership clear
(buckets own the shards).

**Accepted trade-offs:** ~10-15 ns/op overhead versus the global engine
single-threaded; same-symbol hot-spot contention is unchanged (one shard
mutex); 2^32 orders per symbol before id wrap; 65536 symbols max.

**Rejected:** global atomic sequence (breaks priority); lock-free books
(complexity unjustified); SPSC queues + single-owner matching (a
separate experimental architecture, not the mainline).

## D14. Market data recovery: snapshot + bounded replay + watermark

**Decision:** the publisher keeps a byte-bounded replay ring (16 MB
default) of every published envelope; clients recover with
`ReplayRequest(from_seq)` and fall back to per-symbol
`SnapshotRequest` when the ring has expired
(`ReplayUnavailable(oldest_seq)`); feed handlers apply with a
sequence watermark so replay/live overlaps are duplicate-safe.

**Stream sequences are ENGINE-assigned, one per event.** The engine
stamps a contiguous sequence on every event (each trade, the resting
remainder, each cancel) under the same lock that mutates the book —
assignment after mutation under one lock is airtight: the snapshot
capture reads (book, sequence) under that lock, so a capture either
sees an event's sequence and its effect together or neither. The
sequence counter is separate from the price-time order counter (the
order counter is consumed by every submission but only events reach
the wire — sharing one counter made the stream non-contiguous and broke
handler gap accounting; found by the convergence stress test).
The publisher no longer numbers events itself; the single-publishing-
thread contract (known-limitations.md) is what makes multi-producer
publish ordering well-defined.

**The first capture design was wrong and was found by testing, not
review.** The original snapshot read the book and the publisher's
sequence counter as two separate operations under the publication
mutex: a submit could mutate the book before the capture and publish
after it, so the snapshot contained an event's effect while the event
carried a higher sequence — the handler double-applied it (a
partially-filled maker decremented twice). The convergence stress test
(`ConcurrentProducerThreadAndSnapshotsConverge`, 2000 submits from a
producer thread racing 100 snapshot requests) now proves exact
reconstruction under that interleaving, deterministically.

**Snapshots carry per-order entries, not aggregated levels.**
Aggregated levels would strand the handler: subsequent Trade/
OrderCanceled messages reference individual order ids, so a level-only
snapshot makes the book silently diverge. Order entries (id/side/
price/qty, capped at 2000 per symbol) let the handler rebuild full
order-level state; the wire format carries the true `order_count` so
truncation is detectable.

**Control messages carry seq 0** (ReplayEnd/ReplayUnavailable/requests):
they are not stream events, so they neither advance the handler's gap
tracking nor consume stream sequences. Stale snapshots (seq ≤ the
handler's watermark) are **skipped** — applying them would clobber
newer state (found by the same stress test).

**`connect()` resets handler state; recovery replays from 1.** The
audit (M2) established that reconnecting with a stale book corrupts
state silently. The resolution: reset on connect, recover explicitly —
replay from the ring start (or snapshots when it has expired).

**Rejected:** aggregated-level snapshots (state divergence);
unbounded replay (memory); publisher-assigned event sequences
(not ordered with book mutation — the critical defect above);
applying stale snapshots (state clobbering).

## D12. Sanitizer-first development

**Decision:** every change runs ASan+UBSan and TSan before merging;
`relwithdebinfo` keeps `-DNDEBUG` so profiled builds match release.

**Evidence:** sanitizers caught a real use-after-erase in
`OrderBook::cancel` during Phase 2 and validated the SmallVector
move-assignment leak fix via LeakSanitizer.

## D15. Exchange functionality evaluation: deferred, with designs

The enhancement program asked to *evaluate* order modification,
self-trade prevention, and basic risk controls. Each was designed on
paper and **deferred** — the program's own priority ranking puts
"correctness, measurable engineering improvements and reproducibility
over feature count", and each feature below needs its own
benchmark-backed acceptance before it earns a place:

- **Order modification (reduce/increase/reprice):** a book-level
  `modify(id, new_qty/new_price)` with explicit priority rules is ~150
  lines and testable, but interacts with the O(1) id index (reprice must
  re-sequence) and with market data (new message types). Deferred: not
  needed by any measured workload yet.
- **Self-trade prevention:** requires participant/account identity on
  orders plus a policy (cancel-and-match vs skip-and-rest), both of
  which change matching semantics in observable ways. Deferred: the
  engine currently has no participant model at all.
- **Risk controls (max qty, price collars, exposure, rate limits):**
  cheap at the engine boundary (validation before the shard lock) but
  policy-dependent; an educational engine should not invent compliance
  numbers. Deferred; the validation hooks exist (reject-before-id).

Any of these can be added later as its own reviewed phase; their design
notes live here so the decision is recorded, not lost.
