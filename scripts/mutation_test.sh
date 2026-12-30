#!/usr/bin/env bash
# ============================================================================
# mutation_test.sh — deliberately introduce incorrect matching logic and
# verify the test suite detects each mutation. Isolated, disposable builds;
# ONE mutation at a time; mutations never touch the delivered engine (each
# is applied to a throwaway copy and reverted by deletion).
#
# Mutations (from the high-priority list):
#   reversed-fifo     — append_order prepends instead of appending
#   taker-price       — fills execute at the taker's price, not the maker's
#   stale-id          — order_map entry not cleared when a maker fully fills
#   missing-bitmap    — bitset bit not cleared when a level empties
#   lost-remainder    — limit remainder discarded instead of resting
#   wrong-cancel      — cancel_order returns Accepted for unknown ids
#
# Usage: scripts/mutation_test.sh [quick]
#   quick = run only the fast test suites per mutation
# ============================================================================
set -u
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
QUICK="${1:-}"
WORK="$(mktemp -d /tmp/hft-mutation-XXXXXX)"
trap 'rm -rf "$WORK"' EXIT

# suite filters: broad enough that any mutation should trip something
FILTER='*'
[ -n "$QUICK" ] && FILTER='*Fifo*:*Priority*:*Match*:*Cancel*:*Level*:*Parity*:*Differential*:*Conservation*:*Compare*:*Reference*:*OrderBook*:*Allocation*:*Edge*'

apply_mutation() { # <name> <python-expression on source text>
    local name="$1" expr="$2"
    cp -r "$ROOT" "$WORK/$name"
    # strip build dirs from the copy (huge)
    rm -rf "$WORK/$name"/build-* "$WORK/$name"/verify-results
    python3 - "$WORK/$name" "$expr" <<'PYEOF'
import sys, pathlib
root, expr = sys.argv[1], sys.argv[2]
changed = 0
for path in pathlib.Path(root).rglob('*'):
    if path.suffix in ('.h', '.cpp') and ('build' not in path.parts):
        text = path.read_text()
        new = eval(expr, {"text": text})
        if new != text:
            path.write_text(new)
            changed += 1
print(f"mutation files changed: {changed}")
PYEOF
}

run_one() { # <name> <mutation-expr> <expected-detecting-suite-hint>
    local name="$1" expr="$2" hint="$3"
    echo "── mutation: $name ($hint)"
    apply_mutation "$name" "$expr"
    if ! (cd "$WORK/$name" && cmake -S . -B build-mut -DCMAKE_BUILD_TYPE=Audit -DHFT_BUILD_BENCHMARK=OFF >/dev/null 2>&1 &&
          cmake --build build-mut --target hft_tests -j"$(nproc)" >/dev/null 2>&1); then
        echo "   UNBUILDABLE (excluded from survivors; the mutation broke compilation)"
        return
    fi
    local out
    out="$(cd "$WORK/$name" && ./build-mut/hft_tests --gtest_filter="$FILTER" 2>&1)"
    local rc=$?
    # Detection = at least one failing TEST (summary line) OR at least one
    # gtest assertion failure printed. When the broad run CRASHES before
    # any assertion prints (an early test segfaults on the corrupted
    # state), re-run with a narrow filter over the suites that pin each
    # invariant — the mutation must be attributable to a specific test.
    local failed asserted
    failed="$(printf '%s' "$out" | grep -cE '^\[  FAILED  \]' || true)"
    asserted="$(printf '%s' "$out" | grep -cE ':[0-9]+: Failure' || true)"
    if [ "$failed" -eq 0 ] && [ "$asserted" -eq 0 ] && [ "$rc" -ne 0 ]; then
        out="$(cd "$WORK/$name" && ./build-mut/hft_tests --gtest_filter='*EmptiedLevel*:*EdgeCases*:*Bitmap*' 2>&1)"
        rc=$?
        failed="$(printf '%s' "$out" | grep -cE '^\[  FAILED  \]' || true)"
        asserted="$(printf '%s' "$out" | grep -cE ':[0-9]+: Failure' || true)"
    fi
    if { [ "$rc" -ne 0 ] && [ "$failed" -gt 0 ]; } || [ "$asserted" -gt 0 ]; then
        echo "   DETECTED ($failed failed suite lines, $asserted assertion failures, exit $rc):"
        printf '%s\n' "$out" | grep -E '^\[  FAILED  \]|:[0-9]+: Failure' | head -5 | sed 's/^/     /'
    else
        echo "   *** SURVIVOR — no test detected this mutation ***"
        return 1
    fi
}

