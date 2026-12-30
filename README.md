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
compile-time layout contracts. Correctness is enforced by 215 GoogleTest
cases (Audit flavor), seven-geometry differential fuzzing against a
standard-library oracle, mutation testing, and a three-layer historical
replay validation — 1,332,753 commands replayed from LOBSTER message
streams through two independent books with full parity.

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

Two kinds of numbers, both reproducible — historical LOBSTER replay
throughput measured by `hft_replay bench` with phase separation and
correct denominators, and synthetic scenarios from Google Benchmark.
Benchmark inputs are themselves verified untimed (`hft_bench_verify`) so
a "sweep" that never traded cannot reach a table.

### Historical replay throughput

| Dataset | Events | Parse | Engine (predecoded) | End-to-end | vs StdOrderBook |
| --- | ---: | ---: | ---: | ---: | ---: |
| AAPL 2012-06-21 L5 | 301,587 | 11.1 M ev/s | 13.3 M cmds/s | 6.3 M ev/s | 1.7× |
| MSFT 2012-06-21 L5 | 595,800 | 13.8 M ev/s | 15.4 M cmds/s | 7.4 M ev/s | 1.5× |

The reference column is the `StdOrderBook` oracle driven with the
identical command stream on the same machine — a same-driver comparison,
not a cross-project leaderboard. Soak throughput (mixed ops with
`validate_book()` every 4M commands): 26.1 M ops/s.

### Synthetic scenarios (Google Benchmark)

The nine original scenarios plus six newer families run in
`-DHFT_BUILD_BENCHMARK=ON` builds (`./hft_bench`), each against BOTH the
engine and the `StdOrderBook` baseline. Numbers from the original
development environment (MSVC `-O2`, Windows, 12-core) are preserved in
[docs/5_Test_Infrastructure.md](docs/5_Test_Infrastructure.md); they are
kept out of this section because this repository's Linux/GCC tooling
cannot re-measure that configuration — every figure above is one this
repo's own tools regenerate. Example engine output on the dev machine:

```text
[1] Pure Insertion: 1000000 passive sell orders...   Avg latency: 6.5 ns/op
[2] Pure Matching:  100000 aggressive buys...        Avg latency: 12.8 ns/op
[3] Pure Cancellation: 500000 cancels...             Avg latency: 7.4 ns/op
[4] Mixed Workload: 1000000 ops...                   Avg latency: 12.5 ns/op
```

### Benchmark Environment (this README's replay numbers)

| Component | Value |
| --- | --- |
| Machine | sandboxed container, 2 vCPU |
| Memory | 4 GB |
| OS | Linux 5.10 (x86_64) |
| Compiler | GCC 14.2.0 |
| Build | Audit (`-O2 -g -DHFT_AUDIT_MODE`) |

## Testing & Verification

* **215 GoogleTest cases** (Audit; 178 in Release where the
  Debug-only instrumentation tests compile out) across the matching
  contract matrix, edge cases, differential fuzzing, journal, memory
  pool, zero-allocation and the LOBSTER feed adapter.
* **Differential fuzzing**: seven adversarial book geometries, both
  cancel entry points, adversarial ids; the seed wiring is verified
  end-to-end (`HFT_FUZZ_SEED_BASE_ENV`) by comparing generated command
  streams, not just RNG state.
* **Mutation testing** (`scripts/mutation_test.sh`): six deliberate
  matching-logic mutants, each detected by specific tests. The suite
  originally missed the stale-bitset mutant — two regressions were added
  and the gap closed.
* **Historical validation**
  ([docs/6_Data_And_Validation.md](docs/6_Data_And_Validation.md)):
  controlled fixtures 4/4; snapshot reconstruction with categorized
  mismatch accounting; **differential parity on 1,332,753 translated
  historical commands** across four LOBSTER datasets.
* Sanitizer (ASan/UBSan), Valgrind-memcheck, and static-analysis legs run
  in CI (see `.github/workflows/ci.yml`).

## Build & Run

### Prerequisites

* C++20 compiler (GCC 12+ / Clang 15+ / MSVC 19.30+)
* CMake ≥ 3.14
* For tests: GoogleTest (fetched automatically)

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

### Historical LOBSTER checks (need data/extracted — see data/README.md)

```bash
D=data/extracted/LOBSTER_SampleFile_AAPL_2012-06-21_5
./build-audit/hft_replay differential $D/AAPL_2012-06-21_34200000_57600000_message_5.csv x
./build-audit/hft_replay reconstruct  $D/AAPL_2012-06-21_34200000_57600000_message_5.csv \
                                       $D/AAPL_2012-06-21_34200000_57600000_orderbook_5.csv
./build-audit/hft_replay bench        $D/AAPL_2012-06-21_34200000_57600000_message_5.csv \
                                       $D/AAPL_2012-06-21_34200000_57600000_orderbook_5.csv --runs 5
```

### Capacity planning, soak, mutation testing

```bash
./build-audit/hft_capacity --demo                       # footprints from THIS build's sizes
./build-audit/hft_capacity --verify 100000 100000 0 20000
./build-audit/hft_soak 20000000 4000000                 # long-run stress (invariants + RSS)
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

1. **Validation with teeth.** Differential fuzzing against an independent
   oracle across seven book geometries; negative controls that sabotage
   the harness and *must* fail; mutation testing that measurably closed a
   coverage gap; benchmark-input verification so performance tables
   cannot be built on rejected operations.
2. **Real market data, honestly reported.** LOBSTER NASDAQ order flow is
   replayed through two independent books (1.33M commands, full parity),
   and snapshot reconstruction reports its mismatch categories and
   coverage identities instead of a single silent percentage.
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

Profiling on this sandbox uses gprof (`-pg`); `perf`/FlameGraph recipes
for capable environments are in [scripts/perf.sh](scripts/perf.sh). The
current gprof profile of the replay tool shows parsing and the
reconstruction ledger dominating — the engine core is a minority
consumer on real workloads. Deeper hardware analysis lives in
[docs/1_Hardware_Sympathy_And_Profiling.md](docs/1_Hardware_Sympathy_And_Profiling.md).

## Data & Validation

Four LOBSTER sample datasets (AAPL and MSFT, 2012-06-21, L1 and L5) are
used for replay, differential matching and throughput measurement. Data
is **not** shipped with the repository; [data/README.md](data/README.md)
gives the exact download commands, the SHA-256 manifest and the pairing
rules. [docs/6_Data_And_Validation.md](docs/6_Data_And_Validation.md)
documents the three checks, their verdicts on all four datasets, and the
known limitations of full-book reconstruction from a filtered message
stream (cold start, hidden executions, top-N visibility) — each effect
counted separately rather than folded into one number.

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
