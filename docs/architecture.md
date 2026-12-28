# Architecture

This document describes the design of the simplified exchange matching
engine. It covers the core (order management + matching), the performance
considerations of Phase 3, and the market data interface of Phase 4.

![Architecture diagram](diagrams/architecture.svg)

Diagram sources: [mermaid](diagrams/architecture.mmd) ·
[SVG](diagrams/architecture.svg) (regenerate with
`python3 scripts/gen_architecture_svg.py`).

## Overview

```mermaid
flowchart LR
    subgraph Clients
        A[Trader A]
        B[Trader B]
        C[Trader C]
    end

    subgraph Engine
        ME[MatchingEngine]
        subgraph Books
            OB1["OrderBook AAPL"]
            OB2["OrderBook MSFT"]
        end
    end

    subgraph MarketData
        MD[MarketDataPublisher]
        FH[FeedHandler]
    end

    A -->|submit / cancel| ME
    B -->|submit / cancel| ME
    C -->|submit / cancel| ME
    ME --> OB1
    ME --> OB2
    ME -->|trades| MD
    MD -->|TCP socket| FH
```

## Core components

| Component | File | Responsibility |
|---|---|---|
| `OrderRequest` | `include/exchange/order.h` | Client-facing order: side, type, TIF, symbol, price, quantity |
| `OrderBook` | `include/exchange/order_book.h`, `src/order_book.cpp` | Reference book (std containers): storage, matching, cancellation |
| `FastOrderBook` | `include/exchange/fast_order_book.h`, `src/fast_order_book.cpp` | Optimized book (arena + intrusive lists), identical semantics |
| `MatchingEngine<Book>` | `include/exchange/engine.h` | Symbol routing, id/sequence assignment, locking, trade dispatch |
| `ITradeSink` | `include/exchange/trade.h` | Trade callback used by tests, benchmarks and the market data publisher |
| `MarketDataPublisher` | `include/exchange/md/publisher.h` | TCP fan-out of engine events |
| `FeedHandler` | `include/exchange/md/feed_handler.h` | Feed client: decode + book reconstruction |
| `PublisherBridge` | `include/exchange/md/publisher_bridge.h` | Translates engine results into publications |

## Data representation

- **Price** (`Price = std::int64_t`): fixed point with scale 10⁴
  (1 tick = 0.0001). Exact arithmetic, no floating point in matching.
- **Quantity** (`Quantity = std::uint64_t`): shares; 0 is rejected.
- **OrderId / Sequence** (`std::uint64_t`): monotonically increasing,
  assigned by the engine under lock. Sequence is the "time" in price-time
  priority — it orders equal-priced resting orders by arrival.

## Order book storage

Two implementations behind the same interface (the typed order-book unit
suite runs against both; integration tests exercise the reference book):

- **Reference (`OrderBook`)** — per side a `std::map<Price, Level>` where
  `Level` is a `std::list<OrderNode>`; O(1) cancel via an order-id locator
  map. Correct and simple; every order touches several heap allocations.
- **Optimized (`FastOrderBook`, Phase 3)** — order nodes in a flat arena
  (`std::vector<Node>` + free list), each level an intrusive doubly linked
  list threaded through the arena by 32-bit pool indices, levels in a
  `std::map` for O(log L) insert/erase. No per-order allocation.

A flat sorted level *vector* was prototyped and measured: sweeps were
cache-friendly, but mid-book inserts shifted the whole vector tail (at 10k
levels one add moved ~80 KB), collapsing add throughput to ~30% of the
reference book. The final design keeps map levels. Full experiment numbers:
`docs/performance-analysis.md`.

## Matching rules (Phase 2)

1. Incoming orders match continuously (no auctions).
2. A limit order crossing the opposite book executes immediately; the
   unfilled remainder rests unless IOC/FOK.
3. Best price first; within a price level, lowest sequence (earliest
   arrival) first.
4. Trades execute at the **resting (maker)** order's price.
5. Market orders never rest: they sweep the opposite book. TIF semantics:
   IOC (default) cancels the remainder, FOK is all-or-nothing, GTC is
   rejected as `InvalidTimeInForce`.
6. FOK pre-checks fillability before mutating the book (atomic reject).
7. Partial fills: both maker and taker quantities are decremented; a maker
   at zero is removed from its level; an empty level is removed from the map.

## Matching engine (Phase 2)

- One `MatchingEngine<Book>` owns a book per symbol (created lazily) and
  routes by symbol name (`std::unordered_map<std::string, SymbolIndex>`).
- All access is serialized by a single mutex: correct, simple, and the
  baseline for the contention analysis of Phase 3.
- The engine assigns ids/sequences before the book sees the order; trades
  are delivered to an optional `ITradeSink` in execution order.
