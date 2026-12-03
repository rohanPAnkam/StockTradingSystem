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

OrderRequest limit(Side side, const char* symbol, double price,
                   std::uint64_t qty) {
    OrderRequest request;
    request.side = side;
    request.type = OrderType::Limit;
    request.tif = TimeInForce::GTC;
    request.symbol = symbol;
    request.price = Px(price);
    request.qty = qty;
    return request;
}

OrderRequest market(Side side, const char* symbol, std::uint64_t qty) {
    OrderRequest request;
    request.side = side;
    request.type = OrderType::Market;
    request.tif = TimeInForce::IOC;
    request.symbol = symbol;
    request.qty = qty;
    return request;
}

// A running publisher: listens on an ephemeral port, serves on a thread.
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
};

// End-to-end: engine -> bridge -> publisher (TCP) -> feed handler
// reconstructs the same top-of-book state, with no sequence gaps.
TEST(MarketDataTest, FeedHandlerReconstructsBooksEndToEnd) {
    PublisherFixture fixture;
    ASSERT_TRUE(fixture.ok);
    ASSERT_GT(fixture.publisher.port(), 0u);

    md::FeedHandler handler;
    ASSERT_TRUE(handler.connect("127.0.0.1", fixture.publisher.port()));
    handler.set_timeout_ms(1000);

    // Wait for the publisher to accept the connection; the feed provides no
    // snapshot/replay, so a message published before accept() would be lost.
    {
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::seconds(5);
        while (fixture.publisher.client_count() == 0 &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        ASSERT_EQ(fixture.publisher.client_count(), 1u);
    }

    MatchingEngine<> engine;
    md::PublisherBridge bridge(fixture.publisher);

    // ---- scripted session (see test_scenarios.cpp for engine semantics) --
    // AAPL: sell 101x10 | buy 101x6 (trade) | buy 101x6 (trade, rests 2) |
    //       cancel the resting buy -> empty book
    auto submit = [&](const OrderRequest& request) {
        const SymbolIndex symbol = engine.ensure_symbol(request.symbol);
        const AddResult result = engine.submit(request);
        bridge.on_submit(symbol, request, result);
        return result;
    };

    submit(limit(Side::Sell, "AAPL", 101.0, 10));
    submit(limit(Side::Buy, "AAPL", 101.0, 6));
    const AddResult second_buy = submit(limit(Side::Buy, "AAPL", 101.0, 6));
    ASSERT_EQ(second_buy.remaining, 2u);
    const CancelResult canceled = engine.cancel(second_buy.order_id);
    bridge.on_cancel(engine.symbol_index("AAPL"), canceled);

    // MSFT: sell 50.5x100 | market buy 40 -> sell rests 60
    submit(limit(Side::Sell, "MSFT", 50.5, 100));
    submit(market(Side::Buy, "MSFT", 40));

    // TSLA: sell 250x25 | buy 249x30 (no cross) | market sell 20
    //       -> bid 249 rests 10, ask 250 rests 25
    submit(limit(Side::Sell, "TSLA", 250.0, 25));
    submit(limit(Side::Buy, "TSLA", 249.0, 30));
    submit(market(Side::Sell, "TSLA", 20));

    // ---- consume the feed until it goes quiet ---------------------------
    md::Message message;
    std::uint64_t trades = 0;
    std::uint64_t adds = 0;
    std::uint64_t cancels = 0;
    while (handler.poll_message(message)) {
        switch (message.type) {
            case md::MessageType::Trade: ++trades; break;
            case md::MessageType::OrderAdded: ++adds; break;
            case md::MessageType::OrderCanceled: ++cancels; break;
        }
    }

    EXPECT_EQ(trades, 4u);    // 2 AAPL, 1 MSFT, 1 TSLA
    EXPECT_EQ(adds, 5u);      // AAPL sell + AAPL buy2, MSFT sell,
                              // TSLA sell + TSLA buy
    EXPECT_EQ(cancels, 1u);
    EXPECT_EQ(handler.seq_gaps(), 0u);
    EXPECT_EQ(handler.messages_received(), 10u);

    // ---- reconstructed state matches the engine -------------------------
    const auto view_of = [&](const char* symbol) {
        return handler.book(engine.symbol_index(symbol));
    };

    const auto aapl = view_of("AAPL");
    EXPECT_FALSE(aapl.best_bid.has_value());
    EXPECT_FALSE(aapl.best_ask.has_value());
    EXPECT_EQ(aapl.resting_orders, 0u);

    const auto msft = view_of("MSFT");
    ASSERT_TRUE(msft.best_ask.has_value());
    EXPECT_EQ(*msft.best_ask, Px(50.5));
    EXPECT_EQ(msft.ask_qty, 60u);
    EXPECT_FALSE(msft.best_bid.has_value());

    const auto tsla = view_of("TSLA");
    ASSERT_TRUE(tsla.best_bid.has_value());
    ASSERT_TRUE(tsla.best_ask.has_value());
    EXPECT_EQ(*tsla.best_bid, Px(249.0));
    EXPECT_EQ(tsla.bid_qty, 10u);
    EXPECT_EQ(*tsla.best_ask, Px(250.0));
    EXPECT_EQ(tsla.ask_qty, 25u);
    EXPECT_EQ(tsla.resting_orders, 2u);

    // Engine agrees.
    EXPECT_EQ(engine.book("MSFT").resting_qty(Side::Sell), 60u);
    EXPECT_EQ(engine.book("TSLA").resting_qty(Side::Buy), 10u);
    EXPECT_EQ(engine.book("TSLA").resting_qty(Side::Sell), 25u);
    EXPECT_TRUE(engine.book("AAPL").empty());
}

// Slow-consumer policy: a client that never reads gets disconnected once
// its outbound queue exceeds the limit, instead of stalling the feed.
TEST(MarketDataTest, SlowConsumerIsDisconnected) {
    PublisherFixture fixture;
    ASSERT_TRUE(fixture.ok);
    fixture.publisher.set_max_buffered_bytes(4096);

    md::FeedHandler slow_client; // connects but never polls
    ASSERT_TRUE(slow_client.connect("127.0.0.1", fixture.publisher.port()));

    // Wait for accept() so the client is actually attached.
    {
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::seconds(5);
        while (fixture.publisher.client_count() == 0 &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        ASSERT_EQ(fixture.publisher.client_count(), 1u);
    }

    const md::Trade payload{1, 2, 0, 0, Px(100.0), 100};
    for (int i = 0; i < 5000; ++i) {
        fixture.publisher.publish_trade(payload);
    }

    // Wait for the publisher to drop the client (bounded wait).
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::seconds(10);
    while (fixture.publisher.client_count() != 0 &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    EXPECT_EQ(fixture.publisher.client_count(), 0u);
    slow_client.close();
}

} // namespace
} // namespace exchange
