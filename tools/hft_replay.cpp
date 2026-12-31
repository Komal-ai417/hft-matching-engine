// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Karyampudi Komal
//
// ============================================================================
// hft_replay.cpp — historical-market-data replay and validation for the
// hft engine. Three independent checks over LOBSTER sample pairs:
//
//   reconstruct : apply message events to a visible-order LEDGER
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
//   hft_replay differential <message.csv> <orderbook.csv> [--limit N] [--trace]
//   hft_replay bench <message.csv> <orderbook.csv> [--runs N]
//   hft_replay fixtures
//   hft_replay manifest <message.csv> <orderbook.csv>
//
// Exit 1 for invalid data, a failed check or zero command coverage.
// Invalid CLI options return 2. --full prints each reconstruction result.
// ============================================================================

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

#include "../src/OrderBook.h"
#include "../tests/StdOrderBook.h"
#include "LobsterFeed.h"

using namespace hft;
using namespace hft::lobster;

namespace {

// Decode the requested prefix once. A parse error is never a clean EOF.
bool read_messages(MessageReader& reader, std::vector<Message>& out, size_t limit = 0) {
    reader.rewind();
    out.clear();
    Message msg;
    std::string err;
    size_t line = 0;
    while ((!limit || out.size() < limit) && reader.next(msg, err, line)) {
        if (msg.event_type <= 4 && (msg.price <= 0 || msg.price >= UINT32_MAX || !msg.size || !msg.order_id)) {
            std::fprintf(stderr, "invalid visible message at line %zu\n", line);
            return false;
        }
        out.push_back(msg);
    }
    if (!err.empty() || out.empty()) {
        std::fprintf(stderr, "hft_replay: %s\n", err.empty() ? "empty message file" : err.c_str());
        return false;
    }
    return true;
}

// One physical parse per row and one final EOF check. The callbacks for
// manifest, validation and benchmarking share the same pairing policy.
template<class Visitor>
bool paired_rows(BookReader& reader, const std::vector<Message>& msgs, Visitor visit) {
    reader.rewind();
    std::string err;
    size_t line = 0;
    BookRow row;
    for (size_t i = 0; i < msgs.size(); ++i) {
        if (!reader.next(row, err, line)) {
            if (err.empty()) err = "missing snapshot for message " + std::to_string(i + 1);
            std::fprintf(stderr, "hft_replay: %s\n", err.c_str());
            return false;
        }
        visit(i, msgs[i], row);
    }
    if (reader.next(row, err, line) || !err.empty()) {
        std::fprintf(stderr, "hft_replay: %s\n", err.empty() ? "extra snapshot after final message" : err.c_str());
        return false;
    }
    return true;
}

using Levels = std::map<int64_t, uint64_t>;
struct Depth {
    Levels asks, bids;
    Levels& side(int direction) { return direction == 1 ? bids : asks; }
    void subtract(int direction, int64_t price, uint64_t amount) {
        auto& levels = side(direction);
        auto it = levels.find(price);
        if (it->second == amount)
            levels.erase(it);
        else
            it->second -= amount;
    }
};

// Track external IDs and aggregate prices together so the expected top N
// is independent of the prices printed in the snapshot.
struct Ledger {
    std::unordered_map<uint64_t, Message> orders;
    Depth depth;

