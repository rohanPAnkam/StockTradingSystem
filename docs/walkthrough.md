# Technical Walkthrough & Interview Preparation

Rehearse this until you can give it **without reading**. Every claim
below is checked against the code and the benchmark artifacts. File
pointers are for study; in the room you speak, not read.

---

## 0. The 60-second pitch (memorise the shape)

> "It's a simplified exchange matching engine in C++20. Orders come in as
> limit or market, GTC/IOC/FOK; the engine matches continuously by
> price-time priority, executes at the maker's price, and keeps per-symbol
> books. I built two book implementations — a reference one on std
> containers and an optimized arena + intrusive-list one — and proved
> them equivalent by running the same random stream through both and
> comparing every trade. There are two engines with the same semantics: a
> global-mutex one and a per-symbol sharded one that scales to about
> 44 million orders a second on 4 threads where the global lock collapses
> to about 5 million. Market data goes out over a binary TCP protocol with
> snapshots, bounded replay and reconnect. Everything is tested under
> ASan, UBSan and TSan, and the benchmarks are reproducible from scripts.
> I also have a written audit trail: independent reviews found two real
> recovery bugs, which I stress-tested, fixed, and pinned with tests."

**Then stop.** Let them pick a thread. (For an external reader: the
repo's README states clearly it is educational, not production-grade.)

---

## 1. Architecture in five sentences

1. `MatchingEngine<Book>` owns one book per symbol, a mutex, id and
   sequence counters, and an order-id index (`include/exchange/engine.h`).
2. A `Book` (reference or optimized) stores price levels and matches an
   incoming order in one loop (`src/order_book.cpp:20-95`).
3. Trades are reported through `ITradeSink` (Observer); the
   `PublisherBridge` turns engine results into market-data messages.
4. `MarketDataPublisher` fans messages to TCP clients from bounded
   queues, keeps a replay ring, and answers snapshot/replay requests.
5. `FeedHandler` reconstructs the book from the stream with a sequence
   watermark, and recovers via replay or snapshot
   (`src/md/feed_handler.cpp`).

Diagram: `docs/diagrams/architecture.svg` (source `.mmd`).

---

## 2. Matching semantics — the questions you'll get

**"Walk me through one order."**
`submit()` → validate (qty, price, market+GTC) →
`symbol_index_of()` → id + priority sequence under the lock →
`book.add()` → `match_aggressive()` (best price, then earliest sequence;
trade at the maker's price; partial fills decrement both sides) →
remaining rests if limit+GTC (`rest_limit`), else remainder is
"canceled". Result: `AddResult{filled, remaining, canceled, trades}`;
`filled+remaining+canceled == qty`.

**"Why sequence numbers instead of timestamps?"**
Timestamps have resolution and clock problems; a monotonically
increasing counter assigned under the lock is exact, total and
deterministic. Smaller sequence = earlier priority.

**"Partial fills?"**
`qty = min(taker remaining, maker remaining)`; both decremented; maker
removed at zero and its id reported in `depleted_makers`; taker rests
the remainder. Invariant tested by the randomized/conservation suites.

**"FOK atomicity — how do you guarantee nothing happens on failure?"**
`qty_fillable()` walks the opposite book with the *same* crossing
predicate as the matcher, *before any mutation*; if `< qty`, reject
(`FokNotFillable`) with no trades and untouched book. Test:
`FokRejectedLeavesBookUntouched`. Note: the FOK rejection still consumes
an order id and priority sequence (audit trail) but emits **no stream
event**.

**"Cancellation complexity?"**
O(1). Book side: per-order locator (level iterator + list node) →
unlink. Engine side: `OrderId → SymbolIndex` index, pruned exactly:
inserted only when the taker rests, erased through `depleted_makers`
when makers die, erased on any cancel attempt. No stale entries (that
was a deliberate design choice; a lazy-prune map would leak entries for
orders that are never canceled).

**"What did the FOK pre-check *not* change?"**
It does a double walk (check + execute) — a deliberate simplicity/
correctness trade; the alternative is atomic check-and-commit during
matching. It costs a second scan of the levels the order crosses.

**"IOC vs market?"** IOC limit can rest? No — IOC cancels remainder. Market
orders never rest: IOC remainder canceled, FOK all-or-nothing, GTC
rejected (`InvalidTimeInForce`).

---

## 3. Memory layout — the two books

**"What's the difference between the books?"**
Same interface and semantics. Reference: `std::map<Price, Level>` with
`std::list<OrderNode>` levels and `unordered_map<OrderId, Locator>` —
simple, correct, heap-heavy. Optimized
(`include/exchange/fast_order_book.h`): order nodes in a flat arena
(`std::vector<Node>` + free list) — **zero per-order allocation**;
levels are intrusive doubly-linked lists threaded through the arena by
32-bit indices; levels still in a `std::map` (O(log L)).

**"How do you know the optimized one is correct?"**
The typed test suite runs every order-book test against both; a 5,000-op
randomized stream runs through both engines and compares full trade
ledgers and final book state (`tests/integration/test_invariants.cpp`);
the engine behavior suite is typed over all four engine×book combos.

**"What did you reject and why?"** (key story)
A sorted-`std::vector` level map: sweeps were cache-friendly, but a new
price inserted mid-book shifted the whole vector tail — at 10k levels
one insert moved ~80 KB; add_resting throughput fell to 0.33× and cancel
to 0.08× of reference. Rejected with data; recorded in
`docs/performance-analysis.md` (historical prototype run).

**"Where did the arena actually win?"**
Not in the median (single-thread bounds are dominated by the book work);
the wins show in the latency tails (max latencies lower, e.g. add_resting
at depth 10k: 45 µs vs 93 µs) and in benchmark ns/op tables where
measured. Both directions reported, not cherry-picked.

**Other memory choices:** fixed-point prices (`int64`, ×10⁴) for exact
comparison; `SmallVector<T,4>` for trades/depleted makers (inline, no
allocation for the common case; spills beyond 4).

---

## 4. Concurrency — the deepest part

**"Why does one mutex collapse with threads?"**
Every submit takes the same lock; threads queue. Measured: throughput
*falls* with threads (15.6M @ 1 → 5.1M @ 4 → 3.5M @ 16) and p99.9
explodes (125 ns → 24 µs → 509 µs) while p50 stays flat — the classic
lock-contention signature. Lock is the bottleneck, not matching.

**"Explain the sharded engine."**
One mutex per symbol shard (`include/exchange/sharded_engine.h`).
Cancellation routes without any shared index: the order id embeds the
shard (`id = symbol_index << 32 | counter`), so cancel extracts the
symbol and locks one shard. Symbol lookup uses 64 hash buckets (bucket
mutex per lookup/creation) + a fixed 65536-entry atomic pointer array
for lock-free shard lookup by cancel. Sequences are assigned under the
shard lock (exact price-time); ids are global-atomic (uniqueness only).
All counters are per-shard, so the submit path touches no shared cache
line except the symbol's own bucket.

**"Why did v1 and v2 fail?"** (this is the interview gold)
- v1: per-shard mutexes but a *shared* id→symbol index mutex and a
  `shared_mutex` symbol table — the "shared" lock serialized everyone:
  309 ns/op at 16 threads, no scaling.
- v2: id-embedded routing and bucketed table fixed that, but the
  counters (`total_order_ids_`, `total_sequences_`, `resting_count_`)
  were still global atomics updated per submit — cache-line ping-pong:
  352 ns/op at 8 threads.
- v3: all counters per shard. Submit touches only the symbol's bucket
  lock + shard lock. Result: run A 28.8M @ 2 threads, **43.9M @ 4** (~3x
  single thread), p99.9 250 ns, while the global engine is at 5.1M @ 4 —
  same run, same workload (`add_cross`, depth 100, optimized book, 200k
  ops/thread), 8.60x. A later post-review run on the same host gave
  23.6M @ 2 and 29.7M @ 4 vs 5.7M global (5.19x): quote 5-9x, always
  same-run; host load moves the absolute numbers.

**"Memory ordering — what do you actually rely on?"**
- `shards_[index].store(ptr, release)` / `.load(acquire)`: the shard is
  fully constructed (book, mutex, counters) before the pointer is
  published; cancel's acquire load sees a complete object.
- `shard_count_` and simple counters: `relaxed` — no ordering
  dependency; ordering for creation is provided by the bucket mutex,
  and cancel only needs the ptr acquire.
- `last_published_seq_`, `messages_published_`, stop flag, buffer caps:
  relaxed atomics (diagnostics / flags).
- The real ordering that matters for correctness is **lock**-based:
  snapshot capture reads book + event sequence under the **engine**
  lock; sequences are stamped under the same lock. Don't overclaim
  lock-free.

**"Same-symbol contention?"**
Sharding does nothing for one hot symbol — it serializes on its shard
mutex, measured ≈ global engine plus ~10-15 ns overhead. Honest limit.
Next step would be per-symbol queueing/batching, not sharding.

**"Why not lock-free?"**
Complexity and verification cost are enormous; a simplified engine
should be correct and explainable. If I needed it, the first step is
single-owner matching with SPSC queues (separate architecture), not
lock-free books.

**"How do you test concurrency?"**
Conservation property test: multi-threaded submits/cancels must satisfy
`submitted == 2×traded + canceled + resting` (each trade moves qty from
maker and taker) — typed over all four engine×book combos, run under
TSan. The stress test for market-data consistency runs a producer
thread + snapshot-requesting thread and requires handler book == engine
book exactly (that test found two real bugs: stale snapshots clobbering
newer state, and the publisher-assigned-sequence race).

---

## 5. Market data: framing, sequences, recovery

**"Wire format?"**
Length-delimited binary stream over TCP. Header 20 bytes: magic `MDE1`
(4), version (2), message type (2), payload length (4), stream sequence
(8); fixed-size payloads (OrderAdded 29, OrderCanceled 20, Trade 37
bytes); variable SnapshotReply 20 + 25×N. All little-endian (static_assert).
Decoder validates magic/version/length/type/side and **exact** lengths.
TCP split/merge is handled by buffering + framing; a whole test file
sends split frames, bad versions/lengths/sides, disconnects, timeouts.

**"What are the two sequence counters?"**
- `next_sequence_`: price-time priority, consumed on every accepted
  submission (per shard in the sharded engine).
- `next_event_seq_`: contiguous stream sequence for **published events
  only** (each trade, resting remainder, each cancel).
Separating them matters: sharing one counter made event sequences
non-contiguous (order arrivals consume counter values that never hit the
wire), which broke the feed handler's gap accounting — found by the
consistency stress test. The stream sequence must be gap-free.

**"How is a snapshot consistent?"**
Sequence is stamped under the engine lock (after the book mutation,
before releasing the lock); the provider
(`engine.snapshot_capture`) reads **book and sequence under the same
lock**. A capture either sees an event's effect and its sequence
together or neither: events with seq ≤ capture.seq are fully reflected;
no event with seq > capture.seq is. Events that race the publish (not
yet on the wire) are applied later by their sequence. The publisher
serializes capture against ring writes with a publication lock.
**This was wrong in my first design** (book read and publisher seq read
were separate; a snapshot could contain an event's effect while the
event carried a higher seq → handler double-applied: a partially-filled
maker decremented twice). Fixed by engine-assigned sequences; pinned by
the multi-threaded stress test. That's the strongest debugging story to
tell.

**"Replay?"**
Publisher keeps a byte-bounded ring (16 MB default) of stored
envelopes. `ReplayRequest{from_seq}` re-sends ring entries ≥ from_seq,
then `ReplayEnd{end_seq}`; if from_seq < oldest → `ReplayUnavailable`;
`from_seq > newest` → empty replay + ReplayEnd. Control messages carry
seq 0 (not stream events).

**"Duplicate handling / reconnect?"**
Feed handler keeps `applied_watermark_`: applies only messages with
seq > watermark (plus full state replacement for newer snapshots);
stale snapshots (seq ≤ watermark) are skipped; OrderAdded is idempotent;
unknown maker/cancel ids are skipped. `connect()` resets handler state
(a stale book is worse than an incomplete one) → recovery replays from 1
or snapshots. Demo client reconnects with bounded exponential backoff.
Replayed duplicates below the watermark do not inflate gap counts (gap
tracking resumes only above it).

**"Slow consumer / security?"**
Per-client bounded queue (1 MiB) → disconnected instead of blocking the
feed; byte-bounded replay ring; rx buffer bounded (~64 KiB + frame);
provider exceptions contained (§Medium fixes); no auth/TLS — documented
educational scope.

---

## 6. Benchmark methodology — what to say, and what to distrust

- **Two instruments, one boundary:** `latency_bench` times exactly one
  engine call (`now(); step(); now()`), 100k untimed warmup, percentiles
  from a full sort; `micro_benchmarks` uses Google Benchmark
  `UseManualTime()` + `SetIterationTime()` around exactly one call with
  the same `steady_clock`. Both agree at ~42-50 ns/op at depth 100.
  (The original micro-benchmark timed its own PauseTiming overhead —
  ~586 vs 42 ns; found and fixed in the audit. Tell this story: it
  shows measurement judgment.)
- **Steady-state workloads:** `add_cross` (crossing one level; book
  depth stays fixed), `add_resting`, `market_sweep`, `cancel`, `mixed`
  — each iteration one operation, upkeep/refill untimed.
- **Percentiles:** p50/p90/p99/p99.9 + min/max/mean from full sort of
  per-op latencies. Report tails honestly.
- **Platform caveats:** Apple M2 has a 41.7 ns clock tick — "42 ns" is a
  one-tick floor; wall throughput (16M ops/s ⇒ ~62 ns/op) bounds true
  cost. Machine had background load (recorded); absolute ns are
  indicative, relative same-run comparisons valid. Linux numbers are a
  separate baseline (never compare absolute latency across hardware).
- **The 8.60× comparison is like-for-like:** same CSV row set, same run:
  `add_cross`, depth 100, optimized book, 200,000 ops/thread, global vs
  sharded, threads 1-16. Recorded run A: 5,102,212 vs 43,903,577 at 4
  threads = 8.60×; run B (post-review pipeline, same host/workload):
  5,720,000 vs 29,680,000 = 5.19×. Quote the range (5–9×) and always a
  same-run ratio — absolute sharded throughput moves with host load, the
  pattern (global collapses, sharded scales then flattens) is stable and
  reproduces on the Linux VM.
- **What I'd distrust / fix next:** no CPU affinity pinning on macOS
  (taskset-equivalent impossible), background load, 4P+4E cores → 8/16
  thread scaling flattens for hardware reasons; perf counters and
  flame graphs need bare-metal Linux.
- **Linux: what is validated.** All suites pass on Ubuntu 24.04 aarch64
  (gcc 13.3, 4-vCPU VM); the relative sharding result reproduces (≈6–7×
  at 4 threads). VM absolute latencies are not meaningful (virtualized
  clock reads; no PMU → perf counters unsupported). x86-64 bare metal
  remains: `./scripts/linux-validate.sh` produces the report in one
  command. See `docs/linux-validation-results.md`.
- **Reproduce:** `./scripts/run_benchmarks.sh` → `bench_results/` (JSON,
  CSV, report.md); `./scripts/linux-validate.sh` on Linux.

---

## 7. Rapid-fire answers

| Question | Short answer |
|---|---|
| Why integer prices? | exact comparisons; no FP rounding at tick boundaries |
| Trade price: bid, ask, or midpoint? | maker's price (standard exchange rule) |
| What is O(1) cancel built on? | id→symbol index + per-book locator (level, node) |
| Why is the id index maintained via `depleted_makers`? | book reports fully consumed makers → exact pruning, no stale entries |
| FOK reject side effects? | order id + priority seq consumed; no event; book untouched |
| What's a crossed book, and prove it can't persist? | bid ≥ ask; incoming order consumes all crossing levels → what remains cannot cross |
| Conservation law? | `submitted == 2×traded + canceled + resting` |
| Why does the feed handler need a watermark? | replay/live overlaps and snapshots must not double-apply |
| Why is reconnect resetting state? | stale reconstruction silently corrupts; reconnect must replay/snapshot |
| Why 64 buckets / 65536 symbols? | bound the fixed shard pointer array for lock-free lookup; documented cap |
| Why is the event sequence separate from the priority sequence? | stream events must be contiguous for gap detection |
| What breaks if you share them? | handler gap accounting; found by stress test (see §5) |
| Two book implementations — isn't that maintenance burden? | it's the correctness oracle + measurement baseline; equivalence is tested |
| What would you do with more time? | Linux x86-64 numbers, hot-symbol queueing, order modify + self-trade prevention + risk checks (designs recorded, deferred), perf-guided tuning |
| Biggest weakness? | single-producer publish, hot-symbol contention, no persistence/auth, snapshot cap 2000 orders/symbol — all documented |

---

## 8. Weaknesses to volunteer (never hide them)

1. **Not production-grade** — no auth/TLS, single publisher process,
   in-memory only, no persistence.
2. **Sharding doesn't fix a hot symbol**; same-symbol throughput ceiling
   remains one lock.
3. **Single publishing thread** contract; multi-producer publish is
   out of scope.
4. **Snapshots cap at 2000 orders/symbol** (truncation detectable on
   the wire via true order_count).
5. **Deferred features** — order modification, self-trade prevention,
   risk controls; evaluated in `docs/design-decisions.md` D15.
6. **Linux** — aarch64 VM validation complete (all suites, sharding
   reproduces; VM numbers not representative — no PMU, virtualized
   clock); x86-64 bare-metal remains, one command away
   (`scripts/linux-validate.sh`; report format in
   `docs/linux-validation-results.md`).

---

## 9. Five-minute talk track (order to speak in)

1. Problem + 60s pitch (§0).
2. One order through the engine, including FOK and cancel (§2).
3. The two books + equivalence proof + the rejected vector (§3).
4. Contention story v1→v2→v3 + measured 5–8.6× (§4) — the centrepiece.
5. Snapshot consistency + the bug the stress test found (§5) — shows
   testing discipline.
6. Benchmarks: what's measured, what's quantized, what's pending (§6).
7. Limitations (§8) and what you'd do next.

Rehearse against a friend/recorder; if you can't explain the
cache-line ping-pong with the v2 numbers from memory, re-read §4.
