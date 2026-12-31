// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Karyampudi Komal
//
// ============================================================================
// StdOrderBook.h — a deliberately standard-library-based order book used
// both as the benchmark baseline and as the differential-testing oracle.
// ============================================================================
#pragma once

#include <algorithm>
#include <cstdint>
#include <list>
#include <map>
#include <unordered_map>

#include "../src/Order.h"
#include "../src/OrderBook.h"  // For Trade, RejectReason, etc.

namespace hft {

/// A deliberately standard-library-based order book for benchmarking AND as
/// the differential-testing oracle.
///
/// It mirrors the engine's contract exactly, so the differential fuzzer can
/// feed it arbitrary operation streams:
///  * the same input validation as the engine (zero qty, id bounds, duplicate
///    id, price bounds, market-on-empty-book, filled-quantity out-param);
///  * the same noexcept static_assert on the trade callback;
///  * the same side-map bookkeeping — a fully-filled maker is erased from
///    BOTH order_map_ and side_map_, so the reference's memory footprint
///    does not drift from the engine's.
struct StdOrder {
    OrderId id;
    Price price;
    Quantity quantity;
    Side side;
    OrderType type;
    uint64_t timestamp;  // Realistic field — real books need timestamps
};

class StdOrderBook {
   public:
    explicit StdOrderBook(size_t max_order_id, size_t max_active_orders, Price min_price, Price max_price)
        : min_price_(min_price),
          max_price_(max_price),
          max_order_id_(max_order_id),
          max_active_orders_(max_active_orders),
          next_timestamp_(0) {}

    explicit StdOrderBook(size_t max_orders, Price min_price, Price max_price)
        : StdOrderBook(max_orders, max_orders, min_price, max_price) {}

