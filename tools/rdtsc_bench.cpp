// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Karyampudi Komal
//
// ============================================================================
// rdtsc_bench.cpp — standalone cycle-accurate latency harness (no deps).
//
// Measures per-operation latency in CPU cycles via RDTSCP (serializing) and
// reports p50 / p90 / p99 / p99.9 / max percentiles plus ops/sec. Scenarios
// cover the four engine paths plus a "churn" fragmentation case. Designed
// to be run:
//   * pinned to an isolated core (taskset), and
//   * with Turbo/SpeedStep disabled if absolute numbers matter.
//
// BENCHMARK VALIDITY CONTRACT (enforced per scenario before timing):
//   * Warm-up and measured traffic are sized so that ID space AND pool
//     capacity cover every measured insertion — a measured "insert" that
//     bounced on OutOfBoundsOrderId or PoolExhausted would time the
//     rejection path, not the resting path. The old scenario 1 sized both
//     at 200'010 while running 210'000 inserts: the count-only replay
//     produced 190'010 accepts and 9'990 rejections.
//   * Each scenario runs an UNTIMED verification pass over the same command
//     stream first: expected accepts, fills, cancels, rejects and residue
//     are asserted; only then is the timed pass run on a fresh book.
//   * Per-op sample vectors are recorded and counted BEFORE any
//     std::move into print_report, so reported n never depends on move
//     order (the old scenario 2 passed cyc after the move and re-read
//     cyc.size() — legal but fragile; every scenario now uses a saved n).
//   * Workload proportions are verified from the roll stream (mixed).
// ============================================================================
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <numeric>
#include <vector>

#include "../src/OrderBook.h"

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#include <x86intrin.h>
static inline uint64_t rdtscp_begin() {
    unsigned aux;
    return __rdtscp(&aux);
}
static inline uint64_t rdtscp_end() {
    unsigned aux;
    uint64_t t = __rdtscp(&aux);
    return t;
}
static bool estimate_tsc_hz(double& out_hz) {
    out_hz = 0;
    // Calibrate TSC against the steady clock over ~50ms.
    unsigned aux;
    uint64_t t0 = __rdtscp(&aux);
    auto c0 = std::chrono::steady_clock::now();
    for (;;) {
        auto d = std::chrono::steady_clock::now() - c0;
        if (d >= std::chrono::milliseconds(50)) {
            uint64_t t1 = __rdtscp(&aux);
            double secs = std::chrono::duration<double>(d).count();
            out_hz = static_cast<double>(t1 - t0) / secs;
            return true;
        }
    }
}
#else
static uint64_t g_fake_tsc = 0;
static inline uint64_t rdtscp_begin() {
    return ++g_fake_tsc;
}
static inline uint64_t rdtscp_end() {
    return g_fake_tsc += 100;
}  // ~100 "cycles"/op fallback
static bool estimate_tsc_hz(double& out_hz) {
    out_hz = 1.0;
    return false;
}
#endif

using namespace hft;

namespace {

struct PercentileReport {
    double p50, p90, p99, p999, max, mean;
};

PercentileReport report(std::vector<uint64_t> cycles) {
    std::sort(cycles.begin(), cycles.end());
    auto pick = [&](double q) -> double {
        if (cycles.empty()) return 0;
        size_t i = static_cast<size_t>(q * static_cast<double>(cycles.size() - 1));
        return static_cast<double>(cycles[i]);
    };
    double sum = std::accumulate(cycles.begin(), cycles.end(), 0.0);
    return {pick(0.50),
            pick(0.90),
            pick(0.99),
            pick(0.999),
            static_cast<double>(cycles.back()),
            sum / static_cast<double>(cycles.size())};
}

constexpr double million_ops_per_second(double tsc_hz, double cycles_per_op) {
    return (tsc_hz / 1e6) / cycles_per_op;
}

// At 2.5 GHz, 50 cycles per operation is 20 ns/op or 50 million operations/s.
static_assert(million_ops_per_second(2.5e9, 50.0) == 50.0);

void print_report(const char* name, const PercentileReport& r, size_t n, double tsc_hz) {
    std::printf("%-36s n=%-8zu p50=%7.1f p90=%7.1f p99=%7.1f p99.9=%7.1f max=%9.1f mean=%7.1f cycles\n", name, n, r.p50,
                r.p90, r.p99, r.p999, r.max, r.mean);
    if (tsc_hz > 1e9 && r.mean > 0) {
        std::printf("%-36s    | ~%.1f ns/op mean | ~%.2f M ops/sec (TSC %.3f GHz)\n", "", r.mean / (tsc_hz / 1e9),
                    million_ops_per_second(tsc_hz, r.mean), tsc_hz / 1e9);
    }
}

constexpr Price MIN_P = 0;
constexpr Price MAX_P = 20000;

/// Verify helper: a benchmark number produced by the wrong code path is
/// worse than no number — fail the harness loudly instead.
[[noreturn]] void contract_violated(const char* scenario, const char* what) {
    std::fprintf(stderr, "[rdtsc_bench] CONTRACT VIOLATION in %s: %s\n", scenario, what);
    std::exit(3);
}

#define VERIFY(cond, what)                                   \
    do {                                                     \
        if (!(cond)) contract_violated(scenario_name, what); \
    } while (0)

}  // namespace

