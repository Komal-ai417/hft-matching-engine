# HFT Matching Engine

**A price-time-priority limit order book in C++20 with a zero-allocation
hot path, differential fuzzing against an independent oracle, and
validation on real NASDAQ order flow (LOBSTER).**

![License](https://img.shields.io/badge/license-MIT-blue.svg)
![C++](https://img.shields.io/badge/C++-20-blue.svg)
[![C++ CI](https://github.com/Komal-ai417/hft-matching-engine/actions/workflows/ci.yml/badge.svg)](https://github.com/Komal-ai417/hft-matching-engine/actions/workflows/ci.yml)

The engine is built for deterministic sub-microsecond order handling: a
fixed-capacity memory pool, intrusive doubly-linked FIFO price levels, a
flat price-level array with a two-level bitset best-price index, and
compile-time layout contracts. Tests include differential fuzzing across seven
book geometries, mutation testing and historical replay. The engine and
reference agreed on **1,332,753 translated commands** from four LOBSTER
samples. An independent snapshot check found **5 exact matches in
1,427,293 rows**. See [historical validation](docs/6_Data_And_Validation.md)
for the effects of limited depth and missing initial orders.

## System Architecture

```mermaid
flowchart TD
    subgraph Tools["Replay & Validation (tools/, offline)"]
        LF["LobsterFeed<br/>message + snapshot parsers"]
        TR["hft_replay<br/>fixtures · reconstruct · differential · bench"]
        CAP["hft_capacity · hft_soak · hft_bench_verify"]
    end

    subgraph Engine["OrderBook Core (src/)"]
        OB["OrderBook<br/>price-time-priority matching"]
        POOL[("MemoryPool<br/>fixed slots, LIFO reuse")]
        MAP["Flat id -> slot map<br/>uint32 indices"]
        BB["Bid levels + bitset index"]
        BA["Ask levels + bitset index"]
        JR["Journal ring<br/>(Debug/Audit only)"]
    end

    LVL["PriceLevel<br/>FIFO head/tail, 32 B, aligned"]
    ORD["Order — 24 B<br/>intrusive prev / next"]

    LF --> TR
    TR -->|translated commands| OB
    CAP --> OB
    OB --> MAP
    OB --> POOL
    OB --> BB
    OB --> BA
    OB --> JR
    BB --> LVL
    BA --> LVL
    LVL <--> ORD
```

The matching engine maximizes CPU cache hits and minimizes OS
interruptions: all hot-path code is header-inlined into the caller's
translation unit, and every design decision is recorded with its
alternatives and consequences in [docs/adr/](docs/adr/) — the bitset
price index (ADR-0001), the fixed pool (ADR-0002), the three-layer
validation split (ADR-0003) and the replay translation policy (ADR-0004).

## Performance Snapshot

### Historical replay throughput

`hft_replay bench` reports message parsing, ranked snapshot comparison,
predecoded engine and reference commands, and a timed end-to-end pass
through parsing, translation and matching. Both books use the same fill
counter. File I/O and book construction are excluded. The historical
replay [commands below](#historical-lobster-checks) regenerate the measurements
on your hardware. Record compiler, build flags and system load with any
published rates. The previous timings used a different workload and
combined separate medians.

### Synthetic scenarios (Google Benchmark)

Build `hft_bench` with `-DHFT_BUILD_BENCHMARK=ON` in Release.
`hft_bench_verify all` checks representative synthetic scenarios separately.
See [the test infrastructure guide](docs/5_Test_Infrastructure.md).
These examples come from the original Windows development machine.

```text
[1] Pure Insertion: 1000000 passive sell orders...   Avg latency: 6.5 ns/op
[2] Pure Matching:  100000 aggressive buys...        Avg latency: 12.8 ns/op
[3] Pure Cancellation: 500000 cancels...             Avg latency: 7.4 ns/op
[4] Mixed Workload: 1000000 ops...                   Avg latency: 12.5 ns/op
```

## Testing & Verification

* **GoogleTest** covers matching, edge cases, journal, pool, allocation
  checks and the LOBSTER adapter. Instrumentation tests depend on build type.
* **Differential fuzzing** compares generated command streams under different
  seeds and exercises both cancel entry points across seven book geometries.
* **Mutation testing** runs a clean baseline before introducing six isolated
  defects. Only a failed test assertion counts as a detection. Survivors,
  build failures, timeouts and crashes fail the script.
* **Historical validation** includes five fixtures and synthetic CSV and
  reporting checks. All four historical samples passed differential
  matching and failed snapshot reconstruction. [See the results](docs/6_Data_And_Validation.md).
* CI also exercises sanitizers, Valgrind and static analysis.

## Build & Run

### Prerequisites

* C++20 compiler (GCC 12+ / Clang 15+ / MSVC 19.30+)
* CMake ≥ 3.14
* GoogleTest (fetched automatically)
* Python 3.8+ for the CLI and dashboard checks, plus Bash on Unix for script tests

### Run the test suite

```bash
cmake -S . -B build-audit -DCMAKE_BUILD_TYPE=Audit -DHFT_BUILD_BENCHMARK=OFF
cmake --build build-audit -j
ctest --test-dir build-audit --output-on-failure
```

Build flavors: **Debug** (`-O0 -g`, sanitizers, full instrumentation),
**Audit** (`-O2`, optimized, with canaries, journal, latches and
`validate_book()`), **Release** (`-O3 -fno-exceptions -fno-rtti`, all
instrumentation compiled out).

### Fixtures and tool checks (no data needed)

```bash
./build-audit/hft_replay fixtures      # hand-computed traces, exact outcomes
./build-audit/hft_bench_verify all     # misleading-benchmark detector
```

### Historical LOBSTER checks

Follow the [data guide](data/README.md) to populate `data/extracted`.
The summary records the expected reconstruction mismatches. Run from the
repository root.

```bash
D=data/extracted/LOBSTER_SampleFile_AAPL_2012-06-21_5
M=$D/AAPL_2012-06-21_34200000_57600000_message_5.csv
B=$D/AAPL_2012-06-21_34200000_57600000_orderbook_5.csv
./build-audit/hft_replay manifest "$M" "$B"
./build-audit/hft_replay differential "$M" x
bash scripts/regen_summary.sh data/extracted
./build-audit/hft_replay bench "$M" "$B" --runs 5 > results/bench_AAPL_L5.txt
python3 scripts/dashboard.py --results results
HFT_REPLAY=./build-audit/hft_replay bash scripts/replay_debug.sh "$M" --at 100
```

For detailed snapshot diagnostics run `./build-audit/hft_replay reconstruct "$M" "$B"`.
A mismatch returns 1. Add `--full` for one line per row.

### Capacity planning, soak, mutation testing

```bash
./build-audit/hft_capacity --demo                       # footprints from THIS build's sizes
./build-audit/hft_capacity --verify 100000 100000 0 20000
./build-audit/hft_soak 20000000 4000000                 # long-run stress (invariants + RSS)
bash scripts/fuzz.sh seeds 10 1000                    # ten successive seed windows
bash scripts/mutation_test.sh quick                     # six mutants, disposable builds
```

### One-command verification

`scripts/run_all.sh` runs the full 11-phase pipeline (builds, ctest per
flavor, fuzz sweeps, valgrind, static analysis); `FAST=1` skips the long
legs.

## API

Trade callbacks must be `noexcept` — enforced by a `static_assert`,
because a throwing callback would leave the book inconsistent mid-match.
`add_order` is `[[nodiscard]]` and returns a `RejectReason`; the optional
trailing `filled_out` parameter reports how much of the quantity actually
traded (market-order remainders are discarded, IOC-style).

```cpp
#include "OrderBook.h"

// Max 1M order ids, max 1M resting orders, price range [0, 20000] ticks.
hft::OrderBook ob(1'000'000, 1'000'000, 0, 20000);

// A resting limit order; the callback fires per fill and must be noexcept.
hft::RejectReason r = ob.add_order(
    1, hft::OrderType::Limit, 10050, 100, hft::Side::Buy,
    [](const hft::Trade& trade) noexcept {
        // trade.maker_id / trade.taker_id / trade.price / trade.quantity
    });

// An aggressive market order; filled_out reports the traded quantity.
// (Against an empty opposite side it is rejected MarketOnEmptyBook —
// IOC-style: market orders never rest.)
hft::Quantity filled = 0;
ob.add_order(2, hft::OrderType::Market, 0, 50, hft::Side::Buy,
             [](const hft::Trade&) noexcept {}, &filled);

// Cancel by id (also reachable via add_order(3, OrderType::Cancel, ...)).
ob.cancel_order(1);
```

The full contract — including the single-thread and no-re-entrancy rules,
both enforced by Debug/Audit latches — is in
[docs/4_API_Reference.md](docs/4_API_Reference.md). A compile-guard in
`tests/readme_example.cpp` exercises the same calls, so the documented
API cannot drift from the API that compiles.

## Why This Project

Most limit order book projects stop at correctness against self-written
test cases. This engine goes further in four specific ways:

1. **Regression checks.** Differential fuzzing compares two implementations.
   Negative controls test the checker itself. Mutations cover FIFO, trade
   price, stale IDs, price bitmaps, remainders and cancel results.
2. **Real market data.** The replay tool separately reports per-command
   agreement between two implementations and rank-by-rank agreement with
   published snapshots.
3. **Deterministic latency by construction.** Zero-allocation proof with
   a positive control; compile-time layout contracts; a fixed pool whose
   exhaustion is an observable, tested outcome; instrumentation that
   compiles out of Release entirely.
4. **Decisions recorded, not just described.** ADRs capture the price
   index, pool, validation-split and translation choices together with
   the alternatives they beat.

## Optimization Progression

1. **24-byte `Order`, 32-byte aligned `PriceLevel`** — 2.67 orders per
   cache line vs 2.0 for `alignas(32)` orders; layout enforced by
   `static_assert`.
2. **Intrusive FIFO lists with index links** — no per-order allocation;
   the pool's free-list overlay lives in the first 4 bytes of each slot.
3. **Two-level bitset best-price index** — O(1) best quote with an
   adjacent-hop fast path for the common one-tick move (ADR-0001).
4. **Zero-allocation taker matching** — a taker that fully fills never
   takes a pool slot; bulk maker deallocation unlinks emptied levels in
   one pass.
5. **Gated instrumentation** — journal, canaries, latches and
   `validate_book()` exist only in Debug/Audit (`HFT_DEBUG_TOOLS`), so
   the Release binary carries none of it.

Profiling recipes are in [scripts/perf.sh](scripts/perf.sh) and the
[hardware and profiling guide](docs/1_Hardware_Sympathy_And_Profiling.md).

## Data & Validation

Four LOBSTER sample datasets (AAPL and MSFT, 2012-06-21, L1 and L5) are
used for replay, differential matching and throughput measurement. Data
is **not** shipped with the repository; [data/README.md](data/README.md)
gives the exact download commands, the SHA-256 manifest and the pairing
rules. [docs/6_Data_And_Validation.md](docs/6_Data_And_Validation.md)
documents the three checks, their verdicts on all four datasets, and the
known limitations of full-book reconstruction from a filtered message
stream. The counters distinguish wrong prices from quantity differences
at equal prices.

## Architectural Isolation (Production Environments)

In a production HFT environment on Linux, OS scheduling and networking
interrupts dominate latency spikes. The techniques typically applied
around this engine:

1. **Thread Pinning**: `pthread_setaffinity_np()` to lock the matching
   thread to one core.
2. **CPU Isolation**: `isolcpus` kernel boot parameter to hide cores
   from the scheduler.
3. **Kernel Bypass**: Solarflare/Xilinx + OpenOnload or DPDK to move
   packets from the NIC into user-space memory, skipping the kernel
   network stack.
4. **Jitter Management**: `mlockall(MCL_CURRENT | MCL_FUTURE)` to
   prevent swap-induced page faults (the engine calls it — see
   `tools/mlock_gvisor_sim.c` for the gVisor-compatibility shim).
5. **I-Cache Management**: keep trade callbacks extremely lean or mark
   them `[[noinline]]` to protect the core matching loop's 32 KiB L1I.

## Current Status

Implemented and verified in this tree:

* Limit and market (IOC) matching with price-time priority, both cancel
  entry points, full reject-reason taxonomy
* Fixed-capacity pool with generation counters, poison and settable
  fault handlers
* Three-layer historical validation (`hft_replay`) plus the capacity,
  soak, benchmark-verification and mutation-testing tools
* Six audit defects fixed with regression tests and negative controls
  (cancel-result comparison, per-price parity, allocation-test validity,
  seed wiring, decoder state, journal transitions)

Not yet done (tracked in the upgrade report): binary ITCH 5.0 ingestion,
an interactive replay debugger, benchmark-dashboard automation,
cross-compiler determinism legs, NUMA/cache-controlled experiments.

## Future Work

* **Priority-preserving `reduce_order`** — makes LOBSTER type-2 events
  exact (ADR-0004) and matches venue edit semantics.
* **Binary ITCH 5.0 ingestion** — direct feed parsing alongside CSV.
* **mmap zero-copy input** for the feed adapter (samples are small today;
  full-day files would benefit).
* **Iceberg/reserve orders and IOC/FOK takers** — extend the order-type
  set behind the same validation layering.
* **SPSC lock-free queue** for a separate I/O thread
  (`add_order` is synchronous; the caller owns thread safety).
* **Self-Trade Prevention (STP)** for regulatory compliance.
* **perf/FlameGraph profiling on capable hardware** — cache-miss and
  branch-misprediction breakdowns beyond gprof's flat profile.

## Documentation

| Document | Description |
| :--- | :--- |
| [Hardware Sympathy & Profiling](docs/1_Hardware_Sympathy_And_Profiling.md) | Cache-miss analysis, IPC profiling, bitset operation costs. |
| [Architecture & Memory Layout](docs/2_Architecture_And_Memory_Layout.md) | MemoryPool mechanics, intrusive lists, complexity proofs. |
| [Test Plan & Correctness Matrix](docs/3_Test_Plan_And_Correctness_Matrix.md) | Formal test matrix: priority, boundaries, memory safety. |
| [API Reference](docs/4_API_Reference.md) | Public types, methods, return states, thread-safety contract. |
| [Test Infrastructure](docs/5_Test_Infrastructure.md) | Build flavors, debugging gear, script recipes, the CI pipeline. |
| [Data & Validation](docs/6_Data_And_Validation.md) | The three historical checks, verdicts and known limitations. |
| [ADRs](docs/adr/0001-price-index.md) | Decision records: [0001 price index](docs/adr/0001-price-index.md) · [0002 fixed pool](docs/adr/0002-fixed-pool.md) · [0003 validation layers](docs/adr/0003-validation-layers.md) · [0004 replay translation](docs/adr/0004-replay-translation.md) |
| [Data acquisition & manifest](data/README.md) | Download commands, SHA-256 manifest, pairing rules. |

## License

This project is licensed under the MIT License — see the [LICENSE](LICENSE)
file for details.
