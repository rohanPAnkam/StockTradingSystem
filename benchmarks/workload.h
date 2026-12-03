#ifndef EXCHANGE_BENCH_WORKLOAD_H
#define EXCHANGE_BENCH_WORKLOAD_H

#include <cstdint>
#include <deque>
#include <random>
#include <string>

#include "exchange/engine.h"

namespace exchange::bench {

// A deterministic, steady-state operation driver for benchmarks.
//
// `build()` fills the book to its target depth; `step()` performs exactly
// one measured operation; `upkeep()` (called by the harness *outside* the
// timing region whenever `upkeep_due()` is true) restores the invariant
// state (refilling drained levels, trimming grown books, re-adding canceled
// orders). This keeps every measured op at constant work.
//
// Modes:
//  - AddCross:   resting asks with huge quantity; each step is a limit buy
//                that crosses exactly one level (book never drains).
//  - AddResting: adds resting orders on both sides; upkeep cancels the
//                oldest so the book oscillates around its target depth.
//  - MarketSweep: depth asks of qty 1; each step is a market buy that
//                consumes one level; upkeep refills.
//  - Cancel:     depth resting orders; each step cancels the oldest;
//                upkeep re-adds.
//  - Mixed:      ~10% market, ~20% cancel, ~70% limit adds, rebalanced
//                periodically — an approximation of a retail order flow.
// Workload mode. Defined outside the template so the same values are usable
// with any book type.
enum class WorkloadMode : std::uint8_t {
    AddResting,
    AddCross,
    MarketSweep,
    Cancel,
    Mixed,
};

template <typename Book>
class Workload {
public:
    using Mode = WorkloadMode;

    Workload(Mode mode, std::size_t depth, std::uint64_t seed)
        : mode_(mode), depth_(depth < 1 ? 1 : depth), rng_(seed) {}

    template <typename Engine>
    void build(Engine& engine, const std::string& symbol) {
        switch (mode_) {
            case Mode::AddCross:
                for (std::size_t i = 0; i < depth_; ++i) {
                    rest(engine, symbol, Side::Sell, kBase + tick(i),
                         kHugeQty);
                }
                break;
            case Mode::MarketSweep:
                for (std::size_t i = 0; i < depth_; ++i) {
                    rest(engine, symbol, Side::Sell, kBase + tick(i), 1);
                }
                ask_levels_ = depth_;
                break;
            case Mode::Cancel:
                for (std::size_t i = 0; i < depth_; ++i) {
                    ids_.push_back(
                        rest(engine, symbol, Side::Buy, kBase - tick(i), 1));
                }
                break;
            case Mode::AddResting:
                for (std::size_t i = 0; i < depth_; ++i) {
                    const Side side =
                        (i % 2 == 0) ? Side::Buy : Side::Sell;
                    const Price price =
                        side == Side::Buy ? kBase - tick(i / 2)
                                          : kBase + tick(i / 2);
                    ids_.push_back(rest(engine, symbol, side, price, 1));
                }
                break;
            case Mode::Mixed:
                for (std::size_t i = 0; i < depth_ / 2; ++i) {
                    ids_.push_back(
                        rest(engine, symbol, Side::Buy, kBase - tick(i), 1));
                    rest(engine, symbol, Side::Sell, kBase + tick(i), 1);
                }
                break;
        }
    }

    bool upkeep_due() const {
        switch (mode_) {
            case Mode::AddCross: return false;
            case Mode::MarketSweep: return ask_levels_ == 0;
            case Mode::Cancel: return ids_.empty();
            case Mode::AddResting: return ids_.size() > depth_ * 2;
            case Mode::Mixed: return step_count_ % kRebalanceEvery == 0 &&
                                     step_count_ > 0;
        }
        return false;
    }

    template <typename Engine>
    void upkeep(Engine& engine, const std::string& symbol) {
        switch (mode_) {
            case Mode::AddCross:
                break;
            case Mode::MarketSweep:
                for (std::size_t i = 0; i < depth_; ++i) {
                    rest(engine, symbol, Side::Sell, kBase + tick(i), 1);
                }
                ask_levels_ = depth_;
                break;
            case Mode::Cancel:
                for (std::size_t i = 0; i < depth_; ++i) {
                    ids_.push_back(
                        rest(engine, symbol, Side::Buy, kBase - tick(i), 1));
                }
                break;
            case Mode::AddResting:
                // Trim back to the target depth with hysteresis.
                while (ids_.size() > depth_) {
                    engine.cancel(ids_.front());
                    ids_.pop_front();
                }
                break;
            case Mode::Mixed:
                for (OrderId id : ids_) {
                    engine.cancel(id);
                }
                ids_.clear();
                for (std::size_t i = 0; i < depth_ / 2; ++i) {
                    ids_.push_back(
                        rest(engine, symbol, Side::Buy, kBase - tick(i), 1));
                    rest(engine, symbol, Side::Sell, kBase + tick(i), 1);
                }
                break;
        }
    }

