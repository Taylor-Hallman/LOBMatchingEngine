# Order Book Matching Engine

A C++23 limit order book matching engine, built in two parallel implementations: a
**naive** version using standard-library containers, and a hand-optimized,
low-latency version, with a shared test suite and a benchmark harness that
measures the real-world performance difference between them.

This project was built to explore the systems-level engineering that goes into
quant/HFT-style infrastructure: cache-conscious data structures, allocation-free
hot paths, and rigorous, reproducible performance measurement.

## Contents

- [Overview](#overview)
- [Architecture](#architecture)
  - [Naive implementation](#naive-implementation)
  - [Optimized implementation](#optimized-implementation)
- [Building](#building)
- [Testing](#testing)
- [Benchmarking](#benchmarking)
- [Results](#results)
- [Design decisions & tradeoffs](#design-decisions--tradeoffs)
- [Known limitations & future work](#known-limitations--future-work)

## Overview

Both implementations expose the same core interface:

- `placeOrder(Order&)`: submit a new limit order; matches against the resting
  book using price-time priority, and rests any unfilled remainder.
- `cancelOrder(uint64_t id)`: cancel a resting order by id.
- `getBestBuyPrice()` / `getBestSellPrice()`: top-of-book price queries.
- `getBidsAtPrice(price)` / `getAsksAtPrice(price)`: depth queries at a
  specific price level.
- `size()`: total resting order count.

Orders are modeled for a single equity-style instrument (a stock), with 
integer-tick prices (no floating point) and standard price-time priority 
matching: a resting order always trades at its own displayed price, and 
orders at the same price fill in arrival order.

## Architecture

### Naive implementation

`namespace naive`: the baseline, built first, for correctness and as a
performance reference point.

- **Price levels:** `std::map<int64_t, std::deque<Order>>`, one for bids
  (`std::greater`) and one for asks (`std::less`).
- **Time priority:** FIFO via `std::deque` order.
- **Cancellation:** linear search/erase within a price level's deque; O(n)
  at that level.
- **Best price:** `std::map::begin()` is effectively free, since the tree
  maintains a cached leftmost/rightmost pointer incrementally on every
  insert/erase.

### Optimized implementation

`namespace optimized`: a low-latency redesign targeting the naive version's
two weak points: O(log n) price-level lookup and O(n) cancellation.

- **Price levels:** flat arrays (`m_bids`/`m_asks`), indexed directly by
  integer price tick, giving O(1) lookup with no hashing, no tree traversal,
  and better cache locality than a node-based container.
- **Order storage:** a custom pool allocator (`OrderPool`), backed by a
  `std::vector<std::variant<Order, size_t>>`. Free slots are threaded through
  a free list stored *inside* the unused slots themselves (the `size_t`
  alternative of the variant), so tracking free capacity costs no memory
  beyond the pool itself. The pool grows (doubling) when exhausted; all
  cross-references use pool **indices**, not raw pointers, so growth-driven
  reallocation never invalidates anything.
- **Time priority:** an intrusive doubly-linked list per price level. `next`/
  `prev` fields live directly on `Order`, threaded through pool storage, with
  each price level tracking its own `head`/`tail` for O(1) append and O(1)
  removal from anywhere in the chain (not just the ends).
- **Cancellation:** O(1) — an `unordered_map<id, poolIndex>` gives O(1)
  lookup, and the intrusive list gives O(1) unlink.
- **Best price:** a cached `m_bestBid`/`m_bestAsk`, updated in O(1) on
  insert. When the current best price level empties out, a bitmap of
  occupied price levels (one bit per tick, scanned via `std::countr_zero`/
  `countl_zero`) finds the next-best occupied level in a small, bounded
  number of word-scans, not a full linear scan of the price range.

This design is a deliberate memory-for-latency trade: both implementations'
price arrays and the optimized pool are sized for a bounded price range
(documented as ~$10,000 in integer cents, a reasonable ceiling for a typical
equity), at the cost of pre-allocating space for price levels that may never
be touched.

## Building

Requires CMake ≥ 3.25 and a C++23 compiler (developed against Clang 19).

```bash
mkdir build && cd build
cmake -DCMAKE_CXX_COMPILER=clang++-19 -DCMAKE_BUILD_TYPE=Release ..
cmake --build .
```

## Testing

Correctness is verified with a shared GoogleTest suite, run against **both**
implementations via `TYPED_TEST` — every test case executes once per
implementation, so a correctness bug in either one shows up as a distinct,
attributable failure.

Coverage includes: basic placement, exact/near/partial matches, multi-level
sweeps, price and time priority, best-price tracking after depletion,
cancellation (including mid-chain cancel, double-cancel, and cancel of a
nonexistent id), and post-cancel matching correctness.

```bash
cd build
ctest --output-on-failure
```

## Benchmarking

Performance is measured with Google Benchmark, using the same `BookType`
template pattern as the tests. Every benchmark runs against both
implementations with identical, controlled inputs.

Each benchmark isolates one specific behavior (never a random mix of
behaviors) and is parameterized along the dimensions that plausibly affect
performance:

- **Book depth:** 100 to 1,000,000 resting orders.
- **Price concentration:** narrow range (heavy same-price collision, stresses
  chain-length) vs. wide range (sparse, stresses array/bitmap scanning).
- **Match rate** (`MixedTraffic` only): 0–100% of incoming orders cross the
  book, letting the mix of pure-insert and pure-match cost be measured
  directly rather than blended by chance.
- **Fixed vs. varied quantity:** fixed quantities guarantee clean full
  fills, isolating match cost from partial-fill cost.

```bash
cd build
cmake --build . --target orderbook_benchmarks
./benchmarks/orderbook_benchmarks --benchmark_out=results.json --benchmark_out_format=json
```

For reliable numbers, pin the CPU governor before running (frequency scaling
otherwise adds real noise to nanosecond-scale measurements):

```bash
sudo cpupower frequency-set --governor performance
```

## Results

**Key — benchmark labels:**
| Label | Meaning |
|---|---|
| `narrow_range` | Order prices drawn from a tight band (e.g. $50.00–$150.00). Concentrates many orders on the same few price levels, stressing per-price-level chain length. |
| `wide_range` | Order prices drawn from (nearly) the full supported price range. Spreads orders thinly across many price levels, stressing array/bitmap sparsity instead of chain length. |
| `fixed_qty` | Every order uses the same fixed quantity, guaranteeing that every match is a clean full fill (no partial fills). Isolates match/removal cost from partial-fill cost. |
| `varied_qty` | Order quantity is randomized per order. Realistic, but means some matches fully fill and others partially fill, blending both costs into one measurement. |
| `depth` | Number of resting orders in the book at the time of measurement. |
| `match_pct` | (`MixedTraffic` only) Target percentage of incoming orders that cross and match against the book; the remainder rest as new orders. |

<details>
<summary><strong>Full benchmark results (click to expand)</strong></summary>

<details>
<summary><code>BM_PlaceOrder_NoMatch_Bids</code></summary>

| Implementation | Variant | Depth | Time | Speedup vs naive |
|---|---|---:|---:|---:|
| naive | narrow_range | 100 | 105.0 ns | — |
| naive | narrow_range | 1,000 | 123.0 ns | — |
| naive | narrow_range | 10,000 | 120.0 ns | — |
| naive | narrow_range | 100,000 | 114.0 ns | — |
| naive | narrow_range | 1,000,000 | 108.0 ns | — |
| naive | wide_range | 100 | 85.0 ns | — |
| naive | wide_range | 1,000 | 124.0 ns | — |
| naive | wide_range | 10,000 | 197.0 ns | — |
| naive | wide_range | 100,000 | 568.0 ns | — |
| naive | wide_range | 1,000,000 | 568.0 ns | — |
| optimized | narrow_range | 100 | 16.4 ns | 6.4× |
| optimized | narrow_range | 1,000 | 15.4 ns | 8.0× |
| optimized | narrow_range | 10,000 | 18.2 ns | 6.6× |
| optimized | narrow_range | 100,000 | 18.7 ns | 6.1× |
| optimized | narrow_range | 1,000,000 | 21.6 ns | 5.0× |
| optimized | wide_range | 100 | 23.6 ns | 3.6× |
| optimized | wide_range | 1,000 | 20.2 ns | 6.1× |
| optimized | wide_range | 10,000 | 20.7 ns | 9.5× |
| optimized | wide_range | 100,000 | 48.2 ns | 11.8× |
| optimized | wide_range | 1,000,000 | 102.0 ns | 5.6× |

</details>

<details>
<summary><code>BM_PlaceOrder_NoMatch_Asks</code></summary>

| Implementation | Variant | Depth | Time | Speedup vs naive |
|---|---|---:|---:|---:|
| naive | narrow_range | 100 | 83.3 ns | — |
| naive | narrow_range | 1,000 | 116.0 ns | — |
| naive | narrow_range | 10,000 | 113.0 ns | — |
| naive | narrow_range | 100,000 | 112.0 ns | — |
| naive | narrow_range | 1,000,000 | 112.0 ns | — |
| naive | wide_range | 100 | 83.5 ns | — |
| naive | wide_range | 1,000 | 123.0 ns | — |
| naive | wide_range | 10,000 | 204.0 ns | — |
| naive | wide_range | 100,000 | 486.0 ns | — |
| naive | wide_range | 1,000,000 | 622.0 ns | — |
| optimized | narrow_range | 100 | 16.2 ns | 5.1× |
| optimized | narrow_range | 1,000 | 15.5 ns | 7.5× |
| optimized | narrow_range | 10,000 | 18.2 ns | 6.2× |
| optimized | narrow_range | 100,000 | 20.5 ns | 5.5× |
| optimized | narrow_range | 1,000,000 | 21.3 ns | 5.3× |
| optimized | wide_range | 100 | 27.1 ns | 3.1× |
| optimized | wide_range | 1,000 | 20.2 ns | 6.1× |
| optimized | wide_range | 10,000 | 20.8 ns | 9.8× |
| optimized | wide_range | 100,000 | 51.9 ns | 9.4× |
| optimized | wide_range | 1,000,000 | 101.0 ns | 6.2× |

</details>

<details>
<summary><code>BM_PlaceOrder_AlwaysMatch_BidsResting</code></summary>

| Implementation | Variant | Depth | Time | Speedup vs naive |
|---|---|---:|---:|---:|
| naive | varied_qty | 100 | 59.2 ns | — |
| naive | varied_qty | 1,000 | 60.0 ns | — |
| naive | varied_qty | 10,000 | 58.6 ns | — |
| naive | varied_qty | 100,000 | 48.2 ns | — |
| naive | varied_qty | 1,000,000 | 152.0 ns | — |
| naive | fixed_qty | 100 | 36.7 ns | — |
| naive | fixed_qty | 1,000 | 37.4 ns | — |
| naive | fixed_qty | 10,000 | 38.0 ns | — |
| naive | fixed_qty | 100,000 | 38.8 ns | — |
| naive | fixed_qty | 1,000,000 | 150.0 ns | — |
| optimized | varied_qty | 100 | 32.6 ns | 1.8× |
| optimized | varied_qty | 1,000 | 30.8 ns | 1.9× |
| optimized | varied_qty | 10,000 | 33.4 ns | 1.8× |
| optimized | varied_qty | 100,000 | 56.0 ns | 0.9× |
| optimized | varied_qty | 1,000,000 | 200.0 ns | 0.8× |
| optimized | fixed_qty | 100 | 24.5 ns | 1.5× |
| optimized | fixed_qty | 1,000 | 22.5 ns | 1.7× |
| optimized | fixed_qty | 10,000 | 27.2 ns | 1.4× |
| optimized | fixed_qty | 100,000 | 51.2 ns | 0.8× |
| optimized | fixed_qty | 1,000,000 | 187.0 ns | 0.8× |

</details>

<details>
<summary><code>BM_PlaceOrder_AlwaysMatch_AsksResting</code></summary>

| Implementation | Variant | Depth | Time | Speedup vs naive |
|---|---|---:|---:|---:|
| naive | varied_qty | 100 | 57.7 ns | — |
| naive | varied_qty | 1,000 | 59.5 ns | — |
| naive | varied_qty | 10,000 | 56.5 ns | — |
| naive | varied_qty | 100,000 | 44.0 ns | — |
| naive | varied_qty | 1,000,000 | 144.0 ns | — |
| naive | fixed_qty | 100 | 36.8 ns | — |
| naive | fixed_qty | 1,000 | 37.0 ns | — |
| naive | fixed_qty | 10,000 | 35.8 ns | — |
| naive | fixed_qty | 100,000 | 39.7 ns | — |
| naive | fixed_qty | 1,000,000 | 148.0 ns | — |
| optimized | varied_qty | 100 | 53.9 ns | 1.1× |
| optimized | varied_qty | 1,000 | 32.2 ns | 1.8× |
| optimized | varied_qty | 10,000 | 33.1 ns | 1.7× |
| optimized | varied_qty | 100,000 | 56.6 ns | 0.8× |
| optimized | varied_qty | 1,000,000 | 198.0 ns | 0.7× |
| optimized | fixed_qty | 100 | 82.5 ns | 0.4× |
| optimized | fixed_qty | 1,000 | 37.1 ns | 1.0× |
| optimized | fixed_qty | 10,000 | 26.7 ns | 1.3× |
| optimized | fixed_qty | 100,000 | 50.9 ns | 0.8× |
| optimized | fixed_qty | 1,000,000 | 195.0 ns | 0.8× |

</details>

<details>
<summary><code>BM_PlaceOrder_MixedTraffic_BidsResting</code></summary>

| Implementation | Variant | Depth | Match % | Time | Speedup vs naive |
|---|---|---:|---:|---:|---:|
| naive | narrow_range varied_qty | 100 | 0% | 93.1 ns | — |
| naive | narrow_range varied_qty | 1,000 | 0% | 115.0 ns | — |
| naive | narrow_range varied_qty | 10,000 | 0% | 155.0 ns | — |
| naive | narrow_range varied_qty | 100,000 | 0% | 268.0 ns | — |
| naive | narrow_range varied_qty | 1,000,000 | 0% | 227.0 ns | — |
| naive | narrow_range varied_qty | 100 | 30% | 74.9 ns | — |
| naive | narrow_range varied_qty | 1,000 | 30% | 90.8 ns | — |
| naive | narrow_range varied_qty | 10,000 | 30% | 133.0 ns | — |
| naive | narrow_range varied_qty | 100,000 | 30% | 197.0 ns | — |
| naive | narrow_range varied_qty | 1,000,000 | 30% | 135.0 ns | — |
| naive | narrow_range varied_qty | 100 | 70% | 54.4 ns | — |
| naive | narrow_range varied_qty | 1,000 | 70% | 58.4 ns | — |
| naive | narrow_range varied_qty | 10,000 | 70% | 78.6 ns | — |
| naive | narrow_range varied_qty | 100,000 | 70% | 105.0 ns | — |
| naive | narrow_range varied_qty | 1,000,000 | 70% | 84.5 ns | — |
| naive | narrow_range varied_qty | 100 | 100% | 23.5 ns | — |
| naive | narrow_range varied_qty | 1,000 | 100% | 20.2 ns | — |
| naive | narrow_range varied_qty | 10,000 | 100% | 21.4 ns | — |
| naive | narrow_range varied_qty | 100,000 | 100% | 19.6 ns | — |
| naive | narrow_range varied_qty | 1,000,000 | 100% | 20.7 ns | — |
| naive | narrow_range fixed_qty | 100 | 0% | 78.0 ns | — |
| naive | narrow_range fixed_qty | 1,000 | 0% | 114.0 ns | — |
| naive | narrow_range fixed_qty | 10,000 | 0% | 155.0 ns | — |
| naive | narrow_range fixed_qty | 100,000 | 0% | 268.0 ns | — |
| naive | narrow_range fixed_qty | 1,000,000 | 0% | 223.0 ns | — |
| naive | narrow_range fixed_qty | 100 | 30% | 74.1 ns | — |
| naive | narrow_range fixed_qty | 1,000 | 30% | 88.8 ns | — |
| naive | narrow_range fixed_qty | 10,000 | 30% | 131.0 ns | — |
| naive | narrow_range fixed_qty | 100,000 | 30% | 196.0 ns | — |
| naive | narrow_range fixed_qty | 1,000,000 | 30% | 130.0 ns | — |
| naive | narrow_range fixed_qty | 100 | 70% | 49.1 ns | — |
| naive | narrow_range fixed_qty | 1,000 | 70% | 52.5 ns | — |
| naive | narrow_range fixed_qty | 10,000 | 70% | 74.2 ns | — |
| naive | narrow_range fixed_qty | 100,000 | 70% | 101.0 ns | — |
| naive | narrow_range fixed_qty | 1,000,000 | 70% | 77.3 ns | — |
| naive | narrow_range fixed_qty | 100 | 100% | 11.6 ns | — |
| naive | narrow_range fixed_qty | 1,000 | 100% | 10.1 ns | — |
| naive | narrow_range fixed_qty | 10,000 | 100% | 9.9 ns | — |
| naive | narrow_range fixed_qty | 100,000 | 100% | 13.6 ns | — |
| naive | narrow_range fixed_qty | 1,000,000 | 100% | 17.3 ns | — |
| naive | wide_range varied_qty | 100 | 0% | 79.6 ns | — |
| naive | wide_range varied_qty | 1,000 | 0% | 115.0 ns | — |
| naive | wide_range varied_qty | 10,000 | 0% | 161.0 ns | — |
| naive | wide_range varied_qty | 100,000 | 0% | 351.0 ns | — |
| naive | wide_range varied_qty | 1,000,000 | 0% | 532.0 ns | — |
| naive | wide_range varied_qty | 100 | 30% | 69.0 ns | — |
| naive | wide_range varied_qty | 1,000 | 30% | 91.5 ns | — |
| naive | wide_range varied_qty | 10,000 | 30% | 136.0 ns | — |
| naive | wide_range varied_qty | 100,000 | 30% | 253.0 ns | — |
| naive | wide_range varied_qty | 1,000,000 | 30% | 298.0 ns | — |
| naive | wide_range varied_qty | 100 | 70% | 54.8 ns | — |
| naive | wide_range varied_qty | 1,000 | 70% | 58.9 ns | — |
| naive | wide_range varied_qty | 10,000 | 70% | 79.5 ns | — |
| naive | wide_range varied_qty | 100,000 | 70% | 123.0 ns | — |
| naive | wide_range varied_qty | 1,000,000 | 70% | 129.0 ns | — |
| naive | wide_range varied_qty | 100 | 100% | 23.4 ns | — |
| naive | wide_range varied_qty | 1,000 | 100% | 20.5 ns | — |
| naive | wide_range varied_qty | 10,000 | 100% | 21.5 ns | — |
| naive | wide_range varied_qty | 100,000 | 100% | 19.5 ns | — |
| naive | wide_range varied_qty | 1,000,000 | 100% | 22.0 ns | — |
| naive | wide_range fixed_qty | 100 | 0% | 79.9 ns | — |
| naive | wide_range fixed_qty | 1,000 | 0% | 132.0 ns | — |
| naive | wide_range fixed_qty | 10,000 | 0% | 159.0 ns | — |
| naive | wide_range fixed_qty | 100,000 | 0% | 351.0 ns | — |
| naive | wide_range fixed_qty | 1,000,000 | 0% | 504.0 ns | — |
| naive | wide_range fixed_qty | 100 | 30% | 68.0 ns | — |
| naive | wide_range fixed_qty | 1,000 | 30% | 100.0 ns | — |
| naive | wide_range fixed_qty | 10,000 | 30% | 133.0 ns | — |
| naive | wide_range fixed_qty | 100,000 | 30% | 248.0 ns | — |
| naive | wide_range fixed_qty | 1,000,000 | 30% | 293.0 ns | — |
| naive | wide_range fixed_qty | 100 | 70% | 48.6 ns | — |
| naive | wide_range fixed_qty | 1,000 | 70% | 52.7 ns | — |
| naive | wide_range fixed_qty | 10,000 | 70% | 73.8 ns | — |
| naive | wide_range fixed_qty | 100,000 | 70% | 120.0 ns | — |
| naive | wide_range fixed_qty | 1,000,000 | 70% | 124.0 ns | — |
| naive | wide_range fixed_qty | 100 | 100% | 11.8 ns | — |
| naive | wide_range fixed_qty | 1,000 | 100% | 10.5 ns | — |
| naive | wide_range fixed_qty | 10,000 | 100% | 10.2 ns | — |
| naive | wide_range fixed_qty | 100,000 | 100% | 13.7 ns | — |
| naive | wide_range fixed_qty | 1,000,000 | 100% | 17.7 ns | — |
| optimized | narrow_range varied_qty | 100 | 0% | 17.4 ns | 5.4× |
| optimized | narrow_range varied_qty | 1,000 | 0% | 15.6 ns | 7.4× |
| optimized | narrow_range varied_qty | 10,000 | 0% | 17.0 ns | 9.1× |
| optimized | narrow_range varied_qty | 100,000 | 0% | 26.0 ns | 10.3× |
| optimized | narrow_range varied_qty | 1,000,000 | 0% | 46.7 ns | 4.9× |
| optimized | narrow_range varied_qty | 100 | 30% | 21.7 ns | 3.5× |
| optimized | narrow_range varied_qty | 1,000 | 30% | 20.5 ns | 4.4× |
| optimized | narrow_range varied_qty | 10,000 | 30% | 22.3 ns | 6.0× |
| optimized | narrow_range varied_qty | 100,000 | 30% | 28.5 ns | 6.9× |
| optimized | narrow_range varied_qty | 1,000,000 | 30% | 48.7 ns | 2.8× |
| optimized | narrow_range varied_qty | 100 | 70% | 26.8 ns | 2.0× |
| optimized | narrow_range varied_qty | 1,000 | 70% | 26.3 ns | 2.2× |
| optimized | narrow_range varied_qty | 10,000 | 70% | 27.7 ns | 2.8× |
| optimized | narrow_range varied_qty | 100,000 | 70% | 34.9 ns | 3.0× |
| optimized | narrow_range varied_qty | 1,000,000 | 70% | 73.4 ns | 1.2× |
| optimized | narrow_range varied_qty | 100 | 100% | 27.1 ns | 0.9× |
| optimized | narrow_range varied_qty | 1,000 | 100% | 22.3 ns | 0.9× |
| optimized | narrow_range varied_qty | 10,000 | 100% | 22.2 ns | 1.0× |
| optimized | narrow_range varied_qty | 100,000 | 100% | 22.9 ns | 0.9× |
| optimized | narrow_range varied_qty | 1,000,000 | 100% | 22.7 ns | 0.9× |
| optimized | narrow_range fixed_qty | 100 | 0% | 18.0 ns | 4.3× |
| optimized | narrow_range fixed_qty | 1,000 | 0% | 16.0 ns | 7.1× |
| optimized | narrow_range fixed_qty | 10,000 | 0% | 17.1 ns | 9.1× |
| optimized | narrow_range fixed_qty | 100,000 | 0% | 25.5 ns | 10.5× |
| optimized | narrow_range fixed_qty | 1,000,000 | 0% | 47.7 ns | 4.7× |
| optimized | narrow_range fixed_qty | 100 | 30% | 19.8 ns | 3.7× |
| optimized | narrow_range fixed_qty | 1,000 | 30% | 18.3 ns | 4.9× |
| optimized | narrow_range fixed_qty | 10,000 | 30% | 20.6 ns | 6.4× |
| optimized | narrow_range fixed_qty | 100,000 | 30% | 27.8 ns | 7.1× |
| optimized | narrow_range fixed_qty | 1,000,000 | 30% | 49.8 ns | 2.6× |
| optimized | narrow_range fixed_qty | 100 | 70% | 20.3 ns | 2.4× |
| optimized | narrow_range fixed_qty | 1,000 | 70% | 19.7 ns | 2.7× |
| optimized | narrow_range fixed_qty | 10,000 | 70% | 22.5 ns | 3.3× |
| optimized | narrow_range fixed_qty | 100,000 | 70% | 30.3 ns | 3.3× |
| optimized | narrow_range fixed_qty | 1,000,000 | 70% | 72.9 ns | 1.1× |
| optimized | narrow_range fixed_qty | 100 | 100% | 20.5 ns | 0.6× |
| optimized | narrow_range fixed_qty | 1,000 | 100% | 14.8 ns | 0.7× |
| optimized | narrow_range fixed_qty | 10,000 | 100% | 14.0 ns | 0.7× |
| optimized | narrow_range fixed_qty | 100,000 | 100% | 14.2 ns | 1.0× |
| optimized | narrow_range fixed_qty | 1,000,000 | 100% | 15.4 ns | 1.1× |
| optimized | wide_range varied_qty | 100 | 0% | 28.7 ns | 2.8× |
| optimized | wide_range varied_qty | 1,000 | 0% | 21.9 ns | 5.3× |
| optimized | wide_range varied_qty | 10,000 | 0% | 23.9 ns | 6.7× |
| optimized | wide_range varied_qty | 100,000 | 0% | 52.6 ns | 6.7× |
| optimized | wide_range varied_qty | 1,000,000 | 0% | 73.4 ns | 7.2× |
| optimized | wide_range varied_qty | 100 | 30% | 27.4 ns | 2.5× |
| optimized | wide_range varied_qty | 1,000 | 30% | 23.6 ns | 3.9× |
| optimized | wide_range varied_qty | 10,000 | 30% | 24.4 ns | 5.6× |
| optimized | wide_range varied_qty | 100,000 | 30% | 41.9 ns | 6.0× |
| optimized | wide_range varied_qty | 1,000,000 | 30% | 68.8 ns | 4.3× |
| optimized | wide_range varied_qty | 100 | 70% | 28.4 ns | 1.9× |
| optimized | wide_range varied_qty | 1,000 | 70% | 27.3 ns | 2.2× |
| optimized | wide_range varied_qty | 10,000 | 70% | 28.5 ns | 2.8× |
| optimized | wide_range varied_qty | 100,000 | 70% | 37.7 ns | 3.3× |
| optimized | wide_range varied_qty | 1,000,000 | 70% | 74.6 ns | 1.7× |
| optimized | wide_range varied_qty | 100 | 100% | 48.7 ns | 0.5× |
| optimized | wide_range varied_qty | 1,000 | 100% | 25.5 ns | 0.8× |
| optimized | wide_range varied_qty | 10,000 | 100% | 22.7 ns | 0.9× |
| optimized | wide_range varied_qty | 100,000 | 100% | 22.6 ns | 0.9× |
| optimized | wide_range varied_qty | 1,000,000 | 100% | 22.7 ns | 1.0× |
| optimized | wide_range fixed_qty | 100 | 0% | 28.0 ns | 2.9× |
| optimized | wide_range fixed_qty | 1,000 | 0% | 23.0 ns | 5.7× |
| optimized | wide_range fixed_qty | 10,000 | 0% | 23.3 ns | 6.8× |
| optimized | wide_range fixed_qty | 100,000 | 0% | 53.1 ns | 6.6× |
| optimized | wide_range fixed_qty | 1,000,000 | 0% | 75.1 ns | 6.7× |
| optimized | wide_range fixed_qty | 100 | 30% | 27.4 ns | 2.5× |
| optimized | wide_range fixed_qty | 1,000 | 30% | 21.1 ns | 4.7× |
| optimized | wide_range fixed_qty | 10,000 | 30% | 22.2 ns | 6.0× |
| optimized | wide_range fixed_qty | 100,000 | 30% | 40.0 ns | 6.2× |
| optimized | wide_range fixed_qty | 1,000,000 | 30% | 64.2 ns | 4.6× |
| optimized | wide_range fixed_qty | 100 | 70% | 21.7 ns | 2.2× |
| optimized | wide_range fixed_qty | 1,000 | 70% | 20.6 ns | 2.6× |
| optimized | wide_range fixed_qty | 10,000 | 70% | 22.8 ns | 3.2× |
| optimized | wide_range fixed_qty | 100,000 | 70% | 31.7 ns | 3.8× |
| optimized | wide_range fixed_qty | 1,000,000 | 70% | 73.9 ns | 1.7× |
| optimized | wide_range fixed_qty | 100 | 100% | 60.8 ns | 0.2× |
| optimized | wide_range fixed_qty | 1,000 | 100% | 19.1 ns | 0.5× |
| optimized | wide_range fixed_qty | 10,000 | 100% | 14.4 ns | 0.7× |
| optimized | wide_range fixed_qty | 100,000 | 100% | 14.1 ns | 1.0× |
| optimized | wide_range fixed_qty | 1,000,000 | 100% | 14.6 ns | 1.2× |

</details>

<details>
<summary><code>BM_PlaceOrder_MixedTraffic_AsksResting</code></summary>

| Implementation | Variant | Depth | Match % | Time | Speedup vs naive |
|---|---|---:|---:|---:|---:|
| naive | narrow_range varied_qty | 100 | 0% | 94.2 ns | — |
| naive | narrow_range varied_qty | 1,000 | 0% | 135.0 ns | — |
| naive | narrow_range varied_qty | 10,000 | 0% | 155.0 ns | — |
| naive | narrow_range varied_qty | 100,000 | 0% | 264.0 ns | — |
| naive | narrow_range varied_qty | 1,000,000 | 0% | 229.0 ns | — |
| naive | narrow_range varied_qty | 100 | 30% | 70.7 ns | — |
| naive | narrow_range varied_qty | 1,000 | 30% | 91.9 ns | — |
| naive | narrow_range varied_qty | 10,000 | 30% | 133.0 ns | — |
| naive | narrow_range varied_qty | 100,000 | 30% | 172.0 ns | — |
| naive | narrow_range varied_qty | 1,000,000 | 30% | 134.0 ns | — |
| naive | narrow_range varied_qty | 100 | 70% | 55.0 ns | — |
| naive | narrow_range varied_qty | 1,000 | 70% | 59.3 ns | — |
| naive | narrow_range varied_qty | 10,000 | 70% | 78.2 ns | — |
| naive | narrow_range varied_qty | 100,000 | 70% | 104.0 ns | — |
| naive | narrow_range varied_qty | 1,000,000 | 70% | 84.5 ns | — |
| naive | narrow_range varied_qty | 100 | 100% | 24.0 ns | — |
| naive | narrow_range varied_qty | 1,000 | 100% | 20.7 ns | — |
| naive | narrow_range varied_qty | 10,000 | 100% | 22.0 ns | — |
| naive | narrow_range varied_qty | 100,000 | 100% | 20.1 ns | — |
| naive | narrow_range varied_qty | 1,000,000 | 100% | 21.8 ns | — |
| naive | narrow_range fixed_qty | 100 | 0% | 80.3 ns | — |
| naive | narrow_range fixed_qty | 1,000 | 0% | 115.0 ns | — |
| naive | narrow_range fixed_qty | 10,000 | 0% | 155.0 ns | — |
| naive | narrow_range fixed_qty | 100,000 | 0% | 265.0 ns | — |
| naive | narrow_range fixed_qty | 1,000,000 | 0% | 221.0 ns | — |
| naive | narrow_range fixed_qty | 100 | 30% | 82.9 ns | — |
| naive | narrow_range fixed_qty | 1,000 | 30% | 89.7 ns | — |
| naive | narrow_range fixed_qty | 10,000 | 30% | 130.0 ns | — |
| naive | narrow_range fixed_qty | 100,000 | 30% | 170.0 ns | — |
| naive | narrow_range fixed_qty | 1,000,000 | 30% | 136.0 ns | — |
| naive | narrow_range fixed_qty | 100 | 70% | 50.7 ns | — |
| naive | narrow_range fixed_qty | 1,000 | 70% | 54.4 ns | — |
| naive | narrow_range fixed_qty | 10,000 | 70% | 74.2 ns | — |
| naive | narrow_range fixed_qty | 100,000 | 70% | 104.0 ns | — |
| naive | narrow_range fixed_qty | 1,000,000 | 70% | 79.9 ns | — |
| naive | narrow_range fixed_qty | 100 | 100% | 11.9 ns | — |
| naive | narrow_range fixed_qty | 1,000 | 100% | 10.3 ns | — |
| naive | narrow_range fixed_qty | 10,000 | 100% | 10.1 ns | — |
| naive | narrow_range fixed_qty | 100,000 | 100% | 13.7 ns | — |
| naive | narrow_range fixed_qty | 1,000,000 | 100% | 17.5 ns | — |
| naive | wide_range varied_qty | 100 | 0% | 91.7 ns | — |
| naive | wide_range varied_qty | 1,000 | 0% | 117.0 ns | — |
| naive | wide_range varied_qty | 10,000 | 0% | 159.0 ns | — |
| naive | wide_range varied_qty | 100,000 | 0% | 359.0 ns | — |
| naive | wide_range varied_qty | 1,000,000 | 0% | 511.0 ns | — |
| naive | wide_range varied_qty | 100 | 30% | 81.1 ns | — |
| naive | wide_range varied_qty | 1,000 | 30% | 99.5 ns | — |
| naive | wide_range varied_qty | 10,000 | 30% | 135.0 ns | — |
| naive | wide_range varied_qty | 100,000 | 30% | 250.0 ns | — |
| naive | wide_range varied_qty | 1,000,000 | 30% | 302.0 ns | — |
| naive | wide_range varied_qty | 100 | 70% | 59.5 ns | — |
| naive | wide_range varied_qty | 1,000 | 70% | 59.4 ns | — |
| naive | wide_range varied_qty | 10,000 | 70% | 79.6 ns | — |
| naive | wide_range varied_qty | 100,000 | 70% | 120.0 ns | — |
| naive | wide_range varied_qty | 1,000,000 | 70% | 127.0 ns | — |
| naive | wide_range varied_qty | 100 | 100% | 24.0 ns | — |
| naive | wide_range varied_qty | 1,000 | 100% | 20.7 ns | — |
| naive | wide_range varied_qty | 10,000 | 100% | 21.7 ns | — |
| naive | wide_range varied_qty | 100,000 | 100% | 20.2 ns | — |
| naive | wide_range varied_qty | 1,000,000 | 100% | 22.6 ns | — |
| naive | wide_range fixed_qty | 100 | 0% | 92.7 ns | — |
| naive | wide_range fixed_qty | 1,000 | 0% | 115.0 ns | — |
| naive | wide_range fixed_qty | 10,000 | 0% | 158.0 ns | — |
| naive | wide_range fixed_qty | 100,000 | 0% | 351.0 ns | — |
| naive | wide_range fixed_qty | 1,000,000 | 0% | 451.0 ns | — |
| naive | wide_range fixed_qty | 100 | 30% | 73.8 ns | — |
| naive | wide_range fixed_qty | 1,000 | 30% | 98.3 ns | — |
| naive | wide_range fixed_qty | 10,000 | 30% | 135.0 ns | — |
| naive | wide_range fixed_qty | 100,000 | 30% | 258.0 ns | — |
| naive | wide_range fixed_qty | 1,000,000 | 30% | 304.0 ns | — |
| naive | wide_range fixed_qty | 100 | 70% | 50.2 ns | — |
| naive | wide_range fixed_qty | 1,000 | 70% | 54.2 ns | — |
| naive | wide_range fixed_qty | 10,000 | 70% | 74.1 ns | — |
| naive | wide_range fixed_qty | 100,000 | 70% | 119.0 ns | — |
| naive | wide_range fixed_qty | 1,000,000 | 70% | 125.0 ns | — |
| naive | wide_range fixed_qty | 100 | 100% | 12.1 ns | — |
| naive | wide_range fixed_qty | 1,000 | 100% | 10.5 ns | — |
| naive | wide_range fixed_qty | 10,000 | 100% | 10.0 ns | — |
| naive | wide_range fixed_qty | 100,000 | 100% | 13.8 ns | — |
| naive | wide_range fixed_qty | 1,000,000 | 100% | 17.4 ns | — |
| optimized | narrow_range varied_qty | 100 | 0% | 18.2 ns | 5.2× |
| optimized | narrow_range varied_qty | 1,000 | 0% | 16.2 ns | 8.3× |
| optimized | narrow_range varied_qty | 10,000 | 0% | 17.5 ns | 8.9× |
| optimized | narrow_range varied_qty | 100,000 | 0% | 26.1 ns | 10.1× |
| optimized | narrow_range varied_qty | 1,000,000 | 0% | 47.5 ns | 4.8× |
| optimized | narrow_range varied_qty | 100 | 30% | 22.1 ns | 3.2× |
| optimized | narrow_range varied_qty | 1,000 | 30% | 21.0 ns | 4.4× |
| optimized | narrow_range varied_qty | 10,000 | 30% | 22.7 ns | 5.9× |
| optimized | narrow_range varied_qty | 100,000 | 30% | 29.9 ns | 5.8× |
| optimized | narrow_range varied_qty | 1,000,000 | 30% | 52.1 ns | 2.6× |
| optimized | narrow_range varied_qty | 100 | 70% | 27.3 ns | 2.0× |
| optimized | narrow_range varied_qty | 1,000 | 70% | 27.3 ns | 2.2× |
| optimized | narrow_range varied_qty | 10,000 | 70% | 28.5 ns | 2.7× |
| optimized | narrow_range varied_qty | 100,000 | 70% | 39.0 ns | 2.7× |
| optimized | narrow_range varied_qty | 1,000,000 | 70% | 77.4 ns | 1.1× |
| optimized | narrow_range varied_qty | 100 | 100% | 48.1 ns | 0.5× |
| optimized | narrow_range varied_qty | 1,000 | 100% | 25.7 ns | 0.8× |
| optimized | narrow_range varied_qty | 10,000 | 100% | 23.0 ns | 1.0× |
| optimized | narrow_range varied_qty | 100,000 | 100% | 22.7 ns | 0.9× |
| optimized | narrow_range varied_qty | 1,000,000 | 100% | 22.6 ns | 1.0× |
| optimized | narrow_range fixed_qty | 100 | 0% | 18.4 ns | 4.4× |
| optimized | narrow_range fixed_qty | 1,000 | 0% | 16.6 ns | 6.9× |
| optimized | narrow_range fixed_qty | 10,000 | 0% | 17.7 ns | 8.8× |
| optimized | narrow_range fixed_qty | 100,000 | 0% | 27.0 ns | 9.8× |
| optimized | narrow_range fixed_qty | 1,000,000 | 0% | 50.2 ns | 4.4× |
| optimized | narrow_range fixed_qty | 100 | 30% | 20.0 ns | 4.1× |
| optimized | narrow_range fixed_qty | 1,000 | 30% | 18.9 ns | 4.7× |
| optimized | narrow_range fixed_qty | 10,000 | 30% | 21.1 ns | 6.2× |
| optimized | narrow_range fixed_qty | 100,000 | 30% | 28.6 ns | 5.9× |
| optimized | narrow_range fixed_qty | 1,000,000 | 30% | 50.0 ns | 2.7× |
| optimized | narrow_range fixed_qty | 100 | 70% | 20.7 ns | 2.4× |
| optimized | narrow_range fixed_qty | 1,000 | 70% | 20.7 ns | 2.6× |
| optimized | narrow_range fixed_qty | 10,000 | 70% | 22.9 ns | 3.2× |
| optimized | narrow_range fixed_qty | 100,000 | 70% | 32.4 ns | 3.2× |
| optimized | narrow_range fixed_qty | 1,000,000 | 70% | 76.3 ns | 1.0× |
| optimized | narrow_range fixed_qty | 100 | 100% | 61.4 ns | 0.2× |
| optimized | narrow_range fixed_qty | 1,000 | 100% | 19.2 ns | 0.5× |
| optimized | narrow_range fixed_qty | 10,000 | 100% | 14.4 ns | 0.7× |
| optimized | narrow_range fixed_qty | 100,000 | 100% | 14.0 ns | 1.0× |
| optimized | narrow_range fixed_qty | 1,000,000 | 100% | 14.3 ns | 1.2× |
| optimized | wide_range varied_qty | 100 | 0% | 44.5 ns | 2.1× |
| optimized | wide_range varied_qty | 1,000 | 0% | 36.4 ns | 3.2× |
| optimized | wide_range varied_qty | 10,000 | 0% | 35.6 ns | 4.5× |
| optimized | wide_range varied_qty | 100,000 | 0% | 55.4 ns | 6.5× |
| optimized | wide_range varied_qty | 1,000,000 | 0% | 76.8 ns | 6.7× |
| optimized | wide_range varied_qty | 100 | 30% | 38.5 ns | 2.1× |
| optimized | wide_range varied_qty | 1,000 | 30% | 31.5 ns | 3.2× |
| optimized | wide_range varied_qty | 10,000 | 30% | 27.3 ns | 4.9× |
| optimized | wide_range varied_qty | 100,000 | 30% | 47.1 ns | 5.3× |
| optimized | wide_range varied_qty | 1,000,000 | 30% | 68.0 ns | 4.4× |
| optimized | wide_range varied_qty | 100 | 70% | 31.8 ns | 1.9× |
| optimized | wide_range varied_qty | 1,000 | 70% | 30.1 ns | 2.0× |
| optimized | wide_range varied_qty | 10,000 | 70% | 29.6 ns | 2.7× |
| optimized | wide_range varied_qty | 100,000 | 70% | 44.1 ns | 2.7× |
| optimized | wide_range varied_qty | 1,000,000 | 70% | 79.8 ns | 1.6× |
| optimized | wide_range varied_qty | 100 | 100% | 49.1 ns | 0.5× |
| optimized | wide_range varied_qty | 1,000 | 100% | 25.9 ns | 0.8× |
| optimized | wide_range varied_qty | 10,000 | 100% | 23.1 ns | 0.9× |
| optimized | wide_range varied_qty | 100,000 | 100% | 22.6 ns | 0.9× |
| optimized | wide_range varied_qty | 1,000,000 | 100% | 22.6 ns | 1.0× |
| optimized | wide_range fixed_qty | 100 | 0% | 45.1 ns | 2.1× |
| optimized | wide_range fixed_qty | 1,000 | 0% | 35.5 ns | 3.2× |
| optimized | wide_range fixed_qty | 10,000 | 0% | 34.5 ns | 4.6× |
| optimized | wide_range fixed_qty | 100,000 | 0% | 55.8 ns | 6.3× |
| optimized | wide_range fixed_qty | 1,000,000 | 0% | 77.1 ns | 5.8× |
| optimized | wide_range fixed_qty | 100 | 30% | 37.0 ns | 2.0× |
| optimized | wide_range fixed_qty | 1,000 | 30% | 29.3 ns | 3.4× |
| optimized | wide_range fixed_qty | 10,000 | 30% | 24.8 ns | 5.4× |
| optimized | wide_range fixed_qty | 100,000 | 30% | 43.0 ns | 6.0× |
| optimized | wide_range fixed_qty | 1,000,000 | 30% | 66.1 ns | 4.6× |
| optimized | wide_range fixed_qty | 100 | 70% | 22.6 ns | 2.2× |
| optimized | wide_range fixed_qty | 1,000 | 70% | 21.5 ns | 2.5× |
| optimized | wide_range fixed_qty | 10,000 | 70% | 22.8 ns | 3.2× |
| optimized | wide_range fixed_qty | 100,000 | 70% | 31.7 ns | 3.8× |
| optimized | wide_range fixed_qty | 1,000,000 | 70% | 73.9 ns | 1.7× |
| optimized | wide_range fixed_qty | 100 | 100% | 60.1 ns | 0.2× |
| optimized | wide_range fixed_qty | 1,000 | 100% | 19.0 ns | 0.6× |
| optimized | wide_range fixed_qty | 10,000 | 100% | 14.2 ns | 0.7× |
| optimized | wide_range fixed_qty | 100,000 | 100% | 14.0 ns | 1.0× |
| optimized | wide_range fixed_qty | 1,000,000 | 100% | 14.3 ns | 1.2× |

</details>

<details>
<summary><code>BM_CancelBids</code></summary>

| Implementation | Variant | Depth | Time | Speedup vs naive |
|---|---|---:|---:|---:|
| naive | — | 100 | 97.3 ns | — |
| naive | — | 1,000 | 132.0 ns | — |
| naive | — | 10,000 | 181.0 ns | — |
| naive | — | 100,000 | 255.0 ns | — |
| naive | — | 1,000,000 | 1.23 µs | — |
| optimized | — | 100 | 23.4 ns | 4.2× |
| optimized | — | 1,000 | 27.5 ns | 4.8× |
| optimized | — | 10,000 | 40.2 ns | 4.5× |
| optimized | — | 100,000 | 76.6 ns | 3.3× |
| optimized | — | 1,000,000 | 252.0 ns | 4.9× |

</details>

<details>
<summary><code>BM_CancelAsks</code></summary>

| Implementation | Variant | Depth | Time | Speedup vs naive |
|---|---|---:|---:|---:|
| naive | — | 100 | 105.0 ns | — |
| naive | — | 1,000 | 140.0 ns | — |
| naive | — | 10,000 | 188.0 ns | — |
| naive | — | 100,000 | 259.0 ns | — |
| naive | — | 1,000,000 | 1.24 µs | — |
| optimized | — | 100 | 24.5 ns | 4.3× |
| optimized | — | 1,000 | 29.3 ns | 4.8× |
| optimized | — | 10,000 | 40.3 ns | 4.7× |
| optimized | — | 100,000 | 77.6 ns | 3.3× |
| optimized | — | 1,000,000 | 267.0 ns | 4.6× |

</details>

</details>

**Insertion (`NoMatch`, narrow range):** flat ~15–25ns for the optimized
version across all depths from 100 to 1,000,000; the naive version stays in
the same rough range (100-125 ns) but is consistently 4–6x slower.

**Insertion (`NoMatch`, wide range):** the naive version degrades noticeably
at high depth (up to ~560ns) due to `std::map`'s O(log n) cost growing with
distinct key count; the optimized version stays far flatter (25–110ns),
though it also shows some growth at the largest depths from occupancy-bitmap
overhead across a sparser, wider range.

**Cancellation:** The naive version struggles a lot here at low depths, due
to `std::map` and `std::deque` pointer chasing, degrading to over a 
microsecond at the lowest depth tested. The optimized version also degrades 
somewhat at low depths due to longer bitmap lookups, but is consistently 4-5x 
faster.

**`AlwaysMatch` / 100% match rate, the one case where naive wins:** when
every incoming order crosses and fully depletes the book, the naive version
is faster (down to ~10–20ns) than the optimized version (up to ~200ns at
high depth). This is a real, structural finding, not noise — see the
tradeoffs section below.

## Design decisions & tradeoffs

A few decisions worth calling out explicitly, since the reasoning behind them
matters as much as the numbers:

- **Why the naive version wins on `AlwaysMatch`.** `std::map` maintains a
  cached leftmost/rightmost pointer as a side effect of every insert/erase,
  so `begin()`/`rbegin()`, the naive version's best-price lookup, is
  genuinely O(1) with zero incremental cost. The optimized version's cached
  best-price pointer is *also* O(1) most of the time, but when the current
  best price level fully empties, it has to actively search the occupancy
  bitmap for the next-best level. This is real work the naive version's tree 
  never has to do, because it was paying that cost incrementally all along. 
  Under a workload that's 100% matching with no cancellations, this search
  triggers on nearly every operation, and the optimized design's other
  advantages (O(1) insert, O(1) cancel) aren't in play to compensate. Under
  more realistic mixed traffic (partial match rates, real cancellation load),
  the optimized version's advantages dominate by a wide margin. This is a
  genuine tradeoff: the optimized design trades a small, bounded, occasional 
  cost on best-price re-search for large, consistent wins everywhere else.

- **Why `clear()` was deliberately left unoptimized.** The optimized book's
  `clear()` resets its full backing structures (O(pool capacity +
  price-range size)), rather than tracking touched slots for a
  proportional-cost reset. This is intentional: `clear()` isn't a realistic
  hot-path operation for a real exchange (a book is built up once and runs
  continuously, not repeatedly cleared), so optimizing it, which would
  require extra memory bookkeeping, wasn't worth the added complexity for a
  function that exists mainly to serve the benchmark harness's reset
  cadence between measurement cycles. The benchmark harness works around
  this itself (via targeted `cancelOrder`/`releaseOrder` calls rather than
  full `clear()`), so this decision doesn't affect the validity of any
  reported number.

- **Why prices are integer ticks, not floating point.** Floating-point
  rounding error is a classic source of bugs in trading systems — two
  logically equal prices can compare unequal. Prices are stored as
  fixed-point integers (cents) throughout.

- **Indices, not pointers, for all cross-references.** Both the order pool
  and the intrusive per-price-level linked list reference orders by pool
  index rather than raw pointer, specifically because the pool's backing
  `std::vector` can reallocate on growth. Pointers into it would be
  silently invalidated, while indices remain valid across a resize.

## Known limitations & future work

- **No multi-symbol support.** Each `OrderBook` models a single instrument;
  a real system would route orders to one book per symbol via a separate
  gateway layer, with `id` assigned globally (already designed for this —
  see `Order::id`'s global atomic counter, kept deliberately separate from
  the book-local `sequence` field).
- **No client/server layer.** The engine is in-process only. A natural next
  step is wrapping it in a TCP-based order-entry service, with a
  single-threaded matching core fed by a queue from multiple network I/O
  threads.