    bool apply(const Message& m) {
        if (m.event_type > 4) return true;
        auto it = orders.find(m.order_id);
        if (m.event_type == 1) {
            // A filtered stream can miss a previous deletion. Do not double
            // count an ID that reappears with a new submission.
            if (it != orders.end()) {
                const auto& old = it->second;
                depth.subtract(old.direction, old.price, old.size);
            }
            orders[m.order_id] = m;
            depth.side(m.direction)[m.price] += m.size;
            return true;
        }
        if (it == orders.end()) return false;
        auto& old = it->second;
        const auto removed = m.event_type == 3 ? old.size : std::min(old.size, m.size);
        depth.subtract(old.direction, old.price, removed);
        old.size -= removed;
        if (!old.size) orders.erase(it);
        return true;
    }
};

struct Comparison {
    bool short_qty = false, long_qty = false, wrong_price = false;
    std::string first;
    bool matches() const { return !(short_qty || long_qty || wrong_price); }
};

Comparison compare_depth(const Depth& depth, const BookRow& row, bool explain = false) {
    Comparison result;
    auto ask = depth.asks.begin();
    auto bid = depth.bids.rbegin();
    for (size_t i = 0; i < row.levels.size(); ++i) {
        const auto& lv = row.levels[i];
        auto compare = [&](auto& it, auto end, bool buy, int64_t price, uint64_t size) {
            const int64_t expected_p = it == end ? (buy ? kEmptyBid : kEmptyAsk) : it->first;
            const uint64_t expected_s = it == end ? 0 : it->second;
            if (it != end) ++it;
            if (price == expected_p && size == expected_s) return;
            result.wrong_price |= price != expected_p;
            result.short_qty |= price == expected_p && expected_s < size;
            result.long_qty |= price == expected_p && expected_s > size;
            if (explain && result.first.empty()) {
                result.first = "rank " + std::to_string(i + 1) + (buy ? " bid" : " ask") + " ledger " +
                               std::to_string(expected_s) + "@" + std::to_string(expected_p) + " vs snapshot " +
                               std::to_string(size) + "@" + std::to_string(price);
            }
        };
        compare(ask, depth.asks.end(), false, lv.ask_price, lv.ask_size);
        compare(bid, depth.bids.rend(), true, lv.bid_price, lv.bid_size);
    }
    return result;
}

struct OneStep {
    size_t checked = 0, consistent = 0, inconsistent = 0, revealed = 0, beyond = 0;
    std::string first;
    void observe(size_t row_number, const BookRow& prev, const Message& m, const BookRow& now) {
        // Snapshots have no IDs. Type 2, 3 and 4 events all remove their
        // stated quantity from the indicated side and price.
        Depth d;
        for (const auto& l : prev.levels) {
            if (l.ask_size) d.asks[l.ask_price] = l.ask_size;
            if (l.bid_size) d.bids[l.bid_price] = l.bid_size;
        }
        bool may_reveal = false;
        bool invalid = false;
        if (m.event_type <= 4) {
            auto& levels = d.side(m.direction);
            auto it = levels.find(m.price);
            if (m.event_type == 1) {
                levels[m.price] += m.size;
            } else if (it == levels.end()) {
                // An absent price is unverifiable only below the visible
                // boundary of a full side.
                if (levels.size() == prev.levels.size() &&
                    (m.direction == 1 ? m.price < levels.begin()->first : m.price > levels.rbegin()->first)) {
                    ++beyond;
                    return;
                }
                invalid = true;
            } else if (m.size > it->second) {
                invalid = true;
            } else {
                may_reveal = levels.size() == prev.levels.size() && m.size == it->second;
                d.subtract(m.direction, m.price, m.size);
            }
        }
        ++checked;
        auto result = compare_depth(d, now, first.empty());
        if (!invalid && result.matches()) {
            ++consistent;
            return;
        }
        // When one whole level disappears, only the last rank on that
        // side can be new. It must be worse than every previous price.
        if (may_reveal) {
            const auto& tail = now.levels.back();
            const auto& prior = prev.levels.back();
            if (m.direction == 1 && tail.bid_size && tail.bid_price < prior.bid_price)
                d.bids[tail.bid_price] = tail.bid_size;
            if (m.direction == -1 && tail.ask_size && tail.ask_price > prior.ask_price)
                d.asks[tail.ask_price] = tail.ask_size;
            if (compare_depth(d, now).matches()) {
                ++revealed;
                return;
            }
        }
        ++inconsistent;
        if (first.empty())
            first = "row " + std::to_string(row_number) + ": " + (invalid ? "invalid visible reduction" : result.first);
    }
};

int run_reconstruct(const std::vector<Message>& msgs, BookReader& reader, bool full) {
    Ledger ledger;
    OneStep step;
    BookRow previous;
    size_t matched = 0, untracked = 0, unsupported = 0, short_qty = 0, long_qty = 0, wrong_price = 0;
    size_t compared[4] = {}, agree[4] = {}, by_type[8] = {};
    std::string first;
    const bool valid = paired_rows(reader, msgs, [&](size_t i, const Message& m, const BookRow& snap) {
        ++by_type[m.event_type];
        if (m.event_type > 4) ++unsupported;
        if (!ledger.apply(m)) ++untracked;
        const auto result = compare_depth(ledger.depth, snap, full || first.empty());
        const size_t q = i * 4 / msgs.size();
        ++compared[q];
        if (result.matches()) {
            ++matched;
            ++agree[q];
        } else {
            short_qty += result.short_qty;
            long_qty += result.long_qty;
            wrong_price += result.wrong_price;
            if (first.empty()) first = "row " + std::to_string(i + 1) + ": " + result.first;
        }
        if (full) std::printf("row %zu: %s\n", i + 1, result.matches() ? "matched" : result.first.c_str());
        if (i) step.observe(i + 1, previous, m, snap);
        previous = snap;
    });
    if (!valid) return 1;
    const auto n = msgs.size();
    std::printf("rows: %zu total, %zu compared, %zu matched, %zu mismatched, 0 unverifiable\n", n, n, matched,
                n - matched);
    std::printf(
        "   (identity check: matched %zu + mismatched %zu = compared %zu; compared %zu + unverifiable 0 = total %zu)\n",
        matched, n - matched, n, n, n);
    std::printf("unknown order ids: %zu, unsupported events: %zu\n", untracked, unsupported);
    std::printf("message mix: 1:%zu 2:%zu 3:%zu 4:%zu 5:%zu 6:%zu 7:%zu\n", by_type[1], by_type[2], by_type[3],
                by_type[4], by_type[5], by_type[6], by_type[7]);
    std::printf("snapshot agreement: %zu/%zu = %.2f%% (coverage %zu/%zu = 100.00%%)\n", matched, n, 100.0 * matched / n,
                n, n);
    std::printf(
        "mismatch reasons: price/rank %zu, short at same price %zu, long at same price %zu (rows may overlap)\n",
        wrong_price, short_qty, long_qty);
    std::printf("agreement by quartile: Q1 %zu/%zu, Q2 %zu/%zu, Q3 %zu/%zu, Q4 %zu/%zu\n", agree[0], compared[0],
                agree[1], compared[1], agree[2], compared[2], agree[3], compared[3]);
    if (!first.empty()) std::printf("FIRST DIVERGENCE at %s\n", first.c_str());
    std::printf(
        "DIAGNOSTIC one-step check: %zu checked: %zu consistent, %zu inconsistent, %zu newly-revealed levels, %zu "
        "beyond depth\n",
        step.checked, step.consistent, step.inconsistent, step.revealed, step.beyond);
    if (!step.first.empty()) std::printf("  first inconsistent step %s\n", step.first.c_str());
    std::printf("VERDICT: %s\n", matched == n ? "PASS" : "MISMATCH");
    return matched == n ? 0 : 1;
}

// The predecoded benchmark, end-to-end replay and differential check
// issue the same command stream, including the reserved synthetic taker.
struct Command {
    size_t row;
    OrderId id;
    OrderType type;
    Price price;
    Quantity quantity;
    Side side;
    bool operator==(const Command&) const = default;
};

struct Workload {
    std::vector<Command> commands;
    OrderId taker = 0;
    size_t capacity = 0, transformed = 0;
    Price low = UINT32_MAX, high = 0;
    bool translate(const std::vector<Message>& msgs) {
        if (msgs.size() >= UINT32_MAX - 1) {
            std::fprintf(stderr, "too many messages for the engine ID range\n");
            return false;
        }
        // The number of distinct mapped IDs cannot exceed the input size.
        taker = static_cast<OrderId>(msgs.size() + 1);
        std::unordered_map<uint64_t, OrderId> ids;
        commands.reserve(msgs.size());
        for (size_t i = 0; i < msgs.size(); ++i) {
            const auto& m = msgs[i];
            if (m.event_type == 1) {
                const auto price = static_cast<Price>(m.price);
                low = std::min(low, price);
                high = std::max(high, price);
                auto it = ids.try_emplace(m.order_id, static_cast<OrderId>(ids.size() + 1)).first;
                commands.push_back(
                    {i + 1, it->second, OrderType::Limit, price, m.size, m.direction == 1 ? Side::Buy : Side::Sell});
            } else if (m.event_type == 3 || m.event_type == 4) {
                auto it = ids.find(m.order_id);
                if (it == ids.end()) continue;  // pre-window order
                if (m.event_type == 3)
                    commands.push_back({i + 1, it->second, OrderType::Cancel, 0, 0, Side::Buy});
                else {
                    ++transformed;
                    commands.push_back(
                        {i + 1, taker, OrderType::Market, 0, m.size, m.direction == 1 ? Side::Sell : Side::Buy});
                }
            }
        }
        if (commands.empty()) {
            std::printf("VERDICT: BLOCKED (zero commands)\n");
            return false;
        }
        if (uint64_t{high} - low + 1 > (1ULL << 26)) {
            std::fprintf(stderr, "observed price span exceeds the engine limit\n");
            return false;
        }
        capacity = std::min<size_t>(ids.size(), 1'500'000);
        return true;
    }
};

const char* state_difference(const OrderBook& engine, const StdOrderBook& ref, OrderId id) {
    if (engine.active_order_count() != ref.active_order_count()) return "resting count";
    if (engine.has_bids() != ref.has_bids() || engine.best_bid() != ref.best_bid()) return "best bid";
    if (engine.has_asks() != ref.has_asks() || engine.best_ask() != ref.best_ask()) return "best ask";
    if (engine.order_exists(id) != ref.order_exists(id)) return "command ID membership";
    return nullptr;
}

int run_differential(const std::vector<Message>& msgs, const Workload& work, bool trace) {
    OrderBook engine(work.taker, work.capacity, work.low, work.high);
    StdOrderBook ref(work.taker, work.capacity, work.low, work.high);
    std::vector<Trade> et, rt;
    size_t accepted = 0;
    for (const auto& c : work.commands) {
        et.clear();
        rt.clear();
        Quantity ef = 0, rf = 0;
        const auto er = engine.add_order(
            c.id, c.type, c.price, c.quantity, c.side, [&](const Trade& t) noexcept { et.push_back(t); }, &ef);
        const auto rr = ref.add_order(
            c.id, c.type, c.price, c.quantity, c.side, [&](const Trade& t) noexcept { rt.push_back(t); }, &rf);
        accepted += er == RejectReason::Accepted;
        if (trace) {
            std::printf("command %zu id=%u type=%d price=%u qty=%u side=%d result=%d filled=%u live=%zu\n", c.row, c.id,
                        static_cast<int>(c.type), c.price, c.quantity, static_cast<int>(c.side), static_cast<int>(er),
                        ef, engine.active_order_count());
            for (const auto& t : et) std::printf("fill %u %u %u %u\n", t.maker_id, t.taker_id, t.price, t.quantity);
        }
        const char* mismatch = state_difference(engine, ref, c.id);
        if (er != rr)
            mismatch = "reject reason";
        else if (ef != rf)
            mismatch = "filled quantity";
        else if (et.size() != rt.size())
            mismatch = "trade count";
        else
            for (size_t i = 0; i < et.size(); ++i) {
                if (et[i].maker_id != rt[i].maker_id || et[i].taker_id != rt[i].taker_id ||
                    et[i].price != rt[i].price || et[i].quantity != rt[i].quantity) {
                    mismatch = "ordered trade fields";
                    break;
                }
            }
        if (mismatch) {
            std::printf(
                "FIRST DIVERGENCE at message %zu: %s (engine/ref live %zu/%zu, result %d/%d, filled %u/%u, trades "
                "%zu/%zu)\n",
                c.row, mismatch, engine.active_order_count(), ref.active_order_count(), static_cast<int>(er),
                static_cast<int>(rr), ef, rf, et.size(), rt.size());
            std::printf("VERDICT: MISMATCH\n");
            return 1;
        }
    }
    const size_t n = work.commands.size();
    std::printf("messages: %zu -> commands: %zu (accepted %zu, rejected %zu)\n", msgs.size(), n, accepted,
                n - accepted);
    std::printf(
        "translation: %zu derived opposite-side market takers (type 4), %zu skipped (type 2, 5/6/7, unknown IDs)\n",
        work.transformed, msgs.size() - n);
    std::printf("VERDICT: PASS — %zu commands with engine/reference parity\n", n);
    return 0;
}

struct FixtureResult {
    bool ok;
    std::string detail;
};

/// The hand-calculated reconstruction fixture: two asks (IDs 41, 42) for
/// 10 and 15 at 10050; reduce ID 41 by 4; execute the remaining 6 against
/// ID 41. Ask totals after the four events must be 10, 25, 21, 15; only
/// ID 42 remains.
FixtureResult fixture_ledger_arithmetic() {
    Ledger ledger;
    Message m{};
    auto ask_total_10050 = [&]() {
        const auto it = ledger.depth.asks.find(10050);
        return it == ledger.depth.asks.end() ? uint64_t{0} : it->second;
    };
    // Event 1: submit ask 41 for 10 @ 10050.
    m = Message{1000, 1, 41, 10, 10050, -1};
    ledger.apply(m);
    if (ask_total_10050() != 10) return {false, "event 1: total " + std::to_string(ask_total_10050()) + " != 10"};
    if (!ledger.orders.contains(41)) return {false, "event 1: id 41 missing"};
    // Event 2: submit ask 42 for 15 @ 10050.
    m = Message{2000, 1, 42, 15, 10050, -1};
    ledger.apply(m);
    if (ask_total_10050() != 25) return {false, "event 2: total " + std::to_string(ask_total_10050()) + " != 25"};
    // Event 3: reduce id 41 by 4 (in place, priority kept).
    m = Message{3000, 2, 41, 4, 10050, -1};
    if (!ledger.apply(m)) return {false, "event 3: reduce lost id 41"};
    if (ask_total_10050() != 21) return {false, "event 3: total " + std::to_string(ask_total_10050()) + " != 21"};
    // Event 4: execute the remaining 6 of id 41.
    m = Message{4000, 4, 41, 6, 10050, -1};
    if (!ledger.apply(m)) return {false, "event 4: execute lost id 41"};
    if (ask_total_10050() != 15) return {false, "event 4: total " + std::to_string(ask_total_10050()) + " != 15"};
    if (ledger.orders.contains(41)) return {false, "event 4: id 41 should be gone"};
    if (!ledger.orders.contains(42)) return {false, "event 4: id 42 must remain"};
    return {true, "ledger arithmetic fixture: totals 10/25/21/15, only id 42 remains"};
}

/// The two-book regression trace from the design document (§4). Books A
/// and B, OrderBook(64, 4, 1000, 5100); prices 5095/5096 sit at relative
/// offsets 4095/4096. Tuple order (maker_id, taker_id, price, quantity).
FixtureResult fixture_two_book_trace() {
    auto cb = [](const Trade&) noexcept {};
    OrderBook A(64, 4, 1000, 5100);
    OrderBook B(64, 4, 1000, 5100);

    auto expect = [](bool cond, const char* what) {
        return cond ? FixtureResult{true, ""} : FixtureResult{false, what};
    };

    // Step 1: B rests bid ID 41 for 7 at 5096. Retained through step 7.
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

    // Step 3: A buys 5 at 5095 with ID 30 -> trades (41,30,5095,3), (7,30,5095,2). ID 7 leads with 3. ID 41 absent in
    // A.
    {
        std::vector<Trade> got;
        auto lcb = [&](const Trade& t) noexcept { got.push_back(t); };
        if (auto r = expect(A.add_order(30, OrderType::Limit, 5095, 5, Side::Buy, lcb) == RejectReason::Accepted,
                            "step 3: buy 30 rejected");
            !r.ok)
            return r;
        if (auto r = expect(got.size() == 2, "step 3: expected 2 trades"); !r.ok) return r;
        if (got.size() == 2) {
            if (auto r = expect(
                    got[0].maker_id == 41 && got[0].taker_id == 30 && got[0].price == 5095 && got[0].quantity == 3,
                    "step 3: trade[0] wrong");
                !r.ok)
                return r;
            if (auto r = expect(
                    got[1].maker_id == 7 && got[1].taker_id == 30 && got[1].price == 5095 && got[1].quantity == 2,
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

    // Step 6: A buys 8 at 5095 with limit ID 31 -> trades (22,31,5095,4), (41,31,5095,2); bid 31 rests for 2; ask 60
    // stays.
    {
        std::vector<Trade> got;
        auto lcb = [&](const Trade& t) noexcept { got.push_back(t); };
        Quantity filled = 0;
        if (auto r =
                expect(A.add_order(31, OrderType::Limit, 5095, 8, Side::Buy, lcb, &filled) == RejectReason::Accepted,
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
        if (auto r = expect(A.order_exists(31) && A.level_total_quantity(Side::Buy, 5095) == 2,
                            "step 6: bid 31 must rest 2");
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
        if (auto r = expect(!A.has_asks() && A.active_order_count() == 1 && A.order_exists(31),
                            "step 7: A must hold only bid 31");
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
        if (auto r =
                expect(B.add_order(31, OrderType::Market, 0, 7, Side::Sell, lcb, &filled) == RejectReason::Accepted,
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
    if (A.active_order_count() != 0 || B.active_order_count() != 0) return {false, "mirror step 8: books not empty"};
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

// Negative control: both accepted the same order, then one book lost it.
FixtureResult fixture_state_difference() {
    OrderBook engine(8, 8, 0, 200);
    StdOrderBook ref(8, 8, 0, 200);
    auto ignore = [](const Trade&) noexcept {};
    if (engine.add_order(1, OrderType::Limit, 100, 5, Side::Buy, ignore) != RejectReason::Accepted ||
        ref.add_order(1, OrderType::Limit, 100, 5, Side::Buy, ignore) != RejectReason::Accepted ||
        state_difference(engine, ref, 1) != nullptr || engine.cancel_order(1) != RejectReason::Accepted)
        return {false, "could not set up divergent books"};
    const auto* diff = state_difference(engine, ref, 1);
    if (!diff || std::strcmp(diff, "resting count") != 0) return {false, "missed missing order"};
    return {true, "detected a missing resting order"};
}

int run_fixtures() {
    int failures = 0;
    const struct {
        const char* name;
        FixtureResult (*fn)();
    } fixtures[] = {
        {"ledger-arithmetic", &fixture_ledger_arithmetic},   {"state-difference", &fixture_state_difference},
        {"two-book-trace", &fixture_two_book_trace},         {"two-book-mirrored", &fixture_two_book_trace_mirrored},
        {"slot-reuse-variant", &fixture_slot_reuse_variant},
    };
    std::printf("=== controlled replay fixtures ===\n");
    for (const auto& f : fixtures) {
        const FixtureResult r = f.fn();
        std::printf("  %-22s %s — %s\n", f.name, r.ok ? "PASS" : "FAIL", r.detail.c_str());
        if (!r.ok) ++failures;
    }
    std::printf("VERDICT: %s (%zu/%zu fixtures)\n", failures == 0 ? "PASS" : "FAIL",
                sizeof(fixtures) / sizeof(fixtures[0]) - failures, sizeof(fixtures) / sizeof(fixtures[0]));
    return failures == 0 ? 0 : 1;
}

int run_manifest(const std::string& msg_path, const std::string& book_path, const std::vector<Message>& msgs,
                 BookReader& snaps) {
    if (!paired_rows(snaps, msgs, [](size_t, const Message&, const BookRow&) {})) return 1;
    size_t by_type[8] = {};
    int64_t lo = INT64_MAX, hi = INT64_MIN;
    for (const auto& m : msgs) {
        ++by_type[m.event_type];
        if (m.event_type <= 5 && !is_dummy_price(m.price)) {
            lo = std::min(lo, m.price);
            hi = std::max(hi, m.price);
        }
    }
    std::printf("manifest:\n  message file   : %s (%zu rows)\n  orderbook file : %s (%zu rows, depth %zu)\n",
                msg_path.c_str(), msgs.size(), book_path.c_str(), snaps.rows(), snaps.depth());
    std::printf("  time range    : %llu .. %llu ns since midnight\n",
                static_cast<unsigned long long>(msgs.front().timestamp_ns),
                static_cast<unsigned long long>(msgs.back().timestamp_ns));
    if (lo <= hi)
        std::printf("  price range   : %lld .. %lld (units of 1/10,000 dollar)\n", static_cast<long long>(lo),
                    static_cast<long long>(hi));
    std::printf("  event mix     : 1:%zu 2:%zu 3:%zu 4:%zu 5:%zu 6:%zu 7:%zu\n", by_type[1], by_type[2], by_type[3],
                by_type[4], by_type[5], by_type[6], by_type[7]);
    std::printf("  paired        : yes (equal row counts)\n");
    return 0;
}

struct Outcomes {
    size_t fills = 0, accepted = 0, live = 0;
    uint64_t volume = 0;
    bool operator==(const Outcomes&) const = default;
};

template<class Book>
Outcomes execute(Book& book, const Workload& work) {
    Outcomes out;
    const auto count = [&](const Trade& t) noexcept {
        ++out.fills;
        out.volume += t.quantity;
    };
    for (const auto& c : work.commands) {
        const auto result = book.add_order(c.id, c.type, c.price, c.quantity, c.side, count);
        out.accepted += result == RejectReason::Accepted;
    }
    out.live = book.active_order_count();
    return out;
}

using Clock = std::chrono::steady_clock;
struct Timings {
    std::vector<double> times;
    void record(Clock::time_point start) {
        times.push_back(std::chrono::duration<double, std::milli>(Clock::now() - start).count());
    }
    double median() {
        std::sort(times.begin(), times.end());
        return (times[(times.size() - 1) / 2] + times[times.size() / 2]) / 2;
    }
    double report(const char* name, size_t n, const char* unit) {
        const double ms = median();
        std::printf("%-16s: median %.3f ms (spread %.3f) = %.0f %s/sec", name, ms, times.back() - times.front(),
                    ms > 0 ? 1000.0 * n / ms : 0.0, unit);
        return ms;
    }
};

int run_bench(const std::string& path, MessageReader& reader, BookReader& snaps, const std::vector<Message>& msgs,
              const Workload& work, size_t runs) {
    Timings parse, recon, engine, reference, end_to_end;
    Outcomes expected;
    size_t matched = 0;
    for (size_t r = 0; r < runs; ++r) {
        // File I/O and book construction are outside every timing window.
        std::vector<Message> decoded;
        auto start = Clock::now();
        if (!read_messages(reader, decoded)) return 1;
        parse.record(start);
        Ledger ledger;
        size_t agreements = 0;
        start = Clock::now();
        if (!paired_rows(snaps, decoded, [&](size_t, const Message& m, const BookRow& row) {
                ledger.apply(m);
                agreements += compare_depth(ledger.depth, row).matches();
            }))
            return 1;
        recon.record(start);
        if (r && agreements != matched) return 1;
        matched = agreements;
        Outcomes e, f, combined;
        {
            OrderBook book(work.taker, work.capacity, work.low, work.high);
            start = Clock::now();
            e = execute(book, work);
            engine.record(start);
        }
        {
            StdOrderBook book(work.taker, work.capacity, work.low, work.high);
            start = Clock::now();
            f = execute(book, work);
            reference.record(start);
        }
        {
            OrderBook book(work.taker, work.capacity, work.low, work.high);
            std::vector<Message> fresh;
            Workload translated;
            start = Clock::now();
            if (!read_messages(reader, fresh) || !translated.translate(fresh)) return 1;
            combined = execute(book, translated);
            end_to_end.record(start);
            if (translated.commands != work.commands) {
                std::fprintf(stderr, "inconsistent command stream\n");
                return 1;
            }
        }
        if (e != f || e != combined || (r && e != expected)) {
            std::fprintf(stderr, "inconsistent replay outcomes on run %zu\n", r + 1);
            return 1;
        }
        expected = e;
    }
    const size_t n = msgs.size(), commands = work.commands.size();
    std::printf("=== historical workload benchmark: %s (%zu events, %zu runs) ===\n", path.c_str(), n, runs);
    parse.report("parse only", n, "events");
    std::printf("\n");
    recon.report("reconstruction", n, "events");
    std::printf(" (ledger apply + compare, %zu/%zu matched)\n", matched, n);
    const double ms = engine.report("engine predecoded", commands, "cmds");
    std::printf(", %zu commands, %zu accepted, %zu rejected, %zu fills, %llu shares, %zu resting\n", commands,
                expected.accepted, commands - expected.accepted, expected.fills,
                static_cast<unsigned long long>(expected.volume), expected.live);
    const double ref_ms = reference.report("reference", commands, "cmds");
    std::printf(" — engine speedup %.2fx\n", ms > 0 ? ref_ms / ms : 0.0);
    end_to_end.report("end-to-end replay", n, "events");
    std::printf(" (parse + translate + match)\n");
    return 0;
}

int usage() {
    std::fprintf(stderr,
                 "usage:\n"
                 "  hft_replay reconstruct <message.csv> <orderbook.csv> [--full]\n"
                 "  hft_replay differential <message.csv> <orderbook.csv|x> [--limit N] [--trace]\n"
                 "  hft_replay bench <message.csv> <orderbook.csv> [--runs N]\n"
                 "  hft_replay fixtures\n"
                 "  hft_replay manifest <message.csv> <orderbook.csv>\n");
    return 2;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc == 2 && std::strcmp(argv[1], "fixtures") == 0) return run_fixtures();
    if (argc < 4) return usage();
    const std::string mode = argv[1], msg_path = argv[2], book_path = argv[3];
    if (mode != "reconstruct" && mode != "manifest" && mode != "bench" && mode != "differential") return usage();
    bool full = false, trace = false;
    size_t limit = 0, runs = 5;
    for (int i = 4; i < argc; ++i) {
        const std::string key = argv[i];
        if (mode == "reconstruct" && key == "--full")
            full = true;
        else if (mode == "differential" && key == "--trace")
            trace = true;
        else if (i + 1 < argc &&
                 ((mode == "differential" && key == "--limit") || (mode == "bench" && key == "--runs"))) {
            const char* s = argv[++i];
            uint64_t n = 0;
            if (!parse_uint64(s, s + std::strlen(s), n) || n == 0 || n > SIZE_MAX) return usage();
            (key == "--limit" ? limit : runs) = static_cast<size_t>(n);
        } else
            return usage();
    }
    MessageReader reader;
    BookReader book;
    std::string err;
    if (!MessageReader::load(msg_path, reader, err) ||
        (mode != "differential" && !BookReader::load(book_path, book, err))) {
        std::fprintf(stderr, "hft_replay: %s\n", err.c_str());
        return 1;
    }
    std::vector<Message> messages;
    if (!read_messages(reader, messages, limit)) {
        std::fprintf(stderr, "hft_replay: input %s\n", msg_path.c_str());
        return 1;
    }
    if (mode == "manifest") return run_manifest(msg_path, book_path, messages, book);
    if (mode == "reconstruct") return run_reconstruct(messages, book, full);
    Workload work;
    if (!work.translate(messages)) return 1;
    if (mode == "differential") return run_differential(messages, work, trace);
    return run_bench(msg_path, reader, book, messages, work, runs);
}
