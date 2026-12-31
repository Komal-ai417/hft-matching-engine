// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Karyampudi Komal
//
// ============================================================================
// benchmark_ob.cpp — the Google Benchmark suite. Every scenario runs against
// both the engine and the std::map reference so the speedup is measured
// rather than asserted.
// ============================================================================
#include <benchmark/benchmark.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>

#include "../src/OrderBook.h"
#include "StdOrderBook.h"

using namespace hft;

// ============================================================
// 1. Passive Insertion (no matching)
//    Tests: MemoryPool O(1) slab alloc vs heap new/malloc
// ============================================================
template<class BookType>
static void BM_AddOrder_NoMatch(benchmark::State& state) {
    auto ob = std::make_unique<BookType>(10000000, 10000000, 0, 2000);
    OrderId id = 1;
    uint64_t orders_added = 0;
    for (auto _ : state) {
        if (HFT_UNLIKELY(id >= 9990000)) {
            state.PauseTiming();
            ob = std::make_unique<BookType>(10000000, 10000000, 0, 2000);
            id = 1;
            state.ResumeTiming();
        }
        (void)ob->add_order(id++, OrderType::Limit, 100, 10, Side::Sell,
                            [](const Trade& t) noexcept { benchmark::DoNotOptimize(&t); });
        orders_added++;
    }
    state.counters["orders"] = benchmark::Counter(orders_added, benchmark::Counter::kIsRate);
}
BENCHMARK_TEMPLATE(BM_AddOrder_NoMatch, OrderBook);
BENCHMARK_TEMPLATE(BM_AddOrder_NoMatch, StdOrderBook);

// ============================================================
// 2. Continuous match against a deep book
//    Each iteration adds one resting sell and immediately consumes the
//    whole best level with a crossing buy; 5000 price levels are resident,
//    stressing the cache hierarchy and both bitset directions.
//    Tests: bitset best-price scan vs std::map tree walk,
//           pool dealloc vs heap free, array lookup vs hash
// ============================================================
template<class BookType>
static void BM_Matching_DeepBook(benchmark::State& state) {
    const int64_t seed = 5000;
    BookType ob(10000000, 10000000, 0, 20000);
    OrderId id = 1;
    // Seed sells across 5000 price levels
    for (int64_t i = 0; i < seed; ++i) {
        (void)ob.add_order(id++, OrderType::Limit, 10000 + static_cast<Price>(i % 5000), 10, Side::Sell,
                           [](const Trade& t) noexcept {
                               Trade sink = t;
                               benchmark::DoNotOptimize(sink);
                           });
    }
    uint64_t matches = 0;
    OrderId base_id = seed + 1;
    for (auto _ : state) {
        // IDs rotate safely without exhaustion because the orders are immediately consumed.
        OrderId sell_id = base_id + (matches % 100000) * 2;
        OrderId buy_id = base_id + (matches % 100000) * 2 + 1;

        (void)ob.add_order(sell_id, OrderType::Limit, 10000 + static_cast<Price>(matches % 5000), 10, Side::Sell,
                           [](const Trade&) noexcept {});
        (void)ob.add_order(buy_id, OrderType::Limit, 15000, 10, Side::Buy,
                           [](const Trade& t) noexcept { benchmark::DoNotOptimize(&t); });
        matches++;
    }
    // Divide by 2 because each iteration does 1 Add and 1 Match
    state.counters["ops"] = benchmark::Counter(matches * 2, benchmark::Counter::kIsRate);
}
BENCHMARK_TEMPLATE(BM_Matching_DeepBook, OrderBook);
BENCHMARK_TEMPLATE(BM_Matching_DeepBook, StdOrderBook);

// ============================================================
// 3. Batch match — one aggressive buy fills 25 resting sells
//    at the same price level in a single operation.
//    Tests: intrusive linked-list traversal over contiguous
//           pool memory vs std::list node-hopping
// ============================================================
template<class BookType>
static void BM_BatchMatching(benchmark::State& state) {
    constexpr int BATCH = 25;
    BookType ob(10000000, 10000000, 0, 2000);
    uint64_t batches = 0;
    OrderId base_id = 1;
    for (auto _ : state) {
        OrderId batch_base = base_id + (batches % 100000) * (BATCH + 1);
        for (int i = 0; i < BATCH; ++i) {
            (void)ob.add_order(batch_base + i, OrderType::Limit, 100, 10, Side::Sell,
                               [](const Trade& t) noexcept { benchmark::DoNotOptimize(&t); });
        }
        // One aggressive buy sweeps all resting sells
        (void)ob.add_order(batch_base + BATCH, OrderType::Limit, 100, 10 * BATCH, Side::Buy,
                           [](const Trade& t) noexcept { benchmark::DoNotOptimize(&t); });
        batches++;
    }
    // Ops = BATCH additions + 1 aggressive addition (which triggers BATCH trades)
    state.counters["ops"] = benchmark::Counter(batches * (BATCH + 1), benchmark::Counter::kIsRate);
}
BENCHMARK_TEMPLATE(BM_BatchMatching, OrderBook);
BENCHMARK_TEMPLATE(BM_BatchMatching, StdOrderBook);

