# Final Pre-Publication Review

Independent review of the completed implementation against the
pre-publication checklist. Findings are categorized by severity; each
fix is in the git history with the tests that pin it. This document is
the record of the review itself — including the two real defects the
review found and how they were resolved.

## 1. What the review verified (with evidence)

| Claim | Verified by | Result |
|---|---|---|
| Price-time priority, both books | typed unit suite + 5000-op randomized equivalence test (`tests/integration/test_invariants.cpp`) | identical ledgers, deterministic |
| Reference/optimized book equivalence | same suite, byte-identical trade sequences + final books | ✅ |
| Order-id lifecycle, O(1) cancel | `test_engine.cpp` lifecycle tests; index invariant asserted in concurrent conservation test | ✅ |
| Sharded engine scaling | pipeline artifacts `bench_results/latency.csv`: global 5,102,212 vs sharded 43,903,577 ops/s at 4 threads, identical conditions (same book, depth, ops/thread, run) | 8.60x, p99.9 250 ns — a later re-run on the loaded host gave 5.72 M vs 29.68 M (5.19x); direction stable, ratio host-load dependent |
| v1/v2 sharding iterations | recorded development measurements (D13); v1/v2 code was never committed — noted as historical, v3 fully reproducible | see §5 |
| Snapshot consistency | `ConcurrentProducerThreadAndSnapshotsConverge`: 2000 producer submits racing 100 snapshot requests; handler book == engine book exactly, 5/5 repeats | ✅ (after fix, see §2) |
| Replay correctness | `test_market_data_recovery.cpp`: replay recovery, gap-free, duplicate-free, unavailable→snapshot fallback | ✅ |
| Duplicate event handling | watermark + idempotent OrderAdded + skip-unknown maker/cancel; idempotency test | ✅ |
| TCP protocol robustness | scripted raw-server suite (partial frames, bad lengths/versions/types/sides, disconnects, timeouts) | ✅ |
| Clean-checkout reproducibility | fresh `git clone` → debug + release build + full test suite | ✅ |
| Sanitizers | ASan+UBSan, TSan, debug, release — all pass (140 tests) | ✅ |

## 2. Defects found by this review, and their fixes

### CRITICAL (found): snapshot capture raced publication — recovery could both double-apply and lose events
The original capture read the book and the publisher's sequence counter
as separate steps. A submit could mutate the book before the capture and
publish after it: the snapshot then contained an event's effect while
the event carried a higher sequence → the handler re-applied it (a
partially-filled maker decremented twice), or the reverse (event skipped
while its effect was missing from the snapshot).
**Fix:** stream sequences are now ENGINE-assigned — one contiguous
sequence per event, stamped under the same lock that mutates the book,
and the capture reads (book, sequence) under that lock. A separate
counter from the price-time order counter keeps the stream contiguous.
**Pinned by:** the convergence stress test (multi-threaded producer +
snapshot requests), which failed before and passes deterministically
after (5/5 repeats).

### HIGH (found): stale snapshots clobbered newer handler state
A snapshot captured before events the handler had already applied could
arrive after them and replace the newer state; the watermark then
blocked re-application → silently missing orders (the stress test
measured exactly that: 214 vs 426 orders).
**Fix:** snapshots obey the same watermark gate as events — applied only
when their sequence is newer than the handler's state.
**Pinned by:** the same stress test.

### HIGH (found): publisher-assigned sequences were not ordered with queue insertion
Two concurrent publishes could enqueue out of sequence order; the
handler then counted a gap and skipped the real event.
**Fix:** sequences come from the engine (total order under its lock);
the publisher documents and assumes a single publishing thread
(known-limitations.md).

### MEDIUM (fixed)
- Snapshot truncation at 2000 orders was undetectable → wire format now
  carries the true `order_count`.
- A client-controlled SnapshotRequest for an unknown symbol could throw
  through the serve thread (`std::terminate`) → provider wrapped in
  try/catch; the request goes unanswered instead.
- `ensure_symbol` null-deref at the 65536-symbol cap → now throws.
- Client fds leaked when run() exited via stop() → destructor closes
  them.
- `run()` before `listen()` busy-polled → early return.
- Replayed duplicates below the watermark inflated the gap counter →
  gap tracking now runs only above the watermark.
