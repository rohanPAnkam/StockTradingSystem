#ifndef EXCHANGE_TRADE_H
#define EXCHANGE_TRADE_H

#include "exchange/small_vector.h"
#include "exchange/types.h"

namespace exchange {

// A single execution. The trade price is always the resting (maker) order's
// price; the incoming aggressive order is the taker.
struct Trade {
    OrderId maker_id{0};
    OrderId taker_id{0};
    Price price{0};
    Quantity qty{0};
    Side taker_side{Side::Buy};
};

// Callback invoked by MatchingEngine for every execution, in matching order.
// symbol_index identifies the book the trade occurred in.
//
// Contract (M4 in docs/audit-report.md): on_trade is invoked synchronously
// from MatchingEngine::submit while the engine lock is still held. This
// preserves the total execution-order guarantee across threads, but it
// means implementations must not block and must not call back into the
// engine (submit/cancel/ensure_symbol) — doing so self-deadlocks on the
// engine's non-recursive mutex.
class ITradeSink {
public:
    virtual ~ITradeSink() = default;
    virtual void on_trade(SymbolIndex symbol_index, const Trade& trade) = 0;
};

enum class RejectReason : std::uint8_t {
    None = 0,
    InvalidQuantity,      // qty == 0
    InvalidPrice,         // limit order with price <= 0
    InvalidTimeInForce,   // e.g. market order with GTC
    FokNotFillable,       // FOK order could not be fully filled
    SymbolLimitReached,   // sharded engine: fixed symbol capacity exceeded
};

// Result of submitting an order to a book.
struct AddResult {
    bool accepted{false};
    OrderId order_id{0};
    // The stream sequence this submission was stamped with, assigned by
    // the engine UNDER its lock BEFORE the book mutation. Market data
    // publication uses it so event ordering agrees with book mutation
    // ordering (snapshot consistency; see design-decisions.md D14).
    Sequence seq{0};
    Quantity filled{0};      // quantity executed immediately
    Quantity remaining{0};   // quantity resting (always 0 for market orders)
    Quantity canceled{0};    // quantity discarded without executing (IOC
                             // remainder, or the full qty of a rejected FOK)
    RejectReason reject_reason{RejectReason::None};
    // Maker orders whose entire resting quantity was consumed by this
    // order. MatchingEngine uses these to prune its order-id -> symbol
    // index exactly, so the index never holds stale entries.
    SmallVector<OrderId, 4> depleted_makers;
    // Inline capacity 4: most orders execute 0-2 trades, so the common path
    // allocates nothing (see docs/performance-analysis.md).
    SmallVector<Trade, 4> trades;

    // Invariant: filled + remaining + canceled == original qty (when the
    // order passed engine-level validation).
    Quantity total_qty() const { return filled + remaining + canceled; }
};

enum class CancelStatus : std::uint8_t {
    NotFound = 0,
    Canceled = 1,
};

// Result of a cancel request.
struct CancelResult {
    CancelStatus status{CancelStatus::NotFound};
    OrderId order_id{0};
    Quantity removed_qty{0};
    // Stream sequence stamped under the engine lock (see AddResult::seq).
    Sequence seq{0};
};

} // namespace exchange

#endif // EXCHANGE_TRADE_H