// ============================================================
// 4. Add and immediate Cancel
//    Tests: pool alloc+dealloc cycle vs heap alloc+dealloc
// ============================================================
template<class BookType>
static void BM_AddAndCancel(benchmark::State& state) {
    BookType ob(10000000, 10000000, 0, 2000);
    uint64_t ops = 0;
    OrderId base_id = 1;
    for (auto _ : state) {
        OrderId id = base_id + (ops % 100000);
        (void)ob.add_order(id, OrderType::Limit, 100, 10, Side::Sell,
                           [](const Trade& t) noexcept { benchmark::DoNotOptimize(&t); });
        (void)ob.cancel_order(id);
        ops++;
    }
    state.counters["cycles"] = benchmark::Counter(ops, benchmark::Counter::kIsRate);
}
BENCHMARK_TEMPLATE(BM_AddAndCancel, OrderBook);
BENCHMARK_TEMPLATE(BM_AddAndCancel, StdOrderBook);

// ============================================================
// 5. Cancel orders from a deep pre-populated book
//    Tests: O(1) direct order_map_[id] array access vs
//           unordered_map.find() hash lookup with millions
//           of entries causing cache misses & hash collisions
// ============================================================
template<class BookType>
static void BM_CancelInDeepBook(benchmark::State& state) {
    const int64_t count = 5000;
    BookType ob(10000000, 10000000, 0, 20000);
    for (int64_t i = 1; i <= count; ++i) {
        (void)ob.add_order(static_cast<OrderId>(i), OrderType::Limit, 10000 + static_cast<Price>(i % 5000), 10,
                           Side::Sell, [](const Trade& t) noexcept {
                               Trade sink = t;
                               benchmark::DoNotOptimize(sink);
                           });
    }
    OrderId base_id = count + 1;
    uint64_t ops = 0;
    for (auto _ : state) {
        OrderId current_id = base_id + (ops % 100000);
        (void)ob.add_order(current_id, OrderType::Limit, 10000 + static_cast<Price>(ops % 5000), 10, Side::Sell,
                           [](const Trade&) noexcept {});
        (void)ob.cancel_order(current_id);
        ops++;
    }
    state.counters["ops"] = benchmark::Counter(ops * 2, benchmark::Counter::kIsRate);
}
BENCHMARK_TEMPLATE(BM_CancelInDeepBook, OrderBook);
BENCHMARK_TEMPLATE(BM_CancelInDeepBook, StdOrderBook);

// ============================================================
// 6. Market Order against deep book
// ============================================================
template<class BookType>
static void BM_MarketOrder_DeepBook(benchmark::State& state) {
    const int64_t seed = 5000;
    BookType ob(10000000, 10000000, 0, 20000);
    OrderId id = 1;
    for (int64_t i = 0; i < seed; ++i) {
        (void)ob.add_order(id++, OrderType::Limit, 10000 + static_cast<Price>(i % 5000), 10, Side::Sell,
                           [](const Trade& t) noexcept {
                               Trade sink = t;
                               benchmark::DoNotOptimize(sink);
                           });
    }
    uint64_t matches = 0;
    OrderId base_id = seed + 1;
    for (auto _ : state) {
        OrderId sell_id = base_id + (matches % 100000) * 2;
        OrderId buy_id = base_id + (matches % 100000) * 2 + 1;
        (void)ob.add_order(sell_id, OrderType::Limit, 10000 + static_cast<Price>(matches % 5000), 10, Side::Sell,
                           [](const Trade&) noexcept {});
        (void)ob.add_order(buy_id, OrderType::Market, 0, 10, Side::Buy,
                           [](const Trade& t) noexcept { benchmark::DoNotOptimize(&t); });
        matches++;
    }
    state.counters["ops"] = benchmark::Counter(matches * 2, benchmark::Counter::kIsRate);
}
BENCHMARK_TEMPLATE(BM_MarketOrder_DeepBook, OrderBook);
BENCHMARK_TEMPLATE(BM_MarketOrder_DeepBook, StdOrderBook);

// ============================================================
// 7. Sweep 50 price levels with one aggressive order
//    Tests: bitset-accelerated level scanning vs std::map
//           tree traversal + repeated tree rebalancing on erase
// ============================================================
template<class BookType>
static void BM_SweepMultipleLevels(benchmark::State& state) {
    constexpr int LEVELS = 50;
    BookType ob(10000000, 10000000, 0, 2000);
    uint64_t sweeps = 0;
    OrderId base_id = 1;
    for (auto _ : state) {
        OrderId sweep_base = base_id + (sweeps % 10000) * (LEVELS + 1);
        for (int lvl = 0; lvl < LEVELS; ++lvl) {
            (void)ob.add_order(sweep_base + lvl, OrderType::Limit, 100 + lvl, 10, Side::Sell,
                               [](const Trade& t) noexcept { benchmark::DoNotOptimize(&t); });
        }
        // Sweep all levels
        (void)ob.add_order(sweep_base + LEVELS, OrderType::Limit, 200, 10 * LEVELS, Side::Buy,
                           [](const Trade& t) noexcept { benchmark::DoNotOptimize(&t); });
        sweeps++;
    }
    state.counters["ops"] = benchmark::Counter(sweeps * (LEVELS + 1), benchmark::Counter::kIsRate);
}
BENCHMARK_TEMPLATE(BM_SweepMultipleLevels, OrderBook);
BENCHMARK_TEMPLATE(BM_SweepMultipleLevels, StdOrderBook);

