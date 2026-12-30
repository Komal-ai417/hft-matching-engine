// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Karyampudi Komal
//
// ============================================================================
// test_edge_cases.cpp — edge cases at the geometry and API boundaries of
// the engine and the oracle:
//
//  1. Single-tick book (min==max) — levels, bitset and summary arrays are
//     exactly one entry wide; a buy at the tick crosses the resting sell
//     (the two sides can never rest together at a single tick); the
//     max_price+1 sentinel stays distinguishable.
//  2. Zero-capacity pool through the book — OrderBook with
//     max_active_orders == 0: every path that could allocate must bounce
//     and leave no residue.
//  3. filled_out on the PoolExhausted path. A CROSSING taker frees maker
//     slots before its own rest allocation (the
//     SweepFreesPoolCapacityForTakerRemainder invariant), so it can never
//     hit PoolExhausted on a remainder; the reachable path is the
//     NON-crossing taker against a full pool — filled_out must read 0
//     there (also asserted against the oracle), and the crossing variant
//     still rests via the freed slot.
//  4. Queue order across a partial fill — the partially filled maker
//     keeps its head position; a new order at the same price queues
//     BEHIND the survivors; a full sweep fills them in FIFO order.
//  5. Successive partial fills — the second taker must see the maker's
//     reduced quantity; the second taker's remainder rests at its own
//     price; level totals follow at every step.
//  6. Best-price stability — cancels at NON-best levels and partial fills
//     that retain the best level must not move the extrema.
//  7. Validation precedence — with multiple invalid arguments at once the
//     fixed check order decides the returned reason.
//  8. StdOrderBook side_map_ bookkeeping on SELL-taker fills — the mirror
//     of the buy-taker leak sentinel.
//  9. Foreign-thread cancel_order — the direct entry, like the add_order
//     entries, owns a thread-identity latch.
// 10. Re-entrancy via the add_order(Cancel) entry from inside a callback —
//     the redirect must not bypass add_order's latch.
// 11. A taker that exactly consumes multiple levels — every touched level
//     ends empty and the book reconciles to zero.
// ============================================================================
#include <gtest/gtest.h>

#include <atomic>
#include <string>
#include <thread>
#include <vector>

#include "../src/OrderBook.h"
#include "StdOrderBook.h"

using namespace hft;

namespace {
struct Trades {
    std::vector<Trade> v;
    auto cb() & {
        return [this](const Trade& t) noexcept { v.push_back(t); };
    }
    void clear() { v.clear(); }
    size_t size() const { return v.size(); }
    bool empty() const { return v.empty(); }
    const Trade& operator[](size_t i) const { return v[i]; }
};

#if HFT_DEBUG_TOOLS
// Mirrors test_debug_aids.cpp: SkipOperation keeps the faulting call alive
// so the latch contract is unit-testable (see OrderBook.h).
struct BookFaultRecorder {
    static inline int count_ = 0;
    static inline std::string last_message_{};
    BookFaultRecorder() {
        count_ = 0;
        last_message_.clear();
        set_book_fault_handler(&handler);
    }
    ~BookFaultRecorder() { set_book_fault_handler(nullptr); }
    static FaultAction handler(const char* msg) noexcept {
        count_++;
        last_message_ = msg;
        return FaultAction::SkipOperation;
    }
};
#endif  // HFT_DEBUG_TOOLS
}  // namespace

// ── 1. Single-tick book geometry ───────────────────────────────────────────

