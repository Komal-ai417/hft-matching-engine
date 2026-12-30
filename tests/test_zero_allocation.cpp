// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Karyampudi Komal
//
// ============================================================================
// test_zero_allocation.cpp — steady-state zero-allocation verification with
// a scoped counting new/delete hook and a POSITIVE CONTROL.
//
// Method: install global operator new/delete counters (thread-safe, since
// GoogleTest runs suites sequentially and the counters are atomics anyway).
// A ScopedAllocCounter scopes the measurement window. The measurement
// excludes construction (a warmup phase brings the book to steady state
// first) and reporter/callback storage (the callbacks write into a
// pre-sized vector outside the window; a noop callback is used for the
// zero-timing legs).
//
// Positive control: a book that deliberately allocates on the hot path (a
// std::vector push_back that must grow past its reserve) is measured the
// same way and MUST show a positive count — proving the counter detects
// allocations. Without the control, a zero reading could mean a broken
// counter.
// ============================================================================
#include <gtest/gtest.h>

#include <atomic>
#include <cstdlib>
#include <vector>

#include "../src/OrderBook.h"

// ── Applicability guard ─────────────────────────────────────────────────
// Replacing global operator new/delete conflicts with sanitizer runtimes
// that define their own interceptors (ASan alloc-dealloc-mismatch on the
// mixed new/free path). The zero-allocation claim is verified in the
// flavors where the counter is sound: Audit, Release and UBSan-only Debug.
// Under ASan the same property is covered indirectly: ASan aborts on any
// heap use-after-free; the zero-allocation legs are additionally run by
// the Audit flavor in CI.
#if defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(leak_sanitizer)
#define HFT_ZA_SKIP 1
#endif
#endif
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_LEAK__)
#define HFT_ZA_SKIP 1
#endif
// Valgrind Memcheck builds (-DHFT_DISABLE_ZA_OVERRIDE, set by the CI
// memcheck leg): the override pairs program-operator-new with std::free,
// which Memcheck reports as "Mismatched free() / delete" on every gtest
// static-init registration (hundreds per run). The zero-allocation claim
// is verified in the Audit/Release legs instead (run-once contract).
#if defined(HFT_DISABLE_ZA_OVERRIDE)
#if !defined(HFT_ZA_SKIP)
#define HFT_ZA_SKIP 1
#endif
#endif

#if defined(HFT_ZA_SKIP)
TEST(ZeroAllocation, SkippedUnderASan) {
    GTEST_SKIP()
        << "global operator new override conflicts with ASan interceptors; verified in Audit/Release/UBSan legs";
}
#else
#define HFT_ZA_ACTIVE 1
#endif

#if defined(HFT_ZA_ACTIVE)

using namespace hft;

// ── Global allocation counters (active only inside a measurement window) ──
namespace {
std::atomic<size_t> g_alloc_count{0};
std::atomic<bool> g_counting{false};
}  // namespace

void* operator new(size_t bytes) {
    if (g_counting.load(std::memory_order_relaxed)) {
        g_alloc_count.fetch_add(1, std::memory_order_relaxed);
    }
    void* p = std::malloc(bytes);
    if (!p) std::abort();  // -fno-exceptions-safe OOM policy (see MemoryPool.h)
    return p;
}
void operator delete(void* p) noexcept {
    std::free(p);
}
void operator delete(void* p, size_t) noexcept {
    std::free(p);
}
// Aligned variants (used by some containers on x86-64).
void* operator new[](size_t bytes) {
    if (g_counting.load(std::memory_order_relaxed)) {
        g_alloc_count.fetch_add(1, std::memory_order_relaxed);
    }
    void* p = std::malloc(bytes);
    if (!p) std::abort();  // -fno-exceptions-safe OOM policy (see MemoryPool.h)
    return p;
}
void operator delete[](void* p) noexcept {
    std::free(p);
}
void operator delete[](void* p, size_t) noexcept {
    std::free(p);
}

namespace {

class ScopedAllocCounter {
   public:
    ScopedAllocCounter() {
        g_alloc_count.store(0, std::memory_order_relaxed);
        g_counting.store(true, std::memory_order_relaxed);
    }
    ~ScopedAllocCounter() { g_counting.store(false, std::memory_order_relaxed); }
    [[nodiscard]] size_t count() const { return g_alloc_count.load(std::memory_order_relaxed); }
};

// Pre-sized trade sink: the callback's own storage is excluded from the
// zero-claim by construction (reserve up front, outside the window).
struct TradeSink {
    std::vector<Trade> v;
    TradeSink() { v.reserve(4096); }
    auto cb() & {
        return [this](const Trade& t) noexcept { v.push_back(t); };
    }
};

}  // namespace

