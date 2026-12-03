// Market data publisher demo (Phase 4).
//
// Runs a matching engine, publishes every event over TCP, and executes a
// small scripted scenario so a feed handler has something to consume.
//
// Usage:
//   md_publisher_demo [--port=5555]
// Then connect feed handlers with:
//   md_feed_handler 127.0.0.1 5555
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "exchange/engine.h"
#include "exchange/order_book.h"
#include "exchange/md/publisher.h"
#include "exchange/md/publisher_bridge.h"

using namespace exchange;

namespace {

std::atomic<bool> g_running{true};

void on_signal(int) { g_running.store(false); }

std::uint16_t parse_port(int argc, char** argv) {
    for (int i = 1; i < argc; ++i) {
        if (std::strncmp(argv[i], "--port=", 7) == 0) {
            return static_cast<std::uint16_t>(
                std::strtoul(argv[i] + 7, nullptr, 10));
        }
    }
    return 5555;
}

OrderRequest limit(Side side, const char* symbol, double price,
                   std::uint64_t qty) {
    OrderRequest request;
    request.side = side;
    request.type = OrderType::Limit;
    request.tif = TimeInForce::GTC;
    request.symbol = symbol;
    request.price = Price4::from_double(price);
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

} // namespace

int main(int argc, char** argv) {
    const std::uint16_t port = parse_port(argc, argv);
    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);

    MatchingEngine<> engine;
    md::MarketDataPublisher publisher;
    md::PublisherBridge bridge(publisher);

    if (!publisher.listen(port)) {
        std::fprintf(stderr, "failed to listen on port %u\n", port);
        return 1;
    }
    std::printf("market data publisher listening on port %u\n",
                publisher.port());

    std::thread serve_thread([&] { publisher.run(); });

    // Wait (up to 30s) for the first feed handler: the feed provides no
    // snapshot/replay, so subscribers that connect later miss earlier
    // messages by design.
    std::printf("waiting for a feed handler "
                "(md_feed_handler 127.0.0.1 %u)...\n",
                publisher.port());
    {
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::seconds(30);
        while (publisher.client_count() == 0 && g_running.load() &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        if (publisher.client_count() == 0) {
            std::printf("no subscriber connected; running anyway\n");
        } else {
            std::printf("%zu subscriber(s) connected\n",
                        publisher.client_count());
        }
    }

    // ---- scripted scenario ------------------------------------------------
    struct Order {
        OrderRequest request;
    };
    const std::vector<OrderRequest> script = {
        limit(Side::Sell, "AAPL", 101.00, 10),
        limit(Side::Buy, "AAPL", 101.00, 6),
        limit(Side::Buy, "AAPL", 101.00, 6),
        limit(Side::Sell, "MSFT", 50.50, 100),
        market(Side::Buy, "MSFT", 40),
        limit(Side::Sell, "TSLA", 250.00, 25),
        limit(Side::Buy, "TSLA", 249.00, 30),
        market(Side::Sell, "TSLA", 20),
    };

    OrderId pending_cancel{0};
    for (const OrderRequest& request : script) {
        if (!g_running.load()) break;

        const SymbolIndex symbol = engine.ensure_symbol(request.symbol);
        const AddResult result = engine.submit(request);
        bridge.on_submit(symbol, request, result);

        std::printf("[engine] %s %s %s x%llu -> accepted=%d filled=%llu "
                    "remaining=%llu trades=%zu\n",
                    request.symbol.c_str(), to_string(request.side).data(),
                    to_string(request.type).data(),
                    static_cast<unsigned long long>(request.qty),
                    result.accepted ? 1 : 0,
                    static_cast<unsigned long long>(result.filled),
                    static_cast<unsigned long long>(result.remaining),
                    result.trades.size());

        // Cancel the partially resting buy on AAPL (2nd buy: rests 2).
        if (request.side == Side::Buy && request.symbol == "AAPL" &&
            request.price == Price4::from_double(101.00) && pending_cancel == 0) {
            if (result.remaining > 0) {
                pending_cancel = result.order_id;
            }
        }
        if (pending_cancel != 0 && request.symbol == "TSLA") {
            const CancelResult canceled = engine.cancel(pending_cancel);
            bridge.on_cancel(symbol, canceled);
            std::printf("[engine] cancel order %llu -> removed %llu\n",
                        static_cast<unsigned long long>(pending_cancel),
                        static_cast<unsigned long long>(canceled.removed_qty));
            pending_cancel = 0;
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }

    std::printf("scenario finished; serving until Ctrl-C...\n");
    while (g_running.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    publisher.stop();
    serve_thread.join();
    std::printf("publisher stopped\n");
    return 0;
}
