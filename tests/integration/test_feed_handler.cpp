#include <gtest/gtest.h>

#include <chrono>
#include <cstring>
#include <thread>
#include <vector>

#include "exchange/md/feed_handler.h"
#include "exchange/md/messages.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

namespace exchange {
namespace {

using namespace exchange::md;

// A minimal scripted TCP server for protocol-hardening tests: listens on
// an ephemeral port, accepts exactly one connection, sends a script of
// byte chunks (with optional gaps between chunks), then closes. Lets tests
// exercise partial headers, split payloads, multi-frame recvs, malformed
// frames, gaps, and mid-frame disconnects over a real socket.
class ScriptedServer {
public:
    ScriptedServer() = default;
    ~ScriptedServer() {
        stop();
        if (thread_.joinable()) {
            thread_.join();
        }
    }
    ScriptedServer(const ScriptedServer&) = delete;
    ScriptedServer& operator=(const ScriptedServer&) = delete;

    bool start(std::vector<std::vector<std::uint8_t>> script,
               std::chrono::milliseconds gap = std::chrono::milliseconds(5),
               std::chrono::milliseconds hold = std::chrono::milliseconds(100)) {
        const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) return false;
        int reuse = 1;
        ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = 0;
        if (::bind(fd, reinterpret_cast<sockaddr*>(&address),
                   sizeof(address)) != 0 ||
            ::listen(fd, 1) != 0) {
            ::close(fd);
            return false;
        }
        socklen_t length = sizeof(address);
        if (::getsockname(fd, reinterpret_cast<sockaddr*>(&address),
                          &length) != 0) {
            ::close(fd);
            return false;
        }
        port_ = ntohs(address.sin_port);
        script_ = std::move(script);
        gap_ = gap;
        hold_ = hold;
        thread_ = std::thread([this, fd] { serve(fd); });
        return true;
    }

    std::uint16_t port() const { return port_; }

    void stop() {
        if (listener_ok_) {
            listener_ok_ = false;
        }
    }

private:
    void serve(int fd) {
        const int client = ::accept(fd, nullptr, nullptr);
        if (client < 0) {
            ::close(fd);
            return;
        }
        for (const auto& chunk : script_) {
            ::send(client, chunk.data(), chunk.size(), 0);
            if (gap_.count() > 0) {
                std::this_thread::sleep_for(gap_);
            }
        }
        // Hold the connection open so the client can observe the data,
        // then close.
        std::this_thread::sleep_for(hold_);
        ::close(client);
        ::close(fd);
    }

