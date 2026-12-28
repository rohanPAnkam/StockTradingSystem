#include <gtest/gtest.h>

#include <chrono>
#include <thread>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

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
                              std::chrono::seconds(30);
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
    md::FeedHandler::PollResult result = md::FeedHandler::PollResult::Closed;
    while ((result = handler.poll_message(message)) ==
           md::FeedHandler::PollResult::Message) {
        switch (message.type) {
            case md::MessageType::Trade: ++trades; break;
            case md::MessageType::OrderAdded: ++adds; break;
            case md::MessageType::OrderCanceled: ++cancels; break;
            case md::MessageType::SnapshotRequest:
            case md::MessageType::ReplayRequest:
            case md::MessageType::SnapshotReply:
            case md::MessageType::ReplayEnd:
            case md::MessageType::ReplayUnavailable:
                break;
        }
    }
    // The stream went quiet: poll_message must report Timeout (not
    // Closed) — the connection is still alive (M3 in
    // docs/audit-report.md).
    EXPECT_EQ(result, md::FeedHandler::PollResult::Timeout);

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
    // Cap the kernel send buffer too: Linux autotunes TCP send buffers
    // into the megabytes, which would absorb the whole burst before the
    // user-space queue ever exceeds the limit (this is what made the test
    // OS-dependent). With a small send buffer the back-pressure reaches
    // the queue deterministically on any OS.
    fixture.publisher.set_socket_send_buffer_bytes(4096);

    // Raw client with a deliberately small receive buffer, never read:
    // the server's kernel send path backs up quickly, so its user-space
    // queue reaches the limit. (Using a default FeedHandler here was
    // OS-dependent: Linux's larger TCP buffers absorbed the whole burst
    // and the queue never exceeded the limit — the policy correctly did
    // not fire.)
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    ASSERT_GE(fd, 0);
    const int rcvbuf = 4096;
    ::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(fixture.publisher.port());
    ASSERT_EQ(::inet_pton(AF_INET, "127.0.0.1", &address.sin_addr), 1);
    ASSERT_EQ(::connect(fd, reinterpret_cast<sockaddr*>(&address),
                        sizeof(address)),
              0);

    // Wait for accept() so the client is actually attached.
    {
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::seconds(30);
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
                          std::chrono::seconds(60);
    while (fixture.publisher.client_count() != 0 &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    EXPECT_EQ(fixture.publisher.client_count(), 0u);
    ::close(fd);
}

// Reconnect resets sequence expectations and the reconstructed book: the
// new connection must not report false gaps against the previous
// connection's sequence counter, nor keep orders that were seen before
// the disconnect (M2 in docs/audit-report.md).
TEST(MarketDataTest, ReconnectResetsSequenceAndBookState) {
    PublisherFixture fixture;
    ASSERT_TRUE(fixture.ok);

    const auto wait_for_clients = [&](std::size_t expected) {
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::seconds(30);
        while (fixture.publisher.client_count() != expected &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        ASSERT_EQ(fixture.publisher.client_count(), expected);
    };

    md::FeedHandler handler;
    ASSERT_TRUE(handler.connect("127.0.0.1", fixture.publisher.port()));
    wait_for_clients(1);

    // First session: two resting orders, both consumed.
    fixture.publisher.publish_order_added(md::OrderAdded{1, 0, 0, Px(100.0), 10});
    fixture.publisher.publish_order_added(md::OrderAdded{2, 0, 0, Px(101.0), 5});
    md::Message message;
    ASSERT_EQ(handler.poll_message(message), md::FeedHandler::PollResult::Message);
    ASSERT_EQ(handler.poll_message(message), md::FeedHandler::PollResult::Message);
    EXPECT_EQ(handler.messages_received(), 2u);
    EXPECT_EQ(handler.seq_gaps(), 0u);
    EXPECT_EQ(handler.book(0).resting_orders, 2u);
    handler.close();
    wait_for_clients(0); // the dead connection is reaped

    // Second session. The feed has no replay, so publish only after the
    // new client is attached; the publisher sequence continues from 3.
    ASSERT_TRUE(handler.connect("127.0.0.1", fixture.publisher.port()));
    wait_for_clients(1);
    fixture.publisher.publish_order_added(md::OrderAdded{3, 0, 1, Px(200.0), 7});
    fixture.publisher.publish_order_added(md::OrderAdded{4, 0, 1, Px(201.0), 3});

    ASSERT_EQ(handler.poll_message(message), md::FeedHandler::PollResult::Message);
    ASSERT_EQ(handler.poll_message(message), md::FeedHandler::PollResult::Message);

    // No false gaps: the counter was re-baselined on reconnect.
    EXPECT_EQ(handler.seq_gaps(), 0u);
    // The stale book was discarded: only the second session's orders exist.
    const auto view = handler.book(0);
    EXPECT_EQ(view.resting_orders, 2u);
    ASSERT_TRUE(view.best_ask.has_value());
    EXPECT_EQ(*view.best_ask, Px(200.0));
    EXPECT_EQ(view.ask_qty, 7u);
    handler.close();
}

// poll_message distinguishes a quiet-but-alive stream (Timeout) from a
// closed connection (Closed) — M3 in docs/audit-report.md.
TEST(MarketDataTest, TimeoutIsDistinctFromClosed) {
    PublisherFixture fixture;
    ASSERT_TRUE(fixture.ok);

    md::FeedHandler handler;
    ASSERT_TRUE(handler.connect("127.0.0.1", fixture.publisher.port()));
    handler.set_timeout_ms(150);

    md::Message message;
    EXPECT_EQ(handler.poll_message(message),
              md::FeedHandler::PollResult::Timeout);

    handler.close();
    EXPECT_EQ(handler.poll_message(message),
              md::FeedHandler::PollResult::Closed);
}

} // namespace
} // namespace exchange