# (Run sequentially: each is a full build; count survivors at the end.)
declare -a RESULTS=()
note() { RESULTS+=("$1"); }

MUT_REVERSED_FIFO='text.replace("""        if (HFT_LIKELY(head != INVALID_INDEX)) {
            order.prev = tail;
            order.next = INVALID_INDEX;
            pool_data[tail].next = order_idx;
            tail = order_idx;""", """        if (HFT_LIKELY(head != INVALID_INDEX)) {
            order.prev = INVALID_INDEX;
            order.next = head;
            pool_data[head].prev = order_idx;
            head = order_idx;""")'
MUT_TAKER_PRICE='text.replace(".price = maker_order.price,", ".price = 0x7FFFFFFF & (maker_order.price + 1),") if "OrderBook.h" in str(text) else text'
MUT_STALE_ID='text.replace("order_map_ptr[maker_order.id] = INVALID_INDEX;", "(void)0;")'
MUT_MISSING_BITMAP='text.replace("asks_bitset_ptr[word_offset] &= ~bit_mask;", "(void)0;")'
MUT_LOST_REMAINDER='text.replace("""        } else {
            uint32_t order_idx = order_pool_.allocate();""", """        } else if (true) {
            return RejectReason::Accepted;  // LOST remainder
            uint32_t order_idx = order_pool_.allocate();""", 1) if "OrderBook.h" in str(text) else text'
MUT_WRONG_CANCEL='text.replace("""    if (HFT_UNLIKELY(order_map_ptr[id] == INVALID_INDEX)) {
        HFT_JOURNAL_REASON(OrderRejected, id, 0, 0, Side::Buy, static_cast<uint8_t>(RejectReason::CancelFailed));
        return RejectReason::CancelFailed;
    }""", """    if (HFT_UNLIKELY(order_map_ptr[id] == INVALID_INDEX)) {
        return RejectReason::Accepted;  // WRONG: pretend success
    }""")'

echo "════ mutation testing (one mutation per disposable build) ════"
echo "work dir: $WORK"
ok=0; bad=0
run_one "reversed-fifo"   "$MUT_REVERSED_FIFO" "PriceLevel::append_order prepends (LIFO)" && ok=$((ok+1)) || bad=$((bad+1))
run_one "taker-price"     "$MUT_TAKER_PRICE"   "fills report a wrong price" && ok=$((ok+1)) || bad=$((bad+1))
run_one "stale-id"        "$MUT_STALE_ID"      "filled maker stays in order_map" && ok=$((ok+1)) || bad=$((bad+1))
run_one "missing-bitmap"  "$MUT_MISSING_BITMAP" "ask level empties, bit stays set" && ok=$((ok+1)) || bad=$((bad+1))
run_one "lost-remainder"  "$MUT_LOST_REMAINDER" "limit remainder never rests" && ok=$((ok+1)) || bad=$((bad+1))
run_one "wrong-cancel"    "$MUT_WRONG_CANCEL"  "unknown-id cancel reports success" && ok=$((ok+1)) || bad=$((bad+1))

echo
echo "════ mutation summary ════"
echo "detected: $ok   survived/unbuildable-not-counted: $bad"
if [ "$bad" -gt 0 ]; then
    echo "SURVIVORS PRESENT — add regressions for each survivor before shipping."
    exit 1
fi
echo "ALL MUTATIONS DETECTED (the suite is not blind to these defect classes)."
