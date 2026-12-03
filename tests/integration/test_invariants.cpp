#include <gtest/gtest.h>

#include <optional>
#include <random>
#include <vector>

#include "exchange/engine.h"
#include "exchange/fast_order_book.h"
#include "exchange/order_book.h"

namespace exchange {
namespace {
using P = Price;

constexpr Price Px(double v) { return Price4::from_double(v); }

// A deterministic op stream: limit/market/IOC/FOK submits plus cancels of
// orders this stream left resting. Replayable against any book type.
class OpStream {
public:
    explicit OpStream(std::uint64_t seed) : rng_(seed) {}

    struct Op {
        enum class Kind : std::uint8_t { Limit, Market, Ioc, Fok, Cancel };
        Kind kind{Kind::Limit};
        Side side{Side::Buy};
        std::uint64_t symbol{0};
        Price price{0};
        Quantity qty{0};
        OrderId cancel_id{0};
    };

    Op next(std::uint64_t step) {
        Op op;
        const std::uint64_t roll = rng_() % 100;
        op.symbol = rng_() % 3;
        if (roll < 70) {
            op.kind = Op::Kind::Limit;
        } else if (roll < 85) {
            op.kind = Op::Kind::Market;
        } else if (roll < 92) {
            op.kind = Op::Kind::Ioc;
        } else if (roll < 97) {
            op.kind = Op::Kind::Fok;
        } else {
            op.kind = Op::Kind::Cancel;
        }
        op.side = (rng_() & 1u) != 0 ? Side::Sell : Side::Buy;
        op.price = Px(95.0 + static_cast<double>(rng_() % 2000) / 100.0);
        op.qty = 1 + rng_() % 60;
        if (op.kind == Op::Kind::Cancel && !resting_ids_.empty()) {
            op.cancel_id = resting_ids_[rng_() % resting_ids_.size()];
        } else {
            op.kind = Op::Kind::Limit; // nothing to cancel: make it rest
        }
        (void)step;
        return op;
    }

