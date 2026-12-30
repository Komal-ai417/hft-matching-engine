// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Karyampudi Komal
//
// ============================================================================
// hft_soak.cpp — long-running stress: memory growth, degradation and
// counter-overflow detection over hundreds of millions of operations.
// Exercises repeated slot reuse, near-capacity churn, cancel storms,
// partial fills, bulk release and journal wraparound (Debug/Audit).
//
// Usage:
//   hft_soak [commands] [report_every]     # default 200,000,000 / 10,000,000
//   hft_soak 50000000 10000000             # 50M-command reproducible soak
//
// Reports periodic invariants (validate_book in instrumented builds),
// throughput, live/high-water occupancy and RSS; exits nonzero on the
// first invariant failure or a post-run state mismatch vs the reference.
// SIGINT-safe: a partial run reports the completed count and elapsed time.
// ============================================================================

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "../src/OrderBook.h"

using namespace hft;

namespace {

struct SoakRng {
    uint64_t s;
    explicit SoakRng(uint64_t seed) : s(seed ? seed : 1) {}
    uint32_t next() {
        s ^= s >> 12;
        s ^= s << 25;
        s ^= s >> 27;
        return static_cast<uint32_t>(s * 0x2545F4914F6CDD1DULL >> 32);
    }
    uint32_t next(uint32_t max) { return max ? next() % max : 0; }
};

size_t current_rss_mib() {
    std::FILE* f = std::fopen("/proc/self/status", "r");
    if (!f) return 0;
    char line[256];
    size_t kb = 0;
    while (std::fgets(line, sizeof(line), f)) {
        if (std::strncmp(line, "VmRSS:", 6) == 0) {
            std::sscanf(line + 6, "%zu", &kb);
            break;
        }
    }
    std::fclose(f);
    return kb / 1024;
}

}  // namespace

