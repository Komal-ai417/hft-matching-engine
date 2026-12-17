// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Karyampudi Komal
//
// ============================================================================
// test_api_edges.cpp — API-edge contracts that the original suite missed:
//   * empty-book sentinel values (best_bid 0 / best_ask max+1) and getter
//     behavior for out-of-range prices / ids
//   * filled_out zeroed on EVERY rejection path (and on the Cancel entry)
//   * documented "ignored" arguments: Market ignores price, Cancel ignores
//     price/quantity/side
//   * level totals above the uint32 taker space (the documented slow-path
//     invariant: the uint64 accumulator exceeds what any single taker can
//     consume, so the fast path can never fire)
//   * sell-side taker remainder resting at its OWN price (mirror of the
//     existing buy-side test)
//   * move-assignment transfers live state
//   * the four construction-time fatal validations (death tests; identical
//     abort behavior in every build flavor)
//   * the Order record's initialization contract
// ============================================================================

#include <gtest/gtest.h>

#include <type_traits>
#include <vector>

#include "../src/OrderBook.h"

using namespace hft;

namespace {
struct Trades {
    std::vector<Trade> v;
    auto cb() & {
        return [this](const Trade& t) noexcept { v.push_back(t); };
    }
    size_t size() const { return v.size(); }
    const Trade& operator[](size_t i) const { return v[i]; }
};
}  // namespace

// ── Empty-book sentinels ───────────────────────────────────────────────

TEST(OrderBookApiEdges, EmptyBookSentinelsAndCounts) {
    OrderBook ob(100, 100, 500, 1500);
    EXPECT_FALSE(ob.has_bids());
    EXPECT_FALSE(ob.has_asks());
    // Documented sentinels: best_bid 0 when empty, best_ask max_price+1.
    EXPECT_EQ(ob.best_bid(), 0u);
    EXPECT_EQ(ob.best_ask(), 1501u);
    EXPECT_EQ(ob.active_order_count(), 0u);
    EXPECT_EQ(ob.price_level_count(Side::Buy), 0u);
    EXPECT_EQ(ob.price_level_count(Side::Sell), 0u);
#if HFT_DEBUG_TOOLS
    EXPECT_TRUE(ob.validate_book());
#endif
}

TEST(OrderBookApiEdges, OrderExistsBoundsShortCircuits) {
    OrderBook ob(100, 100, 0, 1000);
    Trades got;
    (void)ob.add_order(1, OrderType::Limit, 100, 10, Side::Sell, got.cb());
    EXPECT_FALSE(ob.order_exists(0));     // zero is never a valid id
    EXPECT_FALSE(ob.order_exists(101));  // max_order_id + 1
    EXPECT_TRUE(ob.order_exists(1));
    (void)ob.add_order(1, OrderType::Cancel, 0, 0, Side::Buy, got.cb());
    EXPECT_FALSE(ob.order_exists(1));
}

TEST(OrderBookApiEdges, LevelGettersOutOfRangePricesReturnZero) {
    OrderBook ob(100, 100, 500, 1500);
    Trades got;
    (void)ob.add_order(1, OrderType::Limit, 600, 10, Side::Sell, got.cb());
    EXPECT_EQ(ob.level_order_count(Side::Sell, 499), 0u);   // min - 1
    EXPECT_EQ(ob.level_order_count(Side::Sell, 1501), 0u);  // max + 1
    EXPECT_EQ(ob.level_total_quantity(Side::Buy, 499), 0u);
    EXPECT_EQ(ob.level_total_quantity(Side::Buy, 99999), 0u);
    // In-range values still work:
    EXPECT_EQ(ob.level_order_count(Side::Sell, 600), 1u);
    EXPECT_EQ(ob.level_total_quantity(Side::Sell, 600), 10u);
}

// ── filled_out must be zeroed on every rejection path ─────────────────

TEST(OrderBookApiEdges, FilledOutZeroedOnEveryRejectionPath) {
    OrderBook ob(100, 100, 0, 1000);
    Trades got;
    (void)ob.add_order(1, OrderType::Limit, 100, 10, Side::Sell, got.cb());  // resting maker

    Quantity filled = 999;
    EXPECT_EQ(ob.add_order(2, OrderType::Limit, 100, 0, Side::Sell, got.cb(), &filled),
              RejectReason::InvalidQuantity);
    EXPECT_EQ(filled, 0u);

    filled = 999;
    EXPECT_EQ(ob.add_order(0, OrderType::Limit, 100, 5, Side::Sell, got.cb(), &filled),
              RejectReason::OutOfBoundsOrderId);
    EXPECT_EQ(filled, 0u);

    filled = 999;
    EXPECT_EQ(ob.add_order(101, OrderType::Market, 0, 5, Side::Buy, got.cb(), &filled),
              RejectReason::OutOfBoundsOrderId);
    EXPECT_EQ(filled, 0u);

    filled = 999;
    EXPECT_EQ(ob.add_order(1, OrderType::Limit, 200, 5, Side::Sell, got.cb(), &filled),
              RejectReason::DuplicateOrderId);
    EXPECT_EQ(filled, 0u);

    filled = 999;
    EXPECT_EQ(ob.add_order(2, OrderType::Limit, 2000, 5, Side::Sell, got.cb(), &filled),
              RejectReason::OutOfBoundsPrice);
    EXPECT_EQ(filled, 0u);

    filled = 999;
    // Market SELL: the opposite (bid) side is empty -> MarketOnEmptyBook.
    EXPECT_EQ(ob.add_order(2, OrderType::Market, 0, 5, Side::Sell, got.cb(), &filled),
              RejectReason::MarketOnEmptyBook);
    EXPECT_EQ(filled, 0u);
}

