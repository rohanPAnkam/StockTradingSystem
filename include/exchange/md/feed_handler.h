#ifndef EXCHANGE_MD_FEED_HANDLER_H
#define EXCHANGE_MD_FEED_HANDLER_H

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "exchange/md/messages.h"
#include "exchange/types.h"

namespace exchange::md {

// TCP market data client (Phase 4).
//
// Connects to a MarketDataPublisher, decodes the message stream, and
// reconstructs per-symbol top-of-book state from OrderAdded / Trade /
// OrderCanceled messages. Detects publisher sequence gaps.
//
// Book reconstruction notes (matching the publisher's event ordering):
// trades are published before the taker's OrderAdded, so Trade messages
// only decrement the *maker*, whose OrderAdded was seen earlier.
class FeedHandler {
public:
    FeedHandler() = default;
    ~FeedHandler();
    FeedHandler(const FeedHandler&) = delete;
    FeedHandler& operator=(const FeedHandler&) = delete;

    // Blocking connect (TCP, no timeout handling beyond OS defaults).
    // Resets all protocol and book-reconstruction state: a reconnected
    // handler starts from a clean slate (the feed provides no
    // snapshot/replay — see docs/known-limitations.md).
    bool connect(const std::string& host, std::uint16_t port);
    void close();
    bool connected() const { return fd_ >= 0; }

    // Sets a receive timeout; poll_message() then returns Timeout when the
    // stream goes quiet for longer than `milliseconds` (0 = block forever).
    void set_timeout_ms(int milliseconds);

    // Outcome of poll_message.
    enum class PollResult : std::uint8_t {
        Message, // `out` was filled and book state updated
        Timeout, // no data within the receive timeout; stream is alive
        Closed,  // orderly disconnect, socket error, or malformed stream
    };

    // Wait for and decode the next message. Updates the reconstructed book
    // on Message (skipped when seq <= applied_watermark: duplicate-safe).
    PollResult poll_message(Message& out);

    // ---- recovery (snapshot + replay, Phase 4) --------------------------
    // Send a request to the publisher. Blocking small sends; returns false
    // on write failure.
    bool send_snapshot_request(SymbolIndex symbol);
    bool send_replay_request(std::uint64_t from_seq);

    // The highest stream sequence applied to the reconstructed book.
    std::uint64_t applied_watermark() const { return applied_watermark_; }
    void set_applied_watermark(std::uint64_t watermark) {
        applied_watermark_ = watermark;
    }

    // Reconstructed state.
    struct BookView {
        std::optional<Price> best_bid;
        std::optional<Price> best_ask;
        Quantity bid_qty{0}; // total resting volume at the best bid
        Quantity ask_qty{0}; // total resting volume at the best ask
        std::size_t resting_orders{0};
    };
    BookView book(SymbolIndex symbol) const;

    // Statistics.
    std::uint64_t messages_received() const { return messages_received_; }
    std::uint64_t seq_gaps() const { return seq_gaps_; }

private:
    struct Resting {
        Price price{0};
        Side side{Side::Buy};
        Quantity remaining{0};
    };

    void apply(const Message& message);

    int fd_{-1};
    std::vector<std::uint8_t> buffer_;
    bool saw_first_message_{false};
    std::uint64_t next_seq_{1};
    std::uint64_t applied_watermark_{0};
    std::uint64_t messages_received_{0};
    std::uint64_t seq_gaps_{0};

    // Reconstructed state: per symbol, resting orders by id and aggregated
    // per-price quantities per side.
    std::unordered_map<SymbolIndex, std::unordered_map<OrderId, Resting>>
        resting_;
    std::unordered_map<SymbolIndex, std::map<Price, Quantity>> bids_;
    std::unordered_map<SymbolIndex, std::map<Price, Quantity>> asks_;
    std::unordered_map<SymbolIndex, std::size_t> resting_count_;
};

} // namespace exchange::md

#endif // EXCHANGE_MD_FEED_HANDLER_H
