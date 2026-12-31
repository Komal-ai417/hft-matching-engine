# ADR-0002: Fixed-capacity memory pool over a growing allocator

- **Status:** Accepted (inherited; contrast documented)
- **Date:** 2026-12-23
- **Context:** Resting orders need storage with O(1) allocate/free and no
  OS interaction on the hot path. The references split two ways:
  Crypto-toolbox and Tilak both GROW their pools on demand, trading
  determinism for unboundedness; Mercury uses a slab pool with retirement
  hooks like ours.
- **Decision:** A pre-allocated `MemoryPool<T>` with a fixed slot count
  (`max_active_orders`), an intrusive free list overlaid on the first 4
  bytes of each slot via `memcpy` (strict-aliasing safe), LIFO reuse,
  slot-state stamps + generation counters and 0xDD poison in
  Debug/Audit. Exhaustion returns `RejectReason::PoolExhausted` — it
  never allocates, never throws, never grows.
- **Consequences:**
  - The zero-allocation claim is structural, not statistical:
    `test_zero_allocation.cpp` proves it with a counting `operator new`
    and a positive control. A crossing taker whose quantity fully fills
    never takes a slot at all.
  - Capacity is a deployment decision, not an implementation detail:
    `tools/hft_capacity.cpp` computes the footprint from the live
    build's `sizeof`/`alignof` and `--verify` cross-checks against
    measured post-touch RSS (observed ratio 1.28 on the test geometry).
  - `PoolExhausted` is an observable, testable outcome (the soak tool
    exercises exhaustion and recovery deliberately). A growing pool would
    turn a sizing mistake into silent latency cliffs instead.
  - The cost: an undersized pool rejects orders. That is the correct
    behaviour for an engine whose latency contract is the product.
- **Compared against:** growth-on-demand pools: simpler ops-wise, but
  allocation appears on the hot path precisely when the book is busiest;
  `std::list`/`std::deque` node allocation: per-order heap traffic.
