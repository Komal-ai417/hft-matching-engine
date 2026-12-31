# ADR-0001: Two-level bitset price index over std::map / BST

- **Status:** Accepted (inherited from the original design; re-validated
  in the four-repository review)
- **Date:** 2026-12-23
- **Context:** The engine needs the best bid/ask price and the price-level
  arrays. Alternatives seen across the reference repositories:
  `std::map<Price, Level>` (Mercury's `BookSide` baseline), a hand-rolled
  balanced BST over price nodes (Crypto-toolbox `bst.c`), and a flat
  sorted array of levels (Tilak `flat_levels.hpp`).
- **Decision:** A flat `std::vector<PriceLevel>` indexed by
  `price − min_price` with a two-level bitset (64-bit word bitset +
  64-bit summary words) for best-price scans. Best ask = lowest set bit;
  best bid = highest set bit; a fast adjacent-hop path covers the common
  one-tick move without any scan.
- **Consequences:**
  - O(1) level access; best-price scans bounded by the bitset word count,
    with the adjacent-hop path making the steady-state move a single load
    and test.
  - Memory scales with the *price range*, not the occupied level count —
    the capacity calculator (`tools/hft_capacity.cpp`) exists precisely to
    make that cost explicit before construction (≈32 B per tick per side).
  - Construction aborts on ranges beyond 2^26 ticks (~1 GiB/side) — a
    deliberate fatal-error policy for what is almost certainly a unit
    mix-up.
  - Bit-clearing on level-empty is a correctness-critical invariant;
    mutation testing found our suite originally missed a stale-bit mutant,
    and `EmptiedLevelClearsBitsetBit` /
    `EmptiedLevelBitNotResurrectedByScan` now pin it.
- **Compared against:** BST (pointer chasing, rebalancing on the hot
  path); std::map (allocation per level, cache-hostile nodes); flat
  sorted array (O(n) insert/erase mid-book). The bitset trades memory for
  latency — the right trade only for a bounded, known tick range, which
  an HFT deployment has.