// ============================================================
// 8. Wide Spread Matching — orders across 10000+ levels
//    Destroys std::map cache locality with deep tree traversal
// ============================================================
template<class BookType>
static void BM_WideSpreadMatching(benchmark::State& state) {
    const int64_t seed = 10000;
    BookType ob(10000000, 10000000, 0, 20000);
    OrderId id = 1;
    // Seed sells across 10000 price levels
    for (int64_t i = 0; i < seed; ++i) {
        (void)ob.add_order(id++, OrderType::Limit, 5000 + static_cast<Price>(i % 10000), 10, Side::Sell,
                           [](const Trade& t) noexcept {
                               Trade sink = t;
                               benchmark::DoNotOptimize(sink);
                           });
    }
    uint64_t matches = 0;
    OrderId base_id = seed + 1;
    for (auto _ : state) {
        OrderId sell_id = base_id + (matches % 100000) * 2;
        OrderId buy_id = base_id + (matches % 100000) * 2 + 1;
        (void)ob.add_order(sell_id, OrderType::Limit, 5000 + static_cast<Price>(matches % 10000), 10, Side::Sell,
                           [](const Trade&) noexcept {});
        (void)ob.add_order(buy_id, OrderType::Limit, 15000, 10, Side::Buy,
                           [](const Trade& t) noexcept { benchmark::DoNotOptimize(&t); });
        matches++;
    }
    state.counters["ops"] = benchmark::Counter(matches * 2, benchmark::Counter::kIsRate);
}
BENCHMARK_TEMPLATE(BM_WideSpreadMatching, OrderBook);
BENCHMARK_TEMPLATE(BM_WideSpreadMatching, StdOrderBook);

// ============================================================
// 9. Mixed Workload — realistic 50/20/30 insert/match/cancel
// ============================================================
template<class BookType>
static void BM_MixedWorkload(benchmark::State& state) {
    BookType ob(10000000, 10000000, 0, 5000);
    uint64_t i = 0;
    for (auto _ : state) {
        uint64_t op = i % 10;
        OrderId current_id = 1 + (i % 100000);
        if (op < 5) {
            // Insert passive
            (void)ob.add_order(current_id, OrderType::Limit, 1000 + (i % 200), 10, Side::Sell,
                               [](const Trade& t) noexcept { benchmark::DoNotOptimize(&t); });
        } else if (op < 7) {
            // Aggressive match
            (void)ob.add_order(current_id, OrderType::Limit, 1200, 10, Side::Buy,
                               [](const Trade& t) noexcept { benchmark::DoNotOptimize(&t); });
        } else {
            // Cancel a recent order (ensure it's not the one we just added if we can help it, though it might be
            // missing)
            OrderId cancel_id = 1 + ((i + 99995) % 100000);
            (void)ob.cancel_order(cancel_id);
        }
        ++i;
    }
    state.counters["ops"] = benchmark::Counter(i, benchmark::Counter::kIsRate);
}
BENCHMARK_TEMPLATE(BM_MixedWorkload, OrderBook);
BENCHMARK_TEMPLATE(BM_MixedWorkload, StdOrderBook);

