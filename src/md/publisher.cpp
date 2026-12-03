#include "exchange/md/publisher.h"

#include <cerrno>
#include <cstring>
#include <utility>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

namespace exchange::md {
namespace {

bool set_nonblocking(int fd) {
    const int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) return false;
    return fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

} // namespace

MarketDataPublisher::~MarketDataPublisher() {
    stop();
    if (listener_fd_ >= 0) {
        ::close(listener_fd_);
    }
}

bool MarketDataPublisher::listen(std::uint16_t port) {
    if (listener_fd_ >= 0) {
        return false; // already listening
    }
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return false;

    int reuse = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_ANY);
    address.sin_port = htons(port);

    if (::bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) !=
        0) {
        ::close(fd);
        return false;
    }
    if (::listen(fd, 16) != 0) {
        ::close(fd);
        return false;
    }
    set_nonblocking(fd);
    listener_fd_ = fd;
    return true;
}

std::uint16_t MarketDataPublisher::port() const {
    if (listener_fd_ < 0) return 0;
    sockaddr_in address{};
    socklen_t length = sizeof(address);
    if (::getsockname(listener_fd_, reinterpret_cast<sockaddr*>(&address),
                      &length) != 0) {
        return 0;
    }
    return ntohs(address.sin_port);
}

void MarketDataPublisher::publish_envelope(
    std::vector<std::uint8_t> envelope) {
    {
        // Record for replay (evicting by bytes keeps the ring bounded).
        std::unique_lock<std::shared_mutex> publication_lock(
            publication_mutex_);
        std::uint64_t message_seq = 0;
        if (envelope.size() >= kHeaderSize) {
            std::memcpy(&message_seq, envelope.data() + 12,
                        sizeof(message_seq));
        }
        replay_ring_.push_back(envelope);
        replay_seqs_.push_back(message_seq);
        replay_bytes_ += envelope.size();
        while (replay_bytes_ > replay_max_bytes_ && !replay_ring_.empty()) {
            replay_bytes_ -= replay_ring_.front().size();
            replay_ring_.pop_front();
            replay_seqs_.pop_front();
        }
    }

    std::lock_guard<std::mutex> lock(clients_mutex_);
    for (auto& client : clients_) {
        std::lock_guard<std::mutex> client_lock(client->mutex);
        if (client->drop) {
            continue;
        }
        if (client->queue.size() - client->sent + envelope.size() >
            max_buffered_bytes_.load(std::memory_order_relaxed)) {
            // Slow consumer: drop the connection instead of stalling the
            // feed for other clients.
            client->drop = true;
            continue;
        }
        client->queue.insert(client->queue.end(), envelope.begin(),
                             envelope.end());
    }
}

void MarketDataPublisher::set_snapshot_provider(SnapshotProvider provider) {
    std::unique_lock<std::shared_mutex> lock(publication_mutex_);
    snapshot_provider_ = std::move(provider);
}

void MarketDataPublisher::set_replay_max_bytes(std::size_t bytes) {
    std::unique_lock<std::shared_mutex> lock(publication_mutex_);
    replay_max_bytes_ = bytes;
    while (replay_bytes_ > replay_max_bytes_ && !replay_ring_.empty()) {
        replay_bytes_ -= replay_ring_.front().size();
        replay_ring_.pop_front();
        replay_seqs_.pop_front();
    }
}

void MarketDataPublisher::enqueue_to_client(
    Client& client, std::vector<std::uint8_t> envelope) {
    std::lock_guard<std::mutex> client_lock(client.mutex);
    if (!client.drop &&
        client.queue.size() - client.sent + envelope.size() <=
            max_buffered_bytes_.load(std::memory_order_relaxed)) {
        client.queue.insert(client.queue.end(), envelope.begin(),
                            envelope.end());
    }
}

void MarketDataPublisher::enqueue_snapshot(Client& client,
                                           SymbolIndex symbol) {
    BookSnapshot snapshot;
    std::uint64_t capture_seq = 0;
    {
        // Serialize capture against publication: events published after
        // this block carry seq > capture_seq and are applied by the client
        // on top of the snapshot; events before are already included.
        std::unique_lock<std::shared_mutex> publication_lock(
            publication_mutex_);
        if (!snapshot_provider_) {
            return; // no provider configured
        }
        snapshot = snapshot_provider_(symbol);
        capture_seq = seq_.load(std::memory_order_relaxed);
    }
    SnapshotReply reply;
    reply.symbol = symbol;
    reply.seq = capture_seq;
    reply.orders = std::move(snapshot.orders);
    enqueue_to_client(client, encode_snapshot_reply(capture_seq, reply));
}