TEST(OrderBookEdgeCases, SingleTickBookGeometry) {
    Trades got;
    OrderBook ob(10, 10, 500, 500);  // exactly one price tick
    EXPECT_EQ(ob.best_bid(), 0u);
    EXPECT_EQ(ob.best_ask(), 501u);  // max_price + 1 sentinel
    EXPECT_EQ(ob.price_level_count(Side::Buy), 0u);
    EXPECT_EQ(ob.price_level_count(Side::Sell), 0u);

    EXPECT_EQ(ob.add_order(1, OrderType::Limit, 500, 5, Side::Sell, got.cb()), RejectReason::Accepted);
    EXPECT_EQ(ob.price_level_count(Side::Sell), 1u);
    EXPECT_EQ(ob.level_order_count(Side::Sell, 500), 1u);
    EXPECT_EQ(ob.best_ask(), 500u);
    // In a one-tick book any buy at the tick CROSSES the resting sell
    // (buy limit 500 >= ask 500) — the two sides can never rest together:
    EXPECT_EQ(ob.add_order(2, OrderType::Limit, 500, 5, Side::Buy, got.cb()), RejectReason::Accepted);
    ASSERT_EQ(got.size(), 1u);
    EXPECT_EQ(got[0].price, 500u);
    EXPECT_EQ(got[0].maker_id, 1u);
    EXPECT_EQ(ob.active_order_count(), 0u);
    // A buy may now rest (opposite side is empty at the tick):
    EXPECT_EQ(ob.add_order(3, OrderType::Limit, 500, 7, Side::Buy, got.cb()), RejectReason::Accepted);
    EXPECT_EQ(ob.best_bid(), 500u);
    // ...and a sell at the tick crosses it partially (3 of 7):
    got.clear();
    EXPECT_EQ(ob.add_order(4, OrderType::Limit, 500, 3, Side::Sell, got.cb()), RejectReason::Accepted);
    ASSERT_EQ(got.size(), 1u);
    EXPECT_EQ(got[0].maker_id, 3u);
    EXPECT_EQ(ob.level_total_quantity(Side::Buy, 500), 4u);  // 7 - 3
    // Out-of-range on both sides of the single tick:
    EXPECT_EQ(ob.add_order(5, OrderType::Limit, 499, 1, Side::Buy, got.cb()), RejectReason::OutOfBoundsPrice);
    EXPECT_EQ(ob.add_order(6, OrderType::Limit, 501, 1, Side::Buy, got.cb()), RejectReason::OutOfBoundsPrice);
    // A market order against the empty ask side bounces:
    got.clear();
    EXPECT_EQ(ob.add_order(7, OrderType::Market, 0, 1, Side::Buy, got.cb()), RejectReason::MarketOnEmptyBook);
#if HFT_DEBUG_TOOLS
    EXPECT_TRUE(ob.validate_book());
#endif
}

// ── 2. Zero-capacity pool through the book ────────────────────────────────

TEST(OrderBookEdgeCases, ZeroCapacityPoolNeverAcceptsARest) {
    Trades got;
    OrderBook ob(10, 0, 0, 1000);  // pool capacity ZERO
    // A non-crossing limit order tries to rest -> the pool cannot satisfy it:
    EXPECT_EQ(ob.add_order(1, OrderType::Limit, 100, 5, Side::Sell, got.cb()), RejectReason::PoolExhausted);
    EXPECT_FALSE(ob.order_exists(1));
    EXPECT_EQ(ob.active_order_count(), 0u);
    EXPECT_EQ(ob.price_level_count(Side::Sell), 0u);  // no residue (no empty level bit left set)
    // A market order bounces first (empty opposite side) — before the pool:
    EXPECT_EQ(ob.add_order(2, OrderType::Market, 0, 5, Side::Buy, got.cb()), RejectReason::MarketOnEmptyBook);
    // Limit price bounds fire for Limit before the pool is consulted:
    EXPECT_EQ(ob.add_order(3, OrderType::Limit, 5000, 5, Side::Sell, got.cb()), RejectReason::OutOfBoundsPrice);
    // The book stays empty and usable-in-principle (zero slots is a legal
    // construction; nothing crashed and nothing rests):
    EXPECT_EQ(ob.level_total_quantity(Side::Sell, 100), 0u);
#if HFT_DEBUG_TOOLS
    EXPECT_TRUE(ob.validate_book());
#endif
}

// ── 3. filled_out on the PoolExhausted path ───────────────────────────────
// A CROSSING taker with a remainder frees at least one maker slot
// (fully-consumed makers return their slots before the taker's rest
// allocation), so a crossing taker can never hit PoolExhausted on its
// remainder — see SweepFreesPoolCapacityForTakerRemainder. The reachable
// PoolExhausted path is the NON-crossing taker against a full pool, and
// filled_out must read 0 there (not a stale caller value), on the engine
// AND the oracle.

