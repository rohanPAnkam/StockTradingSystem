# Architecture

This document describes the design of the simplified exchange matching
engine. It covers the core (order management + matching), the performance
considerations of Phase 3, and the market data interface of Phase 4.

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
| `OrderBook` | `include/exchange/order_book.h`, `src/order_book.cpp` | Single-symbol book: storage, matching, cancellation |
| `MatchingEngine<Book>` | `include/exchange/engine.h` | Symbol routing, id/sequence assignment, locking, trade dispatch |
| `ITradeSink` | `include/exchange/trade.h` | Trade callback used by tests, benchmarks and the market data publisher |

## Data representation

- **Price** (`Price = std::int64_t`): fixed point with scale 10⁴
  (1 tick = 0.0001). Exact arithmetic, no floating point in matching.
- **Quantity** (`Quantity = std::uint64_t`): shares; 0 is rejected.
- **OrderId / Sequence** (`std::uint64_t`): monotonically increasing,
  assigned by the engine under lock. Sequence is the "time" in price-time
  priority — it orders equal-priced resting orders by arrival.

## Order book storage (Phase 1/2 reference implementation)

Per side, a `std::map<Price, Level>` where `Level` is a `std::list<OrderNode>`
in ascending arrival-sequence order:

- bids: ascending map, best bid read from `rbegin()`
- asks: ascending map, best ask read from `begin()`
- O(1) cancel via `std::unordered_map<OrderId, Locator>` holding
  `{level iterator, node iterator}`.

This design favors correctness and clarity. Phase 3 replaces the node-based
containers with an arena + intrusive lists + a sorted level vector and
quantifies the difference (see `docs/performance-analysis.md`).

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
- Cancellation is O(number of symbols) — a documented simplification; the
  engine cannot safely prune an id→symbol index because maker depletion
  after a partial fill is not reported back.

## Threading model

- `OrderBook` is **not** thread-safe; the engine owns the lock.
- `submit()` and `cancel()` are thread-safe entry points.
- Property test `ConcurrentSubmissionsPreserveBookInvariants` verifies
  conservation (`submitted == traded + canceled + resting`) under
  multi-threaded load and is run under ThreadSanitizer.

## Market data (Phase 4)

A `MarketDataPublisher` subscribes to engine events (adds, cancels,
executions) and fans them out over TCP to `FeedHandler` processes. See
`docs/architecture.md#market-data` section (added in Phase 4) for protocol
details.