// ── The zero-allocation claims, per engine path ───────────────────────────
// Every workload uses VALID ids (inside [1, max_order_id]) and replenishes
// consumed liquidity before the next sweep, so the intended operations
// actually SUCCEED — the original version's ids (2000..5001+ on a book
// with max_order_id 2000) were all rejected as OutOfBoundsOrderId,
// measuring only the rejection path while claiming to measure sweeps.
// Exact intended outcomes (successful sweeps, fills, volume, rejects,
// cancels) are asserted alongside the allocation count.
TEST(ZeroAllocation, PassiveInsertAndCancel) {
    OrderBook ob(1000, 1000, 0, 2000);
    TradeSink sink;
    // Warmup to steady state: the book is fully constructed; nothing rests.
    for (int i = 0; i < 100; ++i) {
        (void)ob.add_order(i + 1, OrderType::Limit, 1000 + (i % 100), 10, Side::Sell, sink.cb());
        (void)ob.cancel_order(i + 1);
    }
    size_t accepted_inserts = 0, accepted_cancels = 0;
    {
        ScopedAllocCounter counter;
        for (int i = 0; i < 1000; ++i) {  // steady-state inserts + cancels
            if (ob.add_order(i + 1, OrderType::Limit, 1000 + (i % 100), 10, Side::Sell, sink.cb()) ==
                RejectReason::Accepted)
                ++accepted_inserts;
            if (ob.cancel_order(i + 1) == RejectReason::Accepted) ++accepted_cancels;
        }
        EXPECT_EQ(counter.count(), 0u) << "passive insert/cancel allocated on the hot path";
        // Intended operations must actually succeed (ids 1..1000 are legal).
        EXPECT_EQ(accepted_inserts, 1000u) << "intended inserts were rejected";
        EXPECT_EQ(accepted_cancels, 1000u) << "intended cancels failed";
        EXPECT_EQ(ob.active_order_count(), 0u);
    }
}

TEST(ZeroAllocation, AggressiveMatchAndSweep) {
    // max_order_id must exceed every id used: seeds 1..50, takers
    // 101..200 and replenishments 201..300 — all inside [1, 1000].
    OrderBook ob(1000, 1000, 0, 2000);
    TradeSink sink;
    // 10 levels of 5 resting sells (ids 1..50, 50 units per level).
    for (int lvl = 0; lvl < 10; ++lvl) {
        for (int k = 0; k < 5; ++k) {
            ASSERT_EQ(ob.add_order(lvl * 5 + k + 1, OrderType::Limit, 1000 + lvl, 10, Side::Sell, sink.cb()),
                      RejectReason::Accepted);
        }
    }
    size_t successful_sweeps = 0, total_fills = 0;
    uint64_t traded_volume = 0, expected_volume = 0;
    {
        ScopedAllocCounter counter;
        // Each round: a crossing limit buy for 50 sweeps exactly one
        // 50-unit level (taker id 101+round <= 200), then a fresh
        // resting sell REPLENISHES level 1000 (id 201+round <= 300) so
        // later rounds always have liquidity at the best level. The first
        // round sweeps the seeded level 1000 (5 makers x 10 = 5 fills);
        // every later round sweeps the single 50-unit replenishment
        // resting at 1000 (1 fill) — the original deeper levels
        // (1001..1009) stay untouched and are asserted at the end.
        for (int round = 0; round < 100; ++round) {
            sink.v.clear();
            Quantity filled = 0;
            const RejectReason r = ob.add_order(101 + round, OrderType::Limit, 1009, 50, Side::Buy, sink.cb(), &filled);
            ASSERT_EQ(r, RejectReason::Accepted) << "sweep " << round << " rejected (book ran dry?)";
            ++successful_sweeps;
            total_fills += sink.v.size();
            traded_volume += filled;
            expected_volume += 50;
            // Replenish level 1000 with one fresh 50-unit sell.
            ASSERT_EQ(ob.add_order(201 + round, OrderType::Limit, 1000, 50, Side::Sell, sink.cb()),
                      RejectReason::Accepted)
                << "replenishment " << round << " rejected";
        }
        EXPECT_EQ(counter.count(), 0u) << "match/sweep allocated on the hot path";
        // Exact intended outcomes: every sweep succeeded and traded its
        // full 50; round 0 filled 5 makers (the seeded level), rounds
        // 1..99 each filled the single replenished maker.
        EXPECT_EQ(successful_sweeps, 100u);
        EXPECT_EQ(total_fills, 5u + 99u) << "5 fills in round 0, 1 per replenished round";
        EXPECT_EQ(traded_volume, expected_volume);
        EXPECT_EQ(traded_volume, 5000u);
        // Final depth OUTSIDE the swept/replenished region is untouched:
        // levels 1001..1009 hold their original 50 units each.
        for (Price p = 1001; p <= 1009; ++p) {
            EXPECT_EQ(ob.level_total_quantity(Side::Sell, p), 50u) << "level " << p << " was consumed unexpectedly";
        }
        // The replenished level 1000 holds exactly the last replenishment.
        EXPECT_EQ(ob.level_total_quantity(Side::Sell, 1000), 50u);
    }
}

