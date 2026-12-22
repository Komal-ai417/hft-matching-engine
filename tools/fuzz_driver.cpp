// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Karyampudi Komal
//
// ============================================================================
// fuzz_driver.cpp — libFuzzer entry point around the differential core.
//
// Input encoding: four big-endian 32-bit words per command (16 bytes);
// only complete records are decoded and a trailing fragment is discarded
// (see tests/fuzz_script.h). Corpora recorded under the old misreading
// (comment said eight bytes/command; the loop consumed four words/command)
// should be regenerated — the old decoder also synthesized padding at the
// end of input, so its command streams are not reproducible under this one.
//
// Parity checks per command: reject reason, filled_out, four-field trades
// (maker id, TAKER id, price, quantity), resting count. The taker id is
// compared as a first-class field: a driver that swapped maker and taker
// would otherwise pass unnoticed.
//
// Coverage knobs vs the old driver:
//   * ID_SPAN (600) > POOL (500): distinct valid ids CAN fill the pool via
//     passive rests, making PoolExhausted reachable without id collisions.
//   * Boundary ids (1, max, 0, max+1), zero quantity, and boundary prices
//     (MIN_P, MAX_P, MIN_P-1, MAX_P+1) are folded in deterministically.
//   * filled_out starts NONZERO: every accepted path must overwrite it, so
//     a missed write surfaces as a stale value divergence.
//   * Both cancellation entry points are exercised: word0 bit 14 selects
//     direct cancel_order vs the add_order(Cancel) redirect.
// ============================================================================
#include <cstdio>
#include <cstring>
#include <vector>

#include "../src/OrderBook.h"
#include "StdOrderBook.h"
#include "fuzz_script.h"

using namespace hft;
using namespace hft::fuzz;