    std::thread thread_;
    std::vector<std::vector<std::uint8_t>> script_;
    std::chrono::milliseconds gap_{5};
    std::chrono::milliseconds hold_{100};
    std::uint16_t port_{0};
    bool listener_ok_{true};
};

// ---------------------------------------------------------------------------
// Framing robustness
// ---------------------------------------------------------------------------

TEST(FeedHandlerTest, ReassemblesFramesSplitAcrossReads) {
    const auto frame = encode_order_added(1, OrderAdded{7, 0, 0, 100, 10});
    ScriptedServer server;
    ASSERT_TRUE(server.start({
        {frame.begin(), frame.begin() + 7},     // partial header
        {frame.begin() + 7, frame.begin() + 13}, // still partial
        {frame.begin() + 13, frame.end()},       // remainder
    }));

    FeedHandler handler;
    ASSERT_TRUE(handler.connect("127.0.0.1", server.port()));
    Message message;
    EXPECT_EQ(handler.poll_message(message), FeedHandler::PollResult::Message);
    EXPECT_EQ(message.type, MessageType::OrderAdded);
    EXPECT_EQ(message.order_added.order_id, 7u);
    EXPECT_EQ(message.order_added.qty, 10u);
}

TEST(FeedHandlerTest, ConsumesMultipleFramesFromOneRecv) {
    const auto first = encode_order_added(1, OrderAdded{1, 0, 0, 100, 10});
    const auto second = encode_trade(2, Trade{1, 2, 0, 1, 100, 4});
    std::vector<std::uint8_t> batch;
    batch.insert(batch.end(), first.begin(), first.end());
    batch.insert(batch.end(), second.begin(), second.end());

    ScriptedServer server;
    ASSERT_TRUE(server.start({std::move(batch)}));

    FeedHandler handler;
    ASSERT_TRUE(handler.connect("127.0.0.1", server.port()));
    Message message;
    EXPECT_EQ(handler.poll_message(message), FeedHandler::PollResult::Message);
    EXPECT_EQ(message.type, MessageType::OrderAdded);
    EXPECT_EQ(handler.poll_message(message), FeedHandler::PollResult::Message);
    EXPECT_EQ(message.type, MessageType::Trade);
    EXPECT_EQ(message.trade.qty, 4u);
}

TEST(FeedHandlerTest, DetectsSequenceGaps) {
    ScriptedServer server;
    ASSERT_TRUE(server.start({
        encode_order_added(1, OrderAdded{1, 0, 0, 100, 10}),
        encode_order_added(3, OrderAdded{2, 0, 0, 101, 5}), // seq 2 skipped
    }));

    FeedHandler handler;
    ASSERT_TRUE(handler.connect("127.0.0.1", server.port()));
    Message message;
    EXPECT_EQ(handler.poll_message(message), FeedHandler::PollResult::Message);
    EXPECT_EQ(handler.poll_message(message), FeedHandler::PollResult::Message);
    EXPECT_EQ(handler.messages_received(), 2u);
    EXPECT_EQ(handler.seq_gaps(), 1u);
}

// ---------------------------------------------------------------------------
// Malformed streams
// ---------------------------------------------------------------------------

TEST(FeedHandlerTest, OversizedLengthCloses) {
    const auto good = encode_order_added(1, OrderAdded{});
    auto bad = good;
    const std::uint32_t huge = kMaxPayloadSize + 1;
    std::memcpy(bad.data() + 8, &huge, sizeof(huge));
    ScriptedServer server;
    ASSERT_TRUE(server.start({std::move(bad)}));

    FeedHandler handler;
    ASSERT_TRUE(handler.connect("127.0.0.1", server.port()));
    Message message;
    EXPECT_EQ(handler.poll_message(message), FeedHandler::PollResult::Closed);
}

TEST(FeedHandlerTest, UnsupportedVersionCloses) {
    const auto good = encode_order_added(1, OrderAdded{});
    auto bad = good;
    const std::uint16_t version = 9;
    std::memcpy(bad.data() + 4, &version, sizeof(version));
    ScriptedServer server;
    ASSERT_TRUE(server.start({std::move(bad)}));

    FeedHandler handler;
    ASSERT_TRUE(handler.connect("127.0.0.1", server.port()));
    Message message;
    EXPECT_EQ(handler.poll_message(message), FeedHandler::PollResult::Closed);
}

TEST(FeedHandlerTest, UnknownTypeCloses) {
    const auto good = encode_order_added(1, OrderAdded{});
    auto bad = good;
    const std::uint16_t type = 99;
    std::memcpy(bad.data() + 6, &type, sizeof(type));
    ScriptedServer server;
    ASSERT_TRUE(server.start({std::move(bad)}));

    FeedHandler handler;
    ASSERT_TRUE(handler.connect("127.0.0.1", server.port()));
    Message message;
    EXPECT_EQ(handler.poll_message(message), FeedHandler::PollResult::Closed);
}

TEST(FeedHandlerTest, InvalidSideByteCloses) {
    const auto good = encode_order_added(1, OrderAdded{});
    auto bad = good;
    bad[kHeaderSize + 12] = 0xFF;
    ScriptedServer server;
    ASSERT_TRUE(server.start({std::move(bad)}));

    FeedHandler handler;
    ASSERT_TRUE(handler.connect("127.0.0.1", server.port()));
    Message message;
    EXPECT_EQ(handler.poll_message(message), FeedHandler::PollResult::Closed);
}

TEST(FeedHandlerTest, MidFrameDisconnectCloses) {
    const auto frame = encode_order_added(1, OrderAdded{7, 0, 0, 100, 10});
    ScriptedServer server;
    ASSERT_TRUE(server.start(
        {{frame.begin(), frame.begin() + 10}}, // truncated frame
        std::chrono::milliseconds(10)));

    FeedHandler handler;
    ASSERT_TRUE(handler.connect("127.0.0.1", server.port()));
    Message message;
    // Server closes after holding the connection: Closed, not Message.
    EXPECT_EQ(handler.poll_message(message), FeedHandler::PollResult::Closed);
}

TEST(FeedHandlerTest, QuietStreamTimesOut) {
    ScriptedServer server;
    // Server stays open (1000 ms) far longer than the client's 150 ms
    // receive timeout, so poll_message must report Timeout, not Closed.
    ASSERT_TRUE(server.start({}, std::chrono::milliseconds(0),
                             std::chrono::milliseconds(1000)));

    FeedHandler handler;
    ASSERT_TRUE(handler.connect("127.0.0.1", server.port()));
    handler.set_timeout_ms(150);
    Message message;
    EXPECT_EQ(handler.poll_message(message), FeedHandler::PollResult::Timeout);
}

} // namespace
} // namespace exchange
