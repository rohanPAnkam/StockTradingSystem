#include <gtest/gtest.h>

#include <chrono>
#include <thread>

#include "exchange/engine.h"
#include "exchange/order_book.h"
#include "exchange/md/feed_handler.h"
#include "exchange/md/messages.h"
#include "exchange/md/publisher.h"
#include "exchange/md/publisher_bridge.h"

namespace exchange {
namespace {

constexpr Price Px(double v) { return Price4::from_double(v); }

// Compares the handler's reconstructed book against the engine's book:
// order counts, best levels, and best-level quantities must agree.
void expect_books_match(MatchingEngine<>& engine, const md::FeedHandler& handler,
                        const char* symbol) {
    const BookSnapshot engine_snap = engine.snapshot(symbol);
    const auto view = handler.book(engine.symbol_index(symbol));

    ASSERT_EQ(view.resting_orders, engine_snap.order_count);
    ASSERT_EQ(view.resting_orders, engine_snap.orders.size());

    Price best_bid = 0;
    Price best_ask = 0;
    Quantity bid_qty_at_best = 0;
    Quantity ask_qty_at_best = 0;
    for (const OrderInfo& order : engine_snap.orders) {
        if (order.side == Side::Buy) {
            if (best_bid == 0 || order.price > best_bid) {
                best_bid = order.price;
                bid_qty_at_best = order.remaining;
            } else if (order.price == best_bid) {
                bid_qty_at_best += order.remaining;
            }
        } else {
            if (best_ask == 0 || order.price < best_ask) {
                best_ask = order.price;
                ask_qty_at_best = order.remaining;
            } else if (order.price == best_ask) {
                ask_qty_at_best += order.remaining;
            }
        }
    }

    if (best_bid == 0) {
        EXPECT_FALSE(view.best_bid.has_value());
    } else {
        ASSERT_TRUE(view.best_bid.has_value());
        EXPECT_EQ(*view.best_bid, best_bid);
        EXPECT_EQ(view.bid_qty, bid_qty_at_best);
    }
    if (best_ask == 0) {
        EXPECT_FALSE(view.best_ask.has_value());
    } else {
        ASSERT_TRUE(view.best_ask.has_value());
        EXPECT_EQ(*view.best_ask, best_ask);
        EXPECT_EQ(view.ask_qty, ask_qty_at_best);
    }
}

struct PublisherFixture {
    md::MarketDataPublisher publisher;
    std::thread thread;
    bool ok{false};

    explicit PublisherFixture() {
        ok = publisher.listen(0);
        if (ok) {
            thread = std::thread([this] { publisher.run(); });
        }
    }
    ~PublisherFixture() {
        publisher.stop();
        if (thread.joinable()) {
            thread.join();
        }
    }

