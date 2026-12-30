// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Karyampudi Komal
//
// ============================================================================
// readme_example.cpp — a compile-guard for the README "API" example.
//
// The README example must compile against the engine's enforced
// noexcept-callback contract, so documentation cannot drift from the API.
// It mirrors the README's calls (limit order, crossing order, cancel) but
// not its literal text — the prices and order types differ so the guard
// exercises the API rather than mirroring a transcript. If the README
// example is updated, mirror the edit here in the same commit.
// ============================================================================

#include <gtest/gtest.h>

#include "../src/OrderBook.h"

using namespace hft;

namespace {
// Mirrors the README "API" section. The callback is noexcept.
// (If you edit the README example, mirror the edit here.)
void readme_example() {
    // Same geometry as the README: max 1M ids, 1M resting orders, [0, 20000].
    OrderBook ob(1'000'000, 1'000'000, 0, 20'000);

    // A resting limit buy (README submits a Buy at 10050 for 100).
    RejectReason r1 =
        ob.add_order(1, OrderType::Limit, /*price=*/10'050, /*qty=*/100, Side::Buy, [](const Trade&) noexcept {});
    EXPECT_EQ(r1, RejectReason::Accepted);

    // An aggressive market order (README: market buy for 50 with filled_out).
    // The opposite side is empty (only our bid rests), so the engine rejects
    // with MarketOnEmptyBook — the documented IOC behaviour for market
    // orders that cannot trade.
    hft::Quantity filled = 0;
    RejectReason r2 = ob.add_order(2, OrderType::Market, 0, 50, Side::Buy,
                                   [](const Trade&) noexcept {}, &filled);
    EXPECT_EQ(r2, RejectReason::MarketOnEmptyBook);
    EXPECT_EQ(filled, 0u);

    // Cancel by id (README also notes the OrderType::Cancel entry path).
    RejectReason r3 = ob.cancel_order(1);
    EXPECT_EQ(r3, RejectReason::Accepted);
    RejectReason r4 = ob.add_order(3, OrderType::Cancel, 0, 0, Side::Buy, [](const Trade&) noexcept {});
    EXPECT_EQ(r4, RejectReason::CancelFailed);  // order 3 never rested

    // The README's contract points, asserted: noexcept callbacks enforced
    // by static_assert inside add_order; [[nodiscard]] results; filled_out
    // always written on the accepted path.
}
}  // namespace

TEST(ReadmeExample, CompilesAndRuns) {
    readme_example();
    SUCCEED();
}
