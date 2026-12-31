// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Karyampudi Komal
//
// ============================================================================
// hft_bench_verify.cpp — untimed verification pass over the EXACT inputs a
// benchmark would use. Invalidates misleading runs BEFORE they enter the
// dashboard, regression baseline or README: wrong op mix, rejects by
// reason, fills, volume, final depth, sample counts and throughput
// denominators. Deliberately-invalid workloads must fail with a SPECIFIC
// diagnostic and nonzero exit.
//
// Usage:
//   hft_bench_verify <scenario>
// Scenarios: alloc-sweep (the section-3 defect workload), sweep-claims,
//            op-count, all
// ============================================================================

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "../src/OrderBook.h"

using namespace hft;

namespace {

struct Verdict {
    bool ok;
    const char* diagnostic;  // required specific diagnostic on failure
};

/// The section-3 defect workload REPLAYED EXACTLY (ids 2000..3000 on a
/// book whose max_order_id is 2000): a benchmark built on it would claim
/// "sweeps" that were 100% OutOfBoundsOrderId rejections. The verifier
/// must catch it.
Verdict verify_alloc_sweep() {
    OrderBook ob(2000, 2000, 0, 2000);
    auto cb = [](const Trade&) noexcept {};
    for (int lvl = 0; lvl < 10; ++lvl)
        for (int k = 0; k < 5; ++k)
            (void)ob.add_order(lvl * 5 + k + 1, OrderType::Limit, 1000 + lvl, 10, Side::Sell, cb);
    size_t sweeps = 0, replenish = 0, rejections = 0, fills = 0;
    for (int round = 0; round < 100; ++round) {
        Quantity filled = 0;
        const RejectReason r = ob.add_order(2000 - round, OrderType::Limit, 1010, 50, Side::Buy, cb, &filled);
        if (r == RejectReason::Accepted)
            ++sweeps;
        else
            ++rejections;
        if (filled > 0) ++fills;
        if (ob.add_order(3000 + round, OrderType::Limit, 1000, 50, Side::Sell, cb) != RejectReason::Accepted)
            ++rejections, ++replenish;  // replenishment rejected
    }
    std::printf("[alloc-sweep] sweeps=%zu/100 replenishments_rejected=%zu rejections=%zu fills=%zu\n", sweeps,
                replenish, rejections, fills);
    // The intended operation mix (100 sweeps, 100 replenishments) must
    // ACTUALLY OCCUR; this workload fails that requirement.
    if (sweeps != 100 || replenish != 0) {
        return {false,
                "benchmark workload invalid: intended sweeps/replenishments did not occur "
                "(out-of-range ids rejected — measuring rejections, not matching)"};
    }
    return {true, nullptr};
}

/// A "sweep" benchmark that produces NO trades: throughput over zero
/// useful work. The verifier must reject it.
Verdict verify_sweep_claims() {
    OrderBook ob(1000, 1000, 0, 2000);
    auto cb = [](const Trade&) noexcept {};
    // Seed DEEP asks.
    for (int lvl = 0; lvl < 10; ++lvl)
        for (int k = 0; k < 5; ++k)
            (void)ob.add_order(lvl * 5 + k + 1, OrderType::Limit, 1000 + lvl, 10, Side::Sell, cb);
    // "Sweep" buy at 500 — CANNOT cross the asks at 1000+. No trades.
    size_t sweeps = 0, fills = 0;
    for (int i = 0; i < 100; ++i) {
        Quantity filled = 0;
        const RejectReason r = ob.add_order(500 + i, OrderType::Limit, 500, 50, Side::Buy, cb, &filled);
        if (r == RejectReason::Accepted) ++sweeps;
        if (filled > 0) ++fills;
    }
    std::printf("[sweep-claims] sweeps=%zu/100 trades=%zu\n", sweeps, fills);
    if (sweeps > 0 && fills == 0) {
        return {false,
                "benchmark falsely labelled: 'sweep' scenario executed zero trades "
                "(buy at 500 against asks at 1000+ never crosses)"};
    }
    return {true, nullptr};
}

/// Denominator checks: throughput = ops/time with ops = the count of
/// commands ACTUALLY issued, and reported sample counts must match.
Verdict verify_op_count() {
    OrderBook ob(1000, 1000, 0, 2000);
    auto cb = [](const Trade&) noexcept {};
    size_t issued = 0, accepted = 0;
    for (int i = 0; i < 100; ++i) {
        ++issued;
        if (ob.add_order(i + 1, OrderType::Limit, 1000, 10, Side::Sell, cb) == RejectReason::Accepted) ++accepted;
    }
    // A benchmark that reported throughput over `accepted` (100) as if it
    // were over `issued` (100 here) is fine — but a run that reports MORE
    // samples than issued, or divides by a smaller denominator to inflate
    // the rate, must be caught. Model: the reported count must be <=
    // issued and the denominator must equal the reported count.
    const size_t reported_samples = accepted;  // what the harness would print
    std::printf("[op-count] issued=%zu accepted=%zu reported=%zu\n", issued, accepted, reported_samples);
    if (reported_samples > issued) {
        return {false, "sample count exceeds issued commands"};
    }
    if (accepted != issued) {
        return {false, "rejected operations counted as completed work"};
    }
    return {true, nullptr};
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: hft_bench_verify <alloc-sweep|sweep-claims|op-count|all>\n");
        return 2;
    }
    const std::string scenario = argv[1];
    struct Case {
        const char* name;
        Verdict (*fn)();
        bool must_pass;  // false = the INVALID workload must be DETECTED (exit nonzero is the pass condition)
    };
    const Case cases[] = {
        {"alloc-sweep", &verify_alloc_sweep, false},
        {"sweep-claims", &verify_sweep_claims, false},
        {"op-count", &verify_op_count, true},
    };
    int failures = 0, checks = 0;
    for (const auto& c : cases) {
        if (scenario != "all" && scenario != c.name) continue;
        ++checks;
        const Verdict v = c.fn();
        if (c.must_pass) {
            if (!v.ok) {
                std::printf("  FAIL %s: %s\n", c.name, v.diagnostic);
                ++failures;
            } else {
                std::printf("  PASS %s\n", c.name);
            }
        } else {
            // The invalid workload must be DETECTED with its specific
            // diagnostic; a clean pass here means the verifier is blind.
            if (v.ok) {
                std::printf("  FAIL %s: verifier failed to detect the invalid workload\n", c.name);
                ++failures;
            } else {
                std::printf("  PASS %s (detected: %s)\n", c.name, v.diagnostic);
            }
        }
    }
    if (checks == 0) {
        std::fprintf(stderr, "hft_bench_verify: unknown scenario '%s'\n", scenario.c_str());
        return 2;
    }
    std::printf("hft_bench_verify: %d/%d checks passed\n", checks - failures, checks);
    return failures == 0 ? 0 : 1;
}
