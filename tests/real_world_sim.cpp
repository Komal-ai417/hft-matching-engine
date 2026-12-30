// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Karyampudi Komal
//
// ============================================================================
// real_world_sim.cpp — market-maker/retail/institutional event stream replayed
// against both books, compared on wall time and peak memory.
//
// The event count is overridable via argv[1] so CI can smoke-run it fast.
// ============================================================================
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <memory>
#include <random>
#include <vector>

#ifdef _WIN32
// psapi.h pulls in <windows.h> itself (and the SDK's own ordering is
// irrelevant here) — what matters is that NOMINMAX is defined BEFORE the
// first header that reaches windows.h, otherwise the minwindef.h min/max
// macros break std::min and numeric_limits in the engine headers below.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <psapi.h>
#include <windows.h>
#endif

#include "../src/OrderBook.h"
#include "../tests/StdOrderBook.h"

using namespace hft;

// A simple deterministic random number generator for reproducible events
struct FastRNG {
    uint64_t state = 123456789;
    uint32_t next() {
        state ^= state >> 12;
        state ^= state << 25;
        state ^= state >> 27;
        return static_cast<uint32_t>(state * 0x2545F4914F6CDD1DULL >> 32);
    }
    uint32_t next(uint32_t max) { return next() % max; }
};

struct Event {
    enum Type { MM_Quote, Retail_Limit, Institutional_Sweep };
    Type type;
    OrderId id;
    Side side;
    Price price;
    Quantity qty;
    OrderId cancel_id;
};

size_t getPeakMemoryUsage() {
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS pmc;
    if (GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc))) {
        return pmc.PeakWorkingSetSize;
    }
    return 0;
#else
    // Linux: VmHWM from /proc/self/status (peak resident set), in bytes.
    std::FILE* f = std::fopen("/proc/self/status", "r");
    if (!f) return 0;
    char line[256];
    size_t peak_kb = 0;
    while (std::fgets(line, sizeof(line), f)) {
        if (std::strncmp(line, "VmHWM:", 6) == 0) {
            std::sscanf(line + 6, "%zu", &peak_kb);
            break;
        }
    }
    std::fclose(f);
    return peak_kb * 1024;
#endif
}

size_t getCurrentMemoryUsage() {
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS pmc;
    if (GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc))) {
        return pmc.WorkingSetSize;
    }
    return 0;
#else
    // Linux: current VmRSS, in bytes.
    std::FILE* f = std::fopen("/proc/self/status", "r");
    if (!f) return 0;
    char line[256];
    size_t rss_kb = 0;
    while (std::fgets(line, sizeof(line), f)) {
        if (std::strncmp(line, "VmRSS:", 6) == 0) {
            std::sscanf(line + 6, "%zu", &rss_kb);
            break;
        }
    }
    std::fclose(f);
    return rss_kb * 1024;
#endif
}

