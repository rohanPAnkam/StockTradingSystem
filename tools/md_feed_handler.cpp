// Market data feed handler demo (Phase 4).
//
// Connects to a MarketDataPublisher, decodes the stream, and prints every
// message plus the reconstructed top-of-book for the affected symbol.
// Sequence gaps and malformed messages are reported.
//
// Usage:
//   md_feed_handler HOST PORT
#include <cinttypes>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>

#include "exchange/md/feed_handler.h"
#include "exchange/md/messages.h"

using namespace exchange;

namespace {

const char* type_name(md::MessageType type) {
    switch (type) {
        case md::MessageType::OrderAdded: return "OrderAdded";
        case md::MessageType::OrderCanceled: return "OrderCanceled";
        case md::MessageType::Trade: return "Trade";
        case md::MessageType::SnapshotRequest: return "SnapshotRequest";
        case md::MessageType::ReplayRequest: return "ReplayRequest";
        case md::MessageType::SnapshotReply: return "SnapshotReply";
        case md::MessageType::ReplayEnd: return "ReplayEnd";
        case md::MessageType::ReplayUnavailable: return "ReplayUnavailable";
    }
    return "?";
}

void print_book(const md::FeedHandler::BookView& view) {
    std::printf("    top-of-book: ");
    if (view.best_bid) {
        std::printf("bid %.4f x %" PRIu64,
                    Price4::to_double(*view.best_bid), view.bid_qty);
    } else {
        std::printf("bid -");
    }
    if (view.best_ask) {
        std::printf(" / ask %.4f x %" PRIu64,
                    Price4::to_double(*view.best_ask), view.ask_qty);
    } else {
        std::printf(" / ask -");
    }
    std::printf(" (resting orders: %zu)\n", view.resting_orders);
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 3) {
        std::fprintf(stderr, "usage: md_feed_handler HOST PORT\n");
        return 2;
    }
    const std::string host = argv[1];
    const std::uint16_t port =
        static_cast<std::uint16_t>(std::strtoul(argv[2], nullptr, 10));

    // Reconnect with bounded exponential backoff, then recover via replay
    // (the feed has no snapshot/replay for late subscribers, but replay
    // from 1 rebuilds everything still in the publisher's ring).
    md::FeedHandler handler;
    for (int attempt = 0;; ++attempt) {
        if (handler.connect(host, port)) {
            std::printf("connected to %s:%u\n", host.c_str(), port);
            handler.set_timeout_ms(500);
            // Recovery: replay from the beginning of the ring. If history
            // expired, the publisher will say so and the book may be
            // incomplete (a snapshot request needs a symbol list).
            handler.send_replay_request(1);
            break;
        }
        if (attempt >= 10) {
            std::fprintf(stderr, "giving up after 10 attempts\n");
            return 1;
        }
        const int backoff_ms = 100 << std::min(attempt, 5); // 100..3200 ms
        std::fprintf(stderr, "connect failed; retrying in %d ms...\n",
                     backoff_ms);
        std::this_thread::sleep_for(
            std::chrono::milliseconds(backoff_ms));
    }

    md::Message message;
    while (handler.poll_message(message) ==
           md::FeedHandler::PollResult::Message) {
        std::printf("[seq %" PRIu64 "] %s", message.seq,
                    type_name(message.type));
        switch (message.type) {
            case md::MessageType::OrderAdded: {
                const auto& m = message.order_added;
                std::printf(" order=%" PRIu64 " symbol=%u side=%s "
                            "price=%.4f qty=%" PRIu64 "\n",
                            m.order_id, m.symbol,
                            to_string(static_cast<Side>(m.side)).data(),
                            Price4::to_double(m.price), m.qty);
                break;
            }
            case md::MessageType::OrderCanceled: {
                const auto& m = message.order_canceled;
                std::printf(" order=%" PRIu64 " symbol=%u removed=%" PRIu64
                            "\n",
                            m.order_id, m.symbol, m.removed);
                break;
            }
            case md::MessageType::Trade: {
                const auto& m = message.trade;
                std::printf(" maker=%" PRIu64 " taker=%" PRIu64 " symbol=%u "
                            "price=%.4f qty=%" PRIu64 " taker=%s\n",
                            m.maker_id, m.taker_id, m.symbol,
                            Price4::to_double(m.price), m.qty,
                            to_string(static_cast<Side>(m.taker_side)).data());
                break;
            }
            case md::MessageType::SnapshotReply: {
                const auto& m = message.snapshot_reply;
                std::printf(" symbol=%u seq=%" PRIu64 " orders=%zu\n",
                            m.symbol, m.seq, m.orders.size());
                break;
            }
            case md::MessageType::ReplayEnd: {
                std::printf(" end_seq=%" PRIu64 "\n", message.replay_end.end_seq);
                break;
            }
            case md::MessageType::ReplayUnavailable: {
                std::printf(" oldest_seq=%" PRIu64 " (history expired; "
                            "request snapshots)\n",
                            message.replay_unavailable.oldest_seq);
                break;
            }
            case md::MessageType::SnapshotRequest:
            case md::MessageType::ReplayRequest:
                break;
        }
        if (message.type == md::MessageType::OrderAdded ||
            message.type == md::MessageType::OrderCanceled ||
            message.type == md::MessageType::Trade) {
            const SymbolIndex symbol =
                message.type == md::MessageType::OrderAdded
                    ? message.order_added.symbol
                    : message.type == md::MessageType::OrderCanceled
                          ? message.order_canceled.symbol
                          : message.trade.symbol;
            print_book(handler.book(symbol));
        }
    }

    std::printf("disconnected. messages=%" PRIu64 " seq_gaps=%" PRIu64 "\n",
                handler.messages_received(), handler.seq_gaps());
    return 0;
}
