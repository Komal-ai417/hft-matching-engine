#!/usr/bin/env bash
# ============================================================================
# fuzz.sh — continuous-fuzzing recipes.
#   Mode A (default): libFuzzer differential core — needs clang.
#   Mode B: g++ fallback — long-running random differential driver via the
#           gtest binary (seed sweep; hours of coverage without deps).
# Usage:
#   scripts/fuzz.sh libfuzzer [seconds]     # clang only
#   scripts/fuzz.sh seeds [count]           # any compiler, via hft_tests
# ============================================================================
# -e matters: without it a failed compile below used to fall through to
# executing the (missing) fuzzer binary — exit 127 masking the real error.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
MODE="${1:-auto}"

if [ "$MODE" = "libfuzzer" ]; then
    command -v clang++ >/dev/null || { echo "[X] clang++ required for libFuzzer"; exit 2; }
    SECONDS_TO_RUN="${2:-120}"
    OUT="$ROOT/fuzz-corpus"; mkdir -p "$OUT" "$ROOT/build-fuzz"
    # -I tests: fuzz_driver.cpp includes "StdOrderBook.h" (the reference
    # oracle), which lives in tests/ — the old -I"$ROOT" never resolved it.
    clang++ -std=c++20 -O2 -g -fsanitize=fuzzer,address,undefined \
        -I"$ROOT/tests" -I"$ROOT/src" \
        "$ROOT/tools/fuzz_driver.cpp" "$ROOT/src/OrderBook.cpp" \
        -o "$ROOT/build-fuzz/hft_fuzz"
    # `|| rc=$?` (not bare invocation) so set -e lets a found-crash exit
    # code reach the caller after the status echo.
    rc=0
    "$ROOT/build-fuzz/hft_fuzz" -max_total_time="$SECONDS_TO_RUN" -max_len=8192 "$OUT" || rc=$?
    [ "$rc" -eq 0 ] && echo "[OK] libFuzzer run clean (corpus: $OUT)"
    exit "$rc"
fi

# Each run prints its actual base and compiled window width. Advance by
# that width and fail if an old binary silently ignores the requested base.
COUNT="${2:-10}"
BASE="${3:-1}"
if ! [[ $COUNT =~ ^[1-9][0-9]{0,8}$ && $BASE =~ ^[1-9][0-9]{0,17}$ ]]; then
    echo "usage: scripts/fuzz.sh seeds [positive-count] [positive-base]" >&2
    exit 2
fi
BUILD="$ROOT/build-audit"
if [ ! -x "$BUILD/hft_tests" ]; then
    cmake -S "$ROOT" -B "$BUILD" -DCMAKE_BUILD_TYPE=Audit -DHFT_BUILD_BENCHMARK=OFF
    cmake --build "$BUILD" --target hft_tests -j"$(nproc)"
fi
log=$(mktemp)
trap 'rm -f "$log"' EXIT
for ((i = 1; i <= COUNT; ++i)); do
    if ! HFT_FUZZ_SEED_BASE_ENV="$BASE" "$BUILD/hft_tests" --gtest_filter='DifferentialFuzz.*:FuzzSeeding.*' >"$log" 2>&1; then
        cat "$log" >&2
        echo "Replay failing window with scripts/fuzz.sh seeds 1 $BASE" >&2
        exit 1
    fi
    width=$(awk -v base="$BASE" '$1=="seed-window" && $2==base {print $3}' "$log")
    [[ $width =~ ^[1-9][0-9]*$ ]] || { echo "Missing or incorrect seed window for $BASE" >&2; exit 1; }
    echo "[OK] sweep $i, base $BASE, width $width"
    BASE=$((BASE + width))
done
echo "ALL SWEEP ITERATIONS PASSED"
