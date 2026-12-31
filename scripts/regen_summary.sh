#!/usr/bin/env bash
# Refresh the four historical checks. Preserve the last complete report on error.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
DATA="${1:-$ROOT/data/extracted}"
OUT="${2:-$ROOT/results/historical_checks_summary.txt}"
BIN="${HFT_REPLAY:-$ROOT/build-audit/hft_replay}"
[[ -x "$BIN" ]] || { echo "Build hft_replay first ($BIN missing)" >&2; exit 1; }
mkdir -p "$(dirname "$OUT")"
work=$(mktemp -d "$(dirname "$OUT")/.replay.XXXXXX")
trap 'rm -rf "$work"' EXIT

run_dataset() {
    local symbol=$1 depth=$2 rc=0
    local stem="${symbol}_2012-06-21"
    local prefix="$DATA/LOBSTER_SampleFile_${stem}_$depth/${stem}_34200000_57600000"
    local message="${prefix}_message_$depth.csv" book="${prefix}_orderbook_$depth.csv"
    local label="$symbol 2012-06-21 L$depth"
    # Cold-start differences are valid observations. A parse error, missing
    # data, zero coverage or a failed process cannot publish a new summary.
    "$BIN" reconstruct "$message" "$book" >"$work/block" || rc=$?
    if ! { [[ $rc == 0 ]] && grep -qx 'VERDICT: PASS' "$work/block"; } &&
       ! { [[ $rc == 1 ]] && grep -qx 'VERDICT: MISMATCH' "$work/block"; }; then
        echo "Invalid reconstruction for $label (exit $rc)" >&2
        exit 1
    fi
    echo "### $label — reconstruct"
    cat "$work/block"
    echo
    "$BIN" differential "$message" x >"$work/block" || { cat "$work/block" >&2; exit 1; }
    grep -q '^VERDICT: PASS' "$work/block" &&
        grep -Eq '^messages: [1-9][0-9]* -> commands: [1-9][0-9]* ' "$work/block" ||
        { echo "Invalid differential result for $label" >&2; exit 1; }
    echo "### $label — differential"
    cat "$work/block"
    echo
}

for depth in 1 5; do
    for symbol in AAPL MSFT; do
        run_dataset "$symbol" "$depth" >>"$work/summary"
    done
done
mv "$work/summary" "$OUT"
echo "Wrote $OUT"