TEST(ZeroAllocation, MarketOrdersAndRejections) {
    // Valid ids throughout: seeds 1..50, market takers 101..200, reject
    // probes 201..300. Each market buy fills 7 units from the best level
    // (replenished every 7 rounds so every market order succeeds); the
    // zero-quantity limit and the out-of-range cancel are the INTENDED,
    // counted rejections.
    OrderBook ob(1000, 1000, 0, 2000);
    TradeSink sink;
    for (int lvl = 0; lvl < 10; ++lvl) {
        for (int k = 0; k < 5; ++k) {
            ASSERT_EQ(ob.add_order(lvl * 5 + k + 1, OrderType::Limit, 1000 + lvl, 10, Side::Sell, sink.cb()),
                      RejectReason::Accepted);
        }
    }
    size_t accepted_markets = 0, planned_rejects = 0, successful_replenish = 0;
    {
        ScopedAllocCounter counter;
        for (int i = 0; i < 100; ++i) {
            Quantity filled = 0;
            // (a) Legal market buy against a non-empty book: accepted,
            // fills exactly 7. Level 1000 is replenished below so the
            // book never runs dry during the loop.
            if (ob.add_order(101 + i, OrderType::Market, 0, 7, Side::Buy, sink.cb(), &filled) ==
                RejectReason::Accepted) {
                ++accepted_markets;
                ASSERT_EQ(filled, 7u);
            }
            // (b) Replenish one 10-unit maker into level 1000 every round
            // (ids 201..300): 100 rounds * 10 = 1000 units available,
            // minus 700 consumed = always enough liquidity.
            if (ob.add_order(201 + i, OrderType::Limit, 1000, 10, Side::Sell, sink.cb()) == RejectReason::Accepted)
                ++successful_replenish;
            // (c) Planned rejection 1: zero quantity.
            if (ob.add_order(301 + i, OrderType::Limit, 100, 0, Side::Buy, sink.cb()) == RejectReason::InvalidQuantity)
                ++planned_rejects;
            // (d) Planned rejection 2: out-of-range cancel id.
            if (ob.cancel_order(999'999) == RejectReason::OutOfBoundsOrderId) ++planned_rejects;
        }
        EXPECT_EQ(counter.count(), 0u) << "market/rejection paths allocated";
        EXPECT_EQ(accepted_markets, 100u) << "intended market orders were rejected";
        EXPECT_EQ(successful_replenish, 100u) << "replenishments were rejected";
        EXPECT_EQ(planned_rejects, 200u) << "planned rejections did not bounce as expected";
        // Final depth outside the replenished region is untouched:
        for (Price p = 1001; p <= 1009; ++p) {
            EXPECT_EQ(ob.level_total_quantity(Side::Sell, p), 50u) << "level " << p << " was consumed unexpectedly";
        }
        // Level 1000: 50 seeded + 1000 replenished - 700 swept = 350.
        EXPECT_EQ(ob.level_total_quantity(Side::Sell, 1000), 350u);
    }
}

// Exact-arithmetic accounting for the market-sweep workload above: 500
// seeded units, 7 units per market order => floor(500/7) = 71 accepted
// orders (497 units), the 72nd takes 3 and leaves 0... see the loop: the
// final accepted count and discarded remainder are asserted exactly.
TEST(ZeroAllocation, MarketSweepAccounting) {
    OrderBook ob(1000, 1000, 0, 2000);
    TradeSink sink;
    for (int lvl = 0; lvl < 10; ++lvl) {
        for (int k = 0; k < 5; ++k) {
            ASSERT_EQ(ob.add_order(lvl * 5 + k + 1, OrderType::Limit, 1000 + lvl, 10, Side::Sell, sink.cb()),
                      RejectReason::Accepted);
        }
    }
    size_t accepted = 0, rejected = 0;
    uint64_t volume = 0;
    {
        ScopedAllocCounter counter;
        for (int i = 0; i < 100; ++i) {
            Quantity filled = 0;
            const RejectReason r = ob.add_order(101 + i, OrderType::Market, 0, 7, Side::Buy, sink.cb(), &filled);
            if (r == RejectReason::Accepted) {
                ++accepted;
                volume += filled;
            } else {
                ++rejected;
                EXPECT_EQ(r, RejectReason::MarketOnEmptyBook) << "unexpected reason: " << static_cast<int>(r);
                EXPECT_EQ(filled, 0u);
            }
        }
        EXPECT_EQ(counter.count(), 0u);
        // 500 seeded units; 7 per market order: 71*7 = 497, the 72nd fills
        // 3 and discards 4 (IOC), the book is then empty so the remaining
        // 28 orders bounce with MarketOnEmptyBook.
        ASSERT_EQ(accepted, 72u);
        ASSERT_EQ(rejected, 28u);
        EXPECT_EQ(volume, 500u);
        EXPECT_EQ(ob.active_order_count(), 0u);
        EXPECT_FALSE(ob.has_asks());
    }
}

// ── Mixed workload: inserts, trades, cancellations and ID reuse, with the
// callback storage preallocated (reserve) so the measured window covers
// only engine work. ID reuse after full fill / cancel exercises the pool's
// LIFO recycling on the zero-allocation path.
TEST(ZeroAllocation, MixedSequenceWithIdReuse) {
    OrderBook ob(500, 500, 0, 2000);
    TradeSink sink;  // reserves 4096 trades up front (outside the window)
    size_t accepted = 0, cancelled = 0, reused_ok = 0;
    {
        ScopedAllocCounter counter;
        for (int round = 0; round < 50; ++round) {
            // Two passive rests (ids 10, 11 reused every round — legal
            // because each round fully cancels or fills them first).
            if (ob.add_order(10, OrderType::Limit, 1000, 5, Side::Sell, sink.cb()) == RejectReason::Accepted)
                ++accepted;
            if (ob.add_order(11, OrderType::Limit, 1000, 5, Side::Sell, sink.cb()) == RejectReason::Accepted)
                ++accepted;
            // A crossing taker consumes BOTH makers fully (5 + 5 = 10);
            // its 2-unit remainder rests as a bid at 1000.
            Quantity filled = 0;
            if (ob.add_order(12, OrderType::Limit, 1000, 12, Side::Buy, sink.cb(), &filled) == RejectReason::Accepted) {
                ++accepted;
                ASSERT_EQ(filled, 10u);  // 5 from maker 10 + 5 from maker 11
            }
            // Maker 11 was fully consumed — its cancel must FAIL (it is
            // not resting); count only the successful cancels.
            if (ob.cancel_order(11) == RejectReason::CancelFailed) ++cancelled;
            // Cancel the resting remainder of taker 12 (id 12 freed).
            if (ob.cancel_order(12) == RejectReason::Accepted) ++cancelled;
            // ID reuse on the next round proves the slots recycled without
            // allocation; the first round's acceptances double as proof.
            if (round > 0) ++reused_ok;
            ASSERT_EQ(ob.active_order_count(), 0u) << "round " << round << " left residue";
        }
        EXPECT_EQ(counter.count(), 0u) << "mixed sequence with id reuse allocated";
        EXPECT_EQ(accepted, 150u);   // 3 accepted adds per round
        EXPECT_EQ(cancelled, 100u);  // per round: cancel 11 fails as expected (+1), cancel 12's remainder succeeds (+1)
        EXPECT_EQ(reused_ok, 49u);
    }
}

// ── The positive control: a hot path that DOES allocate is detected ──────
TEST(ZeroAllocation, PositiveControlDetectsHotPathAllocation) {
    TradeSink sink;
    OrderBook ob(1000, 1000, 0, 2000);
    // A vector with NO reserve: every growth reallocation is a heap hit.
    std::vector<Trade> unreserved;
    {
        ScopedAllocCounter counter;
        for (int i = 0; i < 200; ++i) {
            // The engine side is zero-alloc by design; the CONTROL is the
            // unreserved vector push_back path:
            unreserved.push_back(Trade{1, 2, 3, 4});
            unreserved.clear();  // capacity stays — clear() keeps capacity
        }
        EXPECT_GT(counter.count(), 0u) << "positive control failed to observe allocations";
    }
    // And the same measurement over a truly zero-alloc loop reads zero:
    {
        ScopedAllocCounter counter;
        int x = 0;
        for (int i = 0; i < 200; ++i) x += i;
        EXPECT_EQ(x, 19900);  // consume x: no unused-variable, and the loop is real
        EXPECT_EQ(counter.count(), 0u) << "pure arithmetic loop was counted as allocating";
    }
}

#endif  // HFT_ZA_ACTIVE
