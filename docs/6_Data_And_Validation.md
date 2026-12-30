# Data & Validation — Historical Replay

This document explains the three historical-data checks behind
`tools/hft_replay`, the verdicts they produced on the four LOBSTER sample
datasets, and every known limitation of replaying a filtered message
stream against top-of-book snapshots. For how to obtain and verify the
data itself, see [data/README.md](../data/README.md).

## The three checks

`hft_replay` separates three questions that are easy to conflate:

| Mode | Question | Compares against | Verdict semantics |
| --- | --- | --- | --- |
| `fixtures` | Does the engine still implement the documented contract? | Hand-computed traces | PASS only if every step matches exactly (0 exit on success) |
| `reconstruct` | Do the feed events explain the published snapshots? | The paired orderbook CSV | PASS if every compared row agrees; mismatches are categorized by reason, never hidden |
| `differential` | Do two independent implementations agree when driven with the same commands from real events? | `StdOrderBook` (std::map/list oracle) | PASS only if reject reason, filled quantity, ordered trades and resting count match after EVERY command |

The checks are deliberately layered: `fixtures` needs no data and runs in
CI (`ctest` entry `hft_replay_fixtures`); `reconstruct` validates our
*understanding of the feed*; `differential` validates the *engine* on a
real workload shape. A bug in the engine cannot be masked by a bug in the
feed adapter because the two checks compare different things, and the
differential check drives both books through the identical translation.

## Translation policy (feed events → engine commands)

Each mapping is documented; anything not expressible in the engine's
public contract is skipped and **counted**, never silently dropped.

| LOBSTER event | Translation | Exact? |
| --- | --- | --- |
| 1 — new limit order | `add_order(Limit, price, size, side)` with the external id remapped into the engine's uint32 id space | exact |
| 2 — partial cancel (in-place size reduction, priority kept) | **skipped** — the engine's contract has no priority-preserving reduce; cancel+re-add loses time priority, which would falsify the trace | skipped, counted |
| 3 — deletion | `cancel_order(id)` | exact |
| 4 — execution of a visible order | a synthetic opposite-side **market** taker of the executed size consumes the maker. This is a *derived* workload: the historical aggressor's own instruction is not in the data | derived (clearly labelled) |
| 5 — hidden execution, 6 — halt, 7 — other | **skipped** — hidden orders are, by definition, not part of the visible book the engine models | skipped, counted |

## Verdicts on the four sample datasets

Measured on the sandbox environment (2 vCPU, GCC 14.2.0, Audit build).

### Differential matching — PASS on all four datasets

| Dataset | Messages | Commands (accepted / rejected) | Skipped | Verdict |
| --- | ---: | ---: | ---: | --- |
| AAPL 2012-06-21 L1 | 118,497 | 92,019 (87,579 / 4,440) | 26,478 | **PASS — full parity** |
| AAPL 2012-06-21 L5 | 301,587 | 275,913 (267,294 / 8,619) | 25,674 | **PASS — full parity** |
| MSFT 2012-06-21 L1 | 411,409 | 385,535 (367,358 / 18,177) | 25,874 | **PASS — full parity** |
| MSFT 2012-06-21 L5 | 595,800 | 579,286 (575,004 / 4,282) | 16,514 | **PASS — full parity** |

Every command's reject reason, `filled_out`, full trade vector
(maker id, taker id, price, quantity — in order) and resting count matched
between `OrderBook` and `StdOrderBook`. 1,332,753 commands in total.

### Reconstruction — MISMATCH, with measured root causes

Full-book reconstruction from a filtered stream cannot fully succeed, and
we report exactly how it fails instead of hiding it. Three effects
dominate, each visible as its own counter in the tool's output:

1. **Cold start.** Orders resting when the sample window opens have no
   type-1 submission in the data, so the ledger starts short of liquidity.
   Agreement improves as those orders leave the book (the tool prints
   per-quartile agreement to make the decay visible).
2. **Hidden liquidity.** A type-5 execution consumes size the visible
   book never had, leaving the ledger long at that level. These are
   counted per row (`long liquidity`) and per event (`unsupported types`).
3. **The visibility boundary.** With depth-N snapshots, any event priced
   outside the current top N ranks refers to orders we cannot see. The
   one-step diagnostic counts these separately (`beyond depth`,
   `newly-revealed levels`) so they are not mistaken for application
   errors.

The identity `matched + mismatched = compared` and
`compared + unverifiable = total` hold on every run; a divergence that
broke the arithmetic would print `BROKEN` and exit nonzero.

### One-step diagnostic (clearly labelled)

Seeding the ledger from snapshot k−1 and applying only event k isolates
event-application semantics from the cold start. Consistency on the four
datasets: AAPL L1 55.8%, AAPL L5 51.5%, MSFT L1 50.8%, MSFT L5 49.8% of
steps, with the remainder accounted for by newly-revealed levels and
untracked ids as above. **This is a diagnostic; the long-run
reconstruction verdict above is the claim of record.**

## Controlled fixtures

`hft_replay fixtures` runs four hand-computed traces, including the
two-book regression trace from the design document (both cancel entry
points, slot reuse by a different id, exact trade tuples, both books'
final state), its bid/ask mirror at reflected prices, and the ledger
arithmetic fixture (totals 10/25/21/15 with FIFO preserved). These pin
behaviour the historical data cannot express (e.g. the type-2 reduce we
refuse to translate).

## Throughput on the historical workload

See `results/` and the README's performance section. On this sandbox:
parse 11–14 M events/s, engine 13–15 M cmds/s on predecoded commands,
end-to-end replay 6.3–7.4 M events/s, with the `StdOrderBook` reference
driven by the identical command stream for a same-driver comparison.

## Known limitations

* **No aggressor instructions.** Type-4 events tell us a resting order
  was consumed; the taker's actual order (price limit, time-in-force) is
  not in the data. The differential check therefore proves engine/oracle
  agreement on a *derived* workload, not a re-creation of history.
* **Type-2 reduce not modelled.** Priority-preserving reductions are
  skipped (see the translation table). A future `reduce_order` API could
  make this exact; see ADR-0004.
* **Top-N visibility.** All snapshot comparisons are bounded by the
  requested depth; deeper levels are unverifiable by construction.
* **Single day, two symbols.** The four samples are one trading day of
  AAPL and MSFT. Broadening needs more datasets, not code changes.