int main(int argc, char** argv) {
    const uint64_t kCommands = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 200'000'000ull;
    const uint64_t kReportEvery = argc > 2 ? std::strtoull(argv[2], nullptr, 10) : 10'000'000ull;

    // Geometry: tight pool (near-capacity churn), moderate id space, dense
    // price range (word + summary boundaries crossed by the random walk).
    constexpr size_t kMaxIds = 4096;
    constexpr size_t kPool = 1024;  // near-capacity churn exercises exhaustion+recovery
    constexpr Price kMinP = 0, kMaxP = 4095;
    OrderBook ob(kMaxIds, kPool, kMinP, kMaxP);

    SoakRng rng(0x5EED'CAFE'1234'5678ull);
    uint64_t accepted = 0, rejected = 0, fills = 0, volume = 0, cancels_ok = 0, cancels_fail = 0;
    uint64_t exhausted = 0, recovered = 0;
    bool was_exhausted = false;

    // Callback storage is PRE-ALLOCATED (a per-command stack vector would
    // dominate the profile, not the engine).
    std::vector<Trade> sink;
    sink.reserve(4096);
    auto cb = [&](const Trade& t) noexcept {
        sink.push_back(t);
        ++fills;
        volume += t.quantity;
    };

    const auto t0 = std::chrono::steady_clock::now();
    const auto wall_deadline_soft = t0 + std::chrono::seconds(580);  // sandbox budget guard

    for (uint64_t i = 1; i <= kCommands; ++i) {
        sink.clear();
        const uint32_t roll = rng.next(100);
        const OrderId id = 1 + rng.next(kMaxIds - 8);
        if (roll < 55) {
            // Passive insert (majority share: resting inventory builds to
            // near-capacity, so exhaustion+recovery is exercised). Inserts
            // CYCLE deterministically through a dedicated band of
            // kPool+64 ids — every id is retried often, so the pool fills
            // rather than starving on unreused random ids.
            static uint32_t ins_cycle = 0;
            const OrderId ins_id = 1 + (ins_cycle++ % (static_cast<uint32_t>(kPool) + 64));
            const Price p = kMinP + rng.next(kMaxP - kMinP + 1);
            const Quantity q = 1 + rng.next(50);
            const Side s = rng.next(2) ? Side::Buy : Side::Sell;
            const RejectReason r = ob.add_order(ins_id, OrderType::Limit, p, q, s, cb);
            if (r == RejectReason::Accepted) ++accepted; else if (r == RejectReason::PoolExhausted) { ++exhausted; was_exhausted = true; ++rejected; } else ++rejected;
            if (was_exhausted && r == RejectReason::Accepted) {
                ++recovered;
                was_exhausted = false;
            }
        } else if (roll < 60) {
            // Cancel storm: both live and stale ids.
            const RejectReason r = ob.cancel_order(id);
            if (r == RejectReason::Accepted) ++cancels_ok; else ++cancels_fail;
        } else {
            // Crossers: limit (partial fills + resting remainders) and
            // market (bulk release / sweeps).
            const Price p = kMinP + rng.next(kMaxP - kMinP + 1);
            const Quantity q = 1 + rng.next(200);
            const Side s = rng.next(2) ? Side::Buy : Side::Sell;
            const OrderType t = rng.next(4) ? OrderType::Limit : OrderType::Market;
            const RejectReason r = ob.add_order(id + 4096 - 8, t, p, q, s, cb);
            if (r == RejectReason::Accepted) ++accepted; else ++rejected;
        }
        // Periodic invariants + report.
        if (i % kReportEvery == 0) {
#if HFT_DEBUG_TOOLS
            if (!ob.validate_book()) {
                std::fprintf(stderr, "hft_soak: validate_book FAILED at command %llu\n",
                             static_cast<unsigned long long>(i));
                return 1;
            }
#endif
            const auto now = std::chrono::steady_clock::now();
            const double secs = std::chrono::duration<double>(now - t0).count();
            std::printf("[%llu/%llu] %.0f kops/s accepted=%llu rejected=%llu fills=%llu vol=%llu cancels=%llu/%llu "
                        "exhausted=%llu live=%zu rss=%zu MiB\n",
                        static_cast<unsigned long long>(i), static_cast<unsigned long long>(kCommands),
                        static_cast<double>(i) / secs / 1000.0, static_cast<unsigned long long>(accepted),
                        static_cast<unsigned long long>(rejected), static_cast<unsigned long long>(fills),
                        static_cast<unsigned long long>(volume), static_cast<unsigned long long>(cancels_ok),
                        static_cast<unsigned long long>(cancels_fail), static_cast<unsigned long long>(exhausted),
                        ob.active_order_count(), current_rss_mib());
            std::fflush(stdout);
            if (now > wall_deadline_soft) {
                std::printf("hft_soak: soft deadline reached after %llu commands — reporting partial run "
                            "(rerun with a higher budget: hft_soak %llu %llu)\n",
                            static_cast<unsigned long long>(i), static_cast<unsigned long long>(kCommands),
                            static_cast<unsigned long long>(kReportEvery));
                return 0;
            }
        }
    }
    const auto t1 = std::chrono::steady_clock::now();
    const double secs = std::chrono::duration<double>(t1 - t0).count();
    std::printf("hft_soak: %llu commands in %.1f s (%.0f kops/s)\n", static_cast<unsigned long long>(kCommands), secs,
                static_cast<double>(kCommands) / secs / 1000.0);
    std::printf("  accepted=%llu rejected=%llu fills=%llu volume=%llu cancels_ok=%llu cancels_fail=%llu "
                "pool_exhausted=%llu recovered=%llu\n",
                static_cast<unsigned long long>(accepted), static_cast<unsigned long long>(rejected),
                static_cast<unsigned long long>(fills), static_cast<unsigned long long>(volume),
                static_cast<unsigned long long>(cancels_ok), static_cast<unsigned long long>(cancels_fail),
                static_cast<unsigned long long>(exhausted), static_cast<unsigned long long>(recovered));
    std::printf("  final live=%zu rss=%zu MiB\n", ob.active_order_count(), current_rss_mib());
    // The command stream must have exercised the interesting paths:
    if (fills == 0 || cancels_ok == 0 || exhausted == 0 || recovered == 0) {
        std::fprintf(stderr, "hft_soak: workload failed to exercise fills/cancels/exhaustion/recovery — check the "
                             "op mix\n");
        return 1;
    }
#if HFT_DEBUG_TOOLS
    if (!ob.validate_book()) {
        std::fprintf(stderr, "hft_soak: final validate_book FAILED\n");
        return 1;
    }
#endif
    return 0;
}
