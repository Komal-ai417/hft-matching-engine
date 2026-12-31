# Historical replay and validation

The replay tool answers three different questions. The [data guide](../data/README.md)
lists the four LOBSTER archives, checksums and pairing instructions. The
[translation policy](adr/0004-replay-translation.md) describes the event mapping.

| Mode | What passes |
| --- | --- |
| `fixtures` | Hand-computed book operations, ledger totals and the intentional disagreement check all behave as expected. |
| `reconstruct` | After every message the ledger agrees with all published ranks, including price, size and empty slots on both sides. |
| `differential` | At least one command is issued and the engine and reference agree after every command. |

The sample results below use GCC 14.2 and the Audit build. Each row covers
one symbol on 2012-06-21. The L1 and L5 samples overlap. Totals count
work done across four runs, so they can include the same market event twice.

## Engine versus reference

| Dataset | Messages | Commands | Accepted | Rejected | Skipped | Verdict |
| --- | ---: | ---: | ---: | ---: | ---: | --- |
| AAPL L1 | 118,497 | 92,019 | 87,579 | 4,440 | 26,478 | PASS |
| AAPL L5 | 301,587 | 275,913 | 267,294 | 8,619 | 25,674 | PASS |
| MSFT L1 | 411,409 | 385,535 | 367,358 | 18,177 | 25,874 | PASS |
| MSFT L5 | 595,800 | 579,286 | 575,004 | 4,282 | 16,514 | PASS |

`OrderBook` and `StdOrderBook` agreed on **1,332,753 translated commands**.
The checker compares the return code, filled quantity, each ordered trade
(maker ID, taker ID, price, size), resting count, best bid and ask including
empty sides, and whether the command ID remains live. Both books consume
the same translation. An error shared by the translator can go undetected.

Submissions create limit orders. A deletion cancels the mapped ID. For a
visible execution the adapter sends an opposite-side market order of the
reported size. It can fill a different maker because the feed omits the
aggressor's instructions. Deletions and executions without a prior ID
mapping are skipped. Type 2 would require a priority-preserving reduction.
The adapter skips it along with hidden executions, cross trades and halts.
A translated cancel can fail if an earlier synthetic taker filled the order.
Both books must return the same result for that cancel.

## Ledger versus published snapshots

**All four reconstructions returned MISMATCH.** Only 5 of 1,427,293 rows
matched every visible rank. Requiring the actual best prices to match
catches a stale snapshot even if the quantities still match at its listed
prices. Starting from an empty book and receiving only changes inside a
limited window can leave orders missing or stale. The counters describe
observations. They cannot identify the cause of each discrepancy.

| Dataset | Exact rows | Compared rows | Rows with a price or rank mismatch | Unknown order IDs |
| --- | ---: | ---: | ---: | ---: |
| AAPL L1 | 2 | 118,497 | 118,490 | 14,980 |
| AAPL L5 | 2 | 301,587 | 301,578 | 12,197 |
| MSFT L1 | 1 | 411,409 | 411,301 | 19,409 |
| MSFT L5 | 0 | 595,800 | 593,451 | 8,010 |

The ledger tracks visible IDs and total size by side and price. It applies
types 1–4 and compares the ordered top N against the paired row, even for
a skipped event. A row may have both a price mismatch at one rank and a
size mismatch at another. The quantity counters only compare equal prices.

### One-step diagnostic

To isolate a single transition, start from the previous snapshot and apply
the next event to the aggregate at its side and price. Snapshots lack order
IDs. When a whole level disappears, the last rank can expose a previously
invisible price. The diagnostic counts this separately if all other ranks
match and the new level lies beyond the previous boundary.

| Dataset | Transitions | Consistent | Newly revealed | Inconsistent | Beyond depth |
| --- | ---: | ---: | ---: | ---: | ---: |
| AAPL L1 | 118,496 | 88,425 | 30,071 | 0 | 0 |
| AAPL L5 | 301,586 | 221,944 | 79,642 | 0 | 0 |
| MSFT L1 | 411,408 | 409,377 | 2,031 | 0 | 0 |
| MSFT L5 | 595,799 | 593,762 | 2,037 | 0 | 0 |

The first row has no predecessor. Reseeding each transition hides accumulated
drift, so this diagnostic never changes the reconstruction verdict.

## Reproduction

Build the Audit configuration as described in the [README](../README.md).
CTest runs five built-in fixtures, including a negative control that removes
one resting order from only the engine. With Python 3.8 or newer CTest also
runs the synthetic CSV checks. On Unix it exercises the reporting scripts.
These tests work without market data.

```bash
ctest --test-dir build-audit --output-on-failure
bash scripts/regen_summary.sh data/extracted
python3 scripts/dashboard.py --results results
```

The summary script requires all four pairs. It records explicit snapshot
mismatches and only replaces the previous report after every differential
check passes. The dashboard flags zero, missing or inconsistent coverage.

```bash
d=data/extracted/LOBSTER_SampleFile_AAPL_2012-06-21_5
m=$d/AAPL_2012-06-21_34200000_57600000_message_5.csv
b=$d/AAPL_2012-06-21_34200000_57600000_orderbook_5.csv
./build-audit/hft_replay manifest "$m" "$b"
./build-audit/hft_replay differential "$m" x --limit 1000 --trace
HFT_REPLAY=./build-audit/hft_replay bash scripts/replay_debug.sh "$m" --at 100
./build-audit/hft_replay reconstruct "$m" "$b"
```

The differential command reads messages only. Its `--limit` counts input
rows before translation. The debugger compares three traces of commands
and fills, and accepts the snapshot file as a second argument for a
row-by-row view. A mismatch returns 1, including when the debugger runs
reconstruction. `--full` prints each rank comparison result by row.
Malformed or empty input and unequal pair lengths fail validation.
Incorrect command-line usage returns 2.

## Benchmark scope

`hft_replay bench` requires a valid data pair and a positive run count.
It reports medians and the maximum minus minimum time across runs. Parsing
starts with message bytes in memory. Reconstruction decodes snapshots,
applies predecoded messages, compares ranks and reports actual agreement.
The engine and reference each use a fresh book and the same predecoded
commands and counting callback. Their rates use issued commands. End-to-end
replay times one continuous message parse, translation and matching pass,
with input events as the denominator. Disk I/O and book construction are
outside the timers. The benchmark compares aggregate results across runs.
Use `differential` for per-command validation.
