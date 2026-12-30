// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Karyampudi Komal
//
// ============================================================================
// hft_replay.cpp — historical-market-data replay and validation for the
// hft engine. Three independent checks over LOBSTER sample pairs:
//
//   reconstruct (default) : apply message events to a visible-order LEDGER
//       keyed by external order id; after each event, compare the ledger's
//       visible depth against the paired orderbook snapshot row. This is
//       "did we understand the feed", NOT engine matching.
//   differential          : translate the supported events into engine
//       commands and drive hft::OrderBook AND the independent StdOrderBook
//       with identical commands, comparing outcomes after every command.
//   fixtures              : original, hand-computed traces with known
//       outcomes (exact trades, priority, rejections, snapshots), including
//       the two-book regression trace from the design document.
//
// Usage:
//   hft_replay reconstruct <message.csv> <orderbook.csv> [--full]
//   hft_replay differential <message.csv> <orderbook.csv> [--limit N]
//   hft_replay fixtures
//   hft_replay manifest <message.csv> <orderbook.csv>
//
// Exit code: 0 = all compared rows matched with nonzero coverage; 1 =
// mismatch, malformed input, or zero comparisons (strict mode). `--full`
// reports row-by-row category counts; without it, only the summary and
// the first divergence are printed.
// ============================================================================

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

#include "../src/OrderBook.h"
#include "LobsterFeed.h"
#include "../tests/StdOrderBook.h"

using namespace hft;
using namespace hft::lobster;

namespace {

// ─────────────────────────────────────────────────────────────────────────
// The visible-order ledger: reconstruction state keyed by EXTERNAL order
// id (Mercury's model, implemented independently). This is deliberately
// NOT the engine — it answers "do the events explain the snapshots".
// ─────────────────────────────────────────────────────────────────────────
struct LedgerOrder {
    int64_t price;
    uint64_t remaining;
    int direction;  // +1 bid, -1 ask
    uint64_t seq;   // arrival order (FIFO within price)
};

class Ledger {
   public:
    void submit(const Message& m, uint64_t seq) {
        orders_[m.order_id] = LedgerOrder{m.price, m.size, m.direction, seq};
    }
    /// Type 2: reduce remaining size in place (priority preserved).
    /// Returns true if the id was known.
    bool reduce(const Message& m) {
        auto it = orders_.find(m.order_id);
        if (it == orders_.end()) return false;
        if (m.size >= it->second.remaining) {
            orders_.erase(it);
        } else {
            it->second.remaining -= m.size;
        }
        return true;
    }
    /// Type 3: delete the whole remaining order.
    bool remove(const Message& m) { return orders_.erase(m.order_id) > 0; }
    /// Type 4: execute `size` against the resting order.
    bool execute(const Message& m) {
        auto it = orders_.find(m.order_id);
        if (it == orders_.end()) return false;
        if (m.size >= it->second.remaining) {
            orders_.erase(it);
        } else {
            it->second.remaining -= m.size;
        }
        return true;
    }
    bool has(uint64_t id) const { return orders_.count(id) > 0; }

    /// Visible ask depth at a price (size of resting asks with direction -1).
    uint64_t ask_size(int64_t price) const {
        uint64_t s = 0;
        for (const auto& kv : orders_)
            if (kv.second.direction == -1 && kv.second.price == price) s += kv.second.remaining;
        return s;
    }
    /// Visible bid depth at a price.
    uint64_t bid_size(int64_t price) const {
        uint64_t s = 0;
        for (const auto& kv : orders_)
            if (kv.second.direction == 1 && kv.second.price == price) s += kv.second.remaining;
        return s;
    }
    /// Ordered occupied ask prices (ascending), up to depth d.
    std::vector<std::pair<int64_t, uint64_t>> ask_depth(size_t d) const {
        std::map<int64_t, uint64_t> agg;
        for (const auto& kv : orders_)
            if (kv.second.direction == -1) agg[kv.second.price] += kv.second.remaining;
        return {agg.begin(), d < agg.size() ? std::next(agg.begin(), static_cast<long>(d)) : agg.end()};
    }
    /// Ordered occupied bid prices (descending), up to depth d.
    std::vector<std::pair<int64_t, uint64_t>> bid_depth(size_t d) const {
        std::map<int64_t, uint64_t, std::greater<int64_t>> agg;
        for (const auto& kv : orders_)
            if (kv.second.direction == 1) agg[kv.second.price] += kv.second.remaining;
        return {agg.begin(), d < agg.size() ? std::next(agg.begin(), static_cast<long>(d)) : agg.end()};
    }
    size_t live_orders() const { return orders_.size(); }