// ============================================================
// 10. The "Churn" Test — fragmentation stress.
//     Setup: 100k orders across random prices; cancel a random 50k.
//     Each timed batch inserts 10k passive sells into the fragmented pool.
//     Reclaim that batch off the clock before reusing any order ID.
// ============================================================
namespace {

[[noreturn]] void bench_contract_violated(const char* scenario, const char* what) {
    std::fprintf(stderr, "[hft_bench] CONTRACT VIOLATION in %s: %s\n", scenario, what);
    std::exit(4);
}
#define BVERIFY(cond, what)                                        \
    do {                                                           \
        if (!(cond)) bench_contract_violated(scenario_name, what); \
    } while (0)

template<class BookType>
struct ChurnWorkload {
    static constexpr OrderId kBatch = 10'000;
    static constexpr OrderId kFirst = 150'001;
    BookType book{200'010, 150'010, 0, 20'000};
    uint64_t seed = 0x1234'5678'9ABC'DEF0ULL;

    uint32_t next(uint32_t limit) {
        seed ^= seed >> 12;
        seed ^= seed << 25;
        seed ^= seed >> 27;
        return static_cast<uint32_t>(seed * 0x2545F4914F6CDD1DULL >> 32) % limit;
    }

    ChurnWorkload() {
        const char* scenario_name = "BM_Churn";
        std::vector<OrderId> ids;
        ids.reserve(100'000);
        for (OrderId id = 1; id <= 100'000; ++id) {
            const Side side = next(2) ? Side::Buy : Side::Sell;
            const auto result = book.add_order(id, OrderType::Limit, 1000 + next(10'000), 10, side, noop);
            BVERIFY(result == RejectReason::Accepted, "seed add rejected");
            ids.push_back(id);
        }
        for (size_t i = ids.size() - 1; i > 0; --i) {
            std::swap(ids[i], ids[next(static_cast<uint32_t>(i + 1))]);
        }
        // Some seed orders already traded. Only resting orders can be cancelled.
        for (size_t i = 0; i < ids.size() / 2; ++i) {
            const auto expected = book.order_exists(ids[i]) ? RejectReason::Accepted : RejectReason::CancelFailed;
            BVERIFY(book.cancel_order(ids[i]) == expected, "cancel outcome diverged from resting state");
        }
    }

    static void noop(const Trade&) noexcept {}

    void insert_batch() {
        // All seed bids are below 11,000. Every measured sell must rest.
        for (OrderId id = kFirst; id < kFirst + kBatch; ++id) {
            const auto result = book.add_order(id, OrderType::Limit, 11'000 + next(9000), 10, Side::Sell, noop);
            if (result != RejectReason::Accepted) bench_contract_violated("BM_Churn", "measured add rejected");
        }
    }

    void clear_batch() {
        for (OrderId id = kFirst; id < kFirst + kBatch; ++id) {
            if (book.cancel_order(id) != RejectReason::Accepted) bench_contract_violated("BM_Churn", "missing sell");
        }
    }
};

}  // namespace

template<class BookType>
static void BM_Churn(benchmark::State& state) {
    ChurnWorkload<BookType> workload;
    while (state.KeepRunningBatch(workload.kBatch)) {
        workload.insert_batch();
        state.PauseTiming();
        workload.clear_batch();
        state.ResumeTiming();
    }
    state.counters["adds"] = benchmark::Counter(state.iterations(), benchmark::Counter::kIsRate);
}
BENCHMARK_TEMPLATE(BM_Churn, OrderBook);
BENCHMARK_TEMPLATE(BM_Churn, StdOrderBook);

// ============================================================
// 11. Allocation path — isolated pool alloc+dealloc cycle.
//     One add + one cancel per iteration at the SAME price level: the
//     purest measurement of MemoryPool allocate/deallocate plus level
//     append/remove, with zero matching and zero bitset work.
// ============================================================
template<class BookType>
static void BM_AllocationPath(benchmark::State& state) {
    BookType ob(1'000'010, 1'000'010, 0, 2000);
    uint64_t ops = 0;
    OrderId id = 1;
    for (auto _ : state) {
        (void)ob.add_order(id, OrderType::Limit, 1000, 10, Side::Sell, [](const Trade&) noexcept {});
        (void)ob.cancel_order(id);
        if (++id > 1'000'000) id = 1;  // IDs are free again after cancel
        ++ops;
    }
    state.counters["cycles"] = benchmark::Counter(ops, benchmark::Counter::kIsRate);
}
BENCHMARK_TEMPLATE(BM_AllocationPath, OrderBook);
BENCHMARK_TEMPLATE(BM_AllocationPath, StdOrderBook);

// ============================================================
// 12. Branch predictability — same op, alternately crossing and not.
//     The engine's match loop exits on `taker_price >= best_ask_`; an
//     alternating stream defeats the branch predictor where a steady
//     stream is perfectly predicted. The delta between the two variants
//     isolates misprediction cost on the hot path.
// ============================================================
template<class BookType>
static void BM_BranchPredictability(benchmark::State& state) {
    BookType ob(2'000'010, 1'000'010, 0, 4000);
    // A stable resting bid at 1000 and ask at 3000.
    (void)ob.add_order(1, OrderType::Limit, 1000, 1'000'000, Side::Buy, [](const Trade&) noexcept {});
    (void)ob.add_order(2, OrderType::Limit, 3000, 1'000'000, Side::Sell, [](const Trade&) noexcept {});
    uint64_t ops = 0;
    OrderId id = 10;
    bool cross = false;
    for (auto _ : state) {
        // cross=false: sell at 2999 rests (no cross). cross=true: sell at
        // 1000 crosses the bid immediately (match branch taken).
        Price p = cross ? 1000 : 2999;
        (void)ob.add_order(id, OrderType::Limit, p, 1, Side::Sell,
                           [](const Trade&) noexcept { benchmark::DoNotOptimize(0); });
        (void)ob.cancel_order(id);  // keep the book shape constant
        cross = !cross;
        ++id;
        ++ops;
    }
    state.counters["ops"] = benchmark::Counter(ops, benchmark::Counter::kIsRate);
}
BENCHMARK_TEMPLATE(BM_BranchPredictability, OrderBook);
BENCHMARK_TEMPLATE(BM_BranchPredictability, StdOrderBook);

// ============================================================
// 13. Cache locality — hot single level vs round-robin across levels.
//     hot:  every op touches price 1000 (L1-resident level + warm slots).
//     cold: every op touches a different price out of 2000 (defeats the
//     level-array cache and spreads pool slots across the slab).
// ============================================================
template<class BookType>
static void BM_CacheLocality(benchmark::State& state) {
    const bool hot = state.range(0) == 1;
    BookType ob(1'000'010, 1'000'010, 0, 4000);
    uint64_t ops = 0;
    OrderId id = 1;
    uint32_t rotator = 0;
    for (auto _ : state) {
        Price p = hot ? 1000 : (500 + (rotator++ % 2000));
        (void)ob.add_order(id, OrderType::Limit, p, 10, Side::Sell, [](const Trade&) noexcept {});
        (void)ob.cancel_order(id);
        ++id;
        ++ops;
    }
    state.counters["ops"] = benchmark::Counter(ops, benchmark::Counter::kIsRate);
}
BENCHMARK_TEMPLATE(BM_CacheLocality, OrderBook)->Arg(1)->Arg(0);
BENCHMARK_TEMPLATE(BM_CacheLocality, StdOrderBook)->Arg(1)->Arg(0);

// ============================================================
// 14. Book-depth scaling — how does match latency scale with the number
//     of populated levels behind the touch? Parameterized depth; the
//     taker consumes only the best level, so the depth cost is purely
//     best-price maintenance + cache pressure, not sweep length.
// ============================================================
template<class BookType>
static void BM_BookDepthScaling(benchmark::State& state) {
    const int64_t depth = state.range(0);
    BookType ob(2'000'010, 2'000'010, 0, 20000);
    OrderId id = 1;
    for (int64_t i = 0; i < depth; ++i) {
        (void)ob.add_order(id++, OrderType::Limit, 10000 + static_cast<Price>(i), 10, Side::Sell,
                           [](const Trade&) noexcept {});
    }
    uint64_t matches = 0;
    for (auto _ : state) {
        // Seed one maker at the touch, then consume it with a taker.
        OrderId maker = 1'500'000 + (matches % 100'000) * 2;
        OrderId taker = maker + 1;
        (void)ob.add_order(maker, OrderType::Limit, 10000, 10, Side::Sell, [](const Trade&) noexcept {});
        (void)ob.add_order(taker, OrderType::Limit, 10000, 10, Side::Buy, [](const Trade& t) noexcept {
            Trade sink = t;
            benchmark::DoNotOptimize(sink);
        });
        ++matches;
    }
    state.counters["matches"] = benchmark::Counter(matches, benchmark::Counter::kIsRate);
}
BENCHMARK_TEMPLATE(BM_BookDepthScaling, OrderBook)->Arg(10)->Arg(100)->Arg(1000)->Arg(10000);
BENCHMARK_TEMPLATE(BM_BookDepthScaling, StdOrderBook)->Arg(10)->Arg(100)->Arg(1000)->Arg(10000);

// ============================================================
// 15. Workload-mix scaling — insert-heavy vs match-heavy vs cancel-heavy.
//     Parameterized mix isolates which operation dominates throughput in
//     each regime (allocation path vs matching path vs unlinking path).
// ============================================================
template<class BookType>
static void BM_WorkloadMix(benchmark::State& state) {
    const int insert_pct = static_cast<int>(state.range(0));
    const int match_pct = static_cast<int>(state.range(1));  // remainder = cancel
    BookType ob(1'000'010, 1'000'010, 0, 5000);
    struct FastRng {
        uint64_t s = 0xC0FF'EE11'2233'4455ULL;
        uint32_t next() {
            s ^= s >> 12;
            s ^= s << 25;
            s ^= s >> 27;
            return static_cast<uint32_t>(s * 0x2545F4914F6CDD1DULL >> 32);
        }
        uint32_t next(uint32_t max) { return max ? next() % max : 0; }
    };
    FastRng rng;
    uint64_t ops = 0;
    OrderId next_id = 1;
    for (auto _ : state) {
        const uint32_t roll = rng.next(100);
        if (static_cast<int>(roll) < insert_pct) {
            (void)ob.add_order(next_id++, OrderType::Limit, 1000 + rng.next(200), 10, Side::Sell,
                               [](const Trade&) noexcept {});
        } else if (static_cast<int>(roll) < insert_pct + match_pct) {
            (void)ob.add_order(next_id++, OrderType::Limit, 1200, 10, Side::Buy, [](const Trade& t) noexcept {
                Trade sink = t;
                benchmark::DoNotOptimize(sink);
            });
        } else {
            (void)ob.cancel_order(1 + rng.next(static_cast<uint32_t>(next_id - 1)));
        }
        ++ops;
    }
    state.counters["ops"] = benchmark::Counter(ops, benchmark::Counter::kIsRate);
}
BENCHMARK_TEMPLATE(BM_WorkloadMix, OrderBook)->Args({90, 5})->Args({50, 25})->Args({10, 80});
BENCHMARK_TEMPLATE(BM_WorkloadMix, StdOrderBook)->Args({90, 5})->Args({50, 25})->Args({10, 80});

// ============================================================
// 16. Untimed verification of every scenario's workload contract.
//     A benchmark number produced by the wrong code path (a bounce on
//     OutOfBoundsOrderId/PoolExhausted, a cancel that never landed, a
//     match that never filled) is worse than no number. verify_bench()
//     replays each scenario's command stream untimed with counters and
//     hard-fails on any divergence from the designed workload. It runs
//     at process start (before any timing) via a static initializer.
// ============================================================
namespace {

template<class BookType>
void verify_churn_batches() {
    const char* scenario_name = "BM_Churn";
    ChurnWorkload<BookType> workload;
    const auto seeded = workload.book.active_order_count();
    for (int batch = 0; batch < 5; ++batch) {
        workload.insert_batch();
        BVERIFY(workload.book.active_order_count() == seeded + workload.kBatch, "churn: missing inserts");
        workload.clear_batch();
        BVERIFY(workload.book.active_order_count() == seeded, "churn: batch left residue");
    }
}

void verify_bench_scenarios() {
    const char* scenario_name = "startup-verification";

    // 1. Passive insertion: replay a fixed window of the benchmark's stream
    //    (ids 1..999'999, all below the 9.99M rollover boundary) — every add
    //    rests; none rejected. The count is exact for the replayed window.
    {
        scenario_name = "BM_AddOrder_NoMatch";
        hft::OrderBook ob(10'000'000, 10'000'000, 0, 2000);
        uint64_t rest = 0, rejected = 0;
        constexpr uint64_t N = 999'999;
        for (hft::OrderId id = 1; id <= N; ++id) {
            if (ob.add_order(id, hft::OrderType::Limit, 100, 10, hft::Side::Sell, [](const hft::Trade&) noexcept {}) ==
                hft::RejectReason::Accepted)
                ++rest;
            else
                ++rejected;
        }
        BVERIFY(rest == N, "passive-insert replay: rest count wrong");
        BVERIFY(rejected == 0, "passive-insert replay: unexpected rejection");
        BVERIFY(ob.active_order_count() == N, "passive-insert replay: resting count wrong");
    }

    // 2. Deep-book matching: each iteration's sell rests then the buy at
    //    15'000 fully consumes it — trades = iterations, residue = 0.
    {
        scenario_name = "BM_Matching_DeepBook";
        hft::OrderBook ob(10'000'000, 10'000'000, 0, 20'000);
        uint64_t fills = 0;
        for (int64_t i = 0; i < 5'000; ++i) {
            (void)ob.add_order(static_cast<hft::OrderId>(i + 1), hft::OrderType::Limit,
                               10'000 + static_cast<hft::Price>(i % 5'000), 10, hft::Side::Sell,
                               [](const hft::Trade&) noexcept {});
        }
        for (int64_t m = 0; m < 10'000; ++m) {
            hft::OrderId sell_id = 5'001 + (m % 100'000) * 2;
            hft::OrderId buy_id = sell_id + 1;
            (void)ob.add_order(sell_id, hft::OrderType::Limit, 10'000 + static_cast<hft::Price>(m % 5'000), 10,
                               hft::Side::Sell, [](const hft::Trade&) noexcept {});
            uint64_t before = fills;
            (void)ob.add_order(buy_id, hft::OrderType::Limit, 15'000, 10, hft::Side::Buy,
                               [&](const hft::Trade&) noexcept { ++fills; });
            BVERIFY(fills == before + 1, "deep-book match did not fill exactly one maker");
        }
        BVERIFY(ob.active_order_count() == 5'000, "deep-book: base seed drained by the replay");
    }

    // 3. Batch match: 25 adds then one aggressive buy of 250 — 25 trades.
    {
        scenario_name = "BM_BatchMatching";
        hft::OrderBook ob(10'000'000, 10'000'000, 0, 2000);
        constexpr int BATCH = 25;
        for (uint64_t b = 0; b < 200; ++b) {
            hft::OrderId base = 1 + (b % 100'000) * (BATCH + 1);
            for (int i = 0; i < BATCH; ++i) {
                (void)ob.add_order(base + i, hft::OrderType::Limit, 100, 10, hft::Side::Sell,
                                   [](const hft::Trade&) noexcept {});
            }
            uint64_t trades = 0;
            (void)ob.add_order(base + BATCH, hft::OrderType::Limit, 100, 10 * BATCH, hft::Side::Buy,
                               [&](const hft::Trade&) noexcept { ++trades; });
            BVERIFY(trades == BATCH, "batch match did not fill all 25 makers");
            BVERIFY(ob.active_order_count() == 0, "batch match left residue");
        }
    }

    // 4. Add-and-cancel: every add rests and every cancel lands.
    {
        scenario_name = "BM_AddAndCancel";
        hft::OrderBook ob(10'000'000, 10'000'000, 0, 2000);
        for (uint64_t i = 0; i < 100'000; ++i) {
            hft::OrderId id = 1 + (i % 100'000);
            BVERIFY(ob.add_order(id, hft::OrderType::Limit, 100, 10, hft::Side::Sell,
                                 [](const hft::Trade&) noexcept {}) == hft::RejectReason::Accepted,
                    "add-and-cancel: add not accepted");
            BVERIFY(ob.cancel_order(id) == hft::RejectReason::Accepted, "add-and-cancel: cancel not accepted");
        }
    }

    // 5. Cancel-in-deep-book: the interleaved add+cancel always lands.
    {
        scenario_name = "BM_CancelInDeepBook";
        hft::OrderBook ob(10'000'000, 10'000'000, 0, 20'000);
        for (int64_t i = 1; i <= 5'000; ++i) {
            (void)ob.add_order(static_cast<hft::OrderId>(i), hft::OrderType::Limit,
                               10'000 + static_cast<hft::Price>(i % 5'000), 10, hft::Side::Sell,
                               [](const hft::Trade&) noexcept {});
        }
        for (uint64_t i = 0; i < 100'000; ++i) {
            hft::OrderId id = 5'001 + (i % 100'000);
            (void)ob.add_order(id, hft::OrderType::Limit, 10'000 + static_cast<hft::Price>(i % 5'000), 10,
                               hft::Side::Sell, [](const hft::Trade&) noexcept {});
            BVERIFY(ob.cancel_order(id) == hft::RejectReason::Accepted, "deep-book cancel not accepted");
        }
    }

    // 6. Market order deep book: each market buy consumes exactly one maker.
    {
        scenario_name = "BM_MarketOrder_DeepBook";
        hft::OrderBook ob(10'000'000, 10'000'000, 0, 20'000);
        for (int64_t i = 0; i < 5'000; ++i) {
            (void)ob.add_order(static_cast<hft::OrderId>(i + 1), hft::OrderType::Limit,
                               10'000 + static_cast<hft::Price>(i % 5'000), 10, hft::Side::Sell,
                               [](const hft::Trade&) noexcept {});
        }
        for (uint64_t m = 0; m < 10'000; ++m) {
            hft::OrderId sell_id = 5'001 + (m % 100'000) * 2;
            (void)ob.add_order(sell_id, hft::OrderType::Limit, 10'000 + static_cast<hft::Price>(m % 5'000), 10,
                               hft::Side::Sell, [](const hft::Trade&) noexcept {});
            uint64_t trades = 0;
            (void)ob.add_order(sell_id + 1, hft::OrderType::Market, 0, 10, hft::Side::Buy,
                               [&](const hft::Trade&) noexcept { ++trades; });
            BVERIFY(trades >= 1, "market order produced no fill");
        }
    }

    // 7. Sweep: LEVELS adds + one taker of 10*LEVELS — LEVELS trades, residue 0.
    {
        scenario_name = "BM_SweepMultipleLevels";
        hft::OrderBook ob(10'000'000, 10'000'000, 0, 2000);
        constexpr int LEVELS = 50;
        for (uint64_t s = 0; s < 100; ++s) {
            hft::OrderId sweep_base = 1 + (s % 10'000) * (LEVELS + 1);
            for (int lvl = 0; lvl < LEVELS; ++lvl) {
                (void)ob.add_order(sweep_base + lvl, hft::OrderType::Limit, 100 + lvl, 10, hft::Side::Sell,
                                   [](const hft::Trade&) noexcept {});
            }
            uint64_t trades = 0;
            (void)ob.add_order(sweep_base + LEVELS, hft::OrderType::Limit, 200, 10 * LEVELS, hft::Side::Buy,
                               [&](const hft::Trade&) noexcept { ++trades; });
            BVERIFY(trades == LEVELS, "sweep did not fill every level");
            BVERIFY(ob.active_order_count() == 0, "sweep left residue");
        }
    }

    // 8. Wide-spread matching: same shape as scenario 2 over 10k levels.
    {
        scenario_name = "BM_WideSpreadMatching";
        hft::OrderBook ob(10'000'000, 10'000'000, 0, 20'000);
        for (int64_t i = 0; i < 10'000; ++i) {
            (void)ob.add_order(static_cast<hft::OrderId>(i + 1), hft::OrderType::Limit,
                               5'000 + static_cast<hft::Price>(i % 10'000), 10, hft::Side::Sell,
                               [](const hft::Trade&) noexcept {});
        }
        for (uint64_t m = 0; m < 10'000; ++m) {
            hft::OrderId sell_id = 10'001 + (m % 100'000) * 2;
            (void)ob.add_order(sell_id, hft::OrderType::Limit, 5'000 + static_cast<hft::Price>(m % 10'000), 10,
                               hft::Side::Sell, [](const hft::Trade&) noexcept {});
            hft::Quantity filled = 0xDEAD;
            BVERIFY(ob.add_order(
                        sell_id + 1, hft::OrderType::Limit, 15'000, 10, hft::Side::Buy,
                        [](const hft::Trade&) noexcept {}, &filled) == hft::RejectReason::Accepted,
                    "wide-spread taker not accepted");
            BVERIFY(filled == 10, "wide-spread taker not fully filled");
        }
    }

    // 9. Mixed workload: verify the three branches land as designed.
    {
        scenario_name = "BM_MixedWorkload";
        hft::OrderBook ob(10'000'000, 10'000'000, 0, 5000);
        uint64_t i = 0;
        size_t branch_add = 0, branch_match = 0, branch_cancel = 0;
        for (uint64_t n = 0; n < 100'000; ++n) {
            uint64_t op = i % 10;
            hft::OrderId current_id = 1 + (i % 100'000);
            if (op < 5) {
                ++branch_add;
                BVERIFY(ob.add_order(current_id, hft::OrderType::Limit, 1000 + (i % 200), 10, hft::Side::Sell,
                                     [](const hft::Trade&) noexcept {}) == hft::RejectReason::Accepted,
                        "mixed: passive add not accepted");
            } else if (op < 7) {
                ++branch_match;
                BVERIFY(ob.add_order(current_id, hft::OrderType::Limit, 1200, 10, hft::Side::Buy,
                                     [](const hft::Trade&) noexcept {}) == hft::RejectReason::Accepted,
                        "mixed: aggressive buy not accepted");
            } else {
                ++branch_cancel;
                (void)ob.cancel_order(1 + ((i + 99'995) % 100'000));  // miss expected: may or may not land
            }
            ++i;
        }
        BVERIFY(branch_add + branch_match + branch_cancel == 100'000, "mixed: branch accounting broken");
        BVERIFY(branch_add == 50'000 && branch_match == 20'000, "mixed: proportions wrong");
    }

    // 10. Run the timed workload past the former 40k ID wrap on both books.
    verify_churn_batches<OrderBook>();
    verify_churn_batches<StdOrderBook>();

    // 11. Allocation path: add+cancel at the same price, ID rollover at 1M.
    {
        scenario_name = "BM_AllocationPath";
        hft::OrderBook ob(1'000'010, 1'000'010, 0, 2000);
        hft::OrderId id = 1;
        for (uint64_t n = 0; n < 1'000'000; ++n) {
            BVERIFY(ob.add_order(id, hft::OrderType::Limit, 1000, 10, hft::Side::Sell,
                                 [](const hft::Trade&) noexcept {}) == hft::RejectReason::Accepted,
                    "alloc-path: add not accepted");
            BVERIFY(ob.cancel_order(id) == hft::RejectReason::Accepted, "alloc-path: cancel not accepted");
            if (++id > 1'000'000) id = 1;  // IDs are free again after cancel
        }
    }

    // 12. Branch predictability: alternating cross/no-cross, cancel after each.
    {
        scenario_name = "BM_BranchPredictability";
        hft::OrderBook ob(2'000'010, 1'000'010, 0, 4000);
        (void)ob.add_order(1, hft::OrderType::Limit, 1000, 1'000'000, hft::Side::Buy,
                           [](const hft::Trade&) noexcept {});
        (void)ob.add_order(2, hft::OrderType::Limit, 3000, 1'000'000, hft::Side::Sell,
                           [](const hft::Trade&) noexcept {});
        hft::OrderId id = 10;
        bool cross = false;
        for (uint64_t n = 0; n < 100'000; ++n) {
            hft::Price p = cross ? 1000 : 2999;
            hft::Quantity filled = 0xDEAD;
            BVERIFY(ob.add_order(
                        id, hft::OrderType::Limit, p, 1, hft::Side::Sell, [](const hft::Trade&) noexcept {}, &filled) ==
                        hft::RejectReason::Accepted,
                    "branch: add not accepted");
            if (cross) {
                // qty-1 crossing sell fully consumes into the resting bid's
                // 1,000,000 — nothing rests, so the following cancel misses.
                BVERIFY(filled == 1, "branch: crossing sell did not fill");
                BVERIFY(!ob.order_exists(id), "branch: fully-filled sell must not rest");
                BVERIFY(ob.cancel_order(id) == hft::RejectReason::CancelFailed,
                        "branch: cancel of fully-filled sell must miss");
            } else {
                BVERIFY(filled == 0, "branch: non-crossing sell filled unexpectedly");
                BVERIFY(ob.order_exists(id), "branch: non-crossing sell must rest");
                BVERIFY(ob.cancel_order(id) == hft::RejectReason::Accepted, "branch: cancel not accepted");
            }
            cross = !cross;
            ++id;
        }
    }

    // 13. Cache locality (hot/cold): adds + cancels, all land.
    {
        scenario_name = "BM_CacheLocality";
        for (int hot : {1, 0}) {
            hft::OrderBook ob(1'000'010, 1'000'010, 0, 4000);
            hft::OrderId id = 1;
            uint32_t rotator = 0;
            for (uint64_t n = 0; n < 100'000; ++n) {
                hft::Price p = hot ? 1000 : (500 + (rotator++ % 2000));
                BVERIFY(ob.add_order(id, hft::OrderType::Limit, p, 10, hft::Side::Sell,
                                     [](const hft::Trade&) noexcept {}) == hft::RejectReason::Accepted,
                        "locality: add not accepted");
                BVERIFY(ob.cancel_order(id) == hft::RejectReason::Accepted, "locality: cancel not accepted");
                ++id;
            }
        }
    }

    // 14. Book-depth scaling: maker at the touch + taker; trades == matches.
    {
        scenario_name = "BM_BookDepthScaling";
        for (int64_t depth : {10, 100}) {
            hft::OrderBook ob(2'000'010, 2'000'010, 0, 20'000);
            hft::OrderId id = 1;
            for (int64_t i = 0; i < depth; ++i) {
                (void)ob.add_order(id++, hft::OrderType::Limit, 10'000 + static_cast<hft::Price>(i), 10,
                                   hft::Side::Sell, [](const hft::Trade&) noexcept {});
            }
            for (uint64_t m = 0; m < 10'000; ++m) {
                hft::OrderId maker = 1'500'000 + (m % 100'000) * 2;
                (void)ob.add_order(maker, hft::OrderType::Limit, 10'000, 10, hft::Side::Sell,
                                   [](const hft::Trade&) noexcept {});
                hft::Quantity filled = 0xDEAD;
                BVERIFY(ob.add_order(
                            maker + 1, hft::OrderType::Limit, 10'000, 10, hft::Side::Buy,
                            [](const hft::Trade&) noexcept {}, &filled) == hft::RejectReason::Accepted,
                        "depth: taker not accepted");
                BVERIFY(filled == 10, "depth: taker not fully filled");
            }
        }
    }

    // 15. Workload mix (parameterized): all three branches land.
    {
        scenario_name = "BM_WorkloadMix";
        struct FastRng {
            uint64_t s = 0xC0FF'EE11'2233'4455ULL;
            uint32_t next() {
                s ^= s >> 12;
                s ^= s << 25;
                s ^= s >> 27;
                return static_cast<uint32_t>(s * 0x2545F4914F6CDD1DULL >> 32);
            }
            uint32_t next(uint32_t max) { return max ? next() % max : 0; }
        };
        for (auto [ip, mp] : std::vector<std::pair<int, int>>{{90, 5}, {50, 25}}) {
            FastRng rng;
            hft::OrderBook ob(1'000'010, 1'000'010, 0, 5000);
            hft::OrderId next_id = 1;
            size_t inserts = 0, matches = 0, cancels = 0, cancel_misses = 0;
            for (uint64_t n = 0; n < 100'000; ++n) {
                uint32_t roll = rng.next(100);
                if (static_cast<int>(roll) < ip) {
                    ++inserts;
                    BVERIFY(ob.add_order(next_id++, hft::OrderType::Limit, 1000 + rng.next(200), 10, hft::Side::Sell,
                                         [](const hft::Trade&) noexcept {}) == hft::RejectReason::Accepted,
                            "workload-mix: insert not accepted");
                } else if (static_cast<int>(roll) < ip + mp) {
                    ++matches;
                    BVERIFY(ob.add_order(next_id++, hft::OrderType::Limit, 1200, 10, hft::Side::Buy,
                                         [](const hft::Trade&) noexcept {}) == hft::RejectReason::Accepted,
                            "workload-mix: match branch not accepted");
                } else {
                    if (ob.cancel_order(1 + rng.next(static_cast<uint32_t>(next_id - 1))) ==
                        hft::RejectReason::Accepted)
                        ++cancels;
                    else
                        ++cancel_misses;
                }
            }
            BVERIFY(inserts + matches + cancels + cancel_misses == 100'000, "workload-mix: op accounting broken");
        }
    }
}

const bool g_bench_verified = [] {
    verify_bench_scenarios();
    return true;
}();

}  // namespace

BENCHMARK_MAIN();