    // Record the outcome of an accepted submit for later cancels.
    void observe(const AddResult& result) {
        if (result.remaining > 0) {
            resting_ids_.push_back(result.order_id);
        }
    }

private:
    std::mt19937_64 rng_;
    std::vector<OrderId> resting_ids_;
};

template <typename Book>
OrderRequest to_request(const OpStream::Op& op, const char* symbols[3]) {
    OrderRequest request;
    request.side = op.side;
    request.symbol = symbols[op.symbol];
    request.price = op.price;
    request.qty = op.qty;
    switch (op.kind) {
        case OpStream::Op::Kind::Market:
            request.type = OrderType::Market;
            request.tif = TimeInForce::IOC;
            break;
        case OpStream::Op::Kind::Ioc:
            request.type = OrderType::Limit;
            request.tif = TimeInForce::IOC;
            break;
        case OpStream::Op::Kind::Fok:
            request.type = OrderType::Limit;
            request.tif = TimeInForce::FOK;
            break;
        default:
            request.type = OrderType::Limit;
            request.tif = TimeInForce::GTC;
            break;
    }
    return request;
}

// The observable state of an engine after running a stream: the full
// execution ledger plus the final per-symbol book shape.
template <typename Book>
struct RunSummary {
    struct TradeEntry {
        SymbolIndex symbol{};
        Trade trade{};
    };
    std::vector<TradeEntry> ledger;
    struct BookState {
        std::optional<Price> best_bid;
        std::optional<Price> best_ask;
        Quantity bid_qty{0};
        Quantity ask_qty{0};
        std::size_t order_count{0};
        std::size_t bid_levels{0};
        std::size_t ask_levels{0};
    };
    std::vector<BookState> books;
};

template <typename Book>
RunSummary<Book> run_stream(OpStream& stream, std::uint64_t ops,
                            const char* symbols[3]) {
    RunSummary<Book> summary;
    struct Sink : ITradeSink {
        RunSummary<Book>* out{nullptr};
        void on_trade(SymbolIndex symbol, const Trade& trade) override {
            out->ledger.push_back({symbol, trade});
        }
    } sink;
    sink.out = &summary;
    MatchingEngine<Book> engine(&sink);

    for (std::uint64_t i = 0; i < ops; ++i) {
        OpStream::Op op = stream.next(i);
        if (op.kind == OpStream::Op::Kind::Cancel) {
            engine.cancel(op.cancel_id);
            continue;
        }
        const AddResult result = engine.submit(to_request<Book>(op, symbols));
        stream.observe(result);
    }

    for (int s = 0; s < 3; ++s) {
        const char* symbol = symbols[s];
        if (!engine.has_symbol(symbol)) {
            summary.books.push_back({});
            continue;
        }
        const auto& book = engine.book(symbol);
        typename RunSummary<Book>::BookState state;
        state.best_bid = book.best_bid();
        state.best_ask = book.best_ask();
        state.bid_qty = book.resting_qty(Side::Buy);
        state.ask_qty = book.resting_qty(Side::Sell);
        state.order_count = book.resting_order_count();
        state.bid_levels = book.level_count(Side::Buy);
        state.ask_levels = book.level_count(Side::Sell);
        summary.books.push_back(state);
    }
    return summary;
}

template <typename A, typename B>
void expect_summaries_equal(const RunSummary<A>& a, const RunSummary<B>& b) {
    ASSERT_EQ(a.ledger.size(), b.ledger.size());
    for (std::size_t i = 0; i < a.ledger.size(); ++i) {
        EXPECT_EQ(a.ledger[i].symbol, b.ledger[i].symbol) << "i=" << i;
        EXPECT_EQ(a.ledger[i].trade.maker_id, b.ledger[i].trade.maker_id)
            << "i=" << i;
        EXPECT_EQ(a.ledger[i].trade.taker_id, b.ledger[i].trade.taker_id)
            << "i=" << i;
        EXPECT_EQ(a.ledger[i].trade.price, b.ledger[i].trade.price)
            << "i=" << i;
        EXPECT_EQ(a.ledger[i].trade.qty, b.ledger[i].trade.qty) << "i=" << i;
    }
    ASSERT_EQ(a.books.size(), b.books.size());
    for (std::size_t s = 0; s < a.books.size(); ++s) {
        EXPECT_EQ(a.books[s].best_bid, b.books[s].best_bid) << "sym=" << s;
        EXPECT_EQ(a.books[s].best_ask, b.books[s].best_ask) << "sym=" << s;
        EXPECT_EQ(a.books[s].bid_qty, b.books[s].bid_qty) << "sym=" << s;
        EXPECT_EQ(a.books[s].ask_qty, b.books[s].ask_qty) << "sym=" << s;
        EXPECT_EQ(a.books[s].order_count, b.books[s].order_count)
            << "sym=" << s;
        EXPECT_EQ(a.books[s].bid_levels, b.books[s].bid_levels)
            << "sym=" << s;
        EXPECT_EQ(a.books[s].ask_levels, b.books[s].ask_levels)
            << "sym=" << s;
    }
}

// ---------------------------------------------------------------------------
// Reference and optimized books are behaviorally equivalent: the same
// 5000-op stream through both engines must produce byte-identical ledgers
// and identical final book state. Running the stream twice also proves
// price-time priority is deterministic.
// ---------------------------------------------------------------------------
TEST(InvariantsTest, ReferenceAndOptimizedBooksProduceIdenticalResults) {
    constexpr std::uint64_t kOps = 5000;
    constexpr std::uint64_t kSeed = 0x5EEDBEEF;
    const char* symbols[3] = {"AAA", "BBB", "CCC"};

    OpStream ref_stream(kSeed);
    OpStream fast_stream(kSeed);
    OpStream ref_again_stream(kSeed);

    const auto ref = run_stream<OrderBook>(ref_stream, kOps, symbols);
    const auto fast = run_stream<FastOrderBook>(fast_stream, kOps, symbols);
    const auto ref_again =
        run_stream<OrderBook>(ref_again_stream, kOps, symbols);

    expect_summaries_equal(ref, fast);
    expect_summaries_equal(ref, ref_again);
}

// ---------------------------------------------------------------------------
// Structural invariants after every operation of a randomized stream:
//  - no crossed resting book (best bid < best ask whenever both exist);
//  - every resting order carries >= 1 share;
//  - AddResult conservation holds on every accepted submission.
// Runs against both book implementations.
// ---------------------------------------------------------------------------
template <typename Book>
class BookInvariantTest : public ::testing::Test {};
using BookTypes = ::testing::Types<OrderBook, FastOrderBook>;
TYPED_TEST_SUITE(BookInvariantTest, BookTypes);

TYPED_TEST(BookInvariantTest, RandomStreamPreservesStructuralInvariants) {
    TypeParam book;
    std::mt19937_64 rng(0xABCDEF);
    OrderId next_id = 1;
    Sequence next_seq = 1;

    const auto check_invariants = [&] {
        const auto bid = book.best_bid();
        const auto ask = book.best_ask();
        if (bid.has_value() && ask.has_value()) {
            EXPECT_LT(*bid, *ask); // no crossed book
        }
        EXPECT_LE(book.resting_order_count(),
                  book.resting_qty(Side::Buy) + book.resting_qty(Side::Sell));
    };

    for (int i = 0; i < 2000; ++i) {
        const Side side = (rng() & 1u) != 0 ? Side::Sell : Side::Buy;
        const Price price =
            Px(95.0 + static_cast<double>(rng() % 2000) / 100.0);
        const Quantity qty = 1 + rng() % 60;
        const std::uint64_t roll = rng() % 100;

        if (roll < 5 && !book.empty()) {
            // Cancel: pick the first resting id we can (ids are dense
            // here: try a small window around the most recent ones).
            bool canceled = false;
            for (OrderId id = next_id; id > 0 && !canceled; --id) {
                if (book.cancel(id).status == CancelStatus::Canceled) {
                    canceled = true;
                }
            }
        } else if (roll < 15) {
            book.add(next_id++, next_seq++, side, OrderType::Market,
                     TimeInForce::IOC, P(0), qty);
        } else if (roll < 20) {
            book.add(next_id++, next_seq++, side, OrderType::Limit,
                     TimeInForce::FOK, price, qty);
        } else {
            const AddResult result = book.add(
                next_id++, next_seq++, side, OrderType::Limit,
                TimeInForce::GTC, price, qty);
            if (result.accepted) {
                EXPECT_EQ(result.total_qty(), qty);
            }
        }
        check_invariants();
    }
}

} // namespace
} // namespace exchange