    template<typename TradeCallback>
    [[nodiscard]] RejectReason add_order(OrderId id, OrderType type, Price price, Quantity quantity, Side side,
                                         TradeCallback&& on_trade, Quantity* filled_out = nullptr) {
        static_assert(noexcept(std::declval<TradeCallback>()(std::declval<const Trade&>())),
                      "Trade callback must be noexcept — mirrors the engine's contract");

        if (filled_out) *filled_out = 0;

        if (type == OrderType::Cancel) {
            return cancel_order(id);
        }

        if (quantity == 0) return RejectReason::InvalidQuantity;

        // Engine-parity validation.
        if (id == 0 || id > max_order_id_) return RejectReason::OutOfBoundsOrderId;
        if (order_map_.find(id) != order_map_.end()) return RejectReason::DuplicateOrderId;
        if (type == OrderType::Limit && (price < min_price_ || price > max_price_)) {
            return RejectReason::OutOfBoundsPrice;
        }
        if (type == OrderType::Market) {
            // Opposite side of a BUY is the ASKS (you buy against offers);
            // the opposite of a SELL is the BIDS. The StdReference parity
            // tests pin this mapping.
            const bool opposite_empty = (side == Side::Buy) ? asks_.empty() : bids_.empty();
            if (opposite_empty) return RejectReason::MarketOnEmptyBook;
        }

        StdOrder order{
            id,       type == OrderType::Market ? (side == Side::Buy ? MARKET_BUY_PRICE : MARKET_SELL_PRICE) : price,
            quantity, side,
            type,     next_timestamp_++};

        if (side == Side::Buy) {
            // Walk the asks tree from lowest to highest (std::map iterator = tree walk)
            while (order.quantity > 0 && !asks_.empty()) {
                auto best_ask_it = asks_.begin();
                if (best_ask_it->first > order.price) break;

                auto& level = best_ask_it->second;
                auto it = level.begin();
                while (it != level.end() && order.quantity > 0) {
                    Quantity trade_qty = std::min(order.quantity, it->quantity);

                    // Construct trade on stack and invoke callback
                    Trade t{it->id, id, it->price, trade_qty};
                    on_trade(t);

                    order.quantity -= trade_qty;
                    it->quantity -= trade_qty;

                    if (it->quantity == 0) {
                        // Hash table erase (triggers rehash/rebalance).
                        // Erase side_map_ too — a missing erase here leaks one
                        // entry per fully-filled ask.
                        order_map_.erase(it->id);
                        side_map_.erase(it->id);
                        it = level.erase(it);  // Heap deallocation of list node
                        --live_count_;         // maker left the book (parity with sell side)
                    } else {
                        ++it;
                    }
                }
                if (level.empty()) {
                    asks_.erase(best_ask_it);  // Tree rebalancing (Red-Black rotation)
                }
            }
            if (order.quantity > 0 && type == OrderType::Limit) {
                if (live_count_ + 1 > max_active_orders_) {
                    // Engine parity: the engine surfaces *filled_out BEFORE
                    // the PoolExhausted return, so a taker that matched
                    // before the pool filled still reports its partial fill.
                    if (filled_out) *filled_out = quantity - order.quantity;
                    return RejectReason::PoolExhausted;
                }
                // Heap allocation: std::list node + tree node insertion
                bids_[order.price].push_back(order);
                order_map_[id] = std::prev(bids_[order.price].end());
                side_map_[id] = Side::Buy;
                ++live_count_;
            }
        } else {
            // Walk the bids tree from highest to lowest
            while (order.quantity > 0 && !bids_.empty()) {
                auto best_bid_it = bids_.begin();  // std::greater => highest first
                if (best_bid_it->first < order.price) break;

                auto& level = best_bid_it->second;
                auto it = level.begin();
                while (it != level.end() && order.quantity > 0) {
                    Quantity trade_qty = std::min(order.quantity, it->quantity);

                    Trade t{it->id, id, it->price, trade_qty};
                    on_trade(t);

                    order.quantity -= trade_qty;
                    it->quantity -= trade_qty;

                    if (it->quantity == 0) {
                        order_map_.erase(it->id);
                        side_map_.erase(it->id);
                        it = level.erase(it);
                        --live_count_;
                    } else {
                        ++it;
                    }
                }
                if (level.empty()) {
                    bids_.erase(best_bid_it);
                }
            }
            if (order.quantity > 0 && type == OrderType::Limit) {
                if (live_count_ + 1 > max_active_orders_) {
                    // Engine parity: surface the partial fill before the
                    // PoolExhausted return (see the buy leg above).
                    if (filled_out) *filled_out = quantity - order.quantity;
                    return RejectReason::PoolExhausted;
                }
                asks_[order.price].push_back(order);
                order_map_[id] = std::prev(asks_[order.price].end());
                side_map_[id] = Side::Sell;
                ++live_count_;
            }
        }

        if (filled_out) *filled_out = quantity - order.quantity;
        return RejectReason::Accepted;
    }

    [[nodiscard]] RejectReason cancel_order(OrderId id) {
        // Engine parity: the id bounds check fires FIRST (before any map
        // lookup), so id 0 / id > max_order_id bounces as
        // OutOfBoundsOrderId — exactly like OrderBook::cancel_order_impl.
        // (The differential fuzzer now feeds out-of-range cancel ids, so this
        // mirror must hold or parity breaks.)
        if (id == 0 || id > max_order_id_) return RejectReason::OutOfBoundsOrderId;

        auto it = order_map_.find(id);  // Hash lookup
        if (it == order_map_.end()) return RejectReason::CancelFailed;

        auto list_it = it->second;
        Price price = list_it->price;

        // Need to look up side from separate map (realistic cost)
        auto side_it = side_map_.find(id);
        if (side_it == side_map_.end()) return RejectReason::CancelFailed;
        Side side = side_it->second;

        if (side == Side::Buy) {
            auto level_it = bids_.find(price);  // Tree lookup O(log N)
            if (level_it != bids_.end()) {
                level_it->second.erase(list_it);                      // Heap deallocation
                if (level_it->second.empty()) bids_.erase(level_it);  // Tree rebalance
            }
        } else {
            auto level_it = asks_.find(price);
            if (level_it != asks_.end()) {
                level_it->second.erase(list_it);
                if (level_it->second.empty()) asks_.erase(level_it);
            }
        }
        order_map_.erase(it);  // Hash erase
        side_map_.erase(id);   // Hash erase
        --live_count_;
        return RejectReason::Accepted;
    }

