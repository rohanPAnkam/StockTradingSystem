#ifndef EXCHANGE_MD_PUBLISHER_H
#define EXCHANGE_MD_PUBLISHER_H

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <vector>

#include "exchange/md/messages.h"

namespace exchange::md {

// TCP market data server (Phase 4).
//
// Engine events are published from the engine's thread(s) via the
// publish_* methods, which append serialized messages to every connected
// client's outbound queue. A dedicated thread runs `run()`, which accepts
// connections, drains the queues (poll + non-blocking sends), and services
// client recovery requests.
//
// Recovery (Phase 4 of the enhancement program):
//  - a bounded replay ring keeps the last ~16 MB of published envelopes;
//  - clients may send SnapshotRequest / ReplayRequest messages;
//  - snapshots are built through a provider callback (the application
//    resolves the symbol index and reads the engine book); capture is
//    serialized with publication via publication_mutex_, and the reply
//    carries the stream sequence the snapshot is consistent at;
//  - replay from a sequence older than the ring responds
//    ReplayUnavailable(oldest_seq), signalling the client to fall back to
//    snapshots.
//
// Slow-consumer policy: a client whose queue exceeds
// `max_buffered_bytes()` is disconnected rather than stalling the feed
// for everyone else (bounded buffers; no blocking writes).
//
// Scope: streaming + recovery — no authentication, no per-symbol
// subscription filtering. POSIX sockets; Linux and macOS.
class MarketDataPublisher {
public:
    // Builds a consistent book snapshot for a symbol index, returning the
    // book AND the stream sequence it is consistent at (typically
    // engine.snapshot_capture(...) resolved by the application). Event
    // sequences are assigned by the ENGINE under its lock before the book
    // mutation, and the capture reads book+sequence under that same lock —
    // the pairing is what makes snapshot recovery exact (D14).
    //
    // Lifetime contract: the provider may be invoked by the serve thread
    // at any time until run() returns — the objects it captures (e.g. the
    // engine) must outlive the serve thread.
    using SnapshotProvider = std::function<SnapshotCapture(SymbolIndex)>;

    MarketDataPublisher() = default;
    ~MarketDataPublisher();
    MarketDataPublisher(const MarketDataPublisher&) = delete;
    MarketDataPublisher& operator=(const MarketDataPublisher&) = delete;

    // Bind and listen on `port` (0 = ephemeral; see port()).
    bool listen(std::uint16_t port);

    std::uint16_t port() const;
    bool listening() const { return listener_fd_ >= 0; }

    // Fan an event out to every connected client. Thread-safe. Also
    // recorded in the replay ring.
    //
    // `seq` is the ENGINE-assigned stream sequence (AddResult::seq /
    // CancelResult::seq); it is authoritative for ordering. The publisher
    // assumes a SINGLE publishing thread (the engine's event order is a
    // total order only under one producer — see known-limitations.md);
    // publish_* must NOT be called from an ITradeSink callback, which
    // runs under the engine lock (the snapshot path takes the engine lock
    // while holding publication_mutex_ — documented lock order).
    void publish_order_added(std::uint64_t seq, const OrderAdded& payload);
    void publish_order_canceled(std::uint64_t seq,
                                const OrderCanceled& payload);
    void publish_trade(std::uint64_t seq, const Trade& payload);

    // Convenience auto-numbering for tests and single-threaded tools.
    void publish_order_added(const OrderAdded& payload) {
        publish_order_added(next_seq(), payload);
    }
    void publish_order_canceled(const OrderCanceled& payload) {
        publish_order_canceled(next_seq(), payload);
    }
    void publish_trade(const Trade& payload) {
        publish_trade(next_seq(), payload);
    }

    void set_snapshot_provider(SnapshotProvider provider);
    void set_replay_max_bytes(std::size_t bytes);

    // Optional kernel send-buffer cap for accepted connections (bytes;
    // 0 = OS default). A small value makes back-pressure reach the
    // user-space queue quickly; useful for slow-consumer testing.
    void set_socket_send_buffer_bytes(int bytes) {
        socket_send_buffer_bytes_.store(bytes, std::memory_order_relaxed);
    }

    // Serve loop (blocking): accept + drain + service recovery requests.
    // Returns after stop().
    void run();
    void stop();

    // Statistics / knobs. max_buffered_bytes is atomic: it may be changed
    // while serving (reads happen on the publishing thread).
    std::uint64_t messages_published() const {
        return messages_published_.load(std::memory_order_relaxed);
    }
    std::uint64_t last_published_seq() const {
        return last_published_seq_.load(std::memory_order_relaxed);
    }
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
        std::vector<std::uint8_t> rx; // inbound (recovery request) bytes
        std::size_t sent{0};
        bool drop{false};
        std::mutex mutex;
    };

    void publish_envelope(std::uint64_t seq,
                          std::vector<std::uint8_t> envelope);
    void handle_request(Client& client, const Message& request);
    void enqueue_snapshot(Client& client, SymbolIndex symbol);
    void enqueue_replay(Client& client, std::uint64_t from_seq);
    void enqueue_to_client(Client& client,
                           std::vector<std::uint8_t> envelope);
    std::uint64_t next_seq() const {
        return last_published_seq_.load(std::memory_order_relaxed) + 1;
    }

    int listener_fd_{-1};
    std::atomic<bool> stop_requested_{false};
    // Diagnostic count of published envelopes and the last stream sequence
    // (authoritative seqs come from the engine via publish_*).
    std::atomic<std::uint64_t> messages_published_{0};
    std::atomic<std::uint64_t> last_published_seq_{0};
    std::atomic<std::size_t> max_buffered_bytes_{1u << 20};
    std::atomic<int> socket_send_buffer_bytes_{0};

    // Serializes snapshot capture against publication (see class comment).
    std::shared_mutex publication_mutex_;
    SnapshotProvider snapshot_provider_;
    std::deque<std::vector<std::uint8_t>> replay_ring_;
    std::deque<std::uint64_t> replay_seqs_;
    std::size_t replay_bytes_{0};
    std::size_t replay_max_bytes_{16u << 20};

    std::mutex clients_mutex_;
    std::vector<std::unique_ptr<Client>> clients_;
};

} // namespace exchange::md

#endif // EXCHANGE_MD_PUBLISHER_H
