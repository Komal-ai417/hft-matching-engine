# ADR-0004: Replay translation policy — skip what the contract cannot express

- **Status:** Accepted (introduced in this upgrade)
- **Date:** 2026-12-23
- **Context:** Replaying a historical feed through an engine whose public
  contract differs from the venue's forces a choice per event type:
  approximate it silently, or skip it loudly. The two failure modes are
  symmetric: a silent approximation makes the replay "work" while testing
  something that never existed; a silent skip hides coverage gaps.
- **Decision** — Translate submissions and mapped deletions directly.
  Label synthetic takers and count all omitted events. Skip deletions and
  executions of IDs for which no submission has been seen.
  - Type 1 (submission) → exact limit add.
  - Type 3 (deletion) → exact cancel by id.
  - Type 4 (visible execution) → a *derived, clearly labelled* synthetic
    opposite-side market taker of the executed size. The derivation is
    honest about what the data does not contain (the aggressor's own
    instruction); it exercises the engine's sweep path with the real
    consumed sizes.
  - Type 2 (priority-preserving reduce) → **skipped**: the engine has no
    `reduce_order`; cancel+re-add loses time priority and would falsify
    the trace it claims to replay.
  - Types 5/6/7 (hidden execution, cross trade, trading halt) → skipped; hidden liquidity is
    outside the visible-book model by definition.
- **Consequences:**
  - The differential verdict is precise about what it proves: engine and
    oracle agree on every command *actually issued* (1,332,753 across the
    four datasets), not "the engine replays NASDAQ".
  - Skipped counts appear in the tool output next to the verdict, so a
    dataset whose mix changes (e.g. halts) cannot silently shrink
    coverage.
  - If a future `reduce_order(id, delta)` API is added (preserving
    priority), type 2 becomes exact and the skip counter becomes a signal
    to update the translator. The engine's public matching contract is
    otherwise untouched by replay concerns — the adapter lives in
    `tools/`, not `src/`.
  - External ids are remapped into the engine's uint32 id space via a
    deterministic table, so traces are reproducible across runs.
