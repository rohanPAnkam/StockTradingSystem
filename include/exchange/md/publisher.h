#ifndef EXCHANGE_MD_PUBLISHER_H
#define EXCHANGE_MD_PUBLISHER_H

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

#include "exchange/md/messages.h"

namespace exchange::md {

// TCP market data server (Phase 4).
//
// Engine events are published from the engine's thread(s) via the
// publish_* methods, which append serialized messages to every connected
// client's outbound queue. A dedicated thread runs `run()`, which accepts
// connections and drains the queues (poll + non-blocking sends).
//
// Slow-consumer policy: a client whose queue exceeds
// `max_buffered_bytes()` is disconnected rather than stalling the feed for
// everyone else (bounded buffers; no blocking writes).
//
// Scope: streaming feed only — no snapshot/replay, no authentication,
// single process per feed. POSIX sockets; Linux and macOS.
class MarketDataPublisher {
public:
    MarketDataPublisher() = default;
    ~MarketDataPublisher();
    MarketDataPublisher(const MarketDataPublisher&) = delete;
    MarketDataPublisher& operator=(const MarketDataPublisher&) = delete;

    // Bind and listen on `port` (0 = ephemeral; see port()).
    bool listen(std::uint16_t port);

    std::uint16_t port() const;
    bool listening() const { return listener_fd_ >= 0; }

    // Fan an event out to every connected client. Thread-safe.
    void publish_order_added(const OrderAdded& payload);
    void publish_order_canceled(const OrderCanceled& payload);
    void publish_trade(const Trade& payload);

    // Serve loop (blocking): accept + drain. Returns after stop().
    void run();
    void stop();

    // Statistics / knobs. max_buffered_bytes is atomic: it may be changed
    // while serving (reads happen on the publishing thread).
    std::uint64_t messages_published() const { return seq_.load(); }
    std::size_t client_count() const;
    std::size_t max_buffered_bytes() const {
        return max_buffered_bytes_.load(std::memory_order_relaxed);
    }
    void set_max_buffered_bytes(std::size_t bytes) {
        max_buffered_bytes_.store(bytes, std::memory_order_relaxed);
    }

private:
    struct Client {
        int fd{-1};
        std::vector<std::uint8_t> queue;
        std::size_t sent{0};
        bool drop{false};
        std::mutex mutex;
    };

    void publish_envelope(std::vector<std::uint8_t> envelope);

    int listener_fd_{-1};
    std::atomic<bool> stop_requested_{false};
    std::atomic<std::uint64_t> seq_{0};
    std::atomic<std::size_t> max_buffered_bytes_{1u << 20};

    std::mutex clients_mutex_;
    std::vector<std::unique_ptr<Client>> clients_;
};

} // namespace exchange::md

#endif // EXCHANGE_MD_PUBLISHER_H
