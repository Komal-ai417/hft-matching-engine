# Edge Case & Correctness Matrix

Financial matching engines are zero-tolerance systems regarding mathematical correctness and memory safety. The engine is safeguarded by **150 Google Test cases** (116 in Release, where the debug-only cases compile out) split into the following domains.

## 1. Priority & Market Integrity Logic

The core matching algorithm guarantees Price-Time priority. 

| Feature Tested | GTest Case Identifier | Objective & Verification |
| :--- | :--- | :--- |
| **Simple Cross** | `SingleMatch` | Validates that a 1:1 taker/maker cross results in a single Trade output at the correct price. |
| **Price/Time Priority** | `PriceTimePriority` | Submits 3 passive sells at different prices, and 1 passive sell at identical price but later timestamp. Asserts that the aggressive buy sweeps the lowest price first, and identical prices in FIFO time-order. |
| **Multiple Sweeps** | `SweepAcrossMultipleLevels` | Submits a massive taker order that consumes resting liquidity across multiple disjointed price levels. Validates Bitset fast-forwarding logic. |
| **Market Orders** | `MarketBuyOrder`, `MarketSellOrder` | Submits orders without price constraints (`OrderType::Market`). Verifies execution at Best Bid/Ask, and asserts that any un-filled remaining quantity is instantly cancelled (Market orders never rest). |

## 2. Boundary & Invalid Inputs

An HFT Gateway will occasionally feed malformed packets to the engine. The engine uses a `[[nodiscard]] RejectReason` return type to bounce these synchronously.

| Attack Vector | GTest Case Identifier | Handled State |
| :--- | :--- | :--- |
| **Zero Quantity** | `ZeroQuantityRejected` | Instant return `RejectReason::InvalidQuantity`. |
| **Duplicate ID** | `DuplicateOrderIdRejected` | O(1) lookup against `order_map_`. If pointer is active, returns `RejectReason::DuplicateOrderId`. |
| **Out-of-bounds ID** | `OutOfRangeOrderIdRejected` | Protects the array index bound. Bounces with `RejectReason::OutOfBoundsOrderId`. |
| **OOB Price bounds** | `OutOfRangePriceRejected` | Evaluates $Price < Min \vert\vert Price > Max$. Bounces with `RejectReason::OutOfBoundsPrice` to prevent memory corruption in the flat price arrays. |
| **Phantom Cancels** | `CancelNonExistentOrder` | Cancelling an ID that is not currently resting returns `RejectReason::CancelFailed` seamlessly. |

## 3. Memory Safety & CI Defenses

Because the engine manages custom memory layouts, the CI pipeline integrates LLVM AddressSanitizer (ASAN) and UndefinedBehaviorSanitizer (UBSAN) into the Debug builds.

### Stress Testing

- **`AllocDeallocCycleStress`**: Exercises `MemoryPool` integrity with 1,000,000 insert+cancel cycles against a 10-slot pool, then asserts `active_order_count() == 0`, `price_level_count(Side::Sell) == 0`, ID non-existence and that the book still accepts new orders (see `tests/test_ob.cpp`).
- **`ExhaustPoolSilentDrop`**: Evaluates exhaustion handling. When the pool is full, the order is rejected with `RejectReason::PoolExhausted` — no exception, no allocation, and no residue left in the book.

### The `libc++` Mismatch Resolution

During rigorous Clang 18 testing, the AddressSanitizer emitted an
`alloc-dealloc-mismatch` false positive originating in the standard
library's exception machinery (`std::logic_error` string allocations
inside the LLVM libc++ layer), not in the engine.
- **The Engine side:** the engine and its pool are exception-free by
  design — no `throw`, no `try`/`catch`, no `std::logic_error` anywhere
  in `src/` or `tests/`. Faults are reported through a settable fault
  handler that prints a diagnostic and aborts deterministically, so the
  same code path behaves identically under Release's `-fno-exceptions`
  and does not trip the GTest exception-capturing macros. The libc++
  exception-string path that triggered the false positive is therefore
  never reached.
- **The CI side:** the `sanitizers` job runs the suite twice — Debug +
  ASan + UBSan (leak check at exit, `halt_on_error=1`) and a standalone
  LeakSanitizer build. No ASan suppression is set anywhere in the workflow;
  the job's `ASAN_OPTIONS`/`UBSAN_OPTIONS` only *raise* strictness
  (`strict_string_checks`, `detect_stack_use_after_return`, ...).

### Regression Tests (post-incident)

- **`JournalCancelEntriesRecordTrueSide`** (`tests/test_debug_aids.cpp`):
  `cancel_order_impl` used to journal the order's `side` *after* the pool
  slot was deallocated and poisoned, so Debug/Audit journal records showed
  `side = 0xDD` for every cancel — a use-after-free read that falsified
  the audit trail. The implementation snapshots the side before the slot is freed;
  this test replays cancel traffic and asserts every journal record carries
  the order's true side.
