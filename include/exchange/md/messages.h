#ifndef EXCHANGE_MD_MESSAGES_H
#define EXCHANGE_MD_MESSAGES_H

#include <cstddef>
#include <cstdint>
#include <vector>

#include "exchange/types.h"

namespace exchange::md {

// ---------------------------------------------------------------------------
// Wire protocol (Phase 4)
//
// A stream of length-delimited binary messages over TCP:
//
//   +-----------------+  4 bytes  magic   0x4D444531 ("MDE1")
//   | Header          |  2 bytes  version (1)
//   |                 |  2 bytes  message type
//   |                 |  4 bytes  payload length (bytes after header)
//   |                 |  8 bytes  publisher sequence number
//   +-----------------+
//   | Payload         |  type-specific fixed-size struct
//   +-----------------+
//
// All integer fields are little-endian. The engine targets x86-64 and
// ARM64 hosts (both little-endian); a compile-time check enforces this.
// ---------------------------------------------------------------------------

inline constexpr std::uint32_t kMagic = 0x4D444531u;
inline constexpr std::uint16_t kVersion = 1;

enum class MessageType : std::uint16_t {
    OrderAdded = 1,    // an order was accepted and is resting
    OrderCanceled = 2, // a resting order was canceled
    Trade = 3,         // a public execution (maker/taker ids, price, qty)

    // Recovery protocol (Phase 4 of the enhancement program):
    SnapshotRequest = 10,   // client -> server: {symbol}
    ReplayRequest = 11,     // client -> server: {from_seq}
    SnapshotReply = 12,     // server -> client: variable-length order list
    ReplayEnd = 13,         // server -> client: replay finished at end_seq
    ReplayUnavailable = 14, // server -> client: history expired at oldest_seq
};

struct Header {
    std::uint32_t magic{kMagic};
    std::uint16_t version{kVersion};
    std::uint16_t type{0};
    std::uint32_t length{0};
    std::uint64_t seq{0};
};

// Fixed-size payloads (all messages use the same maximum size for simple
// buffer management; unused fields are zero).
struct OrderAdded {
    OrderId order_id{0};
    SymbolIndex symbol{0};
    std::uint8_t side{0}; // Side::Buy / Side::Sell
    Price price{0};
    Quantity qty{0};      // resting quantity
};

struct OrderCanceled {
    OrderId order_id{0};
    SymbolIndex symbol{0};
    Quantity removed{0};
};

struct Trade {
    OrderId maker_id{0};
    OrderId taker_id{0};
    SymbolIndex symbol{0};
    std::uint8_t taker_side{0};
    Price price{0};
    Quantity qty{0};
};

// ---- recovery protocol payloads ----------------------------------------
struct SnapshotRequest {
    SymbolIndex symbol{0};
};

struct ReplayRequest {
    std::uint64_t from_seq{0};
};

// Variable-length: one entry per resting order (id, side, price, qty).
// order_count is the TRUE resting-order count; `orders` may be shorter
// when the snapshot was truncated at kSnapshotMaxOrders.
struct SnapshotReply {
    SymbolIndex symbol{0};
    std::uint64_t seq{0};      // stream sequence the snapshot is consistent at
    std::uint64_t order_count{0};
    std::vector<OrderInfo> orders;
};

struct ReplayEnd {
    std::uint64_t end_seq{0};
};

struct ReplayUnavailable {
    std::uint64_t oldest_seq{0};
};

// A decoded message: header plus the payload relevant to its type.
struct Message {
    MessageType type{};
    std::uint64_t seq{0};
    OrderAdded order_added;
    OrderCanceled order_canceled;
    Trade trade;
    SnapshotRequest snapshot_request;
    ReplayRequest replay_request;
    SnapshotReply snapshot_reply;
    ReplayEnd replay_end;
    ReplayUnavailable replay_unavailable;
};

inline constexpr std::size_t kHeaderSize = 20;
// Snapshots carry up to kSnapshotMaxOrders orders (25 bytes each) plus a
// 16-byte fixed prefix: 16 + 25 * 2000 = 50016 bytes.
inline constexpr std::size_t kMaxPayloadSize = 65536;
inline constexpr std::size_t kMaxMessageSize = kHeaderSize + kMaxPayloadSize;

// Serialize one message into a fresh byte vector (header + payload).
std::vector<std::uint8_t> encode_order_added(std::uint64_t seq,
                                             const OrderAdded& payload);
std::vector<std::uint8_t> encode_order_canceled(std::uint64_t seq,
                                                const OrderCanceled& payload);
std::vector<std::uint8_t> encode_trade(std::uint64_t seq,
                                       const Trade& payload);
std::vector<std::uint8_t> encode_snapshot_request(
    std::uint64_t seq, const SnapshotRequest& payload);
std::vector<std::uint8_t> encode_replay_request(std::uint64_t seq,
                                                const ReplayRequest& payload);
std::vector<std::uint8_t> encode_snapshot_reply(std::uint64_t seq,
                                                const SnapshotReply& payload);
std::vector<std::uint8_t> encode_replay_end(std::uint64_t seq,
                                            const ReplayEnd& payload);
std::vector<std::uint8_t> encode_replay_unavailable(
    std::uint64_t seq, const ReplayUnavailable& payload);

// Decode one message from a complete envelope. Returns false when the
// envelope is malformed (bad magic/version/length/type).
bool decode(const std::uint8_t* data, std::size_t size, Message& out);

} // namespace exchange::md

#endif // EXCHANGE_MD_MESSAGES_H
