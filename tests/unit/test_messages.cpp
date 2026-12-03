#include <gtest/gtest.h>

#include <cstring>

#include "exchange/md/messages.h"

namespace exchange::md {
namespace {

TEST(MessagesTest, OrderAddedRoundtrip) {
    const OrderAdded payload{/*order_id*/ 42, /*symbol*/ 3, /*side*/ 0,
                             Price4::from_double(123.4567), /*qty*/ 999};
    const auto envelope = encode_order_added(7, payload);

    Message message;
    ASSERT_TRUE(decode(envelope.data(), envelope.size(), message));
    EXPECT_EQ(message.type, MessageType::OrderAdded);
    EXPECT_EQ(message.seq, 7u);
    EXPECT_EQ(message.order_added.order_id, 42u);
    EXPECT_EQ(message.order_added.symbol, 3u);
    EXPECT_EQ(message.order_added.side, 0);
    EXPECT_EQ(message.order_added.price, Price4::from_double(123.4567));
    EXPECT_EQ(message.order_added.qty, 999u);
}

TEST(MessagesTest, OrderCanceledRoundtrip) {
    const OrderCanceled payload{/*order_id*/ 7, /*symbol*/ 2, /*removed*/ 55};
    const auto envelope = encode_order_canceled(9, payload);

    Message message;
    ASSERT_TRUE(decode(envelope.data(), envelope.size(), message));
    EXPECT_EQ(message.type, MessageType::OrderCanceled);
    EXPECT_EQ(message.seq, 9u);
    EXPECT_EQ(message.order_canceled.order_id, 7u);
    EXPECT_EQ(message.order_canceled.symbol, 2u);
    EXPECT_EQ(message.order_canceled.removed, 55u);
}

TEST(MessagesTest, TradeRoundtrip) {
    const Trade payload{/*maker*/ 1, /*taker*/ 2, /*symbol*/ 4, /*side*/ 1,
                        Price4::from_double(101.25), /*qty*/ 500};
    const auto envelope = encode_trade(11, payload);

    Message message;
    ASSERT_TRUE(decode(envelope.data(), envelope.size(), message));
    EXPECT_EQ(message.type, MessageType::Trade);
    EXPECT_EQ(message.seq, 11u);
    EXPECT_EQ(message.trade.maker_id, 1u);
    EXPECT_EQ(message.trade.taker_id, 2u);
    EXPECT_EQ(message.trade.symbol, 4u);
    EXPECT_EQ(message.trade.taker_side, 1);
    EXPECT_EQ(message.trade.price, Price4::from_double(101.25));
    EXPECT_EQ(message.trade.qty, 500u);
}

TEST(MessagesTest, RejectsMalformedEnvelopes) {
    Message message;

    // Too short for a header.
    std::uint8_t tiny[4]{};
    EXPECT_FALSE(decode(tiny, sizeof(tiny), message));

    // Valid envelope with corrupted magic.
    const auto good = encode_trade(1, Trade{1, 2, 0, 0, 100, 10});
    auto bad_magic = good;
    bad_magic[0] ^= 0xFF;
    EXPECT_FALSE(decode(bad_magic.data(), bad_magic.size(), message));

    // Corrupted version.
    auto bad_version = good;
    bad_version[5] = 9;
    EXPECT_FALSE(decode(bad_version.data(), bad_version.size(), message));

    // Truncated payload.
    EXPECT_FALSE(decode(good.data(), kHeaderSize + 10, message));

    // Unknown message type.
    auto bad_type = good;
    std::uint16_t unknown = 99;
    std::memcpy(bad_type.data() + 6, &unknown, sizeof(unknown));
    EXPECT_FALSE(decode(bad_type.data(), bad_type.size(), message));

    // Payload length beyond the maximum.
    auto bad_length = good;
    const std::uint32_t huge = kMaxPayloadSize + 1;
    std::memcpy(bad_length.data() + 8, &huge, sizeof(huge));
    EXPECT_FALSE(decode(bad_length.data(), bad_length.size(), message));
}

TEST(MessagesTest, RejectsInvalidSideBytes) {
    Message message;
    const auto good = encode_trade(1, Trade{1, 2, 0, 0, 100, 10});
    auto bad_side = good;
    bad_side[kHeaderSize + 20] = 0xFF; // Trade taker_side
    EXPECT_FALSE(decode(bad_side.data(), bad_side.size(), message));

    const auto added = encode_order_added(1, OrderAdded{1, 0, 0, 100, 10});
    auto bad_added_side = added;
    bad_added_side[kHeaderSize + 12] = 7; // OrderAdded side
    EXPECT_FALSE(decode(bad_added_side.data(), bad_added_side.size(),
                        message));
}

TEST(MessagesTest, RejectsNonExactPayloadLengths) {
    Message message;

    // OrderAdded payload is exactly 29 bytes; 28 is too short.
    {
        auto added = encode_order_added(1, OrderAdded{});
        auto short_frame = added;
        short_frame.resize(kHeaderSize + 28);
        const std::uint32_t len = 28;
        std::memcpy(short_frame.data() + 8, &len, sizeof(len));
        EXPECT_FALSE(decode(short_frame.data(), short_frame.size(), message));
    }

    // OrderCanceled payload is exactly 20 bytes; 19 is too short.
    {
        auto canceled = encode_order_canceled(1, OrderCanceled{});
        auto short_frame = canceled;
        short_frame.resize(kHeaderSize + 19);
        const std::uint32_t len = 19;
        std::memcpy(short_frame.data() + 8, &len, sizeof(len));
        EXPECT_FALSE(decode(short_frame.data(), short_frame.size(), message));
    }

    // Trade payload is exactly 37 bytes; 36 is too short.
    {
        auto trade = encode_trade(1, Trade{});
        auto short_frame = trade;
        short_frame.resize(kHeaderSize + 36);
        const std::uint32_t len = 36;
        std::memcpy(short_frame.data() + 8, &len, sizeof(len));
        EXPECT_FALSE(decode(short_frame.data(), short_frame.size(), message));
    }

    // Trailing bytes are malformed, not ignored (L4): 30 bytes declared
    // for an OrderAdded whose fixed size is 29.
    {
        auto added = encode_order_added(1, OrderAdded{});
        auto long_frame = added;
        long_frame.resize(kHeaderSize + 30);
        const std::uint32_t len = 30;
        std::memcpy(long_frame.data() + 8, &len, sizeof(len));
        EXPECT_FALSE(decode(long_frame.data(), long_frame.size(), message));
    }
}

TEST(MessagesTest, SnapshotReplyRoundtrip) {
    SnapshotReply reply;
    reply.symbol = 2;
    reply.seq = 42;
    reply.order_count = 3;
    reply.orders = {
        OrderInfo{1, Side::Buy, Price4::from_double(100.0), 10},
        OrderInfo{2, Side::Sell, Price4::from_double(101.0), 5},
        OrderInfo{3, Side::Sell, Price4::from_double(101.5), 7},
    };
    const auto envelope = encode_snapshot_reply(42, reply);

    Message message;
    ASSERT_TRUE(decode(envelope.data(), envelope.size(), message));
    EXPECT_EQ(message.type, MessageType::SnapshotReply);
    EXPECT_EQ(message.snapshot_reply.symbol, 2u);
    EXPECT_EQ(message.snapshot_reply.seq, 42u);
    EXPECT_EQ(message.snapshot_reply.order_count, 3u);
    ASSERT_EQ(message.snapshot_reply.orders.size(), 3u);
    EXPECT_EQ(message.snapshot_reply.orders[0].order_id, 1u);
    EXPECT_EQ(message.snapshot_reply.orders[0].side, Side::Buy);
    EXPECT_EQ(message.snapshot_reply.orders[2].price,
              Price4::from_double(101.5));
    EXPECT_EQ(message.snapshot_reply.orders[2].remaining, 7u);
}

TEST(MessagesTest, SnapshotReplyTruncationIsRepresentable) {
    // order_count > entries models a truncated snapshot; decode accepts
    // it and the handler can detect the truncation from the counts.
    SnapshotReply reply;
    reply.symbol = 0;
    reply.seq = 5;
    reply.order_count = 2500; // > kSnapshotMaxOrders
    reply.orders = {OrderInfo{1, Side::Buy, Price4::from_double(100.0), 1}};
    const auto envelope = encode_snapshot_reply(5, reply);

    Message message;
    ASSERT_TRUE(decode(envelope.data(), envelope.size(), message));
    EXPECT_EQ(message.snapshot_reply.order_count, 2500u);
    EXPECT_EQ(message.snapshot_reply.orders.size(), 1u);
}

TEST(MessagesTest, SnapshotReplyRejectsMalformedFrames) {
    Message message;
    const auto good = encode_snapshot_reply(
        1, SnapshotReply{0, 1, 1, {OrderInfo{1, Side::Buy, Price4::from_double(100.0), 1}}});

    // Truncated payload (prefix + partial entry).
    EXPECT_FALSE(decode(good.data(), good.size() - 3, message));

    // order_count smaller than the entry count is malformed.
    auto bad = good;
    const std::uint64_t small = 0;
    std::memcpy(bad.data() + kHeaderSize + 12, &small, sizeof(small));
    EXPECT_FALSE(decode(bad.data(), bad.size(), message));

    // Invalid side byte inside an entry.
    auto bad_side = good;
    bad_side[kHeaderSize + 20 + 8] = 0xFF;
    EXPECT_FALSE(decode(bad_side.data(), bad_side.size(), message));
}

TEST(MessagesTest, EnvelopeSizesAreWithinLimits) {
    const auto added = encode_order_added(1, OrderAdded{});
    const auto canceled = encode_order_canceled(1, OrderCanceled{});
    const auto trade = encode_trade(1, Trade{});
    EXPECT_LE(added.size(), kMaxMessageSize);
    EXPECT_LE(canceled.size(), kMaxMessageSize);
    EXPECT_LE(trade.size(), kMaxMessageSize);
    EXPECT_GE(added.size(), kHeaderSize);
}

} // namespace
} // namespace exchange::md
