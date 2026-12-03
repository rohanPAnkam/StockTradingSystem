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