int main(int argc, char* argv[]) {
    const size_t NUM_EVENTS = (argc > 1) ? static_cast<size_t>(std::strtoull(argv[1], nullptr, 10)) : 5'000'000;
    // Verification mode: run both books over the SAME event stream and check
    // per-event parity (reject reason, filled quantity, trades in order) plus
    // per-event book-state parity (best bid/ask, resting count, level counts).
    // Deterministic (same FastRNG stream), independent of throughput timing,
    // and exits NONZERO at the first mismatch with the offending command.
    // Usage: hft_sim <events> verify               # parity check, exit 0 on success
    //        hft_sim <events> verify selfcheck     # sabotage one trade; MUST exit 1
    //        hft_sim <events> verify cancelcheck   # sabotage one cancel verdict; MUST exit 1
    // The selfcheck leg proves a deliberately mismatched expectation fails
    // the checker (a verification mode that cannot fail is worthless).
    const bool VERIFY_MODE = (argc > 2 && std::strcmp(argv[2], "verify") == 0);
    const bool SELFCHECK = (argc > 3 && std::strcmp(argv[3], "selfcheck") == 0);
    // Negative control for the CANCEL parity path: sabotage the FIRST
    // cancel's reference verdict (Accepted <-> CancelFailed). The checker
    // must fail AT THAT EVENT with a cancel-specific diagnostic — proving
    // the cancel result is really compared (the "lost cancel result"
    // defect let a wrong cancel expectation pass 1,000 events).
    const bool CANCELCHECK = (argc > 3 && std::strcmp(argv[3], "cancelcheck") == 0);

    std::cout << "========================================================\n";
    std::cout << "      HFT Matching Engine - Real World Simulation       \n";
    std::cout << "========================================================\n";

    constexpr Price MIN_PRICE = 0;
    constexpr Price MAX_PRICE = 20000;

    std::cout << "[*] Generating " << NUM_EVENTS << " realistic trading events...\n";

    std::vector<Event> events;
    events.reserve(NUM_EVENTS);

    FastRNG rng;
    Price mid_price = 10000;
    OrderId next_id = 1;

    // Track active MM orders to cancel them
    std::vector<OrderId> active_mm_bids;
    std::vector<OrderId> active_mm_asks;

    for (size_t i = 0; i < NUM_EVENTS; ++i) {
        uint32_t roll = rng.next(100);

        // Random walk the mid price slightly
        if (rng.next(10) == 0) {
            mid_price += (rng.next(2) == 0) ? 1 : -1;
            if (mid_price < 100) mid_price = 100;
            if (mid_price > 19900) mid_price = 19900;
        }

        if (roll < 80) {  // 80% - Market Maker Updates Quotes
            Side side = (rng.next(2) == 0) ? Side::Buy : Side::Sell;
            OrderId cancel_id = 0;

            if (side == Side::Buy) {
                if (!active_mm_bids.empty()) {
                    size_t idx = rng.next(static_cast<uint32_t>(active_mm_bids.size()));
                    cancel_id = active_mm_bids[idx];
                    active_mm_bids[idx] = active_mm_bids.back();
                    active_mm_bids.pop_back();
                }
                Price p = mid_price - 1 - rng.next(10);
                events.push_back({Event::MM_Quote, next_id, side, p, 100, cancel_id});
                active_mm_bids.push_back(next_id);
            } else {
                if (!active_mm_asks.empty()) {
                    size_t idx = rng.next(static_cast<uint32_t>(active_mm_asks.size()));
                    cancel_id = active_mm_asks[idx];
                    active_mm_asks[idx] = active_mm_asks.back();
                    active_mm_asks.pop_back();
                }
                Price p = mid_price + 1 + rng.next(10);
                events.push_back({Event::MM_Quote, next_id, side, p, 100, cancel_id});
                active_mm_asks.push_back(next_id);
            }
            next_id++;
        } else if (roll < 95) {  // 15% - Retail Limit Order
            Side side = (rng.next(2) == 0) ? Side::Buy : Side::Sell;
            Price p = (side == Side::Buy) ? (mid_price - rng.next(5)) : (mid_price + rng.next(5));
            events.push_back({Event::Retail_Limit, next_id++, side, p, 10, 0});
        } else {  // 5% - Institutional Market Sweep (Toxicity)
            Side side = (rng.next(2) == 0) ? Side::Buy : Side::Sell;
            Quantity massive_qty = 500 + rng.next(1000);  // Will sweep multiple levels
            events.push_back({Event::Institutional_Sweep, next_id++, side, 0, massive_qty, 0});
        }
    }

    std::cout << "[*] Events generated. Running Simulation...\n\n";

    // ── Deterministic verification pass (untimed) ──────────────────────────
    // Both books replay the same events; after EVERY event the reject
    // reason, filled quantity, ordered trades and book state must match.
    // The first mismatch prints the offending command and exits nonzero.
    if (VERIFY_MODE) {
        auto engine = std::make_unique<OrderBook>(next_id + 1, 1'000'000, MIN_PRICE, MAX_PRICE);
        auto reference = std::make_unique<StdOrderBook>(next_id + 1, 1'000'000, MIN_PRICE, MAX_PRICE);

        std::vector<Trade> et, rt;
        auto ecb = [&](const Trade& t) noexcept { et.push_back(t); };
        auto rcb = [&](const Trade& t) noexcept { rt.push_back(t); };

        auto describe = [&](size_t i) {
            const Event& ev = events[i];
            const char* kind = ev.type == Event::MM_Quote       ? "MM_Quote"
                               : ev.type == Event::Retail_Limit ? "Retail_Limit"
                                                                : "Inst_Sweep";
            std::printf("  event %zu: %s id=%u side=%s price=%u qty=%u cancel_id=%u\n", i, kind, ev.id,
                        ev.side == Side::Buy ? "Buy" : "Sell", ev.price, ev.qty, ev.cancel_id);
        };

        auto fail = [&](size_t i, const char* what) -> int {
            std::fprintf(stderr, "[VERIFY] MISMATCH at event %zu (%s)\n", i, what);
            describe(i);
            // Command prefix for replay (last up-to-20 events, one per line):
            std::fprintf(stderr, "command prefix (last events):\n");
            for (size_t j = i > 19 ? i - 19 : 0; j <= i; ++j) describe(j);
            return 1;
        };

        // SELFCHECK: sabotage exactly one event's reference result. The
        // parity checker must detect it at that event and exit nonzero.
        size_t sabotaged = 0;
        for (size_t i = 0; i < events.size(); ++i) {
            const Event& ev = events[i];
            et.clear();
            rt.clear();
            RejectReason er = RejectReason::Accepted, rr = RejectReason::Accepted;
            Quantity ef = 0, rf = 0;

            if (ev.cancel_id != 0) {
                er = engine->cancel_order(ev.cancel_id);
                rr = reference->cancel_order(ev.cancel_id);
                // CANCELCHECK negative control: flip the reference's cancel
                // verdict for the FIRST cancel event. The immediate
                // er/rr comparison below must catch it right here.
                if (CANCELCHECK && sabotaged == 0) {
                    sabotaged = i + 1;
                    rr = (rr == RejectReason::Accepted) ? RejectReason::CancelFailed : RejectReason::Accepted;
                }
                // The cancel result must be checked IMMEDIATELY, before the
                // subsequent add_order overwrites er/rr: a stale-cancel bug
                // that both books report identically at the add would
                // otherwise mask a diverging cancel verdict (the "lost
                // cancel result" defect — the check used to live after the
                // add and compared the ADD's result twice).
                if (er != rr) return fail(i, "cancel result diverged");
                // A stale cancel (MM quote whose victim was already filled)
                // must be reported as CancelFailed by BOTH books — never
                // silently accepted.
                if (er != RejectReason::Accepted && er != RejectReason::CancelFailed)
                    return fail(i, "cancel returned an unexpected reason");
            }
            if (ev.type == Event::MM_Quote || ev.type == Event::Retail_Limit) {
                er = engine->add_order(ev.id, OrderType::Limit, ev.price, ev.qty, ev.side, ecb, &ef);
                rr = reference->add_order(ev.id, OrderType::Limit, ev.price, ev.qty, ev.side, rcb, &rf);
            } else if (ev.type == Event::Institutional_Sweep) {
                er = engine->add_order(ev.id, OrderType::Market, 0, ev.qty, ev.side, ecb, &ef);
                rr = reference->add_order(ev.id, OrderType::Market, 0, ev.qty, ev.side, rcb, &rf);
            }

            if (SELFCHECK && sabotaged == 0 && !rt.empty()) {
                // First event that produced a trade: corrupt its expected
                // taker id. The checker must catch it at THIS event.
                sabotaged = i + 1;
                rt[0].taker_id = rt[0].taker_id + 1;  // deliberate wrong expectation
            }
            if (er != rr) return fail(i, "reject reason diverged");
            if (ef != rf) return fail(i, "filled quantity diverged");
            if (et.size() != rt.size()) return fail(i, "trade count diverged");
            for (size_t k = 0; k < et.size() && k < rt.size(); ++k) {
                if (et[k].maker_id != rt[k].maker_id) return fail(i, "trade maker id diverged");
                if (et[k].taker_id != rt[k].taker_id) return fail(i, "trade taker id diverged");
                if (et[k].price != rt[k].price) return fail(i, "trade price diverged");
                if (et[k].quantity != rt[k].quantity) return fail(i, "trade quantity diverged");
            }
            // Book-state parity after every event (cheap introspection):
            if (engine->active_order_count() != reference->active_order_count())
                return fail(i, "resting count diverged");
            if (engine->best_bid() != reference->best_bid()) return fail(i, "best bid diverged");
            if (engine->best_ask() != reference->best_ask()) return fail(i, "best ask diverged");
            if (engine->price_level_count(Side::Buy) != reference->price_level_count(Side::Buy))
                return fail(i, "bid level count diverged");
            if (engine->price_level_count(Side::Sell) != reference->price_level_count(Side::Sell))
                return fail(i, "ask level count diverged");
        }
        std::cout << "[verify] " << events.size() << " events replayed with full engine/reference parity.\n";
        return 0;
    }

    auto run_sim = [&](auto& book, const char* name, size_t& out_mem) {
        uint64_t total_trades = 0;
        uint64_t volume = 0;
        const size_t peak_before = getPeakMemoryUsage();

        // noexcept — matches the engine's enforced callback contract.
        auto on_trade = [&](const Trade& t) noexcept {
            total_trades++;
            volume += t.quantity;
        };

        auto start = std::chrono::high_resolution_clock::now();

        for (const auto& ev : events) {
            if (ev.cancel_id != 0) {
                (void)book->cancel_order(ev.cancel_id);
            }

            if (ev.type == Event::MM_Quote || ev.type == Event::Retail_Limit) {
                (void)book->add_order(ev.id, OrderType::Limit, ev.price, ev.qty, ev.side, on_trade);
            } else if (ev.type == Event::Institutional_Sweep) {
                (void)book->add_order(ev.id, OrderType::Market, 0, ev.qty, ev.side, on_trade);
            }
        }

        auto end = std::chrono::high_resolution_clock::now();
        double ms = std::chrono::duration<double, std::milli>(end - start).count();

        // RSS deltas can read 0 when the allocator reuses arenas; VmHWM
        // (peak resident) is monotonic, so it captures the true footprint.
        const size_t peak_after = getPeakMemoryUsage();
        out_mem = peak_after > peak_before ? peak_after - peak_before : getCurrentMemoryUsage();

        std::cout << "--- " << name << " ---\n";
        std::cout << "Time Elapsed  : " << std::fixed << std::setprecision(2) << ms << " ms\n";
        std::cout << "Throughput    : " << (NUM_EVENTS / (ms / 1000.0)) / 1e6 << " Million Ops/sec\n";
        std::cout << "Total Trades  : " << total_trades << "\n";
        std::cout << "Volume Matched: " << volume << "\n";
        std::cout << "Memory Added  : " << out_mem / (1024.0 * 1024.0) << " MB\n\n";

        return ms;
    };

    double std_ms = 0;
    size_t std_mem = 0;
    {
        // Run StdOrderBook
        auto std_book = std::make_unique<StdOrderBook>(next_id + 1, 1'000'000, MIN_PRICE, MAX_PRICE);
        std_ms = run_sim(std_book, "Standard std::map OrderBook", std_mem);
    }

    // (The std::map book is destroyed here; per-run memory deltas are
    // measured from VmHWM peaks inside run_sim, so no base re-baseline is
    // needed between phases.)

    double custom_ms = 0;
    size_t custom_mem = 0;
    {
        // Run custom OrderBook
        auto custom_book = std::make_unique<OrderBook>(next_id + 1, 1'000'000, MIN_PRICE, MAX_PRICE);
        custom_ms = run_sim(custom_book, "Custom hft::OrderBook", custom_mem);
    }

    std::cout << "========================================================\n";
    std::cout << "TIME DIFFERENCE: The custom OrderBook is " << std::fixed << std::setprecision(2)
              << (std_ms / custom_ms) << "x FASTER than std::map!\n";
    std::cout << "MEMORY DIFFERENCE: The custom OrderBook used " << std::fixed << std::setprecision(2)
              << (double)custom_mem / (1024 * 1024) << " MB vs std::map used " << (double)std_mem / (1024 * 1024)
              << " MB.\n";
    if (std_mem > custom_mem && custom_mem > 0) {
        std::cout << "                   (std::map used " << (double)std_mem / custom_mem << "x more memory)\n";
    }
    std::cout << "========================================================\n";

    return 0;
}