TEST(OrderBookApiEdges, FilledOutZeroOnCancelEntryAndOnRest) {
    OrderBook ob(100, 100, 0, 2000);
    Trades got;
    (void)ob.add_order(1, OrderType::Limit, 100, 10, Side::Sell, got.cb());

    // The Cancel entry path always reports zero filled.
    Quantity filled = 999;
    EXPECT_EQ(ob.add_order(1, OrderType::Cancel, 0, 0, Side::Buy, got.cb(), &filled),
              RejectReason::Accepted);
    EXPECT_EQ(filled, 0u);
    EXPECT_FALSE(ob.order_exists(1));

    // A resting (non-crossing) limit order also reports zero filled.
    filled = 999;
    EXPECT_EQ(ob.add_order(2, OrderType::Limit, 1500, 5, Side::Buy, got.cb(), &filled),
              RejectReason::Accepted);
    EXPECT_EQ(filled, 0u);
    EXPECT_TRUE(ob.order_exists(2));
}

// ── Documented "ignored" arguments ────────────────────────────────────

TEST(OrderBookApiEdges, MarketOrderIgnoresPriceArgument) {
    OrderBook ob(100, 100, 0, 1000);
    Trades got;
    (void)ob.add_order(1, OrderType::Limit, 100, 10, Side::Sell, got.cb());
    Quantity filled = 0;
    // A garbage, out-of-range price argument must NOT reject a Market order
    // ("price is ignored for Market" per the API docs).
    EXPECT_EQ(ob.add_order(2, OrderType::Market, 999'999, 10, Side::Buy, got.cb(), &filled),
              RejectReason::Accepted);
    ASSERT_EQ(got.size(), 1);
    EXPECT_EQ(filled, 10u);
    EXPECT_EQ(ob.active_order_count(), 0u);  // market remainder never rests
}

TEST(OrderBookApiEdges, CancelEntryIgnoresPriceQuantitySideArguments) {
    OrderBook ob(100, 100, 0, 1000);
    Trades got;
    (void)ob.add_order(1, OrderType::Limit, 100, 10, Side::Sell, got.cb());
    // Garbage price/quantity/side must not affect the cancel outcome.
    EXPECT_EQ(ob.add_order(1, OrderType::Cancel, 999'999, 55, Side::Sell, got.cb()),
              RejectReason::Accepted);
    EXPECT_FALSE(ob.order_exists(1));
    EXPECT_EQ(ob.active_order_count(), 0u);
}

// ── Level totals above the uint32 taker space: documented slow path ────

TEST(OrderBookApiEdges, LevelTotalAboveUint32TakesSlowPath) {
    OrderBook ob(100, 100, 0, 2000);
    constexpr Quantity kBig = 3'000'000'000;  // fits uint32; two of them do not
    Trades got;
    (void)ob.add_order(1, OrderType::Limit, 100, kBig, Side::Sell, got.cb());
    (void)ob.add_order(2, OrderType::Limit, 100, kBig, Side::Sell, got.cb());

    // The level's uint64 accumulator holds more than any single uint32 taker
    // can consume, so the "taker >= total" fast path can never fire here.
    EXPECT_EQ(ob.level_total_quantity(Side::Sell, 100), 2ull * kBig);

    Quantity filled = 0;
    EXPECT_EQ(ob.add_order(3, OrderType::Limit, 100, 4'000'000'000, Side::Buy, got.cb(), &filled),
              RejectReason::Accepted);
    ASSERT_EQ(got.size(), 2);
    EXPECT_EQ(got[0].maker_id, 1);
    EXPECT_EQ(got[0].quantity, kBig);
    EXPECT_EQ(got[1].maker_id, 2);
    EXPECT_EQ(got[1].quantity, 1'000'000'000);
    EXPECT_EQ(filled, 4'000'000'000u);
    // Maker 2 retains 2e9; no taker remainder (fully filled).
    EXPECT_EQ(ob.level_total_quantity(Side::Sell, 100), 2'000'000'000ull);
    EXPECT_EQ(ob.level_order_count(Side::Sell, 100), 1u);
    EXPECT_EQ(ob.active_order_count(), 1u);
}

// ── Sell-side taker remainder rests at its OWN price ────────────────────

TEST(OrderBookApiEdges, SellTakerRemainderRestsAtOwnPrice) {
    OrderBook ob(100, 100, 0, 2000);
    Trades got;
    (void)ob.add_order(1, OrderType::Limit, 100, 10, Side::Buy, got.cb());  // resting bid

    // Aggressive sell fills 10 @100, then rests 20 at ITS limit (50):
    (void)ob.add_order(2, OrderType::Limit, 50, 30, Side::Sell, got.cb());
    ASSERT_EQ(got.size(), 1);
    EXPECT_EQ(got[0].price, 100u);
    EXPECT_EQ(ob.level_total_quantity(Side::Sell, 50), 20u);  // NOT at 100
    EXPECT_EQ(ob.best_ask(), 50u);

    // A later buy at 60 must cross the resting remainder at 50:
    got.v.clear();
    (void)ob.add_order(3, OrderType::Limit, 60, 20, Side::Buy, got.cb());
    ASSERT_EQ(got.size(), 1);
    EXPECT_EQ(got[0].price, 50u);
    EXPECT_EQ(got[0].quantity, 20u);
    EXPECT_EQ(ob.active_order_count(), 0u);
}

// ── Move semantics ─────────────────────────────────────────────────────

TEST(OrderBookApiEdges, MoveAssignTransfersState) {
    static_assert(std::is_nothrow_move_assignable_v<OrderBook>,
                  "OrderBook move-assign must stay noexcept");
    OrderBook a(100, 100, 0, 1000);
    Trades got;
    (void)a.add_order(1, OrderType::Limit, 100, 10, Side::Sell, got.cb());

    OrderBook b(10, 10, 0, 1000);  // fresh, never used
    b = std::move(a);
    EXPECT_TRUE(b.order_exists(1));
    EXPECT_EQ(b.active_order_count(), 1u);
    EXPECT_EQ(b.best_ask(), 100u);

    got.v.clear();
    EXPECT_EQ(b.add_order(2, OrderType::Limit, 100, 10, Side::Buy, got.cb()), RejectReason::Accepted);
    ASSERT_EQ(got.size(), 1);
    EXPECT_EQ(got[0].maker_id, 1);  // pool indices stayed valid across the move
#if HFT_DEBUG_TOOLS
    EXPECT_TRUE(b.validate_book());
#endif
}

// ── Order record initialization contract ────────────────────────────────

TEST(OrderRecordContract, DefaultAndParameterizedInitialization) {
    Order d;
    EXPECT_EQ(d.next, INVALID_INDEX);
    EXPECT_EQ(d.prev, INVALID_INDEX);
    EXPECT_EQ(d.id, 0u);
    EXPECT_EQ(d.price, 0u);
    EXPECT_EQ(d.quantity, 0u);
    EXPECT_EQ(d.side, Side::Buy);

    Order o(7, 100, 10, Side::Sell);
    EXPECT_EQ(o.next, INVALID_INDEX);
    EXPECT_EQ(o.prev, INVALID_INDEX);
    EXPECT_EQ(o.id, 7u);
    EXPECT_EQ(o.price, 100u);
    EXPECT_EQ(o.quantity, 10u);
    EXPECT_EQ(o.side, Side::Sell);
}

// ── Construction-time fatal validations (death tests) ──────────────────
// Every invalid-argument abort carries a distinct stderr diagnostic, and
// the behavior is identical in every build flavor (see OrderBook.cpp).

#if !defined(_MSC_VER)
TEST(OrderBookConstructionDeath, MinPriceAboveMaxAborts) {
    ASSERT_DEATH({ OrderBook ob(100, 4, 500, 100); }, "min_price");
}

TEST(OrderBookConstructionDeath, MaxPriceSaturatingPriceTypeAborts) {
    // UINT32_MAX is reserved for the empty-ask sentinel (max_price + 1).
    ASSERT_DEATH({ OrderBook ob(100, 4, 0, 0xFFFFFFFFu); }, "saturates the Price type");
}

TEST(OrderBookConstructionDeath, MaxOrderIdBeyondIdSpaceCapAborts) {
    // Tiny pool: the abort must fire before any oversized order_map_
    // allocation is attempted.
    ASSERT_DEATH({ OrderBook ob(0xFFFFFFFFu, 4, 0, 100); }, "id-space cap");
}

TEST(OrderBookConstructionDeath, PriceRangeBeyondSanityCapAborts) {
    ASSERT_DEATH({ OrderBook ob(100, 4, 0, (1u << 26) + 1); }, "sanity cap");
}
#endif  // !_MSC_VER
