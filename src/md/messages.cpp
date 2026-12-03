#include "exchange/md/messages.h"

#include <bit>
#include <cstring>

static_assert(std::endian::native == std::endian::little,
              "the market data protocol requires a little-endian host");

namespace exchange::md {
namespace {

void append_u16(std::vector<std::uint8_t>& out, std::uint16_t value) {
    const auto* bytes = reinterpret_cast<const std::uint8_t*>(&value);
    out.insert(out.end(), bytes, bytes + sizeof(value));
}

void append_u32(std::vector<std::uint8_t>& out, std::uint32_t value) {
    const auto* bytes = reinterpret_cast<const std::uint8_t*>(&value);
    out.insert(out.end(), bytes, bytes + sizeof(value));
}

void append_u64(std::vector<std::uint8_t>& out, std::uint64_t value) {
    const auto* bytes = reinterpret_cast<const std::uint8_t*>(&value);
    out.insert(out.end(), bytes, bytes + sizeof(value));
}

std::uint16_t read_u16(const std::uint8_t* data) {
    std::uint16_t value;
    std::memcpy(&value, data, sizeof(value));
    return value;
}

std::uint32_t read_u32(const std::uint8_t* data) {
    std::uint32_t value;
    std::memcpy(&value, data, sizeof(value));
    return value;
}

std::uint64_t read_u64(const std::uint8_t* data) {
    std::uint64_t value;
    std::memcpy(&value, data, sizeof(value));
    return value;
}

std::vector<std::uint8_t> make_envelope(MessageType type, std::uint64_t seq,
                                        const std::uint8_t* payload,
                                        std::size_t payload_size) {
    std::vector<std::uint8_t> out;
    out.reserve(kHeaderSize + payload_size);
    append_u32(out, kMagic);
    append_u16(out, kVersion);
    append_u16(out, static_cast<std::uint16_t>(type));
    append_u32(out, static_cast<std::uint32_t>(payload_size));
    append_u64(out, seq);
    out.insert(out.end(), payload, payload + payload_size);
    return out;
}

} // namespace

std::vector<std::uint8_t> encode_order_added(std::uint64_t seq,
                                             const OrderAdded& payload) {
    std::vector<std::uint8_t> body;
    body.reserve(sizeof(payload));
    append_u64(body, payload.order_id);
    append_u32(body, payload.symbol);
    body.push_back(payload.side);
    append_u64(body, static_cast<std::uint64_t>(payload.price));
    append_u64(body, payload.qty);
    return make_envelope(MessageType::OrderAdded, seq, body.data(),
                         body.size());
}

std::vector<std::uint8_t> encode_order_canceled(
    std::uint64_t seq, const OrderCanceled& payload) {
    std::vector<std::uint8_t> body;
    body.reserve(sizeof(payload));
    append_u64(body, payload.order_id);
    append_u32(body, payload.symbol);
    append_u64(body, payload.removed);
    return make_envelope(MessageType::OrderCanceled, seq, body.data(),
                         body.size());
}

std::vector<std::uint8_t> encode_trade(std::uint64_t seq,
                                       const Trade& payload) {
    std::vector<std::uint8_t> body;
    body.reserve(sizeof(payload));
    append_u64(body, payload.maker_id);
    append_u64(body, payload.taker_id);
    append_u32(body, payload.symbol);
    body.push_back(payload.taker_side);
    append_u64(body, static_cast<std::uint64_t>(payload.price));
    append_u64(body, payload.qty);
    return make_envelope(MessageType::Trade, seq, body.data(), body.size());
}

std::vector<std::uint8_t> encode_snapshot_request(
    std::uint64_t seq, const SnapshotRequest& payload) {
    std::vector<std::uint8_t> body;
    append_u32(body, payload.symbol);
    return make_envelope(MessageType::SnapshotRequest, seq, body.data(),
                         body.size());
}

std::vector<std::uint8_t> encode_replay_request(
    std::uint64_t seq, const ReplayRequest& payload) {
    std::vector<std::uint8_t> body;
    append_u64(body, payload.from_seq);
    return make_envelope(MessageType::ReplayRequest, seq, body.data(),
                         body.size());
}

std::vector<std::uint8_t> encode_snapshot_reply(
    std::uint64_t seq, const SnapshotReply& payload) {
    std::vector<std::uint8_t> body;
    body.reserve(20 + 25 * payload.orders.size());
    append_u32(body, payload.symbol);
    append_u64(body, payload.seq);
    append_u64(body, payload.order_count);
    for (const OrderInfo& order : payload.orders) {
        append_u64(body, order.order_id);
        body.push_back(static_cast<std::uint8_t>(order.side));
        append_u64(body, static_cast<std::uint64_t>(order.price));
        append_u64(body, order.remaining);
    }
    return make_envelope(MessageType::SnapshotReply, seq, body.data(),
                         body.size());
}

std::vector<std::uint8_t> encode_replay_end(std::uint64_t seq,
                                            const ReplayEnd& payload) {
    std::vector<std::uint8_t> body;
    append_u64(body, payload.end_seq);
    return make_envelope(MessageType::ReplayEnd, seq, body.data(),
                         body.size());
}

std::vector<std::uint8_t> encode_replay_unavailable(
    std::uint64_t seq, const ReplayUnavailable& payload) {
    std::vector<std::uint8_t> body;
    append_u64(body, payload.oldest_seq);
    return make_envelope(MessageType::ReplayUnavailable, seq, body.data(),
                         body.size());
}

bool decode(const std::uint8_t* data, std::size_t size, Message& out) {
    if (data == nullptr || size < kHeaderSize) {
        return false;
    }
    Header header;
    header.magic = read_u32(data);
    header.version = read_u16(data + 4);
    header.type = read_u16(data + 6);
    header.length = read_u32(data + 8);
    header.seq = read_u64(data + 12);

    if (header.magic != kMagic || header.version != kVersion) {
        return false;
    }
    if (header.length > kMaxPayloadSize ||
        size < kHeaderSize + header.length) {
        return false;
    }
    const auto type = static_cast<MessageType>(header.type);
    const std::uint8_t* body = data + kHeaderSize;
    const std::uint32_t length = header.length;

    out = Message{};
    out.seq = header.seq;
    out.type = type;
    switch (type) {
        case MessageType::OrderAdded: {
            // Exact fixed size; trailing bytes are malformed, not
            // ignored (L4 in docs/audit-report.md).
            if (length != 29) return false; // 8+4+1+8+8
            const std::uint8_t side = body[12];
            if (side > 1) return false; // Side::Sell == 1 (L5)
            out.order_added.order_id = read_u64(body);
            out.order_added.symbol = read_u32(body + 8);
            out.order_added.side = side;
            out.order_added.price =
                static_cast<Price>(read_u64(body + 13));
            out.order_added.qty = read_u64(body + 21);
            return true;
        }
        case MessageType::OrderCanceled: {
            if (length != 20) return false; // 8+4+8
            out.order_canceled.order_id = read_u64(body);
            out.order_canceled.symbol = read_u32(body + 8);
            out.order_canceled.removed = read_u64(body + 12);
            return true;
        }
        case MessageType::Trade: {
            if (length != 37) return false; // 8+8+4+1+8+8
            const std::uint8_t side = body[20];
            if (side > 1) return false;
            out.trade.maker_id = read_u64(body);
            out.trade.taker_id = read_u64(body + 8);
            out.trade.symbol = read_u32(body + 16);
            out.trade.taker_side = side;
            out.trade.price = static_cast<Price>(read_u64(body + 21));
            out.trade.qty = read_u64(body + 29);
            return true;
        }
        case MessageType::SnapshotRequest: {
            if (length != 4) return false;
            out.snapshot_request.symbol = read_u32(body);
            return true;
        }
        case MessageType::ReplayRequest: {
            if (length != 8) return false;
            out.replay_request.from_seq = read_u64(body);
            return true;
        }
        case MessageType::ReplayEnd: {
            if (length != 8) return false;
            out.replay_end.end_seq = read_u64(body);
            return true;
        }
        case MessageType::ReplayUnavailable: {
            if (length != 8) return false;
            out.replay_unavailable.oldest_seq = read_u64(body);
            return true;
        }
        case MessageType::SnapshotReply: {
            // Fixed prefix (4+8+8) + 25 bytes per order entry.
            if (length < 20 || (length - 20) % 25 != 0) return false;
            const std::size_t entry_count = (length - 20) / 25;
            if (entry_count > kSnapshotMaxOrders) return false;
            const std::uint64_t order_count = read_u64(body + 12);
            if (order_count < entry_count) return false; // malformed
            out.snapshot_reply.symbol = read_u32(body);
            out.snapshot_reply.seq = read_u64(body + 4);
            out.snapshot_reply.order_count = order_count;
            out.snapshot_reply.orders.clear();
            out.snapshot_reply.orders.reserve(entry_count);
            const std::uint8_t* entry = body + 20;
            for (std::size_t i = 0; i < entry_count; ++i) {
                const std::uint8_t side = entry[8];
                if (side > 1) return false;
                out.snapshot_reply.orders.push_back(OrderInfo{
                    read_u64(entry),
                    static_cast<Side>(side),
                    static_cast<Price>(read_u64(entry + 9)),
                    read_u64(entry + 17),
                });
                entry += 25;
            }
            return true;
        }
    }
    return false; // unknown type
}

} // namespace exchange::md
