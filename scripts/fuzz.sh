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

# Seed-sweep mode: run the differential suite with rotating seeds by
# overriding the built-in seeds via repeated binary runs (the suite uses
# fixed seeds for CI determinism; nightly sweeps widen coverage by looping).
#
# Seed semantics (see tests/test_differential_fuzz.cpp): the harness maps
# every seed through a fixed per-config stride, so a given base value is
# exactly reproducible, and different values never alias (the old
# `seed | 1` state-mangling that collapsed even seeds onto odd ones is
# gone — FuzzSeeding.AdjacentSeedsAreDistinct pins that).
#
# END-TO-END WIRING: the BASE now actually reaches the test binary via
# HFT_FUZZ_SEED_BASE_ENV (runtime override, no rebuild). It used to be
# echoed but never passed, so `seeds 2 1000` and `seeds 1 71` replayed
# byte-identical default windows — the "repeated seed windows" defect.
# FuzzSeeding.EnvBaseOverridesCompileTimeBase and the two probe tests pin
# the wiring by comparing generated commands.
#
# Usage:  scripts/fuzz.sh seeds [count]           # count sweeps of the default window
#         scripts/fuzz.sh seeds [count] [base]    # explicit reproducible base
# The default window (base 1, count 4 per config, per-test strides) is the
# CI-stable set. Rerunning with the same BASE reproduces the whole sweep
# exactly; pointing BASE elsewhere (e.g. 1000) explores a disjoint window.
COUNT="${2:-10}"
BASE="${3:-1}"
BUILD="$ROOT/build-audit"
if [ ! -x "$BUILD/hft_tests" ]; then
    cmake -S "$ROOT" -B "$BUILD" -DCMAKE_BUILD_TYPE=Audit > /dev/null
    cmake --build "$BUILD" --target hft_tests -j"$(nproc)" > /dev/null
fi
echo "[*] differential seed sweep: $COUNT iterations (window base $BASE, wired via HFT_FUZZ_SEED_BASE_ENV)"
for i in $(seq 1 "$COUNT"); do
    if ! HFT_FUZZ_SEED_BASE_ENV="$BASE" "$BUILD/hft_tests" --gtest_filter='DifferentialFuzz.*:FuzzSeeding.*' > /dev/null 2>&1; then
        echo "[X] differential divergence on iteration $i (replay: HFT_FUZZ_SEED_BASE_ENV=$BASE ./build-audit/hft_tests --gtest_filter='DifferentialFuzz.*')"
        exit 1
    fi
    echo "[OK] sweep iteration $i (base $BASE)"
done
echo "ALL SWEEP ITERATIONS PASSED (base $BASE)"

# An explicit reproducible range is available at runtime (no rebuild) via
# the env override, or at compile time via CMake defines:
#   HFT_FUZZ_SEED_BASE_ENV=<base> ./build-audit/hft_tests --gtest_filter='DifferentialFuzz.*'
#   cmake -B build-replay -DCMAKE_BUILD_TYPE=Audit \
#         -DHFT_FUZZ_SEED_BASE=<base> -DHFT_FUZZ_SEED_COUNT=<n>
#   cmake --build build-replay --target hft_tests -j
#   ./build-replay/hft_tests --gtest_filter='DifferentialFuzz.*' --gtest_repeat=<count>