    // Test drivers construct both books with these same bounds.
    [[nodiscard]] size_t max_order_id() const noexcept { return max_order_id_; }
    [[nodiscard]] Price min_price() const noexcept { return min_price_; }
    [[nodiscard]] Price max_price() const noexcept { return max_price_; }

    // ── Introspection parity with the engine ──
    [[nodiscard]] size_t active_order_count() const noexcept { return live_count_; }
    [[nodiscard]] bool order_exists(OrderId id) const { return order_map_.find(id) != order_map_.end(); }
    [[nodiscard]] size_t side_map_size() const noexcept { return side_map_.size(); }  // leak sentinel
    [[nodiscard]] size_t price_level_count(Side side) const { return side == Side::Buy ? bids_.size() : asks_.size(); }

    /// Resting total quantity at one price level (0 when empty/unknown) —
    /// introspection parity with the engine's level_total_quantity, used
    /// by the per-price differential comparisons.
    [[nodiscard]] uint64_t level_total_quantity(Side side, Price price) const {
        uint64_t total = 0;
        if (side == Side::Buy) {
            const auto it = bids_.find(price);
            if (it != bids_.end())
                for (const StdOrder& o : it->second) total += o.quantity;
        } else {
            const auto it = asks_.find(price);
            if (it != asks_.end())
                for (const StdOrder& o : it->second) total += o.quantity;
        }
        return total;
    }

    /// Resting order count at one price level (0 when empty/unknown) —
    /// introspection parity with the engine's level_order_count.
    [[nodiscard]] uint32_t level_order_count(Side side, Price price) const {
        if (side == Side::Buy) {
            const auto it = bids_.find(price);
            return it != bids_.end() ? static_cast<uint32_t>(it->second.size()) : 0;
        }
        const auto it = asks_.find(price);
        return it != asks_.end() ? static_cast<uint32_t>(it->second.size()) : 0;
    }

    // Best-price parity with the engine: the same sentinel conventions
    // (best_bid 0 when the bid side is empty, best_ask max_price+1 when the
    // ask side is empty) so parity checks and the simulation's verification
    // mode can compare them directly. bids_ is a greater-order map (begin()
    // = highest bid), asks_ ascending (begin() = lowest ask).
    [[nodiscard]] bool has_bids() const noexcept { return !bids_.empty(); }
    [[nodiscard]] bool has_asks() const noexcept { return !asks_.empty(); }
    [[nodiscard]] Price best_bid() const noexcept { return bids_.empty() ? Price{0} : bids_.begin()->first; }
    [[nodiscard]] Price best_ask() const noexcept {
        return asks_.empty() ? Price{max_price_ + 1} : asks_.begin()->first;
    }

   private:
    // Red-Black Tree: O(log N) lookup, insert, delete with pointer chasing
    std::map<Price, std::list<StdOrder>, std::greater<Price>> bids_;
    std::map<Price, std::list<StdOrder>> asks_;

    // Hash table with chaining: O(1) amortized but heap-allocated buckets
    std::unordered_map<OrderId, std::list<StdOrder>::iterator> order_map_;
    std::unordered_map<OrderId, Side> side_map_;  // Realistic: need side tracking

    Price min_price_;
    Price max_price_;
    size_t max_order_id_;
    size_t max_active_orders_;
    size_t live_count_ = 0;
    uint64_t next_timestamp_;
};

}  // namespace hft
