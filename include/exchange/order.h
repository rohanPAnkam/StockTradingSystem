#ifndef EXCHANGE_ORDER_H
#define EXCHANGE_ORDER_H

#include <string>

#include "exchange/types.h"

namespace exchange {

// Client-facing order request. Validated and stamped with an id/sequence by
// MatchingEngine before it reaches a book.
struct OrderRequest {
    Side side{Side::Buy};
    OrderType type{OrderType::Limit};
    TimeInForce tif{TimeInForce::GTC};
    std::string symbol;
    Price price{0};    // required for limit orders; ignored for market orders
    Quantity qty{0};   // must be > 0
};

// An order resting inside a book's price level list.
struct OrderNode {
    OrderId id{0};
    Sequence seq{0};
    Price price{0};
    Quantity remaining{0};
};

} // namespace exchange

#endif // EXCHANGE_ORDER_H
