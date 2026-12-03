#ifndef EXCHANGE_MD_PUBLISHER_BRIDGE_H
#define EXCHANGE_MD_PUBLISHER_BRIDGE_H

#include "exchange/md/messages.h"
#include "exchange/md/publisher.h"
#include "exchange/order.h"
#include "exchange/trade.h"
#include "exchange/types.h"

namespace exchange::md {

// Translates MatchingEngine results into market data publications.
//
// Publication order mirrors the engine's behavior: trades first, then the
// resting remainder (OrderAdded) of a partially filled limit order. Feed
// handlers rely on this ordering to reconstruct books (see
// FeedHandler::apply).
class PublisherBridge {
public:
    explicit PublisherBridge(MarketDataPublisher& publisher)
        : publisher_(publisher) {}

    // Call after MatchingEngine::submit with the request and its result.
    void on_submit(SymbolIndex symbol, const OrderRequest& request,
                   const AddResult& result) {
        for (const exchange::Trade& trade : result.trades) {
            publisher_.publish_trade(
                Trade{trade.maker_id, trade.taker_id, symbol,
                      static_cast<std::uint8_t>(trade.taker_side),
                      trade.price, trade.qty});
        }
        if (result.remaining > 0) {
            publisher_.publish_order_added(
                OrderAdded{result.order_id, symbol,
                           static_cast<std::uint8_t>(request.side),
                           request.price, result.remaining});
        }
    }

    // Call after MatchingEngine::cancel.
    void on_cancel(SymbolIndex symbol, const CancelResult& result) {
        if (result.status == CancelStatus::Canceled) {
            publisher_.publish_order_canceled(
                OrderCanceled{result.order_id, symbol, result.removed_qty});
        }
    }

private:
    MarketDataPublisher& publisher_;
};

} // namespace exchange::md

#endif // EXCHANGE_MD_PUBLISHER_BRIDGE_H