void MarketDataPublisher::enqueue_replay(Client& client,
                                         std::uint64_t from_seq) {
    std::unique_lock<std::shared_mutex> publication_lock(publication_mutex_);
    const std::uint64_t newest = seq_.load(std::memory_order_relaxed);
    const std::uint64_t oldest =
        replay_seqs_.empty() ? newest + 1 : replay_seqs_.front();

    if (from_seq < oldest) {
        // History expired (or nothing buffered): signal the client to
        // fall back to snapshots. Control messages carry seq 0: they are
        // not stream events.
        ReplayUnavailable unavailable;
        unavailable.oldest_seq = oldest;
        enqueue_to_client(client, encode_replay_unavailable(0, unavailable));
        return;
    }

    // Re-send buffered events at or after from_seq, then a ReplayEnd
    // marker at the current stream position (seq 0: not a stream event).
    std::size_t start = 0;
    while (start < replay_seqs_.size() && replay_seqs_[start] < from_seq) {
        ++start;
    }
    for (std::size_t i = start; i < replay_ring_.size(); ++i) {
        enqueue_to_client(client, replay_ring_[i]);
    }
    ReplayEnd end;
    end.end_seq = newest;
    enqueue_to_client(client, encode_replay_end(0, end));
}

void MarketDataPublisher::handle_request(Client& client,
                                         const Message& request) {
    switch (request.type) {
        case MessageType::SnapshotRequest:
            enqueue_snapshot(client, request.snapshot_request.symbol);
            break;
        case MessageType::ReplayRequest:
            enqueue_replay(client, request.replay_request.from_seq);
            break;
        default:
            break; // ignore other client->server traffic
    }
}

void MarketDataPublisher::publish_order_added(const OrderAdded& payload) {
    publish_envelope(
        encode_order_added(seq_.fetch_add(1, std::memory_order_relaxed) + 1,
                           payload));
}

void MarketDataPublisher::publish_order_canceled(
    const OrderCanceled& payload) {
    publish_envelope(encode_order_canceled(
        seq_.fetch_add(1, std::memory_order_relaxed) + 1, payload));
}

void MarketDataPublisher::publish_trade(const Trade& payload) {
    publish_envelope(encode_trade(
        seq_.fetch_add(1, std::memory_order_relaxed) + 1, payload));
}