- **`StdReference.CancelIdBoundsMirrorEngine` +
  `StdReference.EngineOracleCancelBoundsAgree`** (`tests/test_std_reference.cpp`):
  the `StdOrderBook` differential oracle used to answer `CancelFailed` for
  `cancel_order(0)` / ids above `max_order_id`, where the engine (and the
  documented API) answer `OutOfBoundsOrderId`. The fuzzer never generated
  out-of-range ids, so the divergence was invisible. The oracle now runs the
  id bounds check first (mirroring `cancel_order_impl`), the two parity tests
  pin both implementations side by side, and the differential fuzzer feeds
  out-of-range ids (~6% of ops) on every entry path so this class can never
  silently regress.
- **`StdOrderBook` `filled_out` on `PoolExhausted`**: the oracle left the
  out-parameter at 0 when a resting remainder hit an exhausted pool, where
  the engine reports the partially filled quantity. The oracle now surfaces
  the fill before returning `PoolExhausted` (engine parity).

### API-edge coverage (previously untested contracts)

- **Empty-book sentinels** (`test_api_edges.cpp`): `best_bid()==0` and
  `best_ask()==max_price()+1` on a fresh book; `order_exists(0)` and
  `order_exists(max+1)` short-circuit without touching the map; level
  getters return 0 for out-of-range prices.
- **`filled_out` zeroed on every rejection path** (InvalidQuantity,
  OutOfBoundsOrderId, DuplicateOrderId, OutOfBoundsPrice,
  MarketOnEmptyBook, the Cancel entry and non-crossing rests).
- **Documented "ignored" arguments**: Market orders ignore a garbage price
  argument; the Cancel entry ignores price/quantity/side.
- **Level totals above the uint32 taker space**: two 3e9-quantity makers
  force the documented slow path (the `"taker >= total"` fast path can
  never fire), exercising the uint64 accumulator invariant.
- **Construction-time fatal validations** (death tests): the four abort
  paths (min>max, saturating max_price, id-space cap, price-range sanity
  cap) each die with their distinct diagnostic — in every build flavor.
- **Journal unit tests** (`test_journal.cpp`, Debug/Audit): capacity
  rounding to a power of two, field round-trip, ring wrap/retained-window
  arithmetic, `clear()`, `dump()` rendering and the event-name fallback.
- **Opt-in pool leak report** (`test_memory_pool.cpp`, POSIX legs):
  `set_pool_leak_report(true)` makes ~MemoryPool report live slots, and the
  default stays silent.
- **Matching-contract suite** (`test_matching_contract.cpp`, 17 tests): the
  (16, 3, 99, 101) regression fixture (FIFO after a middle-slot reuse) through
  both cancel entry points and a different reusing id, mirrored to resting
  bids; word/summary boundary offsets 62–65 and 4094–4097 exercised through
  both scan directions after cancels AND trades with best prices queried
  immediately; a narrow range ending at `UINT32_MAX - 1`; a valid zero bid vs
  an empty side; bulk-release vs one-by-one-release pool contrasts with
  immediate reuse; quantities near the 32-bit ceiling; multi-command drains;
  callback ordering (best-price-first, FIFO within a level); quantity
  conservation (ΔQ = S − 2F / −F / exact cancel removal); 1,000-sequence
  short-command enumeration with full parity at every step; and the
  ID-rename / tick-translation / side-reflection invariances, plus two
  deliberate wrong-expectation self-proofs (swapped maker, wrong taker id).
- **Fuzz-decoder suite** (`test_fuzz_decoder.cpp`, 9 tests): the byte-count
  table (0/15/16/17/31/32/8192/8208 → 0/0/1/1/1/2/512/513), trailing-fragment
  discard, big-endian word order, field mapping, the command cap and
  two-run reproducibility.
- **Zero-allocation suite** (`test_zero_allocation.cpp`, 4 tests): scoped
  operator-new counters over steady-state hot paths with a POSITIVE
  CONTROL (a hot path that does allocate is detected; a pure loop reads
  zero). Skips under ASan (see docs/5).
- **Edge-case suite** (`test_edge_cases.cpp`, 12 tests): the single-tick
  book geometry (`min_price == max_price`), the zero-capacity pool
  (`max_active_orders == 0`), `filled_out` on the PoolExhausted path (a
  crossing taker frees maker slots before its own rest allocation, so
  only a NON-crossing taker can exhaust the pool), queue order across a
  partial fill (partially filled maker keeps head; later arrivals queue
  behind survivors; the full sweep fills in FIFO order), successive
  partial fills seeing the reduced maker quantity, best-price stability
  under non-best-level cancels and best-level partial fills, the
  validation precedence order (qty -> id -> duplicate -> price ->
  market-on-empty), the oracle's `side_map_` bookkeeping on sell-taker
  fills, the foreign-thread `cancel_order` latch (direct entry), and
  re-entrancy via the `add_order(Cancel)` entry from inside a callback.

**Conclusion (scoped per build flavor):** Debug and Audit builds guarantee double-free and wild-free detection via slot state stamps (`MemoryPool` faults), bounds-check all physical inputs, and verify internal consistency via `validate_book()`. Pure Release builds trust caller invariants by design (zero-overhead contract) — run the Audit flavor in CI before shipping a Release binary. AddressSanitizer/LeakSanitizer runs over the full 150-test suite report zero leaks and zero memory errors; `scripts/run_all.sh` writes the per-phase evidence (including the sanitizer legs) to `verify-results/<UTC-timestamp>/`, with a `summary.txt` roll-up.