- Sharded-engine comment claimed "no shared lock on the submit path" —
  imprecise (the symbol's own bucket lock is taken) → wording corrected.

### LOW (documented, not changed)
- Sharded engine + multi-threaded market data publish is out of scope
  (per-symbol sequences don't form one global stream; single-producer
  contract documented).
- v1/v2 sharding numbers are development measurements, not pipeline
  artifacts (code was never committed); D13 now says so explicitly.
- 2^32 orders per symbol before sharded id wrap; 2^64 stream sequence
  wrap; both documented as unreachable.

## 3. Concurrency-claim verification (independent)

- **v1 failure:** a shared id→symbol index mutex serialized every
  submit — hidden global bottleneck (309 ns/op at 16 threads).
- **v2 failure:** global atomic counters per submit — cache-line
  ping-pong (352 ns/op at 8 threads).
- **v3 success:** id-embedded cancel routing (no shared index), bucketed
  symbol table, and all counters per-shard — the submit path touches
  only the symbol's own bucket and shard locks. Eliminated shared
  cache lines = the counters; verified by the 5-8.6x scaling measurement
  (run-to-run range; see performance-analysis.md).
- **ID uniqueness:** `(symbol_index << 32) | per-shard counter`,
  counter incremented under the shard lock; global engine ids are dense
  under the global lock.
- **Same-symbol contention:** serializes on one shard mutex — measured
  equal to the global engine plus ~10-15 ns overhead (honest).
- **Remaining limitations:** per-op sharding overhead; hot-symbol
  collapse; 65536 symbols; non-dense sharded ids.

## 4. Benchmark methodology verification

The 43.9M / 5.1M / 8.60x / p99.9-250ns claims were re-derived from the
pipeline CSV artifact: both engines ran the identical workload
(add_cross, depth 100, optimized book, 200k ops/thread, same run, same
harness). Timing boundaries: both instruments time exactly one engine
call (manual timing); warmup 100k ops; no affinity pinning on macOS
(documented); machine load was non-zero (documented, indicative numbers
— the Linux runbook is the publication path). Percentile computation:
full sort, index = p·n, clamped — standard.

## 5. Security and reliability

- Malformed packets: exact-length checks per type, magic/version
  validation, side-byte validation, unknown types rejected, rx buffers
  bounded (~64 KB worst case per client).
- Resource exhaustion: per-client queue caps with slow-consumer
  disconnect; replay ring byte-bounded; snapshot payload capped; symbol
  table capped at 65536.
- Connection lifecycle: fd ownership audited (no double-close);
  destructor closes listener + clients; run() exits within the poll
  timeout after stop().
- Memory safety: ASan/UBSan/TSan clean across all suites; the two
  defects in §2 were memory-safe but logically wrong — caught by tests,
  not sanitizers.
- Exception safety: SmallVector grow is strongly exception-safe;
  provider exceptions contained; book-push-before-map-insert prevents
  the allocation-failure desync.
- **Not production-grade**: plain TCP, no auth, no TLS, single
  publisher process, educational scope (see known-limitations.md).

## 6. Linux validation

**Linux aarch64 validation executed** (Ubuntu 24.04 VM, 4 vCPU, gcc 13.3,
kernel 6.8; full report in
[docs/linux-validation-results.md](linux-validation-results.md)): all
four suites pass — debug, release, ASan+UBSan, TSan — including the
multi-threaded conservation and snapshot/replay tests under TSan. The
one-command `scripts/linux-validate.sh` produced the report. The
relative sharding result (≈6-7× at 4 threads) reproduces; absolute
latency in the VM is not meaningful (virtualized clock reads; no PMU, so
`perf stat` counters report `<not supported>`). **x86-64 bare-metal is
still pending** — the same script on the target box closes it, and
bare metal will additionally provide working perf counters. No numbers
were simulated or extrapolated; Linux VM, Linux x86-64 and macOS remain
separate baselines.

## 7. Unresolved technical risks

1. **Single-producer publish** — multi-threaded producers + market data
   needs a per-symbol or lock-protected publish path (documented
   limitation).
2. **Hot-symbol contention** — sharding does not help one busy symbol;
   a production fix (symbol-level queueing/batching) is out of scope.
3. **Linux x86-64 bare-metal numbers pending** — Linux aarch64 VM
   validation is complete (correctness + relative scaling); absolute
   x86-64 latency and perf counters still need the target box.
4. **Snapshot truncation** at 2000 orders/symbol is now detectable but
   still lossy for larger books.
5. **No persistence/durability** — engine and feed state are in-memory
   only.
6. **Deferred features** (order modification, self-trade prevention,
   risk controls) — evaluated and recorded in D15; not implemented.

## 8. Publication-readiness assessment

**Ready for presentation as an educational, performance-oriented
matching engine portfolio project** — with accurate claims, reproducible
artifacts, and a review trail showing how independent scrutiny found and
fixed two real recovery defects. For interviews: every headline number
is re-derivable from `scripts/run_benchmarks.sh` artifacts; every
"rejected design" (sorted-vector levels, sharding v1/v2, publisher-
assigned sequences) has measured reasons in `docs/design-decisions.md`.
Do **not** present it as production-grade; the README and
known-limitations.md state the boundaries explicitly.

Priority summary: 0 open critical, 0 open high, 0 open medium; low
items and unresolved risks are documented above.