namespace {

void report_divergence(const char* what, size_t op, const DecodedCommand& cmd) {
    std::fprintf(stderr, "FUZZ DIVERGENCE at op %zu (%s): command words %08x %08x %08x %08x\n", op, what, cmd.word0,
                 cmd.word1, cmd.word2, cmd.word3);
}

void check_eq(uint64_t engine, uint64_t ref, const char* what, size_t op, const DecodedCommand& cmd) {
    if (engine != ref) {
        report_divergence(what, op, cmd);
        // Let libFuzzer capture the stack + input:
        __builtin_trap();
    }
}

/// Fold an id word toward the configured span, with deterministic boundary
/// visits: 1 in 16 commands use id 1, 1 in 16 the id-space maximum, 1 in 16
/// an out-of-range id (0 or max+1). The rest fold into [1, span].
OrderId fold_id(uint32_t raw, uint32_t span, uint32_t roll) {
    if (roll % 16 == 13) return 1;
    if (roll % 16 == 14) return span;      // max valid id (span == max_order_id here)
    if (roll % 16 == 15) return span + 1;  // out of range high
    if (raw % 32 == 0) return 0;           // out of range low, data-driven
    return 1 + raw % span;
}

Price fold_price(uint32_t raw, Price min_p, Price max_p, uint32_t roll) {
    if (roll % 16 == 12) return min_p;
    if (roll % 16 == 13) return max_p;
    if (roll % 16 == 14) return min_p > 0 ? min_p - 1 : min_p;  // out of range low
    if (roll % 16 == 15) return max_p + 1;                      // out of range high
    return min_p + raw % (max_p - min_p + 1);
}

Quantity fold_qty(uint32_t raw, uint32_t roll) {
    // 1 in 16 commands carries a zero quantity through every entry path.
    if (roll % 16 == 11) return 0;
    return 1 + raw % 50;
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    constexpr Price MIN_P = 500;
    constexpr Price MAX_P = 2500;
    constexpr uint32_t ID_SPAN = 600;  // MORE usable ids than pool slots
    constexpr uint32_t MAX_ORDER_ID = 600;
    constexpr size_t POOL = 500;  // id space > pool: exhaustion reachable
    constexpr size_t MAX_COMMANDS = 512;

    if (size < 16) return 0;  // no complete record

    OrderBook engine(MAX_ORDER_ID, POOL, MIN_P, MAX_P);
    StdOrderBook ref(MAX_ORDER_ID, POOL, MIN_P, MAX_P);
    const ScriptConfig cfg{ID_SPAN, 50, MIN_P, MAX_P, MAX_COMMANDS};
    ScriptDecoder dec(data, size);

    std::vector<Trade> et, rt;
    auto ecb = [&](const Trade& t) noexcept { et.push_back(t); };
    auto rcb = [&](const Trade& t) noexcept { rt.push_back(t); };

    DecodedCommand raw;
    size_t op = 0;
    while (op < MAX_COMMANDS && dec.next_command(raw)) {
        ++op;
        const MappedCommand m = map_command(raw, cfg);
        const uint32_t roll = raw.word1;  // data-driven, deterministic per record

        const OrderId id = fold_id(raw.word1, ID_SPAN, roll);
        const Quantity qty = fold_qty(raw.word2, roll);
        const Price price = fold_price(raw.word3, MIN_P, MAX_P, roll);
        const Side side = m.side;
        const bool direct_cancel = (raw.word0 & 0x4000u) != 0;  // bit 14: entry-point selector

        et.clear();
        rt.clear();
        // NONZERO initial values: every accepted path must overwrite both.
        Quantity ef = 0xDEAD, rf = 0xDEAD;
        RejectReason er, rr;
        if (m.kind == 9) {
            // Cancel — both entry points must agree with the reference.
            // The DIRECT API has no filled_out out-parameter, so on that
            // branch ef/rf are set to 0 here (a cancel fills nothing);
            // only the add_order(Cancel) redirect is under the zeroing
            // contract, and only there is the out-param checked. The old
            // unconditional check compared the 0xDEAD sentinel on the
            // direct path — no code ever wrote it — and trapped on legal
            // inputs (fuzzer-found, first exercised by the clang leg).
            if (direct_cancel) {
                er = engine.cancel_order(id);
                rr = ref.cancel_order(id);
                ef = 0;
                rf = 0;
            } else {
                er = engine.add_order(id, OrderType::Cancel, 0, 0, side, ecb, &ef);
                rr = ref.add_order(id, OrderType::Cancel, 0, 0, side, rcb, &rf);
                check_eq(ef, 0, "cancel filled_out not zeroed", op, raw);
                check_eq(rf, 0, "ref cancel filled_out not zeroed", op, raw);
            }
        } else if (m.kind == 8) {
            er = engine.add_order(id, OrderType::Market, 0, qty, side, ecb, &ef);
            rr = ref.add_order(id, OrderType::Market, 0, qty, side, rcb, &rf);
        } else {
            er = engine.add_order(id, OrderType::Limit, price, qty, side, ecb, &ef);
            rr = ref.add_order(id, OrderType::Limit, price, qty, side, rcb, &rf);
        }

        check_eq(static_cast<uint64_t>(er), static_cast<uint64_t>(rr), "reject code", op, raw);
        check_eq(ef, rf, "filled qty", op, raw);
        check_eq(et.size(), rt.size(), "trade count", op, raw);
        for (size_t i = 0; i < et.size() && i < rt.size(); ++i) {
            check_eq(et[i].maker_id, rt[i].maker_id, "maker id", op, raw);
            check_eq(et[i].taker_id, rt[i].taker_id, "taker id", op, raw);
            check_eq(et[i].price, rt[i].price, "price", op, raw);
            check_eq(et[i].quantity, rt[i].quantity, "qty", op, raw);
        }
        check_eq(engine.active_order_count(), ref.active_order_count(), "resting count", op, raw);
        if (op == MAX_COMMANDS) dec.mark_cap();
    }
    return 0;
}
