// Market data feed handler demo (Phase 4).
//
// Connects to a MarketDataPublisher, decodes the stream, and prints every
// message plus the reconstructed top-of-book for the affected symbol.
// Sequence gaps and malformed messages are reported.
//
// Usage:
//   md_feed_handler HOST PORT
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <string>

#include "exchange/md/feed_handler.h"
#include "exchange/md/messages.h"

using namespace exchange;

namespace {

const char* type_name(md::MessageType type) {
    switch (type) {
        case md::MessageType::OrderAdded: return "OrderAdded";
        case md::MessageType::OrderCanceled: return "OrderCanceled";
        case md::MessageType::Trade: return "Trade";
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

    md::FeedHandler handler;
    if (!handler.connect(host, port)) {
        std::fprintf(stderr, "cannot connect to %s:%u\n", host.c_str(), port);
        return 1;
    }
    std::printf("connected to %s:%u\n", host.c_str(), port);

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