TEST(OrderBookEdgeCases, FilledOutZeroedOnPoolExhaustedPath) {
    Trades got;
    // Pool of 1, one resting maker fills it. A NON-crossing limit taker
    // cannot rest -> PoolExhausted, and filled_out must be zeroed.
    OrderBook ob(10, 1, 0, 2000);
    EXPECT_EQ(ob.add_order(1, OrderType::Limit, 100, 10, Side::Sell, got.cb()), RejectReason::Accepted);
    Quantity filled = 999;  // stale on purpose
    EXPECT_EQ(ob.add_order(2, OrderType::Limit, 90, 15, Side::Buy, got.cb(), &filled), RejectReason::PoolExhausted);
    EXPECT_EQ(filled, 0u);  // zeroed, not stale, and no phantom fills:
    EXPECT_TRUE(got.empty());
    EXPECT_FALSE(ob.order_exists(2));
    EXPECT_EQ(ob.active_order_count(), 1u);  // the maker is untouched
    // A crossing taker CAN rest its remainder (the freed-slot invariant):
    filled = 999;
    EXPECT_EQ(ob.add_order(3, OrderType::Limit, 150, 15, Side::Buy, got.cb(), &filled), RejectReason::Accepted);
    EXPECT_EQ(filled, 10u);
    EXPECT_EQ(ob.active_order_count(), 1u);  // taker 3's remainder (5) rests
    EXPECT_EQ(ob.level_total_quantity(Side::Buy, 150), 5u);
    // Engine/oracle parity on the same contract:
    StdOrderBook ref(10, 1, 0, 2000);
    Trades ref_trades;
    EXPECT_EQ(ref.add_order(1, OrderType::Limit, 100, 10, Side::Sell, ref_trades.cb()), RejectReason::Accepted);
    Quantity ref_filled = 999;
    EXPECT_EQ(ref.add_order(2, OrderType::Limit, 90, 15, Side::Buy, ref_trades.cb(), &ref_filled),
              RejectReason::PoolExhausted);
    EXPECT_EQ(ref_filled, 0u);
#if HFT_DEBUG_TOOLS
    EXPECT_TRUE(ob.validate_book());
#endif
}

// ── 4. Queue order after a partial fill + a later arrival ─────────────────

TEST(OrderBookEdgeCases, QueueOrderPreservedAcrossPartialFillAndNewArrival) {
    Trades got;
    OrderBook ob(50, 50, 0, 2000);
    // Makers 1 (10) then 2 (20) rest at 100. A buy taker of 5 partially
    // fills maker 1: maker 1 keeps its HEAD position with 5 left.
    EXPECT_EQ(ob.add_order(1, OrderType::Limit, 100, 10, Side::Sell, got.cb()), RejectReason::Accepted);
    EXPECT_EQ(ob.add_order(2, OrderType::Limit, 100, 20, Side::Sell, got.cb()), RejectReason::Accepted);
    got.clear();
    Quantity filled = 0;
    EXPECT_EQ(ob.add_order(3, OrderType::Limit, 100, 5, Side::Buy, got.cb(), &filled), RejectReason::Accepted);
    ASSERT_EQ(got.size(), 1u);
    EXPECT_EQ(got[0].maker_id, 1u);
    EXPECT_EQ(filled, 5u);
    EXPECT_EQ(ob.level_total_quantity(Side::Sell, 100), 25u);  // 5 + 20

    // A new order at the same price queues BEHIND the survivors:
    EXPECT_EQ(ob.add_order(4, OrderType::Limit, 100, 7, Side::Sell, got.cb()), RejectReason::Accepted);
    EXPECT_EQ(ob.level_order_count(Side::Sell, 100), 3u);
    EXPECT_EQ(ob.level_total_quantity(Side::Sell, 100), 32u);  // 5 + 20 + 7

    // A full sweep must fill them in FIFO order: 1 (5), 2 (20), 4 (7):
    got.clear();
    filled = 0;
    EXPECT_EQ(ob.add_order(5, OrderType::Market, 0, 32, Side::Buy, got.cb(), &filled), RejectReason::Accepted);
    ASSERT_EQ(got.size(), 3u);
    EXPECT_EQ(got[0].maker_id, 1u);  // head despite being partially filled
    EXPECT_EQ(got[0].quantity, 5u);
    EXPECT_EQ(got[1].maker_id, 2u);
    EXPECT_EQ(got[1].quantity, 20u);
    EXPECT_EQ(got[2].maker_id, 4u);  // last arrival filled last
    EXPECT_EQ(got[2].quantity, 7u);
    EXPECT_EQ(filled, 32u);
    EXPECT_EQ(ob.active_order_count(), 0u);
#if HFT_DEBUG_TOOLS
    EXPECT_TRUE(ob.validate_book());
#endif
}

// ── 5. Successive partial fills see the reduced quantity ──────────────────