- Cancellation is O(1) via an id → symbol index maintained exactly: the
  taker is indexed when it rests, maker ids are pruned when fully
  depleted (books report depletion through `AddResult::depleted_makers`),
  and cancel attempts remove the entry.

## Threading model

Two engines with identical matching semantics:

- **`MatchingEngine<Book>`** — one engine-wide mutex. Correct, simple,
  the contention baseline.
- **`ShardedMatchingEngine<Book>`** — one mutex per symbol; order ids
  embed the symbol index (O(1) cancel routing, no shared index); 64
  hash buckets for the symbol table; fixed 65536-symbol shard array;
  per-shard sequences assigned under the shard lock (price-time priority
  stays exact). Measured: 29.7-43.9 M ops/s at 4 threads across recorded
  runs (global engine: 5.1-5.7 M at the same thread count), p99.9 in the
  sub-microsecond range (see docs/performance-analysis.md Experiment 5;
  design history in docs/design-decisions.md D13).

Both engines: `OrderBook` is **not** thread-safe — the engine owns the
locking. Trade callbacks run under the (shard) lock: order preserved
within a symbol, unspecified across symbols. Property tests
(`ConcurrentSubmissionsPreserveBookInvariants`,
`tests/integration/test_engine_concurrency.cpp` — parameterized over all
four engine/book combinations) verify conservation under multi-threaded
load and pass under ThreadSanitizer.

## Market data (Phase 4)

### Wire protocol

A stream of length-delimited binary messages over TCP:

```
+-----------------+  4 bytes  magic 0x4D444531 ("MDE1")
| Header          |  2 bytes  version (1)
|                 |  2 bytes  message type
|                 |  4 bytes  payload length
|                 |  8 bytes  publisher sequence number
+-----------------+
| Payload         |  OrderAdded | OrderCanceled | Trade (fixed layout)
+-----------------+
```

All integers little-endian (compile-time checked; x86-64/ARM64 hosts).
Message types: `OrderAdded` (resting remainder), `OrderCanceled`, `Trade`
(maker/taker ids, price, qty, taker side).

### Publisher

- Engine events are published from the engine thread via
  `PublisherBridge::on_submit/on_cancel`; each publish appends one encoded
  envelope to every connected client's queue **and to a bounded replay
  ring** (16 MB default, evicted by bytes).
- A dedicated thread runs `MarketDataPublisher::run()`: `poll()`-based
  accept + non-blocking sends + servicing of client recovery requests
  (`SnapshotRequest`, `ReplayRequest`).
- **Snapshots** are built through a provider callback (the application
  resolves the symbol index and calls `engine.snapshot(...)`); capture is
  serialized against publication by `publication_mutex_`, and the reply
  carries the stream sequence the snapshot is consistent at — events
  after that sequence apply on top, earlier ones are skipped.
- **Replay** re-sends ring-buffered envelopes from the requested
  sequence and ends with a `ReplayEnd` marker; if the requested sequence
  predates the ring, the publisher answers `ReplayUnavailable(oldest_seq)`
  and the client falls back to snapshots.
- **Slow-consumer policy**: a client whose queue exceeds
  `max_buffered_bytes()` (1 MiB default) is disconnected rather than
  stalling the feed for everyone.

### Feed handler

`FeedHandler` connects, frames the stream, decodes messages, and
reconstructs per-symbol top-of-book state:

- `OrderAdded` inserts a resting order (idempotent: duplicates do not
  double-count); `Trade` decrements the **maker** (publication order is
  trades first, taker's `OrderAdded` after — the taker never needs a
  decrement); `OrderCanceled` removes the remainder.
- Per-symbol aggregated level maps give best bid/ask with quantity.
- Sequence continuity is validated; gaps are counted and reported.
- **Recovery**: `connect()` resets reconstruction state;
  `send_replay_request(from_seq)` recovers missed events (control
  messages carry seq 0 and do not advance the stream); when history has
  expired, `send_snapshot_request(symbol)` replaces the symbol's state
  with a consistent snapshot. An applied-sequence watermark makes
  application duplicate-safe. The demo tool reconnects with bounded
  exponential backoff (100 ms → 3.2 s, 10 attempts) and replays from 1.
- Verified end-to-end by `tests/integration/test_market_data_recovery.cpp`
  (snapshot catch-up, replay, replay-unavailable fallback, duplicate
  idempotency) and the original `test_market_data.cpp` e2e.

### Demo

```
./build/debug/md_publisher_demo --port=5555   # waits for a subscriber,
                                              # then runs a scripted session
./build/debug/md_feed_handler 127.0.0.1 5555  # prints feed + top-of-book
```
