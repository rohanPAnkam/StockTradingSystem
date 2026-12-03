#ifndef EXCHANGE_TYPES_H
#define EXCHANGE_TYPES_H

#include <cstdint>
#include <cmath>
#include <limits>
#include <string_view>
#include <vector>

namespace exchange {

// Prices are fixed-point integers scaled by 10^4 (1 tick = 0.0001).
// This keeps matching arithmetic exact, branch-free and cache-friendly
// compared to floating point.
using Price = std::int64_t;

// Share counts. Orders with a quantity of zero are rejected.
using Quantity = std::uint64_t;

// Engine-assigned, monotonically increasing identifiers.
using OrderId = std::uint64_t;

// Arrival sequence assigned to every accepted submission. Resting orders at
// the same price level are matched in ascending sequence order (time
// priority).
using Sequence = std::uint64_t;

// Index of a symbol inside MatchingEngine; resolves to the symbol's book.
using SymbolIndex = std::uint32_t;

enum class Side : std::uint8_t { Buy = 0, Sell = 1 };

enum class OrderType : std::uint8_t { Limit = 0, Market = 1 };

enum class TimeInForce : std::uint8_t { GTC = 0, IOC = 1, FOK = 2 };

// One aggregated price level, as reported to market data snapshots.
struct LevelInfo {
    Price price{0};
    Quantity qty{0};
};

// One resting order as reported to market data snapshots.
struct OrderInfo {
    OrderId order_id{0};
    Side side{Side::Buy};
    Price price{0};
    Quantity remaining{0};
};

// A consistent view of one symbol's book (used by market data snapshots).
// Orders are listed individually so a feed handler can rebuild full
// order-level state; aggregation is derived client-side.
struct BookSnapshot {
    SymbolIndex symbol{0};
    std::size_t order_count{0};
    std::vector<OrderInfo> orders;
};

// A book snapshot plus the stream sequence it is consistent at: every
// event with seq <= capture.seq has its effect reflected in capture.book
// and no event with seq > capture.seq has. Both are read under the
// engine's (shard) lock, which is also where event sequences are
// assigned before mutation — the pairing is what makes recovery correct
// (see docs/design-decisions.md D14).
struct SnapshotCapture {
    BookSnapshot book;
    Sequence seq{0};
};

// Cap on orders per symbol in a market data snapshot (bounds the wire
// payload; documented in docs/known-limitations.md).
inline constexpr std::size_t kSnapshotMaxOrders = 2000;

inline constexpr Side opposite(Side side) {
    return side == Side::Buy ? Side::Sell : Side::Buy;
}

// Stable index of a Side for array lookups.
inline constexpr std::size_t side_index(Side side) {
    return static_cast<std::size_t>(side);
}

inline constexpr std::string_view to_string(Side side) {
    return side == Side::Buy ? "Buy" : "Sell";
}

inline constexpr std::string_view to_string(OrderType type) {
    return type == OrderType::Limit ? "Limit" : "Market";
}

inline constexpr std::string_view to_string(TimeInForce tif) {
    switch (tif) {
        case TimeInForce::GTC: return "GTC";
        case TimeInForce::IOC: return "IOC";
        case TimeInForce::FOK: return "FOK";
    }
    return "?";
}

// Conversions to/from the fixed-point price representation.
struct Price4 {
    static constexpr std::int64_t kScale = 10'000;

    // Returns 0 for non-finite or out-of-range inputs. 0 is not a valid
    // price (the engine rejects price <= 0), so invalid conversions are
    // rejected downstream instead of silently producing garbage (NaN
    // would otherwise bypass the engine's price <= 0 check — M6 in
    // docs/audit-report.md).
    static Price from_double(double value) {
        if (!std::isfinite(value)) return 0;
        const double scaled = value * static_cast<double>(kScale);
        constexpr double kMax =
            static_cast<double>(std::numeric_limits<Price>::max());
        constexpr double kMin =
            static_cast<double>(std::numeric_limits<Price>::min());
        if (scaled >= kMax || scaled <= kMin) return 0;
        return static_cast<Price>(std::llround(scaled));
    }

    static double to_double(Price price) {
        return static_cast<double>(price) / static_cast<double>(kScale);
    }

    static constexpr Price max() { return std::numeric_limits<Price>::max(); }
};

} // namespace exchange

#endif // EXCHANGE_TYPES_H
