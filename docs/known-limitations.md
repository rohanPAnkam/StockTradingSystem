# Known Limitations

This project is a **performance-oriented educational exchange matching
engine**, not production-grade HFT infrastructure. The limitations below
are deliberate scope boundaries; each is called out where relevant in the
code.

## Matching semantics

- **No self-trade prevention.** Orders have no participant identity; the
  engine will happily match two orders from the same account.
- **No order modification.** Orders are add/cancel only; no
  quantity-reduce/increase or price modification (a future phase).
- **No priority beyond price-time.** No pro-rata, no maker-taker fee
  logic, no hidden/iceberg orders, no pegged orders, no auction phases.
- **No risk controls.** No maximum order quantity, price collars,
  per-account exposure limits, or rate limits beyond rejecting
  non-positive prices and zero quantities.
- **Order-id and sequence counters wrap at 2⁶⁴** (unreachable in practice;
  asserted pool limits guard the book-side index width).
- **Book-level APIs assume unique order ids.** The engine guarantees
  uniqueness; calling `OrderBook::add` directly with a duplicate id
  triggers an assertion in debug builds and is undefined otherwise.

## Concurrency

- **MatchingEngine: single engine-wide mutex.** All symbols serialize
  through one lock; measured contention collapse at 4-8 threads (see
  `docs/performance-analysis.md`).
- **ShardedMatchingEngine:** per-symbol mutexes, but
  - **same-symbol hot spots serialize** on one shard mutex (no benefit
    over the global engine there, plus ~10-15 ns/op overhead);
  - **order ids are not dense** (symbol index embedded in the high 32
    bits); 2^32 orders per symbol before id wrap;
  - **65536 symbols maximum** (`kMaxSymbols`; exceeding it rejects
    orders with `RejectReason::SymbolLimitReached`);
  - cross-symbol trade delivery order is unspecified.
- **Trade callbacks run under the (shard) lock.** Sinks must not block or
  re-enter the engine (documented on `ITradeSink`).
- **Introspection APIs are not thread-safe.** `book()`, `symbol_index()`,
  `has_symbol()`, counters: call when quiesced.
- **No lock-free structures.** Deliberately; correctness first.

## Market data

- **Replay is bounded.** The publisher's replay ring holds the last
  ~16 MB of envelopes; a request older than the ring gets
  `ReplayUnavailable` and must fall back to snapshots.
- **Single publishing thread.** The publisher assumes one thread calls
  `publish_*` (the engine's event order is a total order only under one
  producer). Multi-producer publish is not supported; the sharded
  engine's sequences are per-symbol, so the market data pipeline is
  designed around the global-lock engine.
- **Snapshots are capped** at 2000 orders per symbol
  (`kSnapshotMaxOrders`); the wire format carries the true
  `order_count`, so truncation is detectable client-side.
- **Snapshots are per-symbol** (requested explicitly); there is no
  multi-symbol atomic snapshot.
- **`publish_*` must not be called from an `ITradeSink` callback**
  (which runs under the engine lock; the snapshot path takes the engine
  lock while holding the publication mutex).
- **Reconnect resets handler state** by design (see
  `design-decisions.md` D14): recovery replays from 1 or snapshots; a
  caller that skips recovery gets an incomplete book without a hard
  error (replayed/unknown maker ids are skipped silently).
- **Sequence gaps are reported, not repaired** automatically: the
  handler counts them; the caller decides whether to recover.
- **No authentication/encryption**; plain TCP, loopback/demo use.
- **No per-client message filtering**; every client receives every
  message.
- **Slow-consumer policy is disconnect** (bounded queues), not
  back-pressure to the engine.
- **Unbounded client count** (memory is bounded per client, but the
  number of clients is not capped).

## Benchmarking

- **macOS numbers are indicative.** Taken on Apple M2 with background
  load; `steady_clock` latencies are quantized to the 41.7 ns tick.
- **Linux: correctness validated, performance still VM-only.** All
  suites (debug/release/ASan/TSan) pass on Ubuntu 24.04 **aarch64** in a
  4-vCPU VM (`docs/linux-validation-results.md`). The VM exposes no PMU
  (perf counters unsupported) and its virtualized clock reads inflate
  per-op latency ~8x, so the Linux benchmark numbers there are a VM
  baseline only: do **not** compare them with the macOS host numbers. A
  bare-metal **x86-64** run is still pending — `scripts/linux-validate.sh`
  produces the report in one command.
- **The sorted-vector prototype data is historical** (the variant no
  longer exists in the tree); it cannot be reproduced by the current
  pipeline.
- **Cross-platform latency comparison is invalid**; only same-machine,
  same-run comparisons are claimed.

## Platform

- **POSIX only** (Linux/macOS): sockets, poll, sysctl. No Windows
  support.
- **Little-endian hosts assumed** for the wire protocol (compile-time
  checked; x86-64 and ARM64 are little-endian).
