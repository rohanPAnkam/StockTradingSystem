# Beginner's Guide: Understanding This Project From Zero

This guide assumes no prior knowledge of exchanges, C++ systems
programming, or networking. It explains every concept the project uses,
how to run it, what output to expect, and why each design decision was
made. Read it top to bottom once; then read it again alongside the code.

---

## Part 1 — What problem does this project solve?

A **stock exchange** is a marketplace where buyers and sellers meet.
Real exchanges (NYSE, Nasdaq) and trading firms (HRT, Jane Street,
Optiver — the companies this project is aimed at) run software that
does this meeting automatically, millions of times per second.

The software that does the "meeting" is called a **matching engine**.
Its job in one sentence:

> When someone wants to buy and someone wants to sell at compatible
> prices, execute the trade. When nobody is compatible, store the
> orders in an **order book** and keep them for later.

Think of it like this: you go to a fruit market wanting to buy apples
for at most ₹100/kg. A vendor wants to sell for at least ₹95/kg. You
are *compatible* (100 ≥ 95): a trade happens at some price in between.
The matching engine's rules decide *at exactly which price* and *in
what order* people get matched. This project implements those rules in
C++20, fast enough to handle millions of orders per second.

### The two jobs in detail

1. **Matching** — decide which buy order pairs with which sell order,
   and at what price. The rules must be *fair and deterministic*:
   everyone agrees on the outcome.
2. **Maintaining the order book** — orders that can't match right now
   must be stored efficiently so that matching, adding, and canceling
   orders is fast even when the book holds thousands of orders.

---

## Part 2 — The core concepts, one at a time

### 2.1 Buy and sell orders

Every order has a **side**:

- **BUY** — "I want to purchase shares"
- **SELL** — "I want to sell shares I own"

An order also says **how many** shares (the *quantity*) and **which
stock** (the *symbol*, e.g. `AAPL` for Apple).

### 2.2 Limit orders vs market orders

- **Limit order** — "buy at most ₹100" (a *limit price*). This order
  will **never trade above** (buy) or **below** (sell) its limit. If
  it can't trade immediately, it **rests** in the order book.
- **Market order** — "buy immediately at whatever the best available
  price is". Market orders have no price limit; they trade against
  whatever is available right now and **never rest** — if there aren't
  enough shares, the remainder is discarded (canceled).

### 2.3 The order book: bids and asks

The book has two sides:

| Side | Contains | Sorted by | Best is… |
|---|---|---|---|
| **Bids** | resting BUY orders | highest price first | the **best bid** (what buyers are willing to pay) |
| **Asks** | resting SELL orders | lowest price first | the **best ask** (what sellers demand) |

Example book for AAPL:

```
BIDS (buyers)              ASKS (sellers)
  99.00 x 100  shares        101.00 x 50  shares
  98.50 x 250  shares        101.50 x 200 shares
```

The **spread** is the gap between best bid and best ask (here:
101.00 − 99.00 = 2.00). The **depth** is how many price *levels* the
book has. A trade happens only when a buy price ≥ a sell price — this
is called **crossing** the book.

### 2.4 Price-time priority — the matching rule

When a new order arrives and can trade against resting orders, two
rules decide who gets filled:

1. **Price priority** — the resting order with the *best* price goes
   first. A buyer is served by the lowest ask; a seller by the highest
   bid. (Price beats time, always.)
2. **Time priority** — among resting orders at the *same* price, the
   one that arrived **first** is filled first.

Example: the book has two asks at 100.00 — order A arrived at 10:00,
order B at 10:01. A buy order arrives: it fills **A before B**, even
though both offer the same price.

**How does the code know "who arrived first"?** Not by wall-clock
time! Clocks have limited resolution and can be wrong. The engine
stamps every order with a **sequence number**: a counter that goes
1, 2, 3, … every time an order arrives. Smaller sequence = earlier.
This is exact, deterministic, and testable.

### 2.5 Maker vs taker, and the trade price

- The order that was already resting in the book is the **maker**
  (it "made" liquidity).