    template <typename Engine>
    void step(Engine& engine, const std::string& symbol) {
        ++step_count_;
        switch (mode_) {
            case Mode::AddCross: {
                // Limit buy at the best ask price: crosses exactly one
                // level; the level's huge quantity means it never drains.
                engine.submit(limit(Side::Buy, symbol, kBase, 1));
                break;
            }
            case Mode::MarketSweep: {
                engine.submit(market(Side::Buy, symbol, 1));
                if (ask_levels_ > 0) {
                    --ask_levels_;
                }
                break;
            }
            case Mode::Cancel: {
                const OrderId id = ids_.front();
                ids_.pop_front();
                engine.cancel(id);
                break;
            }
            case Mode::AddResting: {
                const Side side =
                    (step_count_ % 2 == 0) ? Side::Buy : Side::Sell;
                // Prices stay inside the resting band: buys below the best
                // ask, sells above the best bid.
                const std::size_t band = depth_ > 1 ? depth_ - 1 : 1;
                const Price price =
                    side == Side::Buy
                        ? kBase - 1 -
                              tick(static_cast<std::size_t>(rng_() % band))
                        : kBase + 1 +
                              tick(static_cast<std::size_t>(rng_() % band));
                const AddResult result =
                    engine.submit(limit(side, symbol, price, 1));
                if (result.remaining > 0) {
                    ids_.push_back(result.order_id);
                }
                break;
            }
            case Mode::Mixed: {
                const std::uint64_t roll = rng_() % 10;
                if (roll == 0) {
                    engine.submit(market(Side::Buy, symbol, 5));
                } else if (roll <= 2 && !ids_.empty()) {
                    const OrderId id = ids_.front();
                    ids_.pop_front();
                    engine.cancel(id);
                } else {
                    const Side side =
                        (roll % 2 == 0) ? Side::Buy : Side::Sell;
                    const Price price =
                        side == Side::Buy ? kBase : kBase + 1;
                    const AddResult result =
                        engine.submit(limit(side, symbol, price, 1));
                    if (result.remaining > 0) {
                        ids_.push_back(result.order_id);
                    }
                }
                break;
            }
        }
    }

private:
    // 1000.0000 in fixed point. Not constexpr: Price4::from_double is not a
    // constant expression before C++23.
    static const Price kBase;
    static constexpr Quantity kHugeQty = 1'000'000'000;
    static constexpr std::uint64_t kRebalanceEvery = 500;

    static Price tick(std::size_t i) {
        return static_cast<Price>(i);
    }

    static OrderRequest limit(Side side, const std::string& symbol,
                              Price price, Quantity qty) {
        OrderRequest request;
        request.side = side;
        request.type = OrderType::Limit;
        request.tif = TimeInForce::GTC;
        request.symbol = symbol;
        request.price = price;
        request.qty = qty;
        return request;
    }

    static OrderRequest market(Side side, const std::string& symbol,
                               Quantity qty) {
        OrderRequest request;
        request.side = side;
        request.type = OrderType::Market;
        request.tif = TimeInForce::IOC;
        request.symbol = symbol;
        request.qty = qty;
        return request;
    }

    template <typename Engine>
    OrderId rest(Engine& engine, const std::string& symbol,
                 Side side, Price price, Quantity qty) {
        const AddResult result = engine.submit(limit(side, symbol, price, qty));
        return result.order_id;
    }

    Mode mode_;
    std::size_t depth_;
    std::mt19937_64 rng_;
    std::deque<OrderId> ids_;
    std::uint64_t step_count_{0};
    std::size_t ask_levels_{0};
};

template <typename Book>
const Price Workload<Book>::kBase = Price4::from_double(1000.0);

} // namespace exchange::bench

#endif // EXCHANGE_BENCH_WORKLOAD_H
