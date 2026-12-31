#!/usr/bin/env bash
# ============================================================================
# mutation_test.sh — deliberately introduce incorrect matching logic and
# verify the test suite detects each mutation. Isolated, disposable builds;
# ONE mutation at a time; mutations never touch the delivered engine (each
# is applied to a fresh source copy in the temporary build tree).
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
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
ulimit -c 0
FILTER='*'
if [[ ${1:-} == quick ]]; then
    FILTER='*Fifo*:*Priority*:*Match*:*Cancel*:*Level*:*Parity*:*Differential*:*Conservation*:*Compare*:*Reference*:*OrderBook*:*Allocation*:*Edge*'
fi

# Copy only build inputs, never local market data, build trees or .git.
cp -R "$ROOT"/{CMakeLists.txt,src,tools,tests} "$WORK/"
cd "$WORK"
extra=()
if [[ -n ${FETCHCONTENT_SOURCE_DIR_GOOGLETEST:-} ]]; then
    extra+=("-DFETCHCONTENT_SOURCE_DIR_GOOGLETEST=$FETCHCONTENT_SOURCE_DIR_GOOGLETEST")
fi
cmake -S . -B build -DCMAKE_BUILD_TYPE=Audit -DHFT_BUILD_BENCHMARK=OFF -DHFT_DISABLE_IPO=ON "${extra[@]}"
build_tests() {
    cmake --build build --target hft_tests --parallel "${CMAKE_BUILD_PARALLEL_LEVEL:-4}" >build.log 2>&1 ||
        { tail -25 build.log >&2; return 1; }
}

# A broken baseline or a missing compiler cannot count as a detection.
build_tests
timeout 300 build/hft_tests --gtest_filter="$FILTER" >baseline.log 2>&1 ||
    { tail -25 baseline.log >&2; exit 2; }
grep -Eq '^\[  PASSED  \] [1-9]' baseline.log || { echo "No baseline tests ran"; exit 2; }

apply_mutation() {
    python3 - "$ROOT/src" "$1" <<'PYEOF'
from pathlib import Path
import sys
changes = {
    'reversed-fifo': ('PriceLevel.h', '        if (HFT_LIKELY(head != INVALID_INDEX)) {\n            order.prev = tail;\n            order.next = INVALID_INDEX;\n            pool_data[tail].next = order_idx;\n            tail = order_idx;', '        if (HFT_LIKELY(head != INVALID_INDEX)) {\n            order.prev = INVALID_INDEX;\n            order.next = head;\n            pool_data[head].prev = order_idx;\n            head = order_idx;', 1),
    'taker-price': ('OrderBook.h', '.price = maker_order.price,', '.price = taker_price,', 6),
    'stale-id': ('OrderBook.h', 'order_map_ptr[maker_order.id] = INVALID_INDEX;', '(void)0;', 6),
    'missing-bitmap': ('OrderBook.h', 'asks_bitset_ptr[word_offset] &= ~bit_mask;', '(void)0;', 2),
    'lost-remainder': ('OrderBook.h', 'if (remaining_qty > 0) {', 'if (remaining_qty > 0) return RejectReason::Accepted;\n    if (remaining_qty > 0) {', 1),
    'wrong-cancel': ('OrderBook.h', '    if (HFT_UNLIKELY(order_map_ptr[id] == INVALID_INDEX)) {\n        HFT_JOURNAL_REASON(OrderRejected, id, 0, 0, Side::Buy, static_cast<uint8_t>(RejectReason::CancelFailed));\n        return RejectReason::CancelFailed;\n    }', '    if (HFT_UNLIKELY(order_map_ptr[id] == INVALID_INDEX)) {\n        return RejectReason::Accepted;  // WRONG: pretend success\n    }', 1),
}
name, old, new, expected = changes[sys.argv[2]]
original = (Path(sys.argv[1]) / name).read_text()
if original.count(old) != expected:
    sys.exit(f"{name}: mutation pattern changed, expected {expected} matches")
(Path("src") / name).write_text(original.replace(old, new))
PYEOF
}

detected=0
survived=0
invalid=0
for mutation in reversed-fifo taker-price stale-id missing-bitmap lost-remainder wrong-cancel; do
    echo "Testing $mutation"
    cp "$ROOT/src/OrderBook.h" "$ROOT/src/PriceLevel.h" src/
    if ! apply_mutation "$mutation" || ! build_tests; then
        echo "UNBUILDABLE $mutation"
        invalid=$((invalid+1))
        continue
    fi
    # Run the diagnostic checks first so an unrelated later crash cannot
    # obscure a failed assertion. Both filters are covered by the baseline.
    case $mutation in
        reversed-fifo) focus=PriceLevelAppendTest.AppendsMaintainFifoOrderAndTotals ;;
        taker-price) focus=OrderBookResting.TakerRemainderRestsAtOwnPriceNotMakerPrice ;;
        stale-id) focus=OrderBookTest.DuplicateIdAfterFullFill ;;
        missing-bitmap) focus=OrderBookEdgeCases.EmptiedLevelClearsBitsetBit ;;
        lost-remainder) focus=OrderBookTest.SingleMatch ;;
        wrong-cancel) focus=OrderBookValidation.DoubleCancelIsFailedCancel ;;
    esac
    for selection in "$focus" "$FILTER"; do
        rc=0
        timeout 300 build/hft_tests --gtest_filter="$selection" >run.log 2>&1 || rc=$?
        if [[ $rc == 1 ]] && grep -q '^\[  FAILED  \]' run.log; then
            grep -m1 '^\[  FAILED  \]' run.log
            detected=$((detected+1))
            continue 2
        fi
        # Retry with the broader filter only when the focused test passed.
        # Preserve timeouts, signals and infrastructure failures as invalid.
        if [[ $rc != 0 ]] || ! grep -Eq '^\[  PASSED  \] [1-9]' run.log; then
            tail -15 run.log >&2
            echo "INCONCLUSIVE $mutation (exit $rc)"
            invalid=$((invalid+1))
            continue 2
        fi
    done
    echo "SURVIVED $mutation"
    survived=$((survived+1))
done
echo "detected: $detected   survived: $survived   invalid: $invalid"
[[ $detected == 6 && $survived == 0 && $invalid == 0 ]]