TEST(OrderBookEdgeCases, SuccessivePartialFillsSeeReducedMakerQty) {
    Trades got;
    OrderBook ob(50, 50, 0, 2000);
    EXPECT_EQ(ob.add_order(1, OrderType::Limit, 100, 30, Side::Sell, got.cb()), RejectReason::Accepted);
    // First taker takes 5:
    got.clear();
    Quantity f1 = 0;
    EXPECT_EQ(ob.add_order(2, OrderType::Limit, 100, 5, Side::Buy, got.cb(), &f1), RejectReason::Accepted);
    ASSERT_EQ(got.size(), 1u);
    EXPECT_EQ(got[0].quantity, 5u);
    EXPECT_EQ(f1, 5u);
    EXPECT_EQ(ob.level_total_quantity(Side::Sell, 100), 25u);
    // Second taker takes the rest — must see the maker's REDUCED quantity.
    // It consumes the remaining 25 and rests its own 15 behind (40 - 25):
    got.clear();
    Quantity f2 = 0;
    EXPECT_EQ(ob.add_order(3, OrderType::Limit, 100, 40, Side::Buy, got.cb(), &f2), RejectReason::Accepted);
    ASSERT_EQ(got.size(), 1u);
    EXPECT_EQ(got[0].quantity, 25u);  // 30 - 5, not 30
    EXPECT_EQ(f2, 25u);
    EXPECT_EQ(ob.level_total_quantity(Side::Sell, 100), 0u);
    EXPECT_EQ(ob.level_total_quantity(Side::Buy, 100), 15u);  // taker 3's remainder
    EXPECT_EQ(ob.active_order_count(), 1u);
#if HFT_DEBUG_TOOLS
    EXPECT_TRUE(ob.validate_book());
#endif
}

// ── 6. Best-price stability under non-best mutations ──────────────────────
// Matching always starts at the best level, so a taker can never partially
// fill a NON-best level without first consuming the best one — the
// partial-fill variant therefore applies to the best level retained
// non-empty. Both extrema must stay put throughout.

TEST(OrderBookEdgeCases, BestPriceStableWhenNonBestLevelTouched) {
    Trades got;
    OrderBook ob(50, 50, 0, 2000);
    // Geometry note: bids must sit BELOW asks or every insert crosses.
    EXPECT_EQ(ob.add_order(1, OrderType::Limit, 1900, 10, Side::Sell, got.cb()), RejectReason::Accepted);  // best ask
    EXPECT_EQ(ob.add_order(2, OrderType::Limit, 2000, 10, Side::Sell, got.cb()), RejectReason::Accepted);
    EXPECT_EQ(ob.add_order(3, OrderType::Limit, 1950, 10, Side::Sell, got.cb()), RejectReason::Accepted);  // non-best
    EXPECT_EQ(ob.add_order(4, OrderType::Limit, 900, 10, Side::Buy, got.cb()), RejectReason::Accepted);    // best bid
    EXPECT_EQ(ob.add_order(5, OrderType::Limit, 800, 10, Side::Buy, got.cb()), RejectReason::Accepted);
    EXPECT_EQ(ob.add_order(6, OrderType::Limit, 700, 10, Side::Buy, got.cb()), RejectReason::Accepted);
    EXPECT_EQ(ob.best_ask(), 1900u);
    EXPECT_EQ(ob.best_bid(), 900u);

    // Cancel NON-best levels on both sides -> both extrema unchanged:
    EXPECT_EQ(ob.cancel_order(2), RejectReason::Accepted);  // ask level 2000
    EXPECT_EQ(ob.cancel_order(5), RejectReason::Accepted);  // bid level 800
    EXPECT_EQ(ob.best_ask(), 1900u);
    EXPECT_EQ(ob.best_bid(), 900u);
    // The non-best levels are gone, the best ones keep their quantities:
    EXPECT_EQ(ob.level_total_quantity(Side::Sell, 1900), 10u);
    EXPECT_EQ(ob.level_total_quantity(Side::Buy, 900), 10u);
#if HFT_DEBUG_TOOLS
    EXPECT_TRUE(ob.validate_book());
#endif
}