- The new order that triggers the match is the **taker** (it "took"
  liquidity).
- **The trade executes at the maker's price.** This is the standard
  exchange rule: the resting order's price is honored. In the code,
  `Trade { maker_id, taker_id, price = maker's price, qty }`.

### 2.6 Partial fills

If the resting side has fewer shares than the new order wants, only
part is filled; the remainder keeps resting (or is canceled, depending
on the order type). Example: you buy 15 at 100, but only 10 are for
sale → you trade 10 and your remaining 5 rests as a bid at 100.

### 2.7 Cancellation

Any resting order can be canceled by its **order ID** (a unique number
the engine assigns when the order arrives). After cancellation the
order is gone and can never trade.

### 2.8 Time-in-force (TIF) — the extra rules

- **GTC (Good 'Til Canceled)** — the default: rest forever until
  matched or canceled.
- **IOC (Immediate Or Cancel)** — trade what you can right now,
  discard the rest. Never rests.
- **FOK (Fill Or Kill)** — either the *entire* order trades
  immediately, or nothing does. If it can't fill fully, the order is
  **rejected** and the book is left untouched (atomic all-or-nothing).

---

## Part 3 — A worked example, step by step

Watch the book change with each order. (All prices in a single stock.)

**Start: empty book.**

1. `SELL 100 x 10` (GTC limit) → nothing to match → **rests**.
   ```
   BIDS: (empty)          ASKS: 100.00 x 10
   ```
2. `SELL 101 x 5` → rests.
   ```
   BIDS: (empty)          ASKS: 100.00 x 10, 101.00 x 5
   ```
3. `BUY 101 x 8` → **crosses**: best ask is 100 (price priority).
   Fills 8 at 100 from order 1 (time priority: order 1 arrived first).
   ```
   BIDS: (empty)          ASKS: 100.00 x 2 (order 1), 101.00 x 5
   ```
4. `BUY 101 x 7` → fills order 1's remaining 2 @ 100, then 5 @ 101
   from order 2. Fully filled → rests nothing.
   ```
   BIDS: (empty)          ASKS: (empty)
   ```
5. `SELL 200 x 3` → rests. `CANCEL that order` → book empty again.
6. `BUY market x 2` → no sellers → fills 0, remainder canceled,
   nothing rests.

This is precisely what the project's **golden scenario test**
(`tests/integration/test_scenarios.cpp`) verifies — with a
hand-computed expected list of trades, and it must match *exactly*.

---

## Part 4 — How the project is organized

```
include/exchange/            ← public interfaces (what each piece does)
  types.h                    ← Price, Quantity, OrderId, Sequence, Side…
  order.h                    ← OrderRequest (what a client sends)
  trade.h                    ← Trade, AddResult, CancelResult, ITradeSink
  order_book.h               ← the reference book (correct & simple)
  fast_order_book.h          ← the optimized book (same behavior, faster)
  engine.h                   ← MatchingEngine: routes symbols, assigns
                                ids/sequences, holds ONE mutex
  sharded_engine.h           ← ShardedMatchingEngine: one mutex per symbol
  small_vector.h             ← vector with inline storage (no allocation)
  md/                        ← market data: protocol, publisher, feed
                                handler, bridge
src/                         ← the implementations (.cpp files)
tests/unit/                  ← unit tests (one piece at a time)
tests/integration/           ← end-to-end tests (whole system together)
benchmarks/                  ← Google Benchmark suite + workload driver
tools/                       ← command-line programs
  latency_bench              ← measures per-op latency + percentiles
  md_publisher_demo          ← demo exchange that streams market data
  md_feed_handler            ← demo client that consumes the stream
scripts/                     ← run benchmarks, analyze, generate docs
docs/                        ← architecture, decisions, limitations, this guide
legacy/                      ← your earlier simulator (kept for reference)
```

**The mental model of the data flow:**

```
Trader code → OrderRequest → MatchingEngine.submit()
                              ├─ assign order id + sequence
                              ├─ route to the symbol's OrderBook
                              ├─ match immediately (trades!)
                              └─ return AddResult {filled, remaining, trades}
                                  └─ (optionally) ITradeSink ← trades
                                        └─ PublisherBridge → TCP stream
                                             └─ FeedHandler rebuilds the book
```

---

## Part 5 — How to run it (and the exact output to expect)

### 5.0 One-time setup

Requirements: **CMake ≥ 3.21, Ninja, a C++20 compiler** (clang on macOS
works; gcc/clang on Linux). GoogleTest and Google Benchmark are
downloaded automatically by CMake the first time (internet needed
once).

macOS with Homebrew: `brew install cmake ninja`
Ubuntu: `sudo apt install cmake ninja-build g++`

### 5.1 Build

```bash
cd StockTrading
cmake --preset debug          # configure (first run downloads deps)
cmake --build --preset debug  # compile
```

You now have programs in `build/debug/`:
`unit_tests`, `integration_tests`, `md_publisher_demo`,
`md_feed_handler`, `latency_bench`, `micro_benchmarks`.

### 5.2 Run the tests

```bash
ctest --preset debug
```

Expected output (real, from this machine):

```
[==========] 112 tests from 9 test suites ran. (16 ms total)
[  PASSED  ] 112 tests.
[==========] 28 tests from 9 test suites ran. (4687 ms total)
[  PASSED  ] 28 tests.
```

112 unit tests prove each piece in isolation (matching rules,
cancellation, price-time priority, the wire protocol, the small
vector). 28 integration tests prove the whole system together: a
hand-computed trading session, both book implementations producing
identical results over 5,000 random orders, multi-threaded conservation
("nothing created, nothing lost"), the market data pipeline over real
sockets, and recovery.

There are also hardened builds you should run once:

```bash
cmake --preset asan && cmake --build --preset asan && ctest --preset asan
cmake --preset tsan && cmake --build --preset tsan && ctest --preset tsan
```

ASan+UBSan detect memory errors and undefined behavior; TSan detects
data races between threads. All pass — this is your "my code is
correct" evidence.

### 5.3 Run the market data demo (two terminals)

Terminal 1 — the exchange:

```bash
./build/debug/md_publisher_demo --port=5555
```

It prints "waiting for a feed handler…" and runs a scripted session of
orders once a client connects.

Terminal 2 — the subscriber:

```bash
./build/debug/md_feed_handler 127.0.0.1 5555
```

Expected output (real):

```
connected to 127.0.0.1:5555
[seq 1] OrderAdded order=1 symbol=0 side=Sell price=101.0000 qty=10
    top-of-book: bid - / ask 101.0000 x 10 (resting orders: 1)
[seq 2] Trade maker=1 taker=2 symbol=0 price=101.0000 qty=6 taker=Buy
    top-of-book: bid - / ask 101.0000 x 4 (resting orders: 1)
[seq 3] Trade maker=1 taker=3 symbol=0 price=101.0000 qty=4 taker=Buy
    top-of-book: bid - / ask - (resting orders: 0)
…
[seq 10] Trade maker=7 taker=8 symbol=2 price=249.0000 qty=20 taker=Sell
    top-of-book: bid 249.0000 x 10 / ask 250.0000 x 25 (resting orders: 2)
disconnected. messages=10 seq_gaps=0
```

Read it as: the feed handler receives market data over a real TCP
socket, **reconstructs its own copy of the order book from the stream**
and prints the top of the book after every event. `seq_gaps=0` means
no message was lost. This is exactly what a trading firm's software
does with real exchange feeds.

### 5.4 Run the benchmarks

```bash
cmake --preset release && cmake --build --preset release
./build/release/latency_bench --book=optimized --mode=add_cross \
    --depth=100 --threads=1 --ops=1000000
```

Expected output (real; your numbers will vary a little):

```
throughput  : 11.6 M ops/s
latency     : p50=42 p90=84 p99=125 p99.9=209 mean=63 ns
```

**How to read it:** the engine processed ~11.6 million matching orders
per second. Half of all orders took ≤ 42 **nanoseconds** (a nanosecond
is a billionth of a second — light travels 30 cm in 1 ns). 99.9% took
≤ 209 ns. The full matrix of all workloads:

```bash
./scripts/run_benchmarks.sh        # several minutes; writes bench_results/
open bench_results/report.md       # full tables
```

The headline comparison (contention = many threads sharing the engine):

| threads | one global lock | per-symbol sharded engine |
|---|---|---|
| 1 | 15.6 M ops/s | 15.3 M ops/s |
| 4 | **5.1-5.7 M** (lock contention!) | **29.7-43.9 M** (two runs) |
| 8 | 4.2 M | 40.5 M |

Lesson: one lock serializes everything — more threads make it *slower*
(they queue on the lock). Giving each symbol its own lock lets
different symbols trade in parallel. This is the "concurrency" story
of the project.

---

## Part 6 — The concepts under the hood (what the C++ actually does)

### 6.1 Prices are integers, not floats

Real exchanges do **not** use `double` for money. `0.1 + 0.2` isn't
exactly `0.3` in floating point, and a matching engine must never be
wrong by one tick. This project stores prices as **fixed-point
integers**: price × 10,000. So `101.00` is stored as `1,010,000`.
Comparisons become exact integer compares (`a >= b`), which are also
the fastest possible operation.

### 6.2 The data structures of the order book

The **reference book** uses the C++ standard library:

- one `std::map<Price, Level>` per side — prices sorted, so "best
  price" is the first/last entry;
- each `Level` is a `std::list<OrderNode>` — orders at that price, in
  arrival (sequence) order;
- an `unordered_map<OrderId, locator>` — finds any order instantly for
  O(1) cancellation.

Complexity of an incoming order: O(log levels) to find the price + the
fills themselves. Simple, obviously correct, and used as the **oracle**
all tests compare against.

The **optimized book** (`FastOrderBook`) answers: *can we make this
faster by controlling memory layout?*

- **Arena pool**: all order nodes live in one `std::vector`; removed
  nodes are recycled through a free list. A new order performs **zero
  heap allocations** (the reference book allocates a `std::list` node
  each time).
- **Intrusive lists**: levels are linked lists threaded *through* the
  arena using 32-bit indices instead of separate list-node objects.
- Levels still use `std::map` (a sorted flat vector was tried and
  *rejected with measurements* — inserting a price in the middle moved
  ~80 KB of level structs at 10k levels; the data is in
  `docs/performance-analysis.md`).

The proof that "optimized" is not "different": the same 5,000-order
randomized stream runs through both books and must produce
**byte-identical trade ledgers**.

### 6.3 Concurrency: why locks and cache lines matter

- **Mutex**: allows only one thread at a time into a critical section.
  The simple engine has ONE mutex → all symbols serialize → contention.
- **Sharding**: one mutex *per symbol*. Different symbols never wait
  for each other.
- **Cache lines**: CPUs don't load memory byte-by-byte; they load
  64-byte chunks. If 8 threads keep incrementing counters that sit in
  the *same* 64-byte chunk, every update invalidates the other
  threads' copies — "cache-line ping-pong". The sharded engine's
  second iteration was slow for exactly this reason, and the shipped
  design keeps every counter inside its own shard. This is what "the
  submit path touches no shared cache line" means.
- **Price-time under concurrency**: sequences are assigned *inside*
  the symbol's lock, so the order in which orders enter the book is
  exactly the sequence order — priority stays exact.

### 6.4 Networking: how the market data actually moves

The publisher and feed handler speak a **binary protocol over TCP**:

```
+-----------------+  4 bytes  magic "MDE1"   ← identifies our protocol
| Header          |  2 bytes  version
|                 |  2 bytes  message type   ← OrderAdded/Canceled/Trade…
|                 |  4 bytes  payload length ← how many bytes follow
|                 |  8 bytes  sequence number ← gap detection
+-----------------+
| Payload         |  fixed-size binary fields
+-----------------+
```

Binary (not JSON) because exchanges need microsecond speed and exact
byte counts. TCP can split one message across many network packets and
merge many messages into one — the feed handler must **frame** (find
message boundaries) and **reassemble** correctly; there is a whole
test suite that deliberately sends split frames, malformed lengths,
and bad versions to prove it survives.

**Recovery**: if a client connects late (or disconnects), it can
request **replay** ("send me everything since sequence N" — served
from a bounded in-memory ring buffer) or a **snapshot** ("give me the
current book for symbol X, plus the sequence it's consistent at").
An applied-sequence **watermark** makes duplicate delivery harmless.

### 6.5 Benchmarking vocabulary

- **Throughput** — operations per second. Measures capacity.
- **Latency** — time for ONE operation. **p50** = median; **p99** =
  the value 99% of operations are below; **p99.9** likewise. The gap
  between p50 and p99.9 is your "tail" — the occasional slow
  operation caused by caches/OS noise.
- **Steady state + warmup** — benchmarks first run 100,000 untimed
  "warmup" ops (to fill caches, warm allocators), then measure. All
  workloads hold the book at a fixed depth so every measured operation
  does the same amount of work.
- **Manual timing** — the harness times *exactly one engine call*
  (the earlier version accidentally timed its own bookkeeping — a
  10× discrepancy that the audit caught and fixed; see
  `docs/audit-report.md`).

---

## Part 7 — The "why" behind key decisions (quick reference)

| Decision | Why |
|---|---|
| Fixed-point integer prices | exact money math, fast compares |
| Sequence numbers for time priority | deterministic, no clock resolution problems |
| Trade at the maker's price | standard exchange rule, rewards liquidity |
| Two books (reference + optimized) | the simple one is the correctness oracle; the fast one is proven equal by randomized testing |
| SmallVector for results | most orders produce ≤ 2 trades → zero allocations |
| O(1) cancel index pruned via `depleted_makers` | no stale entries, no memory growth |
| Per-symbol sharding (v3 of 3 attempts) | v1/v2 measured slow (shared locks, shared counters); only v3 scales (8.6× at 4 threads) |
| Binary length-delimited TCP | speed, exact framing, versioned |
| Snapshot + bounded replay + watermark | clients can recover after disconnect without double-applying events |
| Engine-assigned stream sequences | snapshot capture is only consistent if the event sequence and the book mutation happen under one lock |

Full versions with evidence: `docs/design-decisions.md` (15 decisions),
`docs/architecture.md` (with diagram), `docs/performance-analysis.md`
(experiments with numbers), `docs/known-limitations.md` (what it
deliberately does NOT do).

---

## Part 8 — Suggested learning path

1. Read Part 2 and 3, then run the tests (5.2). Open
   `tests/unit/test_order_book.cpp` and read the first three tests —
   each test is a tiny story in code.
2. Open `include/exchange/order_book.h` + `src/order_book.cpp` and
   trace one order through `add()` → `match_aggressive()` →
   `rest_limit()`. This is the heart of the project (~180 lines).
3. Run the demo (5.3) and watch the feed handler reconstruct the book.
4. Read `include/exchange/sharded_engine.h` comments, then run the
   contention benchmark (5.4) and watch total ops/s rise with threads
   for `sharded` and fall for `global`.
5. Skim `docs/audit-report.md` and `docs/final-review.md` — they show
   the professional workflow: claims → independent review → stress
   test → defect found → fixed → test pinned.
6. Try a small change: add a test in `test_order_book.cpp`, rebuild,
   watch it run. That's how you'll learn the rest.

---

## Part 9 — Questions you should be able to answer after this

1. What is price-time priority, and why do we use sequence numbers
   instead of timestamps?
2. Why does a trade execute at the maker's price?
3. What is the difference between GTC, IOC, and FOK?
4. Why are prices integers, not doubles?
5. What does "O(1) cancellation" mean and what must be true for it to
   work?
6. Why does one global mutex make an engine *slower* with more
   threads, and how does per-symbol sharding fix it?
7. What is a cache line and why does sharing one ruin performance?
8. How does the feed handler know a message was lost? How does it
   recover?
9. What is the difference between throughput and p99 latency?
10. How do you know the "optimized" book is correct, and not just
    fast?
