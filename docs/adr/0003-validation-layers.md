# ADR-0003: Three-layer validation — fixtures, reconstruction, differential

- **Status:** Accepted (introduced in this upgrade; architecture follows
  the layering observed in Mercury, implemented original)
- **Date:** 2026-12-23
- **Context:** Validating a matching engine against historical data
  conflates three different claims: "the engine implements its contract",
  "we understood the feed", and "the engine agrees with an independent
  implementation on this workload". A single "replay and compare"
  pipeline cannot attribute a failure to any one of them. Mercury's
  `BookValidator` compares only level-0 of each snapshot; its own data
  notes document the cold-start divergence that full-book comparison
  produces.
- **Decision:** `tools/hft_replay` implements three independent modes:
  1. **fixtures** — hand-computed traces with exact expected outcomes
     (trade tuples, priorities, rejections, final state). No data
     dependency; runs as a CTest entry in normal CI.
  2. **reconstruct** — a visible-order ledger (keyed by external id)
     applies feed events and is compared against the paired snapshots at
     every requested rank, with mismatches categorized (cold start / hidden
     liquidity / newly-revealed levels / beyond depth) and per-quartile
     agreement printed. A labelled one-step diagnostic isolates
     event-application semantics.
  3. **differential** — feed events are translated to engine commands
     (policy in ADR-0004) and replayed through BOTH `hft::OrderBook` and
     `StdOrderBook`; reject reason, filled quantity, ordered trades and
     resting count must match after every command.
- **Consequences:**
  - Failure attribution is unambiguous: a differential failure is an
    engine bug; a reconstruction failure with a clean differential is a
    feed-semantics or data limitation; a fixture failure is a contract
    regression.
  - The reconstruction verdict on the four LOBSTER samples is an honest
    MISMATCH with measured causes (see
    [docs/6_Data_And_Validation.md](../6_Data_And_Validation.md)) — the
    tool reports the identity `matched + mismatched = compared` so a
    broken comparison cannot masquerade as agreement.
  - The differential check gave the strongest historical result:
    1,332,753 commands with full engine/oracle parity across all four
    datasets.
  - Cost: three code paths to maintain. Shared parsing
    (`tools/LobsterFeed.h`, unit-tested with corruption fixtures in
    `tests/test_lobster_feed.cpp`) keeps the duplication to the check
    logic itself.