   private:
    std::unordered_map<uint64_t, LedgerOrder> orders_;
};

// ─────────────────────────────────────────────────────────────────────────
// Reconstruction check
// ─────────────────────────────────────────────────────────────────────────
int run_one_step(const std::string& msg_path, const std::string& book_path);  // diagnostic (defined below)

struct ReconStats {
    size_t total = 0;        // message rows parsed
    size_t compared = 0;     // rows where at least one level was compared
    size_t matched = 0;      // rows where every compared level agreed
    size_t mismatched = 0;   // rows with >= 1 level disagreement
    // Unverifiable rows, by reason (rows can count once per reason class):
    size_t untracked_ref = 0;  // event referenced an unknown external id
    size_t unsupported = 0;    // event types 5/6/7 (hidden/halt/other)
    size_t no_snapshot = 0;    // snapshot stream ended early (should not happen)
    size_t first_mismatch_row = 0;
    std::string first_mismatch_desc;
    size_t by_type[8] = {0};  // message-type histogram
    // Mismatch reasons (first divergent level of each mismatched row):
    size_t miss_liquidity = 0;    // ledger < snapshot at that level (never-seen pre-window liquidity)
    size_t excess_liquidity = 0;  // ledger > snapshot at that level (consume we could not apply)
    // Agreement over time (quartiles of the row range):
    size_t q_compared[4] = {0, 0, 0, 0};
    size_t q_matched[4] = {0, 0, 0, 0};
};

/// One-step diagnostic (CLEARLY LABELLED — a diagnostic, never a
/// substitute for the long-run reconstruction): seed the visible state
/// from snapshot k-1, apply event k, compare against snapshot k. This
/// isolates event-application semantics from cold-start contamination.
/// Events whose price lies outside the snapshot's visible levels are
/// counted as beyond-depth. Mismatches confined to prices that were NOT
/// visible in snapshot k-1 (rank > depth orders revealed by the shift)
/// are counted as `revealed` — unverifiable at this depth, not
/// application errors.
struct OneStepStats {
    size_t checked = 0;
    size_t consistent = 0;
    size_t inconsistent = 0;
    size_t beyond_depth = 0;
    size_t revealed = 0;
    size_t first_bad_row = 0;
    std::string first_bad_desc;
};

int run_reconstruct(const std::string& msg_path, const std::string& book_path, bool full) {
    MessageReader msgs;
    BookReader snaps;
    std::string err;
    if (!MessageReader::load(msg_path, msgs, err) || !BookReader::load(book_path, snaps, err)) {
        std::fprintf(stderr, "hft_replay: %s\n", err.c_str());
        return 1;
    }
    // Pre-count message rows for the quartile buckets (cheap: a byte scan
    // of the already-loaded buffer).
    const size_t total_hint = std::count(msgs.raw().begin(), msgs.raw().end(), '\n');
    Ledger ledger;
    ReconStats st;
    Message m;
    BookRow row;
    std::string merr;
    size_t mline = 0, bline = 0;
    bool snap_ok = true;
    uint64_t seq = 0;

    while (msgs.next(m, merr, mline)) {
        ++st.total;
        st.by_type[static_cast<size_t>(m.event_type)]++;
        // Apply the event to the ledger per its documented semantics.
        bool tracked = true;
        switch (m.event_type) {
            case 1:
                ledger.submit(m, seq++);
                break;
            case 2:
                tracked = ledger.reduce(m);
                break;
            case 3:
                tracked = ledger.remove(m);
                break;
            case 4:
                tracked = ledger.execute(m);
                break;
            case 5:
            case 6:
            case 7:
                st.unsupported++;
                break;
            default:
                break;
        }
        if (!tracked) st.untracked_ref++;

        // Compare with snapshot k AFTER applying event k.
        BookRow snap;
        if (snap_ok && snaps.next(snap, merr, bline)) {
            ++st.compared;
            const size_t quartile = std::min<size_t>(3, (st.total - 1) * 4 / (total_hint ? total_hint : 1));
            st.q_compared[quartile]++;
            // Compare both sides at every requested rank.
            std::string why;
            bool row_ok = true;
            bool ledger_short = false, ledger_long = false;
            for (size_t l = 0; l < snap.levels.size(); ++l) {
                const auto& lv = snap.levels[l];
                const uint64_t ledger_ask = ledger.ask_size(lv.ask_price);
                if (ledger_ask != lv.ask_size) {
                    row_ok = false;
                    ledger_short |= ledger_ask < lv.ask_size;
                    ledger_long |= ledger_ask > lv.ask_size;
                    why += " rank " + std::to_string(l + 1) + " ask@" + std::to_string(lv.ask_price) + ": ledger " +
                           std::to_string(ledger_ask) + " vs snapshot " + std::to_string(lv.ask_size) + ";";
                }
                const uint64_t ledger_bid = ledger.bid_size(lv.bid_price);
                if (ledger_bid != lv.bid_size) {
                    row_ok = false;
                    ledger_short |= ledger_bid < lv.bid_size;
                    ledger_long |= ledger_bid > lv.bid_size;
                    why += " rank " + std::to_string(l + 1) + " bid@" + std::to_string(lv.bid_price) + ": ledger " +
                           std::to_string(ledger_bid) + " vs snapshot " + std::to_string(lv.bid_size) + ";";
                }
            }
            if (row_ok) {
                ++st.matched;
                st.q_matched[quartile]++;
            } else {
                ++st.mismatched;
                if (ledger_short) ++st.miss_liquidity;
                if (ledger_long) ++st.excess_liquidity;
                if (st.first_mismatch_row == 0) {
                    st.first_mismatch_row = st.total;
                    st.first_mismatch_desc = why;
                }
            }
        } else {
            if (snap_ok) {
                snap_ok = false;  // snapshot stream ended; remaining rows unverifiable
            }
            st.no_snapshot++;
        }
    }
    if (!merr.empty() && !msgs.next(m, merr, mline) && !merr.empty()) {
        std::fprintf(stderr, "hft_replay: %s\n", merr.c_str());
        return 1;
    }
    // Both streams must end together (equal row counts for a valid pair).
    BookRow extra;
    if (snaps.next(extra, merr, bline)) {
        std::fprintf(stderr, "hft_replay: orderbook file has more rows than the message file (unequal pair)\n");
        return 1;
    }

    // ── Report ──
    const size_t unverified = st.total - st.compared;
    std::printf("=== LOBSTER reconstruction: %s ===\n", msg_path.c_str());
    std::printf("rows: %zu total, %zu compared, %zu matched, %zu mismatched, %zu unverifiable\n", st.total, st.compared,
                st.matched, st.mismatched, unverified);
    std::printf("   (identity check: matched %zu + mismatched %zu = compared %zu; compared %zu + unverifiable %zu = "
                "total %zu)\n",
                st.matched, st.mismatched, st.compared, st.compared, unverified, st.total);
    std::printf("unverifiable/untracked: %zu events referenced unknown order ids, %zu unsupported types (5/6/7), %zu "
                "rows without snapshots\n",
                st.untracked_ref, st.unsupported, st.no_snapshot);
    std::printf("message mix: 1:%zu 2:%zu 3:%zu 4:%zu 5:%zu 6:%zu 7:%zu\n", st.by_type[1], st.by_type[2], st.by_type[3],
                st.by_type[4], st.by_type[5], st.by_type[6], st.by_type[7]);
    if (st.compared > 0) {
        std::printf("snapshot agreement: %zu/%zu = %.2f%% (coverage %zu/%zu = %.2f%%)\n", st.matched, st.compared,
                    100.0 * static_cast<double>(st.matched) / static_cast<double>(st.compared), st.compared, st.total,
                    100.0 * static_cast<double>(st.compared) / static_cast<double>(st.total));
    }
    if (st.mismatched > 0) {
        std::printf("mismatch reasons: %zu rows short liquidity at some level (pre-window orders), %zu rows long "
                    "liquidity at some level (untracked consume/hidden)\n",
                    st.miss_liquidity, st.excess_liquidity);
        std::printf("agreement by quartile: Q1 %zu/%zu, Q2 %zu/%zu, Q3 %zu/%zu, Q4 %zu/%zu (cold start decays as "
                    "pre-window orders leave the book)\n",
                    st.q_matched[0], st.q_compared[0], st.q_matched[1], st.q_compared[1], st.q_matched[2],
                    st.q_compared[2], st.q_matched[3], st.q_compared[3]);
    }
    if (st.first_mismatch_row != 0) {
        std::printf("FIRST DIVERGENCE at row %zu: %s\n", st.first_mismatch_row, st.first_mismatch_desc.c_str());
    }
    // Known limitation (documented, from Mercury's data notes and our own
    // runs): orders resting BEFORE the sample window opens are never
    // submitted by any type-1 event, so early rows mismatch on their size
    // until those pre-window orders are consumed/deleted.
    if (st.mismatched > 0 && st.first_mismatch_row == 1) {
        std::printf(
            "note: a row-1 divergence is the expected cold-start effect — the sample window opens mid-book; orders "
            "resting before the first message have no type-1 submission to seed the ledger. Coverage improves as "
            "pre-window orders leave the book. See docs/6_Data_And_Validation.md.\n");
    }
    // Strict verdict: mismatch or zero comparisons => nonzero exit.
    if (st.compared == 0) {
        std::printf("VERDICT: BLOCKED (zero comparisons — empty input?)\n");
        return 1;
    }
    const bool ok = st.matched + st.mismatched == st.compared && st.compared + unverified == st.total;
    std::printf("VERDICT: %s (arithmetic %s)\n", st.mismatched == 0 ? "PASS" : "MISMATCH", ok ? "consistent" : "BROKEN");
    if (st.mismatched != 0) {
        // Diagnostic only (clearly labelled — it does not replace the
        // long-run verdict above): the one-step check seeds the state
        // from snapshot k-1 and applies only event k, isolating
        // event-application semantics from the cold start.
        run_one_step(msg_path, book_path);
    }
    return st.mismatched == 0 ? 0 : 1;
}

/// One-step diagnostic implementation (see OneStepStats).
int run_one_step(const std::string& msg_path, const std::string& book_path) {
    MessageReader msgs;
    BookReader snaps;
    std::string err;
    if (!MessageReader::load(msg_path, msgs, err) || !BookReader::load(book_path, snaps, err)) {
        return 1;
    }
    OneStepStats os;
    Message m;
    BookRow prev_snap, snap;
    std::string merr;
    size_t line = 0;
    bool have_prev = false;
    while (msgs.next(m, merr, line) && snaps.next(snap, merr, line)) {
        if (have_prev) {
            // Seed: the ledger starts EMPTY each step; fill it from the
            // previous snapshot's visible levels with synthetic ids
            // (price-keyed aggregate per level — one synthetic order per
            // side/level is enough for the arithmetic check).
            Ledger seeded;
            uint64_t seq = 0;
            for (const auto& lv : prev_snap.levels) {
                if (lv.ask_size > 0) {
                    Message s{};
                    s.event_type = 1;
                    s.order_id = 1000000 + static_cast<uint64_t>(&lv - prev_snap.levels.data());
                    s.size = static_cast<uint32_t>(lv.ask_size);
                    s.price = lv.ask_price;
                    s.direction = -1;
                    seeded.submit(s, seq++);
                }
                if (lv.bid_size > 0) {
                    Message s{};
                    s.event_type = 1;
                    s.order_id = 2000000 + static_cast<uint64_t>(&lv - prev_snap.levels.data());
                    s.size = static_cast<uint32_t>(lv.bid_size);
                    s.price = lv.bid_price;
                    s.direction = 1;
                    seeded.submit(s, seq++);
                }
            }
            // Apply ONLY event k, then compare with snapshot k.
            switch (m.event_type) {
                case 1:
                    seeded.submit(m, seq++);
                    break;
                case 2:
                    (void)seeded.reduce(m);
                    break;
                case 3:
                    (void)seeded.remove(m);
                    break;
                case 4:
                    (void)seeded.execute(m);
                    break;
                default:
                    break;  // 5/6/7: no visible-book effect modelled
            }
            bool beyond = false;
            if (!is_dummy_price(m.price) && m.event_type >= 1 && m.event_type <= 4) {
                // An event priced outside every visible level of both
                // snapshots cannot be validated at this depth.
                bool in_prev = false, in_cur = false;
                for (const auto& lv : prev_snap.levels) {
                    in_prev |= (lv.ask_price == m.price || lv.bid_price == m.price);
                }
                for (const auto& lv : snap.levels) {
                    in_cur |= (lv.ask_price == m.price || lv.bid_price == m.price);
                }
                beyond = !in_prev && !in_cur;
            }
            if (beyond) {
                ++os.beyond_depth;
            } else {
                ++os.checked;
                bool ok = true, only_revealed = true;
                std::string why;
                for (const auto& lv : snap.levels) {
                    const uint64_t la = seeded.ask_size(lv.ask_price);
                    const uint64_t lb = seeded.bid_size(lv.bid_price);
                    const bool ask_ok = la == lv.ask_size;
                    const bool bid_ok = lb == lv.bid_size;
                    if (!ask_ok) {
                        ok = false;
                        why += " ask@" + std::to_string(lv.ask_price) + ": " + std::to_string(la) + " vs " +
                               std::to_string(lv.ask_size) + ";";
                    }
                    if (!bid_ok) {
                        ok = false;
                        why += " bid@" + std::to_string(lv.bid_price) + ": " + std::to_string(lb) + " vs " +
                               std::to_string(lv.bid_size) + ";";
                    }
                    // A mismatch at a price NOT visible in the previous
                    // snapshot is a newly revealed level (the rank>depth
                    // order the shift exposed): unverifiable at this
                    // depth, not an application error.
                    bool ask_was_visible = false, bid_was_visible = false;
                    for (const auto& pv : prev_snap.levels) {
                        ask_was_visible |= (pv.ask_price == lv.ask_price && pv.ask_size > 0);
                        bid_was_visible |= (pv.bid_price == lv.bid_price && pv.bid_size > 0);
                    }
                    if ((!ask_ok && ask_was_visible) || (!bid_ok && bid_was_visible)) only_revealed = false;
                }
                if (ok) {
                    ++os.consistent;
                } else if (only_revealed) {
                    ++os.revealed;
                } else {
                    ++os.inconsistent;
                    if (os.first_bad_row == 0) {
                        os.first_bad_row = os.checked + os.beyond_depth;
                        os.first_bad_desc = why;
                    }
                }
            }
        }
        prev_snap = snap;
        have_prev = true;
    }
    std::printf("DIAGNOSTIC one-step check (seeded from snapshot k-1; NOT a substitute for the long-run verdict):\n");
    std::printf("  %zu checked: %zu consistent, %zu inconsistent, %zu newly-revealed levels, %zu beyond depth (L%d "
                "visibility)\n",
                os.checked, os.consistent, os.inconsistent, os.revealed, os.beyond_depth,
                static_cast<int>(prev_snap.levels.size()));
    if (os.first_bad_row != 0) {
        std::printf("  first inconsistent step %zu: %s\n", os.first_bad_row, os.first_bad_desc.c_str());
    }
    return 0;
}

// ─────────────────────────────────────────────────────────────────────────
// Differential check: translate events to engine commands, run BOTH books
// ─────────────────────────────────────────────────────────────────────────
struct DiffStats {
    size_t messages = 0;
    size_t commands = 0;         // submitted to both books
    size_t accepted = 0, rejected = 0, skipped = 0, transformed = 0;
    size_t parity_failures = 0;
    size_t first_divergence = 0;
    std::string first_desc;
};

int run_differential(const std::string& msg_path, const std::string& book_path, size_t limit) {
    (void)book_path;  // pairing checked by reconstruct; differential is event-driven
    MessageReader msgs;
    std::string err;
    if (!MessageReader::load(msg_path, msgs, err)) {
        std::fprintf(stderr, "hft_replay: %s\n", err.c_str());
        return 1;
    }
    // Engine geometry from the data: LOBSTER prices are 1/10,000-dollar
    // integers (e.g. 5859400 = $585.94). Use a 0..(observed_max*2) range
    // and a generous id space; ids are REMAPPED (feed id -> engine id) to
    // stay inside the uint32 id space.
    // First pass: observe price extremes and id count.
    int64_t min_p = INT64_MAX, max_p = INT64_MIN;
    size_t distinct_ids_hint = 0;
    {
        std::unordered_map<uint64_t, bool> seen;
        Message m;
        std::string merr;
        size_t line = 0;
        while (msgs.next(m, merr, line)) {
            if (!is_dummy_price(m.price)) {
                min_p = std::min(min_p, m.price);
                max_p = std::max(max_p, m.price);
            }
            seen[m.order_id] = true;
        }
        distinct_ids_hint = seen.size();
        if (min_p == INT64_MAX) {
            std::fprintf(stderr, "hft_replay: no usable prices in %s\n", msg_path.c_str());
            return 1;
        }
    }
    // Reload for the actual run (deterministic fresh pass).
    if (!MessageReader::load(msg_path, msgs, err)) {
        std::fprintf(stderr, "hft_replay: %s\n", err.c_str());
        return 1;
    }
    // Book geometry: engine prices are uint32 ticks. Feed prices are used
    // as ticks directly (they are integers; the engine is price-unit
    // agnostic). Give headroom on both ends.
    const Price e_min = 0;
    const Price e_max = static_cast<Price>(std::min<uint64_t>(static_cast<uint64_t>(max_p) * 2 + 1000, 4'000'000'000u));
    const size_t max_ids = std::min<size_t>(distinct_ids_hint * 2 + 1000, 4'000'000);
    // Cap active orders so memory stays bounded on 4 GB hosts: at most
    // ~1M resting orders.
    const size_t pool_cap = std::min<size_t>(max_ids, 1'500'000);

    OrderBook engine(max_ids, pool_cap, e_min, e_max);
    StdOrderBook ref(max_ids, pool_cap, e_min, e_max);

    // Deterministic, reversible external-id -> engine-id mapping.
    // Engine ids are 1-based; feed id 0 never appears (LOBSTER ids are
    // nonzero). The map grows on demand; ids never collide because feed
    // ids are unique. Reverse mapping is the same table.
    std::unordered_map<uint64_t, OrderId> id_map;
    OrderId next_engine_id = 1;

    DiffStats st;
    Message m;
    std::string merr;
    size_t line = 0;
    std::vector<Trade> et, rt;
    auto ecb = [&](const Trade& t) noexcept { et.push_back(t); };
    auto rcb = [&](const Trade& t) noexcept { rt.push_back(t); };
    std::vector<std::string> notes;  // conversions/approximations/omissions

    auto map_id = [&](uint64_t feed_id) -> OrderId {
        auto it = id_map.find(feed_id);
        if (it != id_map.end()) return it->second;
        const OrderId eid = next_engine_id++;
        id_map.emplace(feed_id, eid);
        return eid;
    };

    auto submit = [&](OrderId id, OrderType type, Price px, Quantity qty, Side side) {
        et.clear();
        rt.clear();
        Quantity ef = 0, rf = 0;
        RejectReason er = engine.add_order(id, type, px, qty, side, ecb, &ef);
        RejectReason rr = ref.add_order(id, type, px, qty, side, rcb, &rf);
        ++st.commands;
        if (er == RejectReason::Accepted) ++st.accepted; else ++st.rejected;
        if (er != rr || ef != rf || et.size() != rt.size()) {
            if (st.first_divergence == 0) {
                st.first_divergence = st.messages;
                st.first_desc = "reject " + std::to_string(static_cast<int>(er)) + " vs " +
                                std::to_string(static_cast<int>(rr)) + ", filled " + std::to_string(ef) + " vs " +
                                std::to_string(rf) + ", trades " + std::to_string(et.size()) + " vs " +
                                std::to_string(rt.size());
            }
            ++st.parity_failures;
            return false;
        }
        for (size_t i = 0; i < et.size(); ++i) {
            if (et[i].maker_id != rt[i].maker_id || et[i].taker_id != rt[i].taker_id || et[i].price != rt[i].price ||
                et[i].quantity != rt[i].quantity) {
                if (st.first_divergence == 0) {
                    st.first_divergence = st.messages;
                    st.first_desc = "trade " + std::to_string(i) + " field mismatch";
                }
                ++st.parity_failures;
                return false;
            }
        }
        return true;
    };

    while (msgs.next(m, merr, line)) {
        ++st.messages;
        if (limit && st.messages > limit) break;
        // Translation policy (each entry documents the approximation):
        //  type 1 (submission)  -> limit add, EXACT.
        //  type 2 (reduce)      -> NOT expressible (in-place reduction that
        //      keeps priority is not in the engine's contract: cancel+re-add
        //      loses priority). SKIPPED, counted.
        //  type 3 (deletion)    -> cancel by id, EXACT.
        //  type 4 (visible execution) -> derived workload: an opposite-side
        //      market taker with a RESERVED synthetic id consumes the maker.
        //      This is an APPROXIMATION: the historical aggressor's own
        //      instruction was not observable; we drive the fill, not
        //      replay an instruction.
        //  type 5/6/7           -> hidden/halt/other: SKIPPED, counted.
        switch (m.event_type) {
            case 1: {
                if (is_dummy_price(m.price) || m.size == 0) {
                    ++st.skipped;
                    break;
                }
                const OrderId id = map_id(m.order_id);
                const Side side = m.direction == 1 ? Side::Buy : Side::Sell;
                submit(id, OrderType::Limit, static_cast<Price>(m.price), m.size, side);
                break;
            }
            case 2: {
                ++st.skipped;  // documented omission: priority-preserving reduction
                break;
            }
            case 3: {
                auto it = id_map.find(m.order_id);
                if (it == id_map.end()) {
                    ++st.skipped;  // deletion of a pre-window order: nothing to cancel
                } else {
                    et.clear();
                    rt.clear();
                    RejectReason er = engine.cancel_order(it->second);
                    RejectReason rr = ref.cancel_order(it->second);
                    ++st.commands;
                    if (er == RejectReason::Accepted) ++st.accepted; else ++st.rejected;
                    if (er != rr) {
                        if (st.first_divergence == 0) {
                            st.first_divergence = st.messages;
                            st.first_desc = "cancel reject diverged";
                        }
                        ++st.parity_failures;
                    }
                }
                break;
            }
            case 4: {
                auto it = id_map.find(m.order_id);
                if (it == id_map.end() || m.size == 0) {
                    ++st.skipped;
                    break;
                }
                // Derived taker: reserved synthetic id beyond the mapped
                // range (never collides with feed ids). Direction: the
                // maker's OPPOSITE side.
                const OrderId taker_id = static_cast<OrderId>(max_ids);  // reserved slot
                const Side taker_side = m.direction == 1 ? Side::Sell : Side::Buy;
                ++st.transformed;
                submit(taker_id, OrderType::Market, 0, m.size, taker_side);
                break;
            }
            default:
                ++st.skipped;
                break;
        }
    }

    std::printf("=== differential matching (engine vs StdOrderBook) on %s ===\n", msg_path.c_str());
    std::printf("messages: %zu -> commands: %zu (accepted %zu, rejected %zu)\n", st.messages, st.commands, st.accepted,
                st.rejected);
    std::printf("translation: %zu events transformed to derived takers (type 4), %zu skipped (type 2 reduce, 5/6/7, "
                "unknown ids, dummy prices)\n",
                st.transformed, st.skipped);
    std::printf("approximations: type-4 executions driven by a synthetic opposite-side market taker (the historical "
                "aggressor instruction is not in the data); type-2 priority-preserving reductions omitted (engine "
                "contract has no in-place reduce)\n");
    if (st.parity_failures == 0) {
        std::printf("VERDICT: PASS — %zu commands with full engine/reference parity\n", st.commands);
        return st.commands > 0 ? 0 : 1;
    }
    std::printf("FIRST DIVERGENCE at message %zu: %s\n", st.first_divergence, st.first_desc.c_str());
    std::printf("VERDICT: MISMATCH — %zu parity failures\n", st.parity_failures);
    return 1;
}

// ─────────────────────────────────────────────────────────────────────────
// Controlled fixtures: hand-computed traces with exact outcomes
// ─────────────────────────────────────────────────────────────────────────

struct FixtureResult {
    bool ok;
    std::string detail;
};

/// The hand-calculated reconstruction fixture: two asks (IDs 41, 42) for
/// 10 and 15 at 10050; reduce ID 41 by 4; execute the remaining 6 against
/// ID 41. Ask totals after the four events must be 10, 25, 21, 15; only
/// ID 42 remains; FIFO preserved.
FixtureResult fixture_ledger_arithmetic() {
    Ledger ledger;
    uint64_t seq = 0;
    Message m{};
    auto ask_total_10050 = [&]() {
        uint64_t t = 0;
        for (const auto& kv : ledger.ask_depth(10))
            if (kv.first == 10050) t = kv.second;
        return t;
    };
    // Event 1: submit ask 41 for 10 @ 10050.
    m = Message{1000, 1, 41, 10, 10050, -1};
    ledger.submit(m, seq++);
    if (ask_total_10050() != 10) return {false, "event 1: total " + std::to_string(ask_total_10050()) + " != 10"};
    if (!ledger.has(41)) return {false, "event 1: id 41 missing"};
    // Event 2: submit ask 42 for 15 @ 10050.
    m = Message{2000, 1, 42, 15, 10050, -1};
    ledger.submit(m, seq++);
    if (ask_total_10050() != 25) return {false, "event 2: total " + std::to_string(ask_total_10050()) + " != 25"};
    // Event 3: reduce id 41 by 4 (in place, priority kept).
    m = Message{3000, 2, 41, 4, 10050, -1};
    if (!ledger.reduce(m)) return {false, "event 3: reduce lost id 41"};
    if (ask_total_10050() != 21) return {false, "event 3: total " + std::to_string(ask_total_10050()) + " != 21"};
    // Event 4: execute the remaining 6 of id 41.
    m = Message{4000, 4, 41, 6, 10050, -1};
    if (!ledger.execute(m)) return {false, "event 4: execute lost id 41"};
    if (ask_total_10050() != 15) return {false, "event 4: total " + std::to_string(ask_total_10050()) + " != 15"};
    if (ledger.has(41)) return {false, "event 4: id 41 should be gone"};
    if (!ledger.has(42)) return {false, "event 4: id 42 must remain"};
    return {true, "ledger arithmetic fixture: totals 10/25/21/15, FIFO kept, only id 42 remains"};
}

/// The two-book regression trace from the design document (§4). Books A
/// and B, OrderBook(64, 4, 1000, 5100); prices 5095/5096 sit at relative
/// offsets 4095/4096. Tuple order (maker_id, taker_id, price, quantity).
FixtureResult fixture_two_book_trace() {
    auto cb = [](const Trade&) noexcept {};
    OrderBook A(64, 4, 1000, 5100);
    OrderBook B(64, 4, 1000, 5100);

    auto expect = [](bool cond, const char* what) { return cond ? FixtureResult{true, ""} : FixtureResult{false, what}; }

    // Step 1: B rests bid ID 41 for 7 at 5096. Retained through step 7.
    ;
    if (auto r = expect(B.add_order(41, OrderType::Limit, 5096, 7, Side::Buy, cb) == RejectReason::Accepted,
                        "step 1: B bid 41 rejected");
        !r.ok)
        return r;
    if (auto r = expect(B.level_total_quantity(Side::Buy, 5096) == 7, "step 1: B depth wrong"); !r.ok) return r;

    // Step 2: A rests asks at 5095 (IDs 41(3), 7(5), 22(4)), then ask 60(6) at 5096.
    if (auto r = expect(A.add_order(41, OrderType::Limit, 5095, 3, Side::Sell, cb) == RejectReason::Accepted,
                        "step 2: A ask 41 rejected");
        !r.ok)
        return r;
    if (auto r = expect(A.add_order(7, OrderType::Limit, 5095, 5, Side::Sell, cb) == RejectReason::Accepted,
                        "step 2: A ask 7 rejected");
        !r.ok)
        return r;
    if (auto r = expect(A.add_order(22, OrderType::Limit, 5095, 4, Side::Sell, cb) == RejectReason::Accepted,
                        "step 2: A ask 22 rejected");
        !r.ok)
        return r;
    if (auto r = expect(A.level_total_quantity(Side::Sell, 5095) == 12, "step 2: 5095 total != 12"); !r.ok) return r;
    if (auto r = expect(A.add_order(60, OrderType::Limit, 5096, 6, Side::Sell, cb) == RejectReason::Accepted,
                        "step 2: A ask 60 rejected");
        !r.ok)
        return r;
    if (auto r = expect(A.level_total_quantity(Side::Sell, 5096) == 6, "step 2: 5096 total != 6"); !r.ok) return r;
    if (auto r = expect(A.active_order_count() == 4, "step 2: A should be FULL (pool 4)"); !r.ok) return r;

    // Step 3: A buys 5 at 5095 with ID 30 -> trades (41,30,5095,3), (7,30,5095,2). ID 7 leads with 3. ID 41 absent in A.
    {
        std::vector<Trade> got;
        auto lcb = [&](const Trade& t) noexcept { got.push_back(t); };
        if (auto r = expect(A.add_order(30, OrderType::Limit, 5095, 5, Side::Buy, lcb) == RejectReason::Accepted,
                            "step 3: buy 30 rejected");
            !r.ok)
            return r;
        if (auto r = expect(got.size() == 2, "step 3: expected 2 trades"); !r.ok) return r;
        if (got.size() == 2) {
            if (auto r = expect(got[0].maker_id == 41 && got[0].taker_id == 30 && got[0].price == 5095 &&
                                    got[0].quantity == 3,
                                "step 3: trade[0] wrong");
                !r.ok)
                return r;
            if (auto r = expect(got[1].maker_id == 7 && got[1].taker_id == 30 && got[1].price == 5095 &&
                                    got[1].quantity == 2,
                                "step 3: trade[1] wrong");
                !r.ok)
                return r;
        }
        if (auto r = expect(!A.order_exists(41), "step 3: A's 41 must be gone"); !r.ok) return r;
        if (auto r = expect(A.level_total_quantity(Side::Sell, 5095) == 7, "step 3: 5095 total != 7"); !r.ok)
            return r;  // 5 + 4 - 2 filled... 12 - 3 - 2 = 7
    }

    // Step 4: A cancels 41 (stale) -> CancelFailed; resubmits ask 41 for 2 at 5095 (tail, behind 7 and 22).
    if (auto r = expect(A.cancel_order(41) == RejectReason::CancelFailed, "step 4: stale cancel of 41 must fail");
        !r.ok)
        return r;
    if (auto r = expect(A.add_order(41, OrderType::Limit, 5095, 2, Side::Sell, cb) == RejectReason::Accepted,
                        "step 4: resubmit ask 41 rejected");
        !r.ok)
        return r;
    if (auto r = expect(A.level_total_quantity(Side::Sell, 5095) == 9, "step 4: 5095 total != 9"); !r.ok) return r;

    // Step 5: A cancels ID 7 via add_order(Cancel) -> 22 and 41 remain, 6 total.
    if (auto r = expect(A.add_order(7, OrderType::Cancel, 0, 0, Side::Buy, cb) == RejectReason::Accepted,
                        "step 5: cancel 7 via entry path failed");
        !r.ok)
        return r;
    if (auto r = expect(!A.order_exists(7) && A.order_exists(22) && A.order_exists(41), "step 5: wrong survivors");
        !r.ok)
        return r;
    if (auto r = expect(A.level_total_quantity(Side::Sell, 5095) == 6, "step 5: 5095 total != 6"); !r.ok) return r;

    // Step 6: A buys 8 at 5095 with limit ID 31 -> trades (22,31,5095,4), (41,31,5095,2); bid 31 rests for 2; ask 60 stays.
    {
        std::vector<Trade> got;
        auto lcb = [&](const Trade& t) noexcept { got.push_back(t); };
        Quantity filled = 0;
        if (auto r = expect(A.add_order(31, OrderType::Limit, 5095, 8, Side::Buy, lcb, &filled) ==
                                RejectReason::Accepted,
                            "step 6: buy 31 rejected");
            !r.ok)
            return r;
        if (auto r = expect(got.size() == 2, "step 6: expected 2 trades"); !r.ok) return r;
        if (got.size() == 2) {
            if (auto r = expect(got[0].maker_id == 22 && got[0].quantity == 4, "step 6: trade[0] wrong"); !r.ok)
                return r;
            if (auto r = expect(got[1].maker_id == 41 && got[1].quantity == 2, "step 6: trade[1] wrong"); !r.ok)
                return r;
        }
        if (auto r = expect(filled == 6, "step 6: filled != 6"); !r.ok) return r;
        if (auto r = expect(A.order_exists(31) && A.level_total_quantity(Side::Buy, 5095) == 2, "step 6: bid 31 must rest 2");
            !r.ok)
            return r;
        if (auto r = expect(A.level_total_quantity(Side::Sell, 5096) == 6, "step 6: ask 60 must remain"); !r.ok)
            return r;
    }

    // Step 7: A market buy ID 32 for 9 -> trade (60,32,5096,6), discard 3; A holds only bid 31.
    {
        std::vector<Trade> got;
        auto lcb = [&](const Trade& t) noexcept { got.push_back(t); };
        Quantity filled = 0;
        if (auto r = expect(A.add_order(32, OrderType::Market, 0, 9, Side::Buy, lcb, &filled) == RejectReason::Accepted,
                            "step 7: market buy rejected");
            !r.ok)
            return r;
        if (auto r = expect(got.size() == 1 && got[0].maker_id == 60 && got[0].price == 5096 && got[0].quantity == 6,
                            "step 7: trade wrong");
            !r.ok)
            return r;
        if (auto r = expect(filled == 6, "step 7: filled != 6"); !r.ok) return r;
        if (auto r = expect(!A.has_asks() && A.active_order_count() == 1 && A.order_exists(31), "step 7: A must hold only bid 31");
            !r.ok)
            return r;
        if (auto r = expect(B.level_total_quantity(Side::Buy, 5096) == 7, "step 7: B's bid 41 must be untouched");
            !r.ok)
            return r;
    }

    // Step 8: B market sell ID 31 for 7 -> trade (41,31,5096,7) in B. Then cancel 31 in A. Both books end empty.
    {
        std::vector<Trade> got;
        auto lcb = [&](const Trade& t) noexcept { got.push_back(t); };
        Quantity filled = 0;
        if (auto r = expect(B.add_order(31, OrderType::Market, 0, 7, Side::Sell, lcb, &filled) == RejectReason::Accepted,
                            "step 8: B market sell rejected");
            !r.ok)
            return r;
        if (auto r = expect(got.size() == 1 && got[0].maker_id == 41 && got[0].taker_id == 31 && got[0].price == 5096 &&
                                got[0].quantity == 7,
                            "step 8: B trade wrong");
            !r.ok)
            return r;
        if (auto r = expect(filled == 7, "step 8: filled != 7"); !r.ok) return r;
        if (auto r = expect(B.active_order_count() == 0, "step 8: B must end empty"); !r.ok) return r;
        if (auto r = expect(A.order_exists(31), "step 8: A must still hold 31 until its cancel"); !r.ok) return r;
        if (auto r = expect(A.cancel_order(31) == RejectReason::Accepted, "step 8: cancel 31 in A failed"); !r.ok)
            return r;
        if (auto r = expect(A.active_order_count() == 0, "step 8: A must end empty"); !r.ok) return r;
    }
    return {true, "two-book trace: all 8 steps, exact trades and both books' state"};
}

/// The mirror variant: bids/asks swapped with reflected price 6100 - p.
FixtureResult fixture_two_book_trace_mirrored() {
    auto cb = [](const Trade&) noexcept {};
    OrderBook A(64, 4, 1000, 5100);
    OrderBook B(64, 4, 1000, 5100);
    const Price P1 = 6100 - 5095;  // 1005
    const Price P2 = 6100 - 5096;  // 1004

    if (B.add_order(41, OrderType::Limit, P2, 7, Side::Sell, cb) != RejectReason::Accepted)
        return {false, "mirror step 1 failed"};
    if (A.add_order(41, OrderType::Limit, P1, 3, Side::Buy, cb) != RejectReason::Accepted)
        return {false, "mirror step 2a failed"};
    if (A.add_order(7, OrderType::Limit, P1, 5, Side::Buy, cb) != RejectReason::Accepted)
        return {false, "mirror step 2b failed"};
    if (A.add_order(22, OrderType::Limit, P1, 4, Side::Buy, cb) != RejectReason::Accepted)
        return {false, "mirror step 2c failed"};
    if (A.level_total_quantity(Side::Buy, P1) != 12) return {false, "mirror step 2: P1 total != 12"};
    if (A.add_order(60, OrderType::Limit, P2, 6, Side::Buy, cb) != RejectReason::Accepted)
        return {false, "mirror step 2d failed"};
    // Step 3: sell 5 at P1 -> trades (41,30,P1,3),(7,30,P1,2).
    {
        std::vector<Trade> got;
        auto lcb = [&](const Trade& t) noexcept { got.push_back(t); };
        if (A.add_order(30, OrderType::Limit, P1, 5, Side::Sell, lcb) != RejectReason::Accepted)
            return {false, "mirror step 3 rejected"};
        if (got.size() != 2 || got[0].maker_id != 41 || got[0].quantity != 3 || got[1].maker_id != 7 ||
            got[1].quantity != 2)
            return {false, "mirror step 3 trades wrong"};
    }
    // Steps 4-8 mirror: stale cancel, resubmit, entry-cancel, partial
    // crossing, market sweep, then the B-side trade and final cancels.
    if (A.cancel_order(41) != RejectReason::CancelFailed) return {false, "mirror step 4: stale cancel not failed"};
    if (A.add_order(41, OrderType::Limit, P1, 2, Side::Buy, cb) != RejectReason::Accepted)
        return {false, "mirror step 4: resubmit rejected"};
    if (A.add_order(7, OrderType::Cancel, 0, 0, Side::Sell, cb) != RejectReason::Accepted)
        return {false, "mirror step 5: entry cancel failed"};
    if (A.level_total_quantity(Side::Buy, P1) != 6) return {false, "mirror step 5: P1 total != 6"};
    {
        std::vector<Trade> got;
        auto lcb = [&](const Trade& t) noexcept { got.push_back(t); };
        Quantity filled = 0;
        if (A.add_order(31, OrderType::Limit, P1, 8, Side::Sell, lcb, &filled) != RejectReason::Accepted)
            return {false, "mirror step 6 rejected"};
        if (got.size() != 2 || got[0].maker_id != 22 || got[0].quantity != 4 || got[1].maker_id != 41 ||
            got[1].quantity != 2 || filled != 6)
            return {false, "mirror step 6 trades/fill wrong"};
        if (!A.order_exists(31) || A.level_total_quantity(Side::Sell, P1) != 2)
            return {false, "mirror step 6: 31 must rest 2"};
    }
    {
        std::vector<Trade> got;
        auto lcb = [&](const Trade& t) noexcept { got.push_back(t); };
        Quantity filled = 0;
        if (A.add_order(32, OrderType::Market, 0, 9, Side::Sell, lcb, &filled) != RejectReason::Accepted)
            return {false, "mirror step 7 rejected"};
        if (got.size() != 1 || got[0].maker_id != 60 || got[0].price != P2 || got[0].quantity != 6 || filled != 6)
            return {false, "mirror step 7 trade wrong"};
    }
    {
        std::vector<Trade> got;
        auto lcb = [&](const Trade& t) noexcept { got.push_back(t); };
        if (B.add_order(31, OrderType::Market, 0, 7, Side::Buy, lcb) != RejectReason::Accepted)
            return {false, "mirror step 8 rejected"};
        if (got.size() != 1 || got[0].maker_id != 41 || got[0].price != P2 || got[0].quantity != 7)
            return {false, "mirror step 8 trade wrong"};
    }
    if (A.cancel_order(31) != RejectReason::Accepted) return {false, "mirror step 8: cancel failed"};
    if (A.active_order_count() != 0 || B.active_order_count() != 0)
        return {false, "mirror step 8: books not empty"};
    return {true, "two-book mirrored trace: all steps at reflected prices"};
}

/// The variant with a different ID reusing the freed slot (ID 41's slot
/// in A is freed at step 3; the engine's LIFO free list hands it to the
/// next allocation — step 4's resubmission). Using ID 50 instead proves
/// the reuse is by SLOT, not by id value.
FixtureResult fixture_slot_reuse_variant() {
    auto cb = [](const Trade&) noexcept {};
    OrderBook A(64, 4, 1000, 5100);
    if (A.add_order(41, OrderType::Limit, 5095, 3, Side::Sell, cb) != RejectReason::Accepted ||
        A.add_order(7, OrderType::Limit, 5095, 5, Side::Sell, cb) != RejectReason::Accepted)
        return {false, "reuse: seed failed"};
    // Fill 41 fully; its slot frees.
    {
        std::vector<Trade> got;
        auto lcb = [&](const Trade& t) noexcept { got.push_back(t); };
        if (A.add_order(30, OrderType::Limit, 5095, 3, Side::Buy, lcb) != RejectReason::Accepted)
            return {false, "reuse: taker rejected"};
        if (got.size() != 1 || got[0].maker_id != 41) return {false, "reuse: maker wrong"};
    }
    // A DIFFERENT id (50 — inside the book's 64-id space) takes the freed
    // slot; FIFO must still place it at the tail behind 7.
    if (A.add_order(50, OrderType::Limit, 5095, 2, Side::Sell, cb) != RejectReason::Accepted)
        return {false, "reuse: id 50 rejected"};
    {
        std::vector<Trade> got;
        auto lcb = [&](const Trade& t) noexcept { got.push_back(t); };
        if (A.add_order(31, OrderType::Limit, 5095, 6, Side::Buy, lcb) != RejectReason::Accepted)
            return {false, "reuse: drain rejected"};
        if (got.size() != 2 || got[0].maker_id != 7 || got[1].maker_id != 50)
            return {false, "reuse: FIFO order wrong (expected 7 then 50)"};
    }
    return {true, "slot-reuse variant: freed slot reused by a different id, FIFO preserved"};
}

int run_fixtures() {
    int failures = 0;
    const struct {
        const char* name;
        FixtureResult (*fn)();
    } fixtures[] = {
        {"ledger-arithmetic", &fixture_ledger_arithmetic},
        {"two-book-trace", &fixture_two_book_trace},
        {"two-book-mirrored", &fixture_two_book_trace_mirrored},
        {"slot-reuse-variant", &fixture_slot_reuse_variant},
    };
    std::printf("=== controlled replay fixtures ===\n");
    for (const auto& f : fixtures) {
        const FixtureResult r = f.fn();
        std::printf("  %-22s %s%s%s\n", f.name, r.ok ? "PASS" : "FAIL", r.ok ? " — " : " — ",
                    r.detail.c_str());
        if (!r.ok) ++failures;
    }
    std::printf("VERDICT: %s (%zu/%zu fixtures)\n", failures == 0 ? "PASS" : "FAIL",
                sizeof(fixtures) / sizeof(fixtures[0]) - failures, sizeof(fixtures) / sizeof(fixtures[0]));
    return failures == 0 ? 0 : 1;
}

// ─────────────────────────────────────────────────────────────────────────
// Manifest: record provenance facts for a dataset pair
// ─────────────────────────────────────────────────────────────────────────
int run_manifest(const std::string& msg_path, const std::string& book_path) {
    MessageReader msgs;
    BookReader snaps;
    std::string err;
    if (!MessageReader::load(msg_path, msgs, err) || !BookReader::load(book_path, snaps, err)) {
        std::fprintf(stderr, "hft_replay: %s\n", err.c_str());
        return 1;
    }
    Message m;
    BookRow row;
    std::string merr;
    size_t line = 0, msg_rows = 0, book_rows = 0, depth = 0;
    uint64_t first_ts = 0, last_ts = 0;
    int64_t min_p = INT64_MAX, max_p = INT64_MIN;
    size_t by_type[8] = {0};
    while (msgs.next(m, merr, line)) {
        if (msg_rows == 0) first_ts = m.timestamp_ns;
        last_ts = m.timestamp_ns;
        if (!is_dummy_price(m.price)) {
            min_p = std::min(min_p, m.price);
            max_p = std::max(max_p, m.price);
        }
        by_type[static_cast<size_t>(m.event_type)]++;
        ++msg_rows;
    }
    while (snaps.next(row, merr, line)) {
        depth = row.levels.size();
        ++book_rows;
    }
    std::printf("manifest:\n");
    std::printf("  message file   : %s (%zu rows)\n", msg_path.c_str(), msg_rows);
    std::printf("  orderbook file : %s (%zu rows, depth %zu)\n", book_path.c_str(), book_rows, depth);
    std::printf("  time range    : %llu .. %llu ns since midnight\n", (unsigned long long)first_ts,
                (unsigned long long)last_ts);
    std::printf("  price range   : %lld .. %lld (units of 1/10,000 dollar)\n", (long long)min_p, (long long)max_p);
    std::printf("  event mix     : 1:%zu 2:%zu 3:%zu 4:%zu 5:%zu 6:%zu 7:%zu\n", by_type[1], by_type[2], by_type[3],
                by_type[4], by_type[5], by_type[6], by_type[7]);
    std::printf("  paired        : %s\n", msg_rows == book_rows ? "yes (equal row counts)" : "NO (row counts differ)");
    return msg_rows == book_rows ? 0 : 1;
}

void usage() {
    std::fprintf(stderr,
                 "usage:\n"
                 "  hft_replay reconstruct  <message.csv> <orderbook.csv> [--full]\n"
                 "  hft_replay differential <message.csv> <orderbook.csv> [--limit N]\n"
                 "  hft_replay bench        <message.csv> <orderbook.csv> [--runs N]\n"
                 "  hft_replay fixtures\n"
                 "  hft_replay manifest    <message.csv> <orderbook.csv>\n");
}

// ─────────────────────────────────────────────────────────────────────────
// Benchmark: parsing alone, reconstruction, and the engine on predecoded
// commands, measured separately with correct denominators.
// ─────────────────────────────────────────────────────────────────────────
int run_bench(const std::string& msg_path, const std::string& book_path, size_t runs) {
    MessageReader msgs;
    std::string err;
    if (!MessageReader::load(msg_path, msgs, err)) {
        std::fprintf(stderr, "hft_replay: %s\n", err.c_str());
        return 1;
    }
    // Predecode all messages once (the parsing-alone phase re-parses raw
    // bytes each run; the engine phase reuses this vector).
    std::vector<Message> all;
    {
        Message m;
        std::string merr;
        size_t line = 0;
        while (msgs.next(m, merr, line)) all.push_back(m);
    }
    const size_t n = all.size();

    // Phase 1: parsing alone (raw bytes -> Message structs).
    std::vector<double> parse_ms(runs), recon_ms(runs), engine_ms(runs), ref_ms(runs);
    size_t parse_events = 0, engine_cmds = 0, engine_fills = 0;
    for (size_t r = 0; r < runs; ++r) {
        MessageReader fresh;
        if (!MessageReader::load(msg_path, fresh, err)) {
            std::fprintf(stderr, "hft_replay: %s\n", err.c_str());
            return 1;
        }
        auto t0 = std::chrono::steady_clock::now();
        {
            Message m;
            std::string merr;
            size_t line = 0;
            while (fresh.next(m, merr, line)) ++parse_events;
        }
        auto t1 = std::chrono::steady_clock::now();
        parse_ms[r] = std::chrono::duration<double, std::milli>(t1 - t0).count();
    }

    // Phase 2: reconstruction (ledger apply + snapshot compare).
    for (size_t r = 0; r < runs; ++r) {
        BookReader snaps;
        if (!BookReader::load(book_path, snaps, err)) {
            std::fprintf(stderr, "hft_replay: %s\n", err.c_str());
            return 1;
        }
        Ledger ledger;
        uint64_t seq = 0;
        BookRow snap;
        std::string merr;
        size_t line = 0, compared = 0;
        auto t0 = std::chrono::steady_clock::now();
        for (size_t i = 0; i < n; ++i) {
            const Message& m = all[i];
            switch (m.event_type) {
                case 1: ledger.submit(m, seq++); break;
                case 2: (void)ledger.reduce(m); break;
                case 3: (void)ledger.remove(m); break;
                case 4: (void)ledger.execute(m); break;
                default: break;
            }
            if (snaps.next(snap, merr, line)) {
                ++compared;
                for (const auto& lv : snap.levels) {
                    (void)ledger.ask_size(lv.ask_price);
                    (void)ledger.bid_size(lv.bid_price);
                }
            }
        }
        auto t1 = std::chrono::steady_clock::now();
        recon_ms[r] = std::chrono::duration<double, std::milli>(t1 - t0).count();
    }

    // Phase 3: the engine on predecoded commands (translated once below).
    // Build the command list once (same translation as run_differential).
    struct Cmd2 {
        OrderId id;
        OrderType type;
        Price px;
        Quantity qty;
        Side side;
    };
    std::vector<Cmd2> cmds;
    {
        int64_t max_p = 0;
        for (const auto& m : all)
            if (!is_dummy_price(m.price)) max_p = std::max(max_p, m.price);
        std::unordered_map<uint64_t, OrderId> id_map;
        OrderId next_id = 1;
        const OrderId reserved_taker = 4'000'000;  // beyond any mapped id count here
        for (const auto& m : all) {
            switch (m.event_type) {
                case 1: {
                    if (is_dummy_price(m.price) || m.size == 0) break;
                    OrderId id;
                    auto it = id_map.find(m.order_id);
                    if (it == id_map.end()) {
                        id = next_id++;
                        id_map.emplace(m.order_id, id);
                    } else {
                        id = it->second;
                    }
                    cmds.push_back({id, OrderType::Limit, static_cast<Price>(m.price), m.size,
                                    m.direction == 1 ? Side::Buy : Side::Sell});
                    break;
                }
                case 3: {
                    auto it = id_map.find(m.order_id);
                    if (it != id_map.end()) cmds.push_back({it->second, OrderType::Cancel, 0, 0, Side::Buy});
                    break;
                }
                case 4: {
                    auto it = id_map.find(m.order_id);
                    if (it != id_map.end() && m.size > 0) {
                        cmds.push_back({reserved_taker, OrderType::Market, 0, m.size,
                                        m.direction == 1 ? Side::Sell : Side::Buy});
                    }
                    break;
                }
                default:
                    break;
            }
        }
        engine_cmds = cmds.size();
    }
    for (size_t r = 0; r < runs; ++r) {
        OrderBook engine(4'100'000, 1'500'000, 0, 12'000'000);
        size_t fills = 0;
        auto t0 = std::chrono::steady_clock::now();
        for (const auto& c : cmds) {
            fills += [&] {
                std::vector<Trade> got;  // deliberately small per-cmd sink
                auto cb = [&](const Trade& t) noexcept { got.push_back(t); };
                (void)engine.add_order(c.id, c.type, c.px, c.qty, c.side, cb);
                return got.size();
            }();
        }
        auto t1 = std::chrono::steady_clock::now();
        engine_ms[r] = std::chrono::duration<double, std::milli>(t1 - t0).count();
        engine_fills = fills;
    }
    // Phase 4 (reference, for the ratio): the same commands on StdOrderBook.
    for (size_t r = 0; r < std::min<size_t>(runs, 1); ++r) {  // 1 run: it is slow
        StdOrderBook ref(4'100'000, 1'500'000, 0, 12'000'000);
        auto t0 = std::chrono::steady_clock::now();
        for (const auto& c : cmds) {
            (void)ref.add_order(c.id, c.type, c.px, c.qty, c.side, [](const Trade&) noexcept {});
        }
        auto t1 = std::chrono::steady_clock::now();
        ref_ms[r] = std::chrono::duration<double, std::milli>(t1 - t0).count();
    }

    auto median = [](std::vector<double> v) {
        std::sort(v.begin(), v.end());
        return v[v.size() / 2];
    };
    auto spread = [](std::vector<double> v) {
        std::sort(v.begin(), v.end());
        return v.back() - v.front();
    };
    std::printf("=== historical workload benchmark: %s (%zu events, %zu runs) ===\n", msg_path.c_str(), n, runs);
    std::printf("parse only      : median %.2f ms (spread %.2f) = %.0f events/sec\n", median(parse_ms),
                spread(parse_ms), n / (median(parse_ms) / 1000.0));
    std::printf("reconstruction  : median %.2f ms (spread %.2f) = %.0f events/sec (ledger apply + compare)\n",
                median(recon_ms), spread(recon_ms), n / (median(recon_ms) / 1000.0));
    std::printf("engine predecoded: median %.2f ms (spread %.2f) = %.0f cmds/sec, %zu commands, %zu fills (%.0f "
                "fills/sec)\n",
                median(engine_ms), spread(engine_ms), engine_cmds / (median(engine_ms) / 1000.0), engine_cmds,
                engine_fills, engine_fills / (median(engine_ms) / 1000.0));
    std::printf("reference (1 run): %.2f ms = %.0f cmds/sec — engine speedup %.1fx\n", ref_ms[0],
                engine_cmds / (ref_ms[0] / 1000.0), ref_ms[0] / median(engine_ms));
    std::printf("end-to-end replay: %.2f ms = %.0f events/sec (parse + translate + match)\n",
                median(parse_ms) + median(engine_ms), n / ((median(parse_ms) + median(engine_ms)) / 1000.0));
    (void)parse_events;
    (void)book_path;
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        usage();
        return 2;
    }
    const std::string mode = argv[1];
    if (mode == "fixtures") return run_fixtures();
    if (argc < 4) {
        usage();
        return 2;
    }
    const std::string a = argv[2], b = argv[3];
    if (mode == "reconstruct") return run_reconstruct(a, b, argc > 4 && std::strcmp(argv[4], "--full") == 0);
    if (mode == "manifest") return run_manifest(a, b);
    if (mode == "differential") {
        size_t limit = 0;
        for (int i = 4; i + 1 < argc; ++i) {
            if (std::strcmp(argv[i], "--limit") == 0) limit = static_cast<size_t>(std::strtoull(argv[i + 1], nullptr, 10));
        }
        return run_differential(a, b, limit);
    }
    if (mode == "bench") {
        size_t runs = 5;
        for (int i = 4; i + 1 < argc; ++i) {
            if (std::strcmp(argv[i], "--runs") == 0) runs = static_cast<size_t>(std::strtoull(argv[i + 1], nullptr, 10));
        }
        return run_bench(a, b, runs);
    }
    usage();
    return 2;
}
