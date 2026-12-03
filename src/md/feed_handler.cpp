#include "exchange/md/feed_handler.h"

#include <cerrno>
#include <cstring>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

namespace exchange::md {

FeedHandler::~FeedHandler() { close(); }

bool FeedHandler::connect(const std::string& host, std::uint16_t port) {
    close();
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return false;

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    if (::inet_pton(AF_INET, host.c_str(), &address.sin_addr) != 1) {
        ::close(fd);
        return false;
    }
    if (::connect(fd, reinterpret_cast<sockaddr*>(&address),
                  sizeof(address)) != 0) {
        ::close(fd);
        return false;
    }
    fd_ = fd;
    buffer_.clear();

    // Reset protocol and reconstruction state: a reconnect must not carry
    // over the previous connection's sequence expectations or a stale
    // book (M2 in docs/audit-report.md).
    saw_first_message_ = false;
    next_seq_ = 1;
    applied_watermark_ = 0;
    messages_received_ = 0;
    seq_gaps_ = 0;
    resting_.clear();
    bids_.clear();
    asks_.clear();
    resting_count_.clear();
    return true;
}

void FeedHandler::close() {
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
    buffer_.clear();
}

void FeedHandler::set_timeout_ms(int milliseconds) {
    if (fd_ < 0) return;
    timeval timeout{};
    timeout.tv_sec = milliseconds / 1000;
    timeout.tv_usec = static_cast<suseconds_t>((milliseconds % 1000) * 1000);
    ::setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
}

FeedHandler::PollResult FeedHandler::poll_message(Message& out) {
    if (fd_ < 0) return PollResult::Closed;

    for (;;) {
        // Try to decode a complete envelope from the buffer.
        if (buffer_.size() >= kHeaderSize) {
            const std::uint32_t length = [&] {
                std::uint32_t value;
                std::memcpy(&value, buffer_.data() + 8, sizeof(value));
                return value; // little-endian host (compile-time checked)
            }();
            if (length > kMaxPayloadSize) {
                return PollResult::Closed; // malformed stream
            }
            if (buffer_.size() >= kHeaderSize + length) {
                if (!decode(buffer_.data(), kHeaderSize + length, out)) {
                    return PollResult::Closed;
                }
                buffer_.erase(buffer_.begin(),
                              buffer_.begin() +
                                  static_cast<std::ptrdiff_t>(kHeaderSize +
                                                              length));
                if (out.seq != 0 && out.seq > applied_watermark_) {
                    // Gap tracking runs only for events above the
                    // watermark: duplicates replayed below it are expected
                    // and must not count as gaps.
                    if (!saw_first_message_) {
                        saw_first_message_ = true;
                        next_seq_ = out.seq + 1;
                    } else if (out.seq != next_seq_) {
                        ++seq_gaps_;
                        next_seq_ = out.seq + 1;
                    } else {
                        ++next_seq_;
                    }
                }
                ++messages_received_;
                // Duplicate-safe application. The invariant is that the
                // reconstructed state is complete through
                // applied_watermark_: events below it were already applied
                // (or their effects came in via snapshot/replay), and a
                // snapshot with seq <= watermark is STALE — applying it
                // would clobber newer state (its capture predates events
                // we already applied; found by
                // ConcurrentSubmitsAndSnapshotsConverge).
                if (out.type == MessageType::ReplayEnd) {
                    applied_watermark_ = std::max(
                        applied_watermark_, out.replay_end.end_seq);
                } else if (out.seq != 0 && out.seq > applied_watermark_) {
                    apply(out); // SnapshotReply replaces symbol state
                    applied_watermark_ = out.seq;
                }
                return PollResult::Message;
            }
        }

        // Need more bytes.
        std::uint8_t chunk[4096];
        const ssize_t received = ::recv(fd_, chunk, sizeof(chunk), 0);
        if (received > 0) {
            buffer_.insert(buffer_.end(), chunk, chunk + received);
            continue;
        }
        if (received == 0) {
            return PollResult::Closed; // orderly disconnect
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return PollResult::Timeout; // quiet stream (SO_RCVTIMEO)
        }
        return PollResult::Closed;
    }
}

bool FeedHandler::send_snapshot_request(SymbolIndex symbol) {
    if (fd_ < 0) return false;
    const auto envelope =
        encode_snapshot_request(0, SnapshotRequest{symbol});
    return ::send(fd_, envelope.data(), envelope.size(), 0) ==
           static_cast<ssize_t>(envelope.size());
}

bool FeedHandler::send_replay_request(std::uint64_t from_seq) {
    if (fd_ < 0) return false;
    const auto envelope = encode_replay_request(0, ReplayRequest{from_seq});
    return ::send(fd_, envelope.data(), envelope.size(), 0) ==
           static_cast<ssize_t>(envelope.size());
}

void FeedHandler::apply(const Message& message) {
    switch (message.type) {
        case MessageType::OrderAdded: {
            const OrderAdded& added = message.order_added;
            // Idempotent: a duplicate (replayed) add must not double-count.
            auto& by_id = resting_[added.symbol];
            if (by_id.find(added.order_id) != by_id.end()) {
                break;
            }
            const Side side = static_cast<Side>(added.side);
            Resting resting{added.price, side, added.qty};
            by_id[added.order_id] = resting;
            ++resting_count_[added.symbol];
            auto& side_book = side == Side::Buy ? bids_[added.symbol]
                                                : asks_[added.symbol];
            side_book[added.price] += added.qty;
            break;
        }
        case MessageType::OrderCanceled: {
            const OrderCanceled& canceled = message.order_canceled;
            auto symbol_it = resting_.find(canceled.symbol);
            if (symbol_it == resting_.end()) break;
            auto order_it = symbol_it->second.find(canceled.order_id);
            if (order_it == symbol_it->second.end()) break;
            const Resting& resting = order_it->second;
            auto& side_book =
                resting.side == Side::Buy ? bids_[canceled.symbol]
                                          : asks_[canceled.symbol];
            const auto level_it = side_book.find(resting.price);
            if (level_it != side_book.end()) {
                if (level_it->second > resting.remaining) {
                    level_it->second -= resting.remaining;
                } else {
                    side_book.erase(level_it);
                }
            }
            symbol_it->second.erase(order_it);
            if (resting_count_[canceled.symbol] > 0) {
                --resting_count_[canceled.symbol];
            }
            break;
        }
        case MessageType::Trade: {
            const Trade& trade = message.trade;
            // The maker is resting (its OrderAdded preceded the trade);
            // the taker's OrderAdded arrives after the trades.
            auto symbol_it = resting_.find(trade.symbol);
            if (symbol_it == resting_.end()) break;
            auto order_it = symbol_it->second.find(trade.maker_id);
            if (order_it == symbol_it->second.end()) break;
            Resting& resting = order_it->second;
            auto& side_book = resting.side == Side::Buy
                                  ? bids_[trade.symbol]
                                  : asks_[trade.symbol];
            const auto level_it = side_book.find(resting.price);
            if (level_it != side_book.end()) {
                if (level_it->second > trade.qty) {
                    level_it->second -= trade.qty;
                } else {
                    side_book.erase(level_it);
                }
            }
            if (resting.remaining > trade.qty) {
                resting.remaining -= trade.qty;
            } else {
                symbol_it->second.erase(order_it);
                if (resting_count_[trade.symbol] > 0) {
                    --resting_count_[trade.symbol];
                }
            }
            break;
        }
        case MessageType::SnapshotReply: {
            // Explicit state replacement: rebuild the symbol's book from
            // the snapshot's order list.
            const SnapshotReply& reply = message.snapshot_reply;
            resting_[reply.symbol].clear();
            bids_[reply.symbol].clear();
            asks_[reply.symbol].clear();
            resting_count_[reply.symbol] = 0;
            for (const OrderInfo& order : reply.orders) {
                const Side side = order.side;
                resting_[reply.symbol][order.order_id] =
                    Resting{order.price, side, order.remaining};
                ++resting_count_[reply.symbol];
                auto& side_book = side == Side::Buy ? bids_[reply.symbol]
                                                    : asks_[reply.symbol];
                side_book[order.price] += order.remaining;
            }
            break;
        }
        case MessageType::SnapshotRequest:
        case MessageType::ReplayRequest:
        case MessageType::ReplayEnd:
        case MessageType::ReplayUnavailable:
            break; // no book effect
    }
}

FeedHandler::BookView FeedHandler::book(SymbolIndex symbol) const {
    BookView view;
    const auto bids_it = bids_.find(symbol);
    if (bids_it != bids_.end() && !bids_it->second.empty()) {
        const auto best = bids_it->second.rbegin();
        view.best_bid = best->first;
        view.bid_qty = best->second;
    }
    const auto asks_it = asks_.find(symbol);
    if (asks_it != asks_.end() && !asks_it->second.empty()) {
        const auto best = asks_it->second.begin();
        view.best_ask = best->first;
        view.ask_qty = best->second;
    }
    const auto count_it = resting_count_.find(symbol);
    if (count_it != resting_count_.end()) {
        view.resting_orders = count_it->second;
    }
    return view;
}

} // namespace exchange::md