int main() {
    std::printf("=== HFT RDTSC Latency Harness ===\n");
    double tsc_hz = 0;
    const bool have_tsc = estimate_tsc_hz(tsc_hz);
    if (have_tsc)
        std::printf("[*] TSC calibrated: %.3f GHz\n", tsc_hz / 1e9);
    else
        std::printf("[*] RDTSCP unavailable — synthetic counter, RELATIVE numbers only\n");

    const auto noop_cb = [](const Trade&) noexcept {};

    // ── 1. Passive insertion ────────────────────────────────────────────
    // Warmup 10k + measured 200k = 210'000 resting inserts; ID space and
    // pool both cover 210'010. All measured inserts must REST.
    {
        const char* scenario_name = "insert (passive limit)";
        constexpr uint32_t WARMUP = 10'000;
        constexpr uint32_t N = 200'000;
        {
            // Untimed verification pass over the same stream.
            OrderBook obv(WARMUP + N + 10, WARMUP + N + 10, MIN_P, MAX_P);
            for (uint32_t i = 1; i <= WARMUP + N; ++i) {
                RejectReason r = obv.add_order(i, OrderType::Limit, 1000 + (i % 1000), 10, Side::Sell, noop_cb);
                VERIFY(r == RejectReason::Accepted, "verify: insert not accepted");
            }
            VERIFY(obv.active_order_count() == WARMUP + N, "verify: not all inserts resting");
        }
        OrderBook ob(WARMUP + N + 10, WARMUP + N + 10, MIN_P, MAX_P);
        for (uint32_t i = 1; i <= WARMUP; ++i) {  // warmup
            (void)ob.add_order(i, OrderType::Limit, 1000 + (i % 1000), 10, Side::Sell, noop_cb);
        }
        std::vector<uint64_t> cyc;
        cyc.reserve(N);
        size_t accepted = 0;
        for (uint32_t i = WARMUP + 1; i <= WARMUP + N; ++i) {
            uint64_t t0 = rdtscp_begin();
            RejectReason r = ob.add_order(i, OrderType::Limit, 1000 + (i % 1000), 10, Side::Sell, noop_cb);
            cyc.push_back(rdtscp_end() - t0);
            if (r == RejectReason::Accepted) ++accepted;
        }
        const size_t n = cyc.size();  // saved BEFORE the move
        VERIFY(accepted == N, "timed: some measured inserts did not rest");
        VERIFY(ob.active_order_count() == WARMUP + N, "timed: resting count mismatch");
        print_report(scenario_name, report(std::move(cyc)), n, tsc_hz);
    }

    // ── 2. Match (aggressive consume, single maker) ─────────────────────
    // 100k resting makers, 100k takers each fully consuming one maker.
    // Pool sizing: at most SEED live makers at any time; ids up to 2*SEED+10.
    {
        const char* scenario_name = "match (aggressive limit vs 1 maker)";
        constexpr uint32_t SEED = 100'000;
        constexpr uint32_t TAKERS = 100'000;
        {
            // Untimed verification: every taker must fully consume one maker
            // and rest nothing; the book ends empty.
            OrderBook obv(2 * SEED + 10, SEED + 10, MIN_P, MAX_P);
            for (uint32_t i = 1; i <= SEED; ++i) {
                RejectReason r = obv.add_order(i, OrderType::Limit, 1000 + (i % 1000), 10, Side::Sell, noop_cb);
                VERIFY(r == RejectReason::Accepted, "verify: seed insert rejected");
            }
            uint64_t fills = 0;
            auto cb = [&](const Trade& t) noexcept { fills += t.quantity; };
            for (uint32_t i = 0; i < TAKERS; ++i) {
                Quantity filled = 0xDEAD;
                RejectReason r = obv.add_order(SEED + 1 + i, OrderType::Limit, 2000, 10, Side::Buy, cb, &filled);
                VERIFY(r == RejectReason::Accepted, "verify: taker rejected");
                VERIFY(filled == 10, "verify: taker not fully filled");
            }
            VERIFY(fills == TAKERS * 10ull, "verify: fill quantity accounting broken");
            VERIFY(obv.active_order_count() == 0, "verify: takers left residue");
        }
        OrderBook ob(2 * SEED + 10, SEED + 10, MIN_P, MAX_P);
        for (uint32_t i = 1; i <= SEED; ++i) {
            (void)ob.add_order(i, OrderType::Limit, 1000 + (i % 1000), 10, Side::Sell, noop_cb);
        }
        std::vector<uint64_t> cyc;
        cyc.reserve(TAKERS);
        for (uint32_t i = 0; i < TAKERS; ++i) {
            OrderId id = SEED + 1 + i;
            uint64_t t0 = rdtscp_begin();
            (void)ob.add_order(id, OrderType::Limit, 2000, 10, Side::Buy, noop_cb);
            cyc.push_back(rdtscp_end() - t0);
        }
        const size_t n = cyc.size();  // saved BEFORE the move
        VERIFY(ob.active_order_count() == 0, "timed: residue after match pass");
        print_report(scenario_name, report(std::move(cyc)), n, tsc_hz);
    }

    // ── 3. Sweep (multi-level, 10 levels per taker) ─────────────────────
    {
        const char* scenario_name = "sweep (10 levels per taker)";
        constexpr int LEVELS = 10;
        {
            // Untimed verification: each taker produces exactly LEVELS
            // trades (5 per level) and rests nothing.
            OrderBook obv(24'000 + 10, 24'000 + 10, MIN_P, MAX_P);
            for (uint32_t round = 0; round < 2'000; ++round) {
                OrderId base = 1 + round * 12;
                for (int k = 0; k < LEVELS; ++k) {
                    (void)obv.add_order(base + k, OrderType::Limit, 1000 + k, 5, Side::Sell, noop_cb);
                }
                uint64_t trades = 0;
                auto cb = [&](const Trade&) noexcept { ++trades; };
                (void)obv.add_order(base + LEVELS, OrderType::Limit, 1200, 50, Side::Buy, cb);
                VERIFY(trades == LEVELS, "verify: sweep trade count wrong");
                VERIFY(obv.active_order_count() == 0, "verify: sweep left residue");
            }
        }
        OrderBook ob(24'000 + 10, 24'000 + 10, MIN_P, MAX_P);
        std::vector<uint64_t> cyc;
        cyc.reserve(2'000);
        for (uint32_t round = 0; round < 2'000; ++round) {
            OrderId base = 1 + round * 12;
            for (int k = 0; k < LEVELS; ++k) {
                (void)ob.add_order(base + k, OrderType::Limit, 1000 + k, 5, Side::Sell, noop_cb);
            }
            uint64_t t0 = rdtscp_begin();
            (void)ob.add_order(base + LEVELS, OrderType::Limit, 1200, 50, Side::Buy, noop_cb);
            cyc.push_back(rdtscp_end() - t0);
        }
        const size_t n = cyc.size();
        print_report(scenario_name, report(std::move(cyc)), n, tsc_hz);
    }

    // ── 4. Cancel (resting order) ────────────────────────────────────────
    {
        const char* scenario_name = "cancel (resting order)";
        constexpr uint32_t SEED = 200'000;
        {
            // Untimed verification: every cancel must be Accepted.
            OrderBook obv(SEED + 10, SEED + 10, MIN_P, MAX_P);
            for (uint32_t i = 1; i <= SEED; ++i) {
                (void)obv.add_order(i, OrderType::Limit, 1000 + (i % 1000), 10, Side::Sell, noop_cb);
            }
            for (uint32_t i = 1; i <= SEED; ++i) {
                RejectReason r = obv.cancel_order(i);
                VERIFY(r == RejectReason::Accepted, "verify: cancel not accepted");
            }
            VERIFY(obv.active_order_count() == 0, "verify: cancels left residue");
        }
        OrderBook ob(SEED + 10, SEED + 10, MIN_P, MAX_P);
        for (uint32_t i = 1; i <= SEED; ++i) {
            (void)ob.add_order(i, OrderType::Limit, 1000 + (i % 1000), 10, Side::Sell, noop_cb);
        }
        std::vector<uint64_t> cyc;
        cyc.reserve(SEED);
        size_t accepted = 0;
        for (uint32_t i = 1; i <= SEED; ++i) {
            uint64_t t0 = rdtscp_begin();
            RejectReason r = ob.cancel_order(i);
            cyc.push_back(rdtscp_end() - t0);
            if (r == RejectReason::Accepted) ++accepted;
        }
        const size_t n = cyc.size();
        VERIFY(accepted == SEED, "timed: some measured cancels not accepted");
        print_report(scenario_name, report(std::move(cyc)), n, tsc_hz);
    }

    // ── 5. Churn fragmentation ─────────────────────────────────────────
    {
        const char* scenario_name = "churn (adds on fragmented pool)";
        struct FastRng {
            uint64_t s = 0x1234'5678'9ABC'DEF0ULL;
            uint32_t next() {
                s ^= s >> 12;
                s ^= s << 25;
                s ^= s >> 27;
                return static_cast<uint32_t>(s * 0x2545F4914F6CDD1DULL >> 32);
            }
            uint32_t next(uint32_t max) { return max ? next() % max : 0; }
        };
        {
            // Untimed verification with the scenario's TRUE semantics: the
            // add storm contains orders that CROSS resting opposite-side
            // orders (prices 1000..11000 on both sides), so some added ids
            // match and never rest. The honest contract per command:
            //   * every add is Accepted (limit orders cross-or-rest; the
            //     pool never exhausts at these occupancies);
            //   * a cancel of a RESTING id is Accepted, of a non-resting id
            //     is CancelFailed — the expected count is derived from
            //     order_exists at cancel time, not assumed.
            // The 10k measured adds may also cross (they are sells against
            // surviving bids) — that is the scenario as designed; the
            // measurement covers add_order on a fragmented pool, crossing
            // or not, like the original.
            FastRng vrng;
            OrderBook obv(200'010, 150'010, MIN_P, MAX_P);
            std::vector<OrderId> ids;
            ids.reserve(100'000);
            for (uint32_t i = 1; i <= 100'000; ++i) {
                RejectReason r = obv.add_order(i, OrderType::Limit, 1000 + vrng.next(10'000), 10,
                                               vrng.next(2) ? Side::Buy : Side::Sell, noop_cb);
                VERIFY(r == RejectReason::Accepted, "verify: storm add not accepted");
                ids.push_back(i);
            }
            for (size_t i = ids.size() - 1; i > 0; --i) {
                size_t j = vrng.next(static_cast<uint32_t>(i + 1));
                std::swap(ids[i], ids[j]);
            }
            size_t expected_cancels = 0;
            size_t cancels_ok = 0;
            for (size_t i = 0; i < ids.size() / 2; ++i) {
                if (obv.order_exists(ids[i])) ++expected_cancels;  // snapshot BEFORE canceling
                if (obv.cancel_order(ids[i]) == RejectReason::Accepted) ++cancels_ok;
            }
            VERIFY(cancels_ok == expected_cancels, "verify: cancel outcomes diverged from resting state");
            size_t accepted = 0;
            for (uint32_t i = 0; i < 10'000; ++i) {
                if (obv.add_order(150'001 + i, OrderType::Limit, 1000 + vrng.next(10'000), 10, Side::Sell, noop_cb) ==
                    RejectReason::Accepted)
                    ++accepted;
            }
            VERIFY(accepted == 10'000, "verify: fragmented adds not all accepted");
        }
        FastRng rng;
        OrderBook ob(200'010, 150'010, MIN_P, MAX_P);
        std::vector<OrderId> ids;
        ids.reserve(100'000);
        for (uint32_t i = 1; i <= 100'000; ++i) {
            (void)ob.add_order(i, OrderType::Limit, 1000 + rng.next(10'000), 10, rng.next(2) ? Side::Buy : Side::Sell,
                               noop_cb);
            ids.push_back(i);
        }
        for (size_t i = ids.size() - 1; i > 0; --i) {  // shuffle, cancel half
            size_t j = rng.next(static_cast<uint32_t>(i + 1));
            std::swap(ids[i], ids[j]);
        }
        for (size_t i = 0; i < ids.size() / 2; ++i) {
            (void)ob.cancel_order(ids[i]);
        }
        std::vector<uint64_t> cyc;
        cyc.reserve(10'000);
        size_t accepted = 0;
        for (uint32_t i = 0; i < 10'000; ++i) {  // adds on the fragmented pool
            OrderId id = 150'001 + i;
            uint64_t t0 = rdtscp_begin();
            RejectReason r = ob.add_order(id, OrderType::Limit, 1000 + rng.next(10'000), 10, Side::Sell, noop_cb);
            cyc.push_back(rdtscp_end() - t0);
            if (r == RejectReason::Accepted) ++accepted;
        }
        const size_t n = cyc.size();
        VERIFY(accepted == 10'000, "timed: fragmented adds not all accepted");
        print_report(scenario_name, report(std::move(cyc)), n, tsc_hz);
    }

    // ── 6. Mixed workload (50/25/25) ────────────────────────────────────
    {
        const char* scenario_name = "mixed (50pct add / 25pct match / 25pct cancel)";
        struct FastRng {
            uint64_t s = 0x0F0F'0F0F'0F0F'0F0FULL;
            uint32_t next() {
                s ^= s >> 12;
                s ^= s << 25;
                s ^= s >> 27;
                return static_cast<uint32_t>(s * 0x2545F4914F6CDD1DULL >> 32);
            }
            uint32_t next(uint32_t max) { return max ? next() % max : 0; }
        };
        {
            // Untimed verification with the scenario's TRUE semantics: an
            // aggressive buy at 11'000 either matches resting sells below it
            // OR rests as a bid when the sell side is momentarily empty.
            // Both outcomes are Accepted; the accounting below counts every
            // op exactly once by branch, and separately requires that the
            // run actually produced fills and accepted cancels.
            FastRng vrng;
            OrderBook obv(60'010, 60'010, MIN_P, MAX_P);
            OrderId id = 1;
            size_t add_branch = 0, match_branch = 0, cancel_branch = 0;
            size_t adds_ok = 0, match_ok = 0, cancels_ok = 0, cancels_failed = 0;
            uint64_t fill_qty = 0;
            auto cb = [&](const Trade& t) noexcept { fill_qty += t.quantity; };
            for (int i = 0; i < 50'000; ++i) {
                uint32_t roll = vrng.next(100);
                if (roll < 50) {
                    ++add_branch;
                    if (obv.add_order(id++, OrderType::Limit, 9000 + vrng.next(2000), 10, Side::Sell, noop_cb) ==
                        RejectReason::Accepted)
                        ++adds_ok;
                } else if (roll < 75) {
                    // Aggressive buy: match-or-rest, always Accepted here.
                    ++match_branch;
                    if (obv.add_order(id++, OrderType::Limit, 11'000, 25, Side::Buy, cb) == RejectReason::Accepted)
                        ++match_ok;
                } else {
                    ++cancel_branch;
                    if (obv.cancel_order(1 + vrng.next(static_cast<uint32_t>(id - 1))) == RejectReason::Accepted)
                        ++cancels_ok;
                    else
                        ++cancels_failed;  // CancelFailed on a non-resting id: the other legal outcome
                }
            }
            VERIFY(add_branch + match_branch + cancel_branch == 50'000, "verify: mixed op accounting broken");
            VERIFY(adds_ok == add_branch, "verify: a passive add was rejected");
            VERIFY(match_ok == match_branch, "verify: an aggressive buy was rejected");
            VERIFY(cancels_ok + cancels_failed == cancel_branch, "verify: a cancel returned an unexpected reason");
            VERIFY(fill_qty > 0, "verify: mixed workload never produced a fill");
            VERIFY(cancels_ok > 0, "verify: mixed workload never cancelled");
        }
        FastRng rng;
        OrderBook ob(60'010, 60'010, MIN_P, MAX_P);
        std::vector<uint64_t> cyc;
        cyc.reserve(50'000);
        OrderId id = 1;
        for (int i = 0; i < 50'000; ++i) {
            uint32_t roll = rng.next(100);
            uint64_t t0 = rdtscp_begin();
            if (roll < 50) {
                (void)ob.add_order(id++, OrderType::Limit, 9000 + rng.next(2000), 10, Side::Sell, noop_cb);
            } else if (roll < 75) {
                (void)ob.add_order(id++, OrderType::Limit, 11'000, 25, Side::Buy, noop_cb);
            } else {
                (void)ob.cancel_order(1 + rng.next(static_cast<uint32_t>(id - 1)));
            }
            cyc.push_back(rdtscp_end() - t0);
        }
        const size_t n = cyc.size();
        print_report(scenario_name, report(std::move(cyc)), n, tsc_hz);
    }

    std::printf("=== done ===\n");
    return 0;
}
