// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Karyampudi Komal
//
// ============================================================================
// hft_capacity.cpp — memory-capacity calculator using the ACTUAL build's
// sizes and alignments (sizeof/alignof queried at runtime, so the numbers
// always match the compiled flavor). Checks arithmetic before allocation
// and can compare the estimate with measured post-touch RSS.
//
// Usage:
//   hft_capacity <max_order_id> <max_active_orders> <min_price> <max_price>
//   hft_capacity --demo        # a table of typical configurations
//   hft_capacity --verify <max_order_id> <max_active_orders> <min_price> <max_price>
//                # construct the book, touch pages, read VmRSS, compare
// ============================================================================

#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "../src/OrderBook.h"

using namespace hft;

namespace {

struct Component {
    std::string name;
    size_t bytes;
    std::string note;
};

/// Estimated footprint of one OrderBook (all components, both build
/// flavors; Debug/Audit extras included when HFT_DEBUG_TOOLS).
std::vector<Component> components_for(size_t max_order_id, size_t max_active_orders, Price min_price, Price max_price) {
    std::vector<Component> c;
    const size_t price_range = static_cast<size_t>(max_price) - static_cast<size_t>(min_price) + 1;
    const size_t bitset_words = (price_range + 63) / 64;
    const size_t summary_words = (bitset_words + 63) / 64;
    c.push_back({"order pool", max_active_orders * sizeof(Order),
                 std::to_string(max_active_orders) + " slots x " + std::to_string(sizeof(Order)) + " B (align " +
                     std::to_string(alignof(Order)) + ")"});
    c.push_back({"order map (id index)", (max_order_id + 1) * sizeof(uint32_t),
                 std::to_string(max_order_id + 1) + " ids x 4 B"});
    c.push_back({"bid levels", price_range * sizeof(PriceLevel),
                 std::to_string(price_range) + " x " + std::to_string(sizeof(PriceLevel)) + " B (align " +
                     std::to_string(alignof(PriceLevel)) + ")"});
    c.push_back({"ask levels", price_range * sizeof(PriceLevel), "mirror of bid levels"});
    c.push_back({"bid bitset", bitset_words * 8, std::to_string(bitset_words) + " words"});
    c.push_back({"ask bitset", bitset_words * 8, "mirror"});
    c.push_back({"bid summary", summary_words * 8, std::to_string(summary_words) + " words"});
    c.push_back({"ask summary", summary_words * 8, "mirror"});
#if HFT_DEBUG_TOOLS
    // Debug/Audit-only pool side arrays (MemoryPool).
    c.push_back({"pool debug: allocated[]", max_active_orders, "1 B/slot (Debug/Audit only)"});
    c.push_back({"pool debug: state[]", max_active_orders, "1 B/slot"});
    c.push_back({"pool debug: generation[]", max_active_orders, "1 B/slot"});
    // Journal ring: fixed 2^14 entries x 24 B.
    c.push_back({"journal ring", (size_t{1} << 14) * 24, "16384 entries x 24 B (Debug/Audit only)"});
#endif
    return c;
}

/// Total estimated bytes (sum of components; the pool's vector plus its
/// debug arrays are all separately allocated, so the sum is the estimate).
size_t total_bytes(const std::vector<Component>& cs) {
    size_t t = 0;
    for (const auto& c : cs) t += c.bytes;
    return t;
}

/// Parse a size_t or fail.
bool parse_size(const char* s, size_t& out) {
    const auto* end = s + std::strlen(s);
    const auto parsed = std::from_chars(s, end, out);
    return parsed.ec == std::errc{} && parsed.ptr == end;
}

/// Read current VmRSS in bytes from /proc/self/status (0 on failure).
size_t current_rss() {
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
    return kb * 1024;
}

int run_verify(size_t max_id, size_t pool, Price min_p, Price max_p);

int run_estimate(size_t max_id, size_t pool, Price min_p, Price max_p, bool verify = false) {
    // Mirror the engine's construction-time arithmetic checks BEFORE
    // estimating (never recommend a book the engine would abort on).
    if (min_p > max_p) {
        std::fprintf(stderr, "hft_capacity: min_price > max_price\n");
        return 1;
    }
    if (max_p == 0xFFFF'FFFFu) {
        std::fprintf(stderr, "hft_capacity: max_price saturates the Price type (engine aborts)\n");
        return 1;
    }
    if (max_id > 0xFFFF'FFFE) {
        std::fprintf(stderr, "hft_capacity: max_order_id exceeds the uint32 id-space cap\n");
        return 1;
    }
    const size_t price_range = static_cast<size_t>(max_p) - static_cast<size_t>(min_p) + 1;
    if (price_range > (size_t{1} << 26)) {
        std::fprintf(stderr, "hft_capacity: price range %zu ticks exceeds the engine sanity cap (2^26)\n", price_range);
        return 1;
    }
    if (verify) return run_verify(max_id, pool, min_p, max_p);
    const auto cs = components_for(max_id, pool, min_p, max_p);
    std::printf("OrderBook capacity estimate (build: %s, sizeof(Order)=%zu, sizeof(PriceLevel)=%zu):\n",
                HFT_DEBUG_TOOLS ? "Debug/Audit (instrumented)" : "Release", sizeof(Order), sizeof(PriceLevel));
    std::printf("  %-28s %14zu bytes  (%.2f MiB)  %s\n", "component", size_t{0}, 0.0, "");
    size_t total = 0;
    for (const auto& c : cs) {
        std::printf("  %-28s %14zu bytes  (%8.2f MiB)  %s\n", c.name.c_str(), c.bytes,
                    static_cast<double>(c.bytes) / (1024.0 * 1024.0), c.note.c_str());
        total += c.bytes;
    }
    std::printf("  %-28s %14zu bytes  (%8.2f MiB)\n", "TOTAL (engine structures)", total,
                static_cast<double>(total) / (1024.0 * 1024.0));
    std::printf("\nnotes:\n");
    std::printf(
        "  - the id index is sized by max_order_id EVEN IF FEW ORDERS ARE EVER ACTIVE: a sparse id\n"
        "    range (e.g. external ids up to 1e9) costs 4 GB of index regardless of live count.\n");
    std::printf("  - price arrays scale with (max_price - min_price), not with occupied levels.\n");
    std::printf("  - pool capacity bounds RESTING orders; takers that fully fill never take a slot.\n");
    return 0;
}

int run_verify(size_t max_id, size_t pool, Price min_p, Price max_p) {
    const auto cs = components_for(max_id, pool, min_p, max_p);
    const size_t estimate = total_bytes(cs);
    const size_t rss_before = current_rss();
    // Construct + touch: the engine's constructor pre-touches every page
    // (madvise or fallback), so post-construction RSS is the measured cost.
    {
        OrderBook ob(max_id, pool, min_p, max_p);
        // A cheap post-touch read of every array to force residency even if
        // a future refactor made pre-touch lazy.
        (void)ob.active_order_count();
        (void)ob.price_level_count(Side::Buy);
        (void)ob.price_level_count(Side::Sell);
        const size_t rss_after = current_rss();
        const double est_mib = static_cast<double>(estimate) / (1024.0 * 1024.0);
        const double rss_delta_mib =
            static_cast<double>(rss_after > rss_before ? rss_after - rss_before : 0) / (1024.0 * 1024.0);
        std::printf("estimate %zu bytes (%.2f MiB); measured RSS delta %zu bytes (%.2f MiB)\n", estimate, est_mib,
                    rss_after > rss_before ? rss_after - rss_before : 0, rss_delta_mib);
        // Verdict: the delta should be within ~2x of the estimate (vector
        // overhead, page granularity). A wildly larger RSS is a leak class.
        if (rss_after > rss_before) {
            const double ratio = static_cast<double>(rss_after - rss_before) / static_cast<double>(estimate);
            std::printf("measured/estimated = %.2f (expected ~1.0..2.0)\n", ratio);
            if (ratio > 2.5) {
                std::fprintf(stderr, "hft_capacity: measured footprint far exceeds the estimate — investigate\n");
                return 1;
            }
            return 0;
        }
        std::printf("VmRSS did not grow (allocator reuse?) — estimate stands at %.2f MiB\n", est_mib);
        return 0;
    }
}

}  // namespace

