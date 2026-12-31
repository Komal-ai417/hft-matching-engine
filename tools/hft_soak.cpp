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
// throughput, occupancy and RSS. An incomplete run or missing coverage fails.
// ============================================================================

#include <charconv>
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
    uint64_t kCommands = 200'000'000, kReportEvery = 10'000'000;
    auto parse = [](const char* arg, uint64_t& v) {
        const auto* end = arg + std::strlen(arg);
        const auto result = std::from_chars(arg, end, v);
        return result.ec == std::errc{} && result.ptr == end && v > 0 && v < UINT64_MAX;
    };
    if (argc > 3 || (argc > 1 && !parse(argv[1], kCommands)) || (argc > 2 && !parse(argv[2], kReportEvery))) {
        std::fprintf(stderr, "usage: hft_soak [positive commands] [positive report interval]\n");
        return 2;
    }

    // Geometry: tight pool (near-capacity churn), moderate id space, dense
    // price range (word + summary boundaries crossed by the random walk).
    constexpr size_t kMaxIds = 4096;
    constexpr size_t kPool = 1024;  // near-capacity churn exercises exhaustion+recovery
    constexpr Price kMinP = 0, kMaxP = 4095;
    constexpr OrderId kPassiveIds = 2 * kPool;
    static_assert(kMaxIds > kPassiveIds);
    OrderBook ob(kMaxIds, kPool, kMinP, kMaxP);

    SoakRng rng(0x5EED'CAFE'1234'5678ull);
    uint64_t accepted = 0, rejected = 0, fills = 0, volume = 0, cancels_ok = 0, cancels_fail = 0;
    uint64_t exhausted = 0, recovered = 0;
    bool was_exhausted = false;
    uint64_t market_fills = 0, limit_fills = 0, crossers = 0, bad_ids = 0;
    size_t peak = 0;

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
        if (roll < 55) {
            // Keep resting buys and sells on their own side of the spread.
            static uint32_t ins_cycle = 0;
            const OrderId ins_id = 1 + (ins_cycle++ % kPassiveIds);
            const Side side = rng.next(2) ? Side::Buy : Side::Sell;
            const Price p = rng.next(2048) + (side == Side::Sell ? 2048 : 0);
            const auto r = ob.add_order(ins_id, OrderType::Limit, p, 1 + rng.next(50), side, cb);
            if (r == RejectReason::Accepted) {
                ++accepted;
                if (was_exhausted && ob.order_exists(ins_id)) {
                    ++recovered;
                    was_exhausted = false;
                }
            } else {
                ++rejected;
                if (r == RejectReason::PoolExhausted) {
                    ++exhausted;
                    was_exhausted = true;
                }
                if (r == RejectReason::OutOfBoundsOrderId) ++bad_ids;
            }
        } else if (roll < 60) {
            const RejectReason r = ob.cancel_order(1 + rng.next(kMaxIds));
            if (r == RejectReason::Accepted)
                ++cancels_ok;
            else
                ++cancels_fail;
        } else {
            ++crossers;
            const OrderId id = kPassiveIds + 1 + rng.next(kMaxIds - kPassiveIds);
            const Side side = rng.next(2) ? Side::Buy : Side::Sell;
            const OrderType type = rng.next(4) ? OrderType::Limit : OrderType::Market;
            const Price p = side == Side::Buy ? kMaxP : kMinP;
            // Most orders consume part of a level. Occasional sweeps
            // span several makers and exercise bulk release.
            const Quantity q = 1 + rng.next(rng.next(32) == 0 ? 200 : 22);
            const auto r = ob.add_order(id, type, p, q, side, cb);
            if (r == RejectReason::Accepted)
                ++accepted;
            else
                ++rejected;
            if (r == RejectReason::OutOfBoundsOrderId) ++bad_ids;
            if (!sink.empty()) ++(type == OrderType::Market ? market_fills : limit_fills);
        }
        peak = std::max(peak, ob.active_order_count());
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
            std::printf(
                "[%llu/%llu] %.0f kops/s accepted=%llu rejected=%llu fills=%llu vol=%llu cancels=%llu/%llu "
                "exhausted=%llu live=%zu rss=%zu MiB\n",
                static_cast<unsigned long long>(i), static_cast<unsigned long long>(kCommands),
                static_cast<double>(i) / secs / 1000.0, static_cast<unsigned long long>(accepted),
                static_cast<unsigned long long>(rejected), static_cast<unsigned long long>(fills),
                static_cast<unsigned long long>(volume), static_cast<unsigned long long>(cancels_ok),
                static_cast<unsigned long long>(cancels_fail), static_cast<unsigned long long>(exhausted),
                ob.active_order_count(), current_rss_mib());
            std::fflush(stdout);
            if (now > wall_deadline_soft) {
                std::printf(
                    "hft_soak: soft deadline reached after %llu commands — reporting partial run "
                    "(rerun with a higher budget: hft_soak %llu %llu)\n",
                    static_cast<unsigned long long>(i), static_cast<unsigned long long>(kCommands),
                    static_cast<unsigned long long>(kReportEvery));
                return 1;
            }
        }
    }
    const auto t1 = std::chrono::steady_clock::now();
    const double secs = std::chrono::duration<double>(t1 - t0).count();
    std::printf("hft_soak: %llu commands in %.1f s (%.0f kops/s)\n", static_cast<unsigned long long>(kCommands), secs,
                static_cast<double>(kCommands) / secs / 1000.0);
    std::printf(
        "  accepted=%llu rejected=%llu fills=%llu volume=%llu cancels_ok=%llu cancels_fail=%llu "
        "pool_exhausted=%llu recovered=%llu\n",
        static_cast<unsigned long long>(accepted), static_cast<unsigned long long>(rejected),
        static_cast<unsigned long long>(fills), static_cast<unsigned long long>(volume),
        static_cast<unsigned long long>(cancels_ok), static_cast<unsigned long long>(cancels_fail),
        static_cast<unsigned long long>(exhausted), static_cast<unsigned long long>(recovered));
    std::printf("  final live=%zu rss=%zu MiB\n", ob.active_order_count(), current_rss_mib());
    // The command stream must have exercised the interesting paths:
    std::printf("  crossers=%llu filled_markets=%llu filled_limits=%llu invalid_ids=%llu peak=%zu\n",
                static_cast<unsigned long long>(crossers), static_cast<unsigned long long>(market_fills),
                static_cast<unsigned long long>(limit_fills), static_cast<unsigned long long>(bad_ids), peak);
    if (bad_ids || !market_fills || !limit_fills || fills == 0 || cancels_ok == 0 || exhausted == 0 || recovered == 0) {
        std::fprintf(stderr,
                     "hft_soak: workload failed to exercise fills/cancels/exhaustion/recovery — check the "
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