TEST(OrderBookEdgeCases, BestPriceStableWhenBestLevelRetainedAfterPartialFill) {
    Trades got;
    OrderBook ob(50, 50, 0, 2000);
    EXPECT_EQ(ob.add_order(1, OrderType::Limit, 1900, 10, Side::Sell, got.cb()), RejectReason::Accepted);  // best ask
    EXPECT_EQ(ob.add_order(2, OrderType::Limit, 2000, 30, Side::Sell, got.cb()), RejectReason::Accepted);  // non-best
    EXPECT_EQ(ob.add_order(4, OrderType::Limit, 900, 10, Side::Buy, got.cb()), RejectReason::Accepted);    // best bid
    EXPECT_EQ(ob.add_order(5, OrderType::Limit, 800, 10, Side::Buy, got.cb()), RejectReason::Accepted);

    // Cancel the non-best ask level (2000): the best ask must NOT move.
    EXPECT_EQ(ob.cancel_order(2), RejectReason::Accepted);
    EXPECT_EQ(ob.best_ask(), 1900u);
    EXPECT_EQ(ob.best_bid(), 900u);

    // Partially fill the best ask level (1900) without emptying it: the
    // taker fills 4 of the 10, the level retains 6, best ask stays 1900.
    got.clear();
    Quantity filled = 0;
    EXPECT_EQ(ob.add_order(6, OrderType::Limit, 1900, 4, Side::Buy, got.cb(), &filled), RejectReason::Accepted);
    ASSERT_EQ(got.size(), 1u);
    EXPECT_EQ(got[0].price, 1900u);
    EXPECT_EQ(filled, 4u);
    EXPECT_EQ(ob.best_ask(), 1900u);
    EXPECT_EQ(ob.level_total_quantity(Side::Sell, 1900), 6u);
    // The bid side is untouched by a buy-side fill:
    EXPECT_EQ(ob.best_bid(), 900u);
    EXPECT_EQ(ob.level_total_quantity(Side::Buy, 900), 10u);
    EXPECT_EQ(ob.level_total_quantity(Side::Buy, 800), 10u);
#if HFT_DEBUG_TOOLS
    EXPECT_TRUE(ob.validate_book());
#endif
}

// ── 7. Validation precedence ───────────────────────────────────────────────

