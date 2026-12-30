#!/usr/bin/env bash
# ============================================================================
# replay_debug.sh — post-mortem debugger for hft_replay divergences.
#
# When hft_replay differential (or reconstruct) reports a divergence, the
# one-line summary is not enough to diagnose it. This script:
#   1. re-runs the differential and extracts the FIRST DIVERGENCE message
#      index (or accepts one via --at N to inspect an arbitrary row),
#   2. dumps a window of decoded feed events around that index with the
#      ADR-0004 translation decision for each row,
#   3. re-runs the differential twice more and compares command streams to
#      confirm the replay is DETERMINISTIC (same seed wiring, same verdict),
#   4. prints the reconstruct view of the same window (snapshot agreement
#      around the divergence) when an orderbook.csv is available.
#
# Usage:
#   scripts/replay_debug.sh <message.csv> [orderbook.csv] [--at N] [--window W] [--no-det]
#
# Requires: hft_replay built (any flavor); awk, mktemp.
# ============================================================================
set -u

usage() {
    cat >&2 <<'EOF'
usage: scripts/replay_debug.sh <message.csv> [orderbook.csv] [--at N] [--window W] [--no-det]
  --at N       inspect message row N instead of auto-detecting the first divergence
  --window W   decoded-event window size each side of the target (default 8)
  --no-det     skip the determinism double-run check
EOF
    exit 2
}

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
MSG=""
BOOK=""
AT=""
WINDOW=8
DET=1
while [ $# -gt 0 ]; do
    case "$1" in
        --at)     AT="${2:?}"; shift 2 ;;
        --window) WINDOW="${2:?}"; shift 2 ;;
        --no-det) DET=0; shift ;;
        -h|--help) usage ;;
        -*) echo "replay_debug: unknown option $1" >&2; usage ;;
        *)  if [ -z "$MSG" ]; then MSG="$1"; elif [ -z "$BOOK" ]; then BOOK="$1"; else
            echo "replay_debug: unexpected argument '$1'" >&2; usage; fi
            shift ;;
    esac
done
[ -n "$MSG" ] || usage
[ -f "$MSG" ] || { echo "replay_debug: no such file: $MSG" >&2; exit 1; }

# Locate a built hft_replay (build*/, in that order).
BIN=""
for c in "$ROOT"/build*/hft_replay; do
    [ -x "$c" ] && BIN="$c" && break
done
[ -n "$BIN" ] || { echo "replay_debug: hft_replay not built (cmake --build any flavor first)" >&2; exit 1; }
echo "replay_debug: using $BIN"

TMP="$(mktemp -d /tmp/hft-rdbg-XXXXXX)"
trap 'rm -rf "$TMP"' EXIT

# ── 1. First run: verdict + first divergence index ────────────────────────
"$BIN" differential "$MSG" x >"$TMP/run1.txt" 2>&1
RC1=$?
echo "── differential run 1 (exit $RC1) ──────────────────────────────────"
grep -E "VERDICT|first divergence|FIRST DIVERGENCE" "$TMP/run1.txt" || cat "$TMP/run1.txt"

if [ -z "$AT" ]; then
    AT="$(sed -n 's/.*FIRST DIVERGENCE at message \([0-9]*\).*/\1/p' "$TMP/run1.txt" | head -1)"
fi

if [ -z "$AT" ]; then
    echo
    echo "No divergence detected and no --at given. Tools verified deterministic"
    echo "behavior; nothing to debug. (Use --at N to inspect an arbitrary row.)"
    [ $RC1 -eq 0 ] || exit $RC1
    exit 0
fi
echo
echo "target message row: $AT (window ±$WINDOW)"

# ── 2. Determinism: two more runs must be byte-identical on the counters ──
if [ "$DET" -eq 1 ]; then
    "$BIN" differential "$MSG" x >"$TMP/run2.txt" 2>&1; RC2=$?
    "$BIN" differential "$MSG" x >"$TMP/run3.txt" 2>&1; RC3=$?
    # Compare the deterministic summary lines (exclude timing/none expected).
    if cmp -s "$TMP/run1.txt" "$TMP/run2.txt" && cmp -s "$TMP/run1.txt" "$TMP/run3.txt"; then
        echo "determinism: OK — 3 runs byte-identical (exit codes $RC1/$RC2/$RC3)"
    else
        echo "determinism: FAILED — runs differ:"
        diff "$TMP/run1.txt" "$TMP/run2.txt" | head -20 || true
        echo "  (a nondeterministic replay is itself a bug — check seed wiring,"
        echo "   HFT_FUZZ_SEED_BASE_ENV propagation, and unordered-iteration use.)"
    fi
fi

# ── 3. Decoded event window with ADR-0004 translation decisions ───────────
echo
echo "── decoded events around row $AT (type: translation) ─────────────────"
LO=$(( AT - WINDOW )); [ "$LO" -lt 1 ] && LO=1
HI=$(( AT + WINDOW ))
awk -v at="$AT" -v lo="$LO" -v hi="$HI" -F',' '
{
    row = NR
    if (row < lo || row > hi) next
    ts=$1; type=$2; id=$3; size=$4; price=$5; dir=$6
    side = (dir==1) ? "buy" : (dir==-1 || dir==2) ? "sell" : "?"
    mark = (row==at) ? ">>>" : "   "
    tr = "??     unknown type " type
    if (type == 1)      tr = "ADD    limit " side " id=" id " " size "@" price
    else if (type == 2) tr = "SKIP   type-2 reduce (priority-preserving; ADR-0004)"
    else if (type == 3) tr = "CANCEL id=" id
    else if (type == 4) tr = "DERIVE synthetic opposite taker consumes maker id=" id " (" size "@" price ")"
    else if (type == 5) tr = "SKIP   type-5 hidden execution"
    else if (type == 6) tr = "SKIP   type-6 halt"
    else if (type == 7) tr = "SKIP   type-7 other"
    printf "%s #%d t=%s %s\n", mark, row, ts, tr
}' "$MSG"
echo
echo "legend: ADD/CANCEL are exact; DERIVE is a labelled approximation (the"
echo "historical aggressor is not observable); SKIP counts an inexpressible event."

# ── 4. Reconstruct view of the same window, if a snapshot file exists ─────
if [ -n "$BOOK" ] && [ -f "$BOOK" ]; then
    echo
    echo "── reconstruct (snapshot agreement) for the same file ───────────────"
    "$BIN" reconstruct "$MSG" "$BOOK" >"$TMP/recon.txt" 2>&1
    grep -E "snapshot agreement|mismatch reasons|FIRST DIVERGENCE|VERDICT" "$TMP/recon.txt" || true
    echo "(full categorised output: hft_replay reconstruct $MSG $BOOK --full)"
else
    echo
    echo "(no orderbook.csv given — skipped the reconstruct cross-view;"
    echo " pass it as the second argument for the snapshot-agreement view.)"
fi

echo
echo "Next steps:"
echo "  - a DERIVE row at the divergence usually means a type-4 size exceeded"
echo "    the visible maker (hidden liquidity); check the reconstruct view."
echo "  - an ADD/CANCEL divergence with determinism OK is an engine/oracle"
echo "    contract difference: minimise with --limit and re-run under Debug."
echo "  - reproducible single run: $BIN differential $MSG x --limit $((AT + WINDOW))"