void MarketDataPublisher::run() {
    constexpr int kTimeoutMs = 100;

    while (!stop_requested_.load(std::memory_order_relaxed)) {
        // Reap clients flagged as dropped (slow consumer, send error).
        // This must happen before polling: a silent dropped client may
        // never produce another fd event.
        {
            std::lock_guard<std::mutex> lock(clients_mutex_);
            for (auto it = clients_.begin(); it != clients_.end();) {
                bool drop = false;
                {
                    std::lock_guard<std::mutex> client_lock((*it)->mutex);
                    drop = (*it)->drop;
                }
                if (drop) {
                    if ((*it)->fd >= 0) {
                        ::close((*it)->fd);
                    }
                    it = clients_.erase(it);
                } else {
                    ++it;
                }
            }
        }

        // Snapshot the client list under the lock.
        std::vector<int> fds;
        fds.reserve(clients_.size() + 1);
        fds.push_back(listener_fd_);
        {
            std::lock_guard<std::mutex> lock(clients_mutex_);
            for (const auto& client : clients_) {
                if (client->fd >= 0) {
                    fds.push_back(client->fd);
                }
            }
        }

        std::vector<pollfd> pollfds;
        pollfds.reserve(fds.size());
        for (int fd : fds) {
            pollfds.push_back(pollfd{fd, POLLIN, 0});
        }
        // Want POLLOUT only when a client has queued data.
        for (std::size_t i = 0; i < fds.size(); ++i) {
            if (fds[i] == listener_fd_) {
                continue;
            }
            bool has_data = false;
            {
                std::lock_guard<std::mutex> lock(clients_mutex_);
                for (const auto& client : clients_) {
                    if (client->fd == fds[i]) {
                        std::lock_guard<std::mutex> client_lock(client->mutex);
                        has_data = client->sent < client->queue.size() ||
                                   client->drop;
                        break;
                    }
                }
            }
            if (has_data) {
                pollfds[i].events |= POLLOUT;
            }
        }

        const int ready =
            ::poll(pollfds.data(), static_cast<nfds_t>(pollfds.size()),
                   kTimeoutMs);
        if (ready <= 0) {
            continue;
        }

        for (std::size_t i = 0; i < pollfds.size(); ++i) {
            const int fd = fds[i];
            const short events = pollfds[i].revents;
            if (events == 0) {
                continue;
            }

            if (fd == listener_fd_) {
                if ((events & POLLIN) != 0) {
                    const int client_fd =
                        ::accept(listener_fd_, nullptr, nullptr);
                    if (client_fd >= 0) {
                        set_nonblocking(client_fd);
                        auto client = std::make_unique<Client>();
                        client->fd = client_fd;
                        std::lock_guard<std::mutex> lock(clients_mutex_);
                        clients_.push_back(std::move(client));
                    }
                }
                continue;
            }

            // Find the client by fd.
            Client* client = nullptr;
            {
                std::lock_guard<std::mutex> lock(clients_mutex_);
                for (const auto& candidate : clients_) {
                    if (candidate->fd == fd) {
                        client = candidate.get();
                        break;
                    }
                }
            }
            if (client == nullptr) {
                continue; // reaped concurrently
            }

            if ((events & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
                // Guard the drop flag: publish_envelope reads it under
                // client->mutex (H1 in docs/audit-report.md).
                std::lock_guard<std::mutex> client_lock(client->mutex);
                client->drop = true;
            }
            if ((events & POLLIN) != 0) {
                // Client->server traffic: recovery requests. Parse under
                // the client lock, handle after releasing it: handlers
                // take publication_mutex_ and must not nest under
                // client->mutex (lock order: publication -> client).
                std::vector<Message> requests;
                {
                    std::lock_guard<std::mutex> client_lock(client->mutex);
                    std::uint8_t chunk[4096];
                    const ssize_t received =
                        ::recv(fd, chunk, sizeof(chunk), 0);
                    if (received > 0) {
                        client->rx.insert(client->rx.end(), chunk,
                                          chunk + received);
                    } else if (received == 0) {
                        client->drop = true;
                    } else if (errno != EAGAIN && errno != EWOULDBLOCK &&
                               errno != EINTR) {
                        client->drop = true;
                    }
                    while (!client->drop &&
                           client->rx.size() >= kHeaderSize) {
                        std::uint32_t length = 0;
                        std::memcpy(&length, client->rx.data() + 8,
                                    sizeof(length));
                        if (length > kMaxPayloadSize) {
                            client->drop = true;
                            break;
                        }
                        if (client->rx.size() < kHeaderSize + length) {
                            break; // wait for the rest of the frame
                        }
                        Message request;
                        if (!decode(client->rx.data(), kHeaderSize + length,
                                    request)) {
                            client->drop = true;
                            break;
                        }
                        requests.push_back(request);
                        client->rx.erase(
                            client->rx.begin(),
                            client->rx.begin() +
                                static_cast<std::ptrdiff_t>(kHeaderSize +
                                                            length));
                    }
                }
                for (const Message& request : requests) {
                    handle_request(*client, request);
                }
            }
            if ((events & POLLOUT) != 0) {
                std::lock_guard<std::mutex> client_lock(client->mutex);
                if (client->drop) {
                    continue;
                }
                const std::size_t available =
                    client->queue.size() - client->sent;
                if (available > 0) {
                    const ssize_t written = ::send(
                        fd, client->queue.data() + client->sent, available, 0);
                    if (written > 0) {
                        client->sent += static_cast<std::size_t>(written);
                        if (client->sent == client->queue.size()) {
                            // Release drained capacity back to the
                            // allocator: without the swap each client pins
                            // up to max_buffered_bytes for its lifetime
                            // (L6 in docs/audit-report.md).
                            std::vector<std::uint8_t>().swap(client->queue);
                            client->sent = 0;
                        }
                    } else if (written < 0 && errno != EAGAIN &&
                               errno != EWOULDBLOCK) {
                        client->drop = true;
                    }
                }
            }

            // Reap dropped clients.
            {
                std::lock_guard<std::mutex> lock(clients_mutex_);
                for (auto it = clients_.begin(); it != clients_.end();) {
                    bool drop = false;
                    {
                        std::lock_guard<std::mutex> client_lock(
                            (*it)->mutex);
                        drop = (*it)->drop;
                    }
                    if (drop) {
                        if ((*it)->fd >= 0) {
                            ::close((*it)->fd);
                        }
                        it = clients_.erase(it);
                    } else {
                        ++it;
                    }
                }
            }
        }
    }
}

void MarketDataPublisher::stop() {
    stop_requested_.store(true, std::memory_order_relaxed);
}

std::size_t MarketDataPublisher::client_count() const {
    std::lock_guard<std::mutex> lock(const_cast<std::mutex&>(clients_mutex_));
    return clients_.size();
}

} // namespace exchange::md