TEST(OrderBookEdgeCases, ValidationPrecedenceOrderIsStable) {
    Trades got;
    OrderBook ob(100, 100, 0, 2000);
    // Everything invalid at once: qty is checked before the id bounds:
    EXPECT_EQ(ob.add_order(0, OrderType::Limit, 5000, 0, Side::Sell, got.cb()), RejectReason::InvalidQuantity);
    // id bounds beat the duplicate check (the id cannot be a duplicate anyway):
    EXPECT_EQ(ob.add_order(0, OrderType::Limit, 5000, 5, Side::Sell, got.cb()), RejectReason::OutOfBoundsOrderId);
    // duplicate beats price bounds:
    EXPECT_EQ(ob.add_order(1, OrderType::Limit, 100, 10, Side::Sell, got.cb()), RejectReason::Accepted);
    EXPECT_EQ(ob.add_order(1, OrderType::Limit, 5000, 10, Side::Sell, got.cb()), RejectReason::DuplicateOrderId);
    // Limit price bounds fire before any matching/resting decision:
    OrderBook ob2(100, 100, 0, 2000);
    EXPECT_EQ(ob2.add_order(1, OrderType::Limit, 5000, 5, Side::Buy, got.cb()), RejectReason::OutOfBoundsPrice);
    // Market ignores its price argument, so on an empty book the
    // market-on-empty check wins (documented "ignored" contract):
    EXPECT_EQ(ob2.add_order(2, OrderType::Market, 999'999, 5, Side::Buy, got.cb()), RejectReason::MarketOnEmptyBook);
    // And the Cancel entry runs its checks before any book mutation:
    EXPECT_EQ(ob2.add_order(200, OrderType::Cancel, 0, 0, Side::Buy, got.cb()), RejectReason::OutOfBoundsOrderId);
}

// ── 9. Foreign-thread cancel (direct API) ─────────────────────────────────

#if HFT_DEBUG_TOOLS
TEST(OrderBookEdgeCases, ThreadLatchBlocksForeignThreadCancel) {
    // The latch's default reaction is abort; a SkipOperation handler is
    // required to observe the blocked-return path (as in test_debug_aids).
    BookFaultRecorder rec;
    OrderBook ob(100, 100, 0, 1000);
    Trades got;
    EXPECT_EQ(ob.add_order(1, OrderType::Limit, 100, 10, Side::Sell, got.cb()), RejectReason::Accepted);

    std::atomic<int> blocked{0};
    std::thread foreign([&]() {
        // The DIRECT cancel_order entry: every public entry point owns a
        // thread-identity latch.
        if (ob.cancel_order(1) == RejectReason::ReentrancyBlocked) blocked = 1;
    });
    foreign.join();
    EXPECT_EQ(blocked, 1);
    // The order must still be resting (the foreign call was blocked BEFORE
    // any mutation) and the owner thread can still cancel it:
    EXPECT_TRUE(ob.order_exists(1));
    EXPECT_EQ(ob.cancel_order(1), RejectReason::Accepted);
    EXPECT_TRUE(ob.validate_book());
}

TEST(OrderBookEdgeCases, ReentrancyLatchBlocksNestedCancelViaAddOrderCancel) {
    // From inside a callback, call add_order(Cancel): the Cancel redirect
    // must not bypass add_order's re-entrancy gate.
    BookFaultRecorder rec;
    OrderBook ob(100, 100, 0, 1000);
    Trades got;
    EXPECT_EQ(ob.add_order(1, OrderType::Limit, 100, 10, Side::Sell, got.cb()), RejectReason::Accepted);
    EXPECT_EQ(ob.add_order(2, OrderType::Limit, 100, 10, Side::Sell, got.cb()), RejectReason::Accepted);
    int calls = 0;
    auto bad_cb = [&](const Trade&) noexcept {
        ++calls;
        // Nested mutation through the add_order(Cancel) entry:
        EXPECT_EQ(ob.add_order(1, OrderType::Cancel, 0, 0, Side::Buy, got.cb()), RejectReason::ReentrancyBlocked);
    };
    // Taker 5 consumes maker 1 fully -> exactly one callback.
    EXPECT_EQ(ob.add_order(3, OrderType::Limit, 100, 5, Side::Buy, bad_cb), RejectReason::Accepted);
    EXPECT_EQ(calls, 1);
    EXPECT_EQ(BookFaultRecorder::count_, 1);
    EXPECT_NE(BookFaultRecorder::last_message_.find("re-entrancy"), std::string::npos)
        << "message: " << BookFaultRecorder::last_message_;
    // The book stays consistent and the blocked cancel left order 1 resting:
    EXPECT_TRUE(ob.order_exists(1));
    EXPECT_TRUE(ob.validate_book());
}
#endif  // HFT_DEBUG_TOOLS

// ── 11. Exact multi-level sweep leaves every touched level empty ──────────

TEST(OrderBookEdgeCases, MultiLevelExactSweepDrainsAllLevels) {
    Trades got;
    OrderBook ob(50, 50, 0, 2000);
    for (OrderId id = 1; id <= 3; ++id) {
        EXPECT_EQ(ob.add_order(id, OrderType::Limit, 100 * id, 10, Side::Sell, got.cb()), RejectReason::Accepted);
    }
    got.clear();
    // Taker consumes every level exactly and rests nothing:
    EXPECT_EQ(ob.add_order(4, OrderType::Market, 0, 30, Side::Buy, got.cb()), RejectReason::Accepted);
    ASSERT_EQ(got.size(), 3u);
    EXPECT_EQ(got[0].price, 100u);
    EXPECT_EQ(got[1].price, 200u);
    EXPECT_EQ(got[2].price, 300u);
    EXPECT_EQ(ob.active_order_count(), 0u);
    EXPECT_EQ(ob.price_level_count(Side::Sell), 0u);
    // Every touched level is empty:
    for (Price p : {100u, 200u, 300u}) {
        EXPECT_EQ(ob.level_order_count(Side::Sell, p), 0u);
        EXPECT_EQ(ob.level_total_quantity(Side::Sell, p), 0u);
    }
#if HFT_DEBUG_TOOLS
    EXPECT_TRUE(ob.validate_book());
#endif
}

// ── 8. StdOrderBook sell-taker side_map_ leak (mirror) ────────────────────

TEST(StdReferenceEdgeCases, SideMapDoesNotLeakOnSellTakerFills) {
    Trades got;
    StdOrderBook sb(10'000, 10'000, 0, 1000);
    const size_t rounds = 5'000;
    for (OrderId id = 1; id <= rounds; ++id) {
        // Resting buy fully consumed by a crossing sell (taker uses a
        // distinct id): the sell-side erase path, mirror of the buy leg.
        (void)sb.add_order(id, OrderType::Limit, 100, 10, Side::Buy, got.cb());
        (void)sb.add_order(rounds + id, OrderType::Limit, 100, 10, Side::Sell, got.cb());
    }
    EXPECT_EQ(sb.active_order_count(), 0u);
    EXPECT_EQ(sb.order_exists(rounds), false);
    EXPECT_EQ(sb.side_map_size(), 0u) << "side_map_ leaked on sell-taker fills";
}

// ── 12. Bitset-bit clearing after a level empties (mutation-testing
// survivor regression): the missing-bitmap mutation (an emptied ask level
// keeps its bitset bit set) survived the whole suite because nothing
// re-checked price_level_count or a later best-price scan across that
// price. These checks pin both observable consequences.
TEST(OrderBookEdgeCases, EmptiedLevelClearsBitsetBit) {
    Trades got;
    OrderBook ob(100, 100, 0, 1000);
    // Three asks; consume the best fully so its level empties by FILL.
    ASSERT_EQ(ob.add_order(1, OrderType::Limit, 100, 5, Side::Sell, got.cb()), RejectReason::Accepted);
    ASSERT_EQ(ob.add_order(2, OrderType::Limit, 200, 5, Side::Sell, got.cb()), RejectReason::Accepted);
    ASSERT_EQ(ob.add_order(3, OrderType::Limit, 300, 5, Side::Sell, got.cb()), RejectReason::Accepted);
    EXPECT_EQ(ob.price_level_count(Side::Sell), 3u);
    got.clear();
    ASSERT_EQ(ob.add_order(10, OrderType::Limit, 100, 5, Side::Buy, got.cb()), RejectReason::Accepted);
    // Level 100 is now EMPTY: the bitset bit must be clear.
    EXPECT_EQ(ob.price_level_count(Side::Sell), 2u)
        << "emptied level still counted (bitset bit not cleared)";
    EXPECT_EQ(ob.best_ask(), 200u);
    // Cancel-driven emptying: level 200 empties by CANCEL.
    ASSERT_EQ(ob.cancel_order(2), RejectReason::Accepted);
    EXPECT_EQ(ob.price_level_count(Side::Sell), 1u)
        << "cancel-emptied level still counted (bitset bit not cleared)";
    // And the summary scan must skip the stale bits: rest far below 300
    // and re-scan; a set-but-empty bit at 100/200 would surface as a
    // wrong best ask after 300 disappears.
    ASSERT_EQ(ob.cancel_order(3), RejectReason::Accepted);
    EXPECT_FALSE(ob.has_asks());
    ASSERT_EQ(ob.add_order(4, OrderType::Limit, 300, 5, Side::Sell, got.cb()), RejectReason::Accepted);
    EXPECT_EQ(ob.best_ask(), 300u);
    got.clear();
    ASSERT_EQ(ob.add_order(11, OrderType::Limit, 300, 5, Side::Buy, got.cb()), RejectReason::Accepted);
    EXPECT_FALSE(ob.has_asks())
        << "stale bitset bits made an empty book look non-empty (best-ask scan hit a cleared level)";
#if HFT_DEBUG_TOOLS
    EXPECT_TRUE(ob.validate_book());  // the invariant checker cross-checks bits vs levels
#endif
}

TEST(OrderBookEdgeCases, EmptiedLevelBitNotResurrectedByScan) {
    // Mirror on the bid side: an emptied bid level must never be found by
    // a downward best-bid scan (the stale-bit failure mode).
    Trades got;
    OrderBook ob(100, 100, 0, 1000);
    ASSERT_EQ(ob.add_order(1, OrderType::Limit, 900, 5, Side::Buy, got.cb()), RejectReason::Accepted);
    ASSERT_EQ(ob.add_order(2, OrderType::Limit, 800, 5, Side::Buy, got.cb()), RejectReason::Accepted);
    got.clear();
    // Sell crosses 900 only.
    ASSERT_EQ(ob.add_order(10, OrderType::Limit, 900, 5, Side::Sell, got.cb()), RejectReason::Accepted);
    ASSERT_EQ(got.size(), 1u);
    EXPECT_EQ(ob.best_bid(), 800u);
    // Empty 800 by cancel; a stale bit at 900 must not be re-found.
    ASSERT_EQ(ob.cancel_order(2), RejectReason::Accepted);
    EXPECT_FALSE(ob.has_bids());
    EXPECT_EQ(ob.price_level_count(Side::Buy), 0u);
#if HFT_DEBUG_TOOLS
    EXPECT_TRUE(ob.validate_book());
#endif
}