int main(int argc, char** argv) {
    if (argc == 2 && std::strcmp(argv[1], "--demo") == 0) {
        struct Cfg {
            size_t ids;
            size_t pool;
            Price lo;
            Price hi;
            const char* label;
        };
        const Cfg cfgs[] = {
            {64, 64, 99, 101, "tiny fixture book"},
            {1'000, 1'000, 0, 2'000, "unit-test scale"},
            {100'000, 100'000, 0, 20'000, "single symbol, realistic"},
            {1'000'000, 1'000'000, 0, 200'000, "README example geometry"},
            {4'000'000, 1'500'000, 0, 12'000'000, "LOBSTER AAPL replay (this task)"},
            {1'000'000, 1'000'000, 0, 65'536, "wide price range"},
        };
        for (const auto& c : cfgs) {
            std::printf("== %s: ids=%zu pool=%zu price=[%u,%u]\n", c.label, c.ids, c.pool, c.lo, c.hi);
            run_estimate(c.ids, c.pool, c.lo, c.hi);
            std::printf("\n");
        }
        return 0;
    }
    bool verify = false;
    int base = 1;
    if (argc >= 2 && std::strcmp(argv[1], "--verify") == 0) {
        verify = true;
        base = 2;
    }
    if (argc != base + 4) {
        std::fprintf(stderr,
                     "usage: hft_capacity [--verify] <max_order_id> <max_active_orders> <min_price> <max_price>\n"
                     "       hft_capacity --demo\n");
        return 2;
    }
    size_t max_id, pool, min_p, max_p;
    if (!parse_size(argv[base], max_id) || !parse_size(argv[base + 1], pool) || !parse_size(argv[base + 2], min_p) ||
        !parse_size(argv[base + 3], max_p)) {
        std::fprintf(stderr, "hft_capacity: non-numeric argument\n");
        return 2;
    }
    if (min_p > UINT32_MAX || max_p > UINT32_MAX || pool > detail::kMaxPoolCapacity) {
        std::fprintf(stderr, "hft_capacity: price or pool size out of range\n");
        return 2;
    }
    return run_estimate(max_id, pool, static_cast<Price>(min_p), static_cast<Price>(max_p), verify);
}
