#!/usr/bin/env bash
# Inspect the first engine/reference divergence or an explicit feed row.
set -euo pipefail
usage() {
    cat >&2 <<'EOF'
usage: scripts/replay_debug.sh <message.csv> [orderbook.csv] [--at N] [--window W] [--no-det]
  --at N       inspect message row N (1-based)
  --window W   rows on each side of the target (default 8)
  --no-det     skip the two additional determinism runs
EOF
    exit 2
}

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
MSG=""
BOOK=""
AT=""
WINDOW=8
DET=1
while (( $# )); do
    case "$1" in
        --at) [[ ${2:-} =~ ^[1-9][0-9]{0,16}$ ]] || usage; AT=$2; shift 2 ;;
        --window) [[ ${2:-} =~ ^(0|[1-9][0-9]{0,16})$ ]] || usage; WINDOW=$2; shift 2 ;;
        --no-det) DET=0; shift ;;
        -*) usage ;;
        *) if [[ -z "$MSG" ]]; then MSG=$1; elif [[ -z "$BOOK" ]]; then BOOK=$1; else usage; fi
           shift ;;
    esac
done
[[ -n "$MSG" ]] || usage
BIN="${HFT_REPLAY:-}"
if [[ -z "$BIN" ]]; then
    for c in "$ROOT"/build*/hft_replay; do
        if [[ -x "$c" ]]; then BIN=$c; break; fi
    done
fi
[[ -x "$BIN" ]] || { echo "Build hft_replay first or set HFT_REPLAY" >&2; exit 1; }
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

# Compare actual commands, fills and results, including on successful feeds.
rc=0
"$BIN" differential "$MSG" x --trace >"$TMP/first" || rc=$?
grep -E '^(messages:|FIRST DIVERGENCE|VERDICT:)' "$TMP/first" || exit 1
if (( rc != 0 )) && ! grep -q '^FIRST DIVERGENCE' "$TMP/first"; then exit "$rc"; fi
if (( DET )); then
    for run in 2 3; do
        next=0
        "$BIN" differential "$MSG" x --trace >"$TMP/repeat" || next=$?
        if [[ "$next" != "$rc" ]] || ! cmp -s "$TMP/first" "$TMP/repeat"; then
            echo "determinism: FAILED on run $run (exit $next, expected $rc)" >&2
            diff -u "$TMP/first" "$TMP/repeat" | head -20 >&2 || true
            exit 1
        fi
    done
    echo "determinism: OK (3 identical command and fill traces)"
fi

divergence=$(sed -n 's/^FIRST DIVERGENCE at message \([0-9]*\).*/\1/p' "$TMP/first")
AT=${AT:-$divergence}
if [[ -n "$BOOK" ]]; then
    recon=0
    "$BIN" reconstruct "$MSG" "$BOOK" --full >"$TMP/recon" || recon=$?
    grep -E '^(snapshot agreement|mismatch reasons|FIRST DIVERGENCE|VERDICT:)' "$TMP/recon" || exit 1
    if (( recon != 0 )); then
        rc=$recon
        if [[ -z "$AT" ]]; then
            AT=$(sed -n 's/^FIRST DIVERGENCE at row \([0-9]*\).*/\1/p' "$TMP/recon")
        fi
    fi
fi
if [[ -z "$AT" ]]; then
    echo "No divergence found. Use --at N to inspect a row."
    exit "$rc"
fi

low=$((AT - WINDOW))
high=$((AT + WINDOW))
echo "Message $AT (window ±$WINDOW)"
# Use the recorded command to distinguish an unmapped ID from a translated
# cancel or execution. Blank lines are skipped just as in the CSV reader.
awk -v at="$AT" -v lo="$low" -v hi="$high" -v stop="$divergence" '
    NR==FNR {
        if ($1=="command" && $2>=lo && $2<=hi) cmd[$2]=$0
        next
    }
    { sub(/\r$/, "") }
    !length($0) { next }
    {
        ++row
        if (row<lo || row>hi) next
        split($0,f,",")
        type=f[2]
        if (stop && row>stop) label="not reached"
        else if (row in cmd) label=(type==1?"ADD":type==3?"CANCEL":"DERIVE opposite market") "  " cmd[row]
        else if (type==2) label="SKIP partial cancel"
        else if (type==5) label="SKIP hidden execution"
        else if (type==6) label="SKIP cross trade"
        else if (type==7) label="SKIP trading halt, phase=" f[5]
        else label="SKIP unknown ID"
        printf "%s #%d %s  %s\n", row==at?">>>":"   ",row,$0,label
    }
    END { if (row<at) {print "Target row is past end of file" > "/dev/stderr"; exit 2} }
' "$TMP/first" "$MSG"
if [[ -n "$BOOK" ]]; then
    awk -v lo="$low" -v hi="$high" '$1=="row" && $2+0>=lo && $2+0<=hi' "$TMP/recon"
fi
exit "$rc"