    void wait_for_clients(std::size_t expected) {
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::seconds(30);
        while (publisher.client_count() != expected &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        ASSERT_EQ(publisher.client_count(), expected);
    }
};

// ---------------------------------------------------------------------------
// Snapshot recovery: a client that connects late (missed all events) asks
// for a snapshot and must reconstruct the same book as the engine, then
// apply subsequent live events on top without duplication.
// ---------------------------------------------------------------------------
TEST(MarketDataRecoveryTest, SnapshotReconstructsBookForLateClient) {
    PublisherFixture fixture;
    ASSERT_TRUE(fixture.ok);

    MatchingEngine<> engine;
    md::PublisherBridge bridge(fixture.publisher);
    fixture.publisher.set_snapshot_provider(
        [&engine](SymbolIndex) { return engine.snapshot_capture("AAPL"); });

    const auto submit = [&](const OrderRequest& request) {
        const SymbolIndex symbol = engine.ensure_symbol(request.symbol);
        const AddResult result = engine.submit(request);
        bridge.on_submit(symbol, request, result);
        return result;
    };
    const auto limit = [](Side side, double price, std::uint64_t qty) {
        OrderRequest request;
        request.side = side;
        request.type = OrderType::Limit;
        request.tif = TimeInForce::GTC;
        request.symbol = "AAPL";
        request.price = Px(price);
        request.qty = qty;
        return request;
    };

    // Engine-driven session BEFORE any client connects (a late client has
    // no live-stream history; only a snapshot can recover it).
    submit(limit(Side::Sell, 100.0, 10)); // order 1 rests
    submit(limit(Side::Sell, 101.0, 5));  // order 2 rests
    submit(limit(Side::Buy, 100.0, 4));   // trades 4 vs order 1

    // Late client connects and requests a snapshot.
    md::FeedHandler handler;
    ASSERT_TRUE(handler.connect("127.0.0.1", fixture.publisher.port()));
    fixture.wait_for_clients(1);
    handler.set_timeout_ms(1000);
    ASSERT_TRUE(handler.send_snapshot_request(0));

    md::Message message;
    ASSERT_EQ(handler.poll_message(message), md::FeedHandler::PollResult::Message);
    ASSERT_EQ(message.type, md::MessageType::SnapshotReply);
    EXPECT_EQ(message.snapshot_reply.symbol, 0u);

    // The snapshot reflects the session: order 1 rests 6 at 100,
    // order 2 rests 5 at 101.
    const auto view = handler.book(0);
    EXPECT_EQ(view.resting_orders, 2u);
    ASSERT_TRUE(view.best_ask.has_value());
    EXPECT_EQ(*view.best_ask, Px(100.0));
    EXPECT_EQ(view.ask_qty, 6u);
    EXPECT_FALSE(view.best_bid.has_value());

    // A live event after the snapshot applies exactly once.
    submit(limit(Side::Buy, 100.0, 2)); // trades 2 vs order 1
    ASSERT_EQ(handler.poll_message(message), md::FeedHandler::PollResult::Message);
    EXPECT_EQ(message.type, md::MessageType::Trade);
    const auto after = handler.book(0);
    EXPECT_EQ(after.ask_qty, 4u); // 6 - 2
    EXPECT_EQ(after.resting_orders, 2u);
}

// ---------------------------------------------------------------------------
// Replay recovery: a client that saw the first events, disconnected, and
// reconnects must receive exactly the missed events (no duplicates, no
// gaps) and converge with the engine.
// ---------------------------------------------------------------------------
TEST(MarketDataRecoveryTest, ReplayRecoversMissedEvents) {
    PublisherFixture fixture;
    ASSERT_TRUE(fixture.ok);

    md::FeedHandler handler;
    ASSERT_TRUE(handler.connect("127.0.0.1", fixture.publisher.port()));
    fixture.wait_for_clients(1);
    handler.set_timeout_ms(1000);

    md::Message message;
    fixture.publisher.publish_order_added(md::OrderAdded{1, 0, 1, Px(100.0), 10});
    ASSERT_EQ(handler.poll_message(message), md::FeedHandler::PollResult::Message);
    ASSERT_EQ(message.seq, 1u);
    EXPECT_EQ(handler.applied_watermark(), 1u);
    handler.close();
    fixture.wait_for_clients(0);

    // Two events published while disconnected.
    fixture.publisher.publish_order_added(md::OrderAdded{2, 0, 1, Px(101.0), 5});
    fixture.publisher.publish_trade(md::Trade{1, 3, 0, 0, Px(100.0), 4});

    // Reconnect. connect() resets reconstructed state (M2), so recovery
    // replays from the beginning of the ring: all three events arrive
    // again and the book is rebuilt exactly, with no gaps or duplicates.
    ASSERT_TRUE(handler.connect("127.0.0.1", fixture.publisher.port()));
    fixture.wait_for_clients(1);
    handler.set_timeout_ms(1000);
    ASSERT_TRUE(handler.send_replay_request(1));

    // Replayed: OrderAdded(1), OrderAdded(2), Trade; then ReplayEnd.
    ASSERT_EQ(handler.poll_message(message), md::FeedHandler::PollResult::Message);
    EXPECT_EQ(message.type, md::MessageType::OrderAdded);
    EXPECT_EQ(message.seq, 1u);
    ASSERT_EQ(handler.poll_message(message), md::FeedHandler::PollResult::Message);
    EXPECT_EQ(message.type, md::MessageType::OrderAdded);
    EXPECT_EQ(message.seq, 2u);
    ASSERT_EQ(handler.poll_message(message), md::FeedHandler::PollResult::Message);
    EXPECT_EQ(message.type, md::MessageType::Trade);
    EXPECT_EQ(message.seq, 3u);
    ASSERT_EQ(handler.poll_message(message), md::FeedHandler::PollResult::Message);
    EXPECT_EQ(message.type, md::MessageType::ReplayEnd);

    // No gaps, no duplicates; the book matches the stream exactly:
    // order 1 (sell 100) rests 6, order 2 (sell 101) rests 5.
    EXPECT_EQ(handler.seq_gaps(), 0u);
    const auto view = handler.book(0);
    EXPECT_EQ(view.resting_orders, 2u);
    ASSERT_TRUE(view.best_ask.has_value());
    EXPECT_EQ(*view.best_ask, Px(100.0));
    EXPECT_EQ(view.ask_qty, 6u);
    EXPECT_FALSE(view.best_bid.has_value());
}

// ---------------------------------------------------------------------------
// Replay unavailable: history expired -> client falls back to snapshots.
// ---------------------------------------------------------------------------
TEST(MarketDataRecoveryTest, ReplayUnavailableFallsBackToSnapshot) {
    PublisherFixture fixture;
    ASSERT_TRUE(fixture.ok);
    fixture.publisher.set_replay_max_bytes(256); // tiny ring: expires fast

    MatchingEngine<> engine;
    md::PublisherBridge bridge(fixture.publisher);
    fixture.publisher.set_snapshot_provider(
        [&engine](SymbolIndex) { return engine.snapshot_capture("AAPL"); });

    // Engine-driven session big enough to overflow the tiny replay ring.
    for (int i = 0; i < 20; ++i) {
        OrderRequest request;
        request.side = Side::Sell;
        request.type = OrderType::Limit;
        request.tif = TimeInForce::GTC;
        request.symbol = "AAPL";
        request.price = Px(100.0 + i);
        request.qty = 1;
        const SymbolIndex symbol = engine.ensure_symbol("AAPL");
        const AddResult result = engine.submit(request);
        bridge.on_submit(symbol, request, result);
    }

    md::FeedHandler handler;
    ASSERT_TRUE(handler.connect("127.0.0.1", fixture.publisher.port()));
    fixture.wait_for_clients(1);
    handler.set_timeout_ms(1000);

    // Replay from 1: long gone from the ring.
    ASSERT_TRUE(handler.send_replay_request(1));
    md::Message message;
    ASSERT_EQ(handler.poll_message(message), md::FeedHandler::PollResult::Message);
    ASSERT_EQ(message.type, md::MessageType::ReplayUnavailable);
    EXPECT_GT(message.replay_unavailable.oldest_seq, 1u);

    // Fall back to a snapshot and verify a complete book.
    ASSERT_TRUE(handler.send_snapshot_request(0));
    ASSERT_EQ(handler.poll_message(message), md::FeedHandler::PollResult::Message);
    ASSERT_EQ(message.type, md::MessageType::SnapshotReply);
    EXPECT_EQ(handler.book(0).resting_orders, 20u);
    EXPECT_EQ(handler.book(0).resting_orders,
              message.snapshot_reply.orders.size());
}

// ---------------------------------------------------------------------------
// Duplicate re-application is prevented: the same OrderAdded delivered
// twice (as a replay race) must not double-count.
// ---------------------------------------------------------------------------
TEST(MarketDataRecoveryTest, DuplicateOrderAddedIsIdempotent) {
    PublisherFixture fixture;
    ASSERT_TRUE(fixture.ok);

    md::FeedHandler handler;
    ASSERT_TRUE(handler.connect("127.0.0.1", fixture.publisher.port()));
    fixture.wait_for_clients(1);
    handler.set_timeout_ms(1000);

    // Publish the same order twice (simulates a replay overlap).
    fixture.publisher.publish_order_added(md::OrderAdded{7, 0, 0, Px(100.0), 10});
    fixture.publisher.publish_order_added(md::OrderAdded{7, 0, 0, Px(100.0), 10});

    md::Message message;
    ASSERT_EQ(handler.poll_message(message), md::FeedHandler::PollResult::Message);
    ASSERT_EQ(handler.poll_message(message), md::FeedHandler::PollResult::Message);

    const auto view = handler.book(0);
    EXPECT_EQ(view.resting_orders, 1u); // not 2
    EXPECT_EQ(view.bid_qty, 10u);       // not 20 (side 0 = Buy)
}

// ---------------------------------------------------------------------------
// Snapshot consistency under concurrency: submits and snapshot requests
// interleave while the publisher captures state. The capture sequence
// (unique publication lock -> engine read -> seq read) means a submit can
// land between the engine read and its own publication; the handler's
// idempotent/skip-unknown application must absorb that overlap and the
// final reconstructed book must equal the engine's book exactly.
// ---------------------------------------------------------------------------
TEST(MarketDataRecoveryTest, ConcurrentSubmitsAndSnapshotsConverge) {
    PublisherFixture fixture;
    ASSERT_TRUE(fixture.ok);

    MatchingEngine<> engine;
    md::PublisherBridge bridge(fixture.publisher);
    fixture.publisher.set_snapshot_provider(
        [&engine](SymbolIndex) { return engine.snapshot_capture("AAPL"); });
    // Snapshot replies are large; ensure the burst fits the per-client
    // queue while the test thread is not draining — otherwise the
    // publisher correctly applies the slow-consumer policy and the
    // recovery test fails for the wrong reason on slow/sanitized runs.
    fixture.publisher.set_max_buffered_bytes(16u << 20);

    md::FeedHandler handler;
    ASSERT_TRUE(handler.connect("127.0.0.1", fixture.publisher.port()));
    fixture.wait_for_clients(1);
    handler.set_timeout_ms(300);

    const auto submit = [&](const OrderRequest& request) {
        const SymbolIndex symbol = engine.ensure_symbol(request.symbol);
        const AddResult result = engine.submit(request);
        bridge.on_submit(symbol, request, result);
    };

    for (int i = 0; i < 500; ++i) {
        OrderRequest request;
        request.symbol = "AAPL";
        request.tif = TimeInForce::GTC;
        if (i % 10 == 0) {
            // Crossing buy: trades against the resting ask at that price.
            request.side = Side::Buy;
            request.type = OrderType::Limit;
            request.price = Px(101.0 + (i % 40));
            request.qty = 1;
        } else if (i % 2 == 0) {
            request.side = Side::Buy;
            request.type = OrderType::Limit;
            request.price = Px(99.0 - (i % 40));
            request.qty = 1;
        } else {
            request.side = Side::Sell;
            request.type = OrderType::Limit;
            request.price = Px(101.0 + (i % 40));
            request.qty = 1;
        }
        submit(request);
        if (i % 7 == 0) {
            handler.send_snapshot_request(0);
        }
    }

    // Drain until the handler has applied the entire published stream.
    md::Message message;
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::seconds(60);
    while (handler.applied_watermark() <
               fixture.publisher.messages_published() &&
           std::chrono::steady_clock::now() < deadline) {
        handler.poll_message(message);
    }
    ASSERT_EQ(handler.applied_watermark(),
              fixture.publisher.messages_published());

    // Stop the serve thread BEFORE the engine dies: in-flight snapshot
    // requests invoke the provider, which references the engine (the
    // publisher documents that the provider must stay valid until run()
    // returns).
    fixture.publisher.stop();
    fixture.thread.join();

    // The handler's reconstructed book must equal the engine's book.
    expect_books_match(engine, handler, "AAPL");
}

// Multi-threaded variant: a dedicated producer thread publishes while the
// main thread requests snapshots, so captures race real submissions (the
// engine stamps stream sequences under its lock, which makes convergence
// deterministic — see D14 and the snapshot-capture invariant).
TEST(MarketDataRecoveryTest, ConcurrentProducerThreadAndSnapshotsConverge) {
    PublisherFixture fixture;
    ASSERT_TRUE(fixture.ok);

    MatchingEngine<> engine;
    md::PublisherBridge bridge(fixture.publisher);
    fixture.publisher.set_snapshot_provider(
        [&engine](SymbolIndex) { return engine.snapshot_capture("AAPL"); });
    // Snapshot replies are large; ensure the burst fits the per-client
    // queue while the test thread is not draining — otherwise the
    // publisher correctly applies the slow-consumer policy and the
    // recovery test fails for the wrong reason on slow/sanitized runs.
    fixture.publisher.set_max_buffered_bytes(16u << 20);

    md::FeedHandler handler;
    ASSERT_TRUE(handler.connect("127.0.0.1", fixture.publisher.port()));
    fixture.wait_for_clients(1);
    handler.set_timeout_ms(300);

    const auto make_request = [](int i) {
        OrderRequest request;
        request.symbol = "AAPL";
        request.tif = TimeInForce::GTC;
        request.qty = 1;
        if (i % 10 == 0) {
            request.side = Side::Buy;
            request.type = OrderType::Limit;
            request.price = Px(101.0 + (i % 40));
        } else if (i % 2 == 0) {
            request.side = Side::Buy;
            request.type = OrderType::Limit;
            request.price = Px(99.0 - (i % 40));
        } else {
            request.side = Side::Sell;
            request.type = OrderType::Limit;
            request.price = Px(101.0 + (i % 40));
        }
        return request;
    };

    std::thread producer([&] {
        for (int i = 0; i < 2000; ++i) {
            const OrderRequest request = make_request(i);
            const SymbolIndex symbol = engine.ensure_symbol(request.symbol);
            const AddResult result = engine.submit(request);
            bridge.on_submit(symbol, request, result);
        }
    });

    // Main thread: request snapshots while the producer publishes.
    for (int i = 0; i < 100; ++i) {
        handler.send_snapshot_request(0);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    producer.join();

    md::Message message;
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::seconds(120);
    while (handler.applied_watermark() <
               fixture.publisher.messages_published() &&
           std::chrono::steady_clock::now() < deadline) {
        handler.poll_message(message);
    }
    ASSERT_EQ(handler.applied_watermark(),
              fixture.publisher.messages_published());

    // Stop the serve thread BEFORE the engine dies (provider lifetime).
    fixture.publisher.stop();
    fixture.thread.join();

    expect_books_match(engine, handler, "AAPL");
}

} // namespace
} // namespace exchange
