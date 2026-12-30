#!/usr/bin/env bash
# ============================================================================
# regen_summary.sh — regenerate the complete 4-dataset historical checks
# summary with the current build's hft_replay, preserving the bench_*.txt
# files (which come from the longer --runs 5 benchmark, kept as-is).
#
# Output: results/historical_checks_summary.txt with, per dataset:
#   reconstruct block (identity, untracked, agreement, quartiles,
#   first divergence, verdict, one-step diagnostic)
#   differential block (messages -> commands, verdict)
# ============================================================================
set -eu
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
DATA="${1:-/home/z/my-project/download/data/extracted}"
OUT="${2:-$ROOT/results/historical_checks_summary.txt}"
BIN="${HFT_REPLAY:-$ROOT/build-audit/hft_replay}"

[ -x "$BIN" ] || { echo "regen: build hft_replay first ($BIN missing)" >&2; exit 1; }
mkdir -p "$(dirname "$OUT")"
: > "$OUT"

run_ds() { # <msg.csv> <book.csv> <label>
    local msg="$1" book="$2" label="$3"
    echo "### $label — reconstruct" >> "$OUT"
    # hft_replay exits nonzero on a MISMATCH verdict — that is the tool
    # reporting an expected data limitation, not a script failure; the
    # verdict itself is captured in the output. Do not abort on it.
    "$BIN" reconstruct "$msg" "$book" >> "$OUT" 2>&1 || true
    echo >> "$OUT"
    echo "### $label — differential" >> "$OUT"
    "$BIN" differential "$msg" x >> "$OUT" 2>&1 || true
    echo >> "$OUT"
}

for L in 1 5; do
    A="$DATA/LOBSTER_SampleFile_AAPL_2012-06-21_$L/AAPL_2012-06-21_34200000_57600000_message_$L.csv"
    AB="$DATA/LOBSTER_SampleFile_AAPL_2012-06-21_$L/AAPL_2012-06-21_34200000_57600000_orderbook_$L.csv"
    M="$DATA/LOBSTER_SampleFile_MSFT_2012-06-21_$L/MSFT_2012-06-21_34200000_57600000_message_$L.csv"
    MB="$DATA/LOBSTER_SampleFile_MSFT_2012-06-21_$L/MSFT_2012-06-21_34200000_57600000_orderbook_$L.csv"
    run_ds "$A" "$AB" "AAPL 2012-06-21 L$L"
    run_ds "$M" "$MB" "MSFT 2012-06-21 L$L"
done

echo "regen: wrote $OUT"
grep -c "VERDICT" "$OUT"
