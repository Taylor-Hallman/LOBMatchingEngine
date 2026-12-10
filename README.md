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
- `modifyOrder(uint64_t id, int64_t newPrice, uint64_t newQty)`: modify a
  resting order by id.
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
- **Modification:** similar to cancellation; O(n) linear search/modify within
  a price level's deque.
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
- **Modification:** Also O(1), for the same reason as cancellation.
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
| naive | narrow_range | 100 | 113.0 ns | — |
| naive | narrow_range | 1,000 | 123.0 ns | — |
| naive | narrow_range | 10,000 | 129.0 ns | — |
| naive | narrow_range | 100,000 | 124.0 ns | — |
| naive | narrow_range | 1,000,000 | 110.0 ns | — |
| naive | wide_range | 100 | 103.0 ns | — |
| naive | wide_range | 1,000 | 131.0 ns | — |
| naive | wide_range | 10,000 | 209.0 ns | — |
| naive | wide_range | 100,000 | 501.0 ns | — |
| naive | wide_range | 1,000,000 | 582.0 ns | — |
| optimized | narrow_range | 100 | 16.0 ns | 7.1× |
| optimized | narrow_range | 1,000 | 15.7 ns | 7.8× |
| optimized | narrow_range | 10,000 | 18.5 ns | 7.0× |
| optimized | narrow_range | 100,000 | 18.3 ns | 6.8× |
| optimized | narrow_range | 1,000,000 | 20.7 ns | 5.3× |
| optimized | wide_range | 100 | 20.5 ns | 5.0× |
| optimized | wide_range | 1,000 | 18.4 ns | 7.1× |
| optimized | wide_range | 10,000 | 19.5 ns | 10.7× |
| optimized | wide_range | 100,000 | 46.3 ns | 10.8× |
| optimized | wide_range | 1,000,000 | 91.0 ns | 6.4× |

</details>

<details>
<summary><code>BM_PlaceOrder_NoMatch_Asks</code></summary>

| Implementation | Variant | Depth | Time | Speedup vs naive |
|---|---|---:|---:|---:|
| naive | narrow_range | 100 | 102.0 ns | — |
| naive | narrow_range | 1,000 | 119.0 ns | — |
| naive | narrow_range | 10,000 | 121.0 ns | — |
| naive | narrow_range | 100,000 | 118.0 ns | — |
| naive | narrow_range | 1,000,000 | 110.0 ns | — |
| naive | wide_range | 100 | 105.0 ns | — |
| naive | wide_range | 1,000 | 146.0 ns | — |
| naive | wide_range | 10,000 | 206.0 ns | — |
| naive | wide_range | 100,000 | 488.0 ns | — |
| naive | wide_range | 1,000,000 | 578.0 ns | — |
| optimized | narrow_range | 100 | 16.1 ns | 6.3× |
| optimized | narrow_range | 1,000 | 15.9 ns | 7.5× |
| optimized | narrow_range | 10,000 | 18.6 ns | 6.5× |
| optimized | narrow_range | 100,000 | 18.2 ns | 6.5× |
| optimized | narrow_range | 1,000,000 | 20.9 ns | 5.3× |
| optimized | wide_range | 100 | 21.2 ns | 5.0× |
| optimized | wide_range | 1,000 | 19.1 ns | 7.6× |
| optimized | wide_range | 10,000 | 19.9 ns | 10.4× |
| optimized | wide_range | 100,000 | 45.8 ns | 10.7× |
| optimized | wide_range | 1,000,000 | 91.0 ns | 6.4× |

</details>

<details>
<summary><code>BM_PlaceOrder_AlwaysMatch_BidsResting</code></summary>

| Implementation | Variant | Depth | Time | Speedup vs naive |
|---|---|---:|---:|---:|
| naive | varied_qty | 100 | 66.6 ns | — |
| naive | varied_qty | 1,000 | 65.4 ns | — |
| naive | varied_qty | 10,000 | 63.1 ns | — |
| naive | varied_qty | 100,000 | 49.4 ns | — |
| naive | varied_qty | 1,000,000 | 157.0 ns | — |
| naive | fixed_qty | 100 | 39.9 ns | — |
| naive | fixed_qty | 1,000 | 42.3 ns | — |
| naive | fixed_qty | 10,000 | 39.9 ns | — |
| naive | fixed_qty | 100,000 | 40.3 ns | — |
| naive | fixed_qty | 1,000,000 | 144.0 ns | — |
| optimized | varied_qty | 100 | 31.8 ns | 2.1× |
| optimized | varied_qty | 1,000 | 29.8 ns | 2.2× |
| optimized | varied_qty | 10,000 | 33.1 ns | 1.9× |
| optimized | varied_qty | 100,000 | 54.1 ns | 0.9× |
| optimized | varied_qty | 1,000,000 | 195.0 ns | 0.8× |
| optimized | fixed_qty | 100 | 23.9 ns | 1.7× |
| optimized | fixed_qty | 1,000 | 21.8 ns | 1.9× |
| optimized | fixed_qty | 10,000 | 26.8 ns | 1.5× |
| optimized | fixed_qty | 100,000 | 56.5 ns | 0.7× |
| optimized | fixed_qty | 1,000,000 | 211.0 ns | 0.7× |

</details>

<details>
<summary><code>BM_PlaceOrder_AlwaysMatch_AsksResting</code></summary>

| Implementation | Variant | Depth | Time | Speedup vs naive |
|---|---|---:|---:|---:|
| naive | varied_qty | 100 | 66.4 ns | — |
| naive | varied_qty | 1,000 | 65.3 ns | — |
| naive | varied_qty | 10,000 | 63.1 ns | — |
| naive | varied_qty | 100,000 | 51.0 ns | — |
| naive | varied_qty | 1,000,000 | 167.0 ns | — |
| naive | fixed_qty | 100 | 39.5 ns | — |
| naive | fixed_qty | 1,000 | 41.6 ns | — |
| naive | fixed_qty | 10,000 | 40.3 ns | — |
| naive | fixed_qty | 100,000 | 41.0 ns | — |
| naive | fixed_qty | 1,000,000 | 145.0 ns | — |
| optimized | varied_qty | 100 | 53.6 ns | 1.2× |
| optimized | varied_qty | 1,000 | 32.0 ns | 2.0× |
| optimized | varied_qty | 10,000 | 33.4 ns | 1.9× |
| optimized | varied_qty | 100,000 | 54.0 ns | 0.9× |
| optimized | varied_qty | 1,000,000 | 192.0 ns | 0.9× |
| optimized | fixed_qty | 100 | 67.3 ns | 0.6× |
| optimized | fixed_qty | 1,000 | 26.6 ns | 1.6× |
| optimized | fixed_qty | 10,000 | 27.4 ns | 1.5× |
| optimized | fixed_qty | 100,000 | 56.1 ns | 0.7× |
| optimized | fixed_qty | 1,000,000 | 210.0 ns | 0.7× |

</details>

<details>
<summary><code>BM_PlaceOrder_MixedTraffic_BidsResting</code></summary>

| Implementation | Variant | Depth | Match % | Time | Speedup vs naive |
|---|---|---:|---:|---:|---:|
| naive | narrow_range varied_qty | 100 | 25% | 84.4 ns | — |
| naive | narrow_range varied_qty | 1,000 | 25% | 104.0 ns | — |
| naive | narrow_range varied_qty | 10,000 | 25% | 160.0 ns | — |
| naive | narrow_range varied_qty | 100,000 | 25% | 244.0 ns | — |
| naive | narrow_range varied_qty | 1,000,000 | 25% | 189.0 ns | — |
| naive | narrow_range varied_qty | 100 | 50% | 71.3 ns | — |
| naive | narrow_range varied_qty | 1,000 | 50% | 82.4 ns | — |
| naive | narrow_range varied_qty | 10,000 | 50% | 104.0 ns | — |
| naive | narrow_range varied_qty | 100,000 | 50% | 143.0 ns | — |
| naive | narrow_range varied_qty | 1,000,000 | 50% | 107.0 ns | — |
| naive | narrow_range varied_qty | 100 | 75% | 52.7 ns | — |
| naive | narrow_range varied_qty | 1,000 | 75% | 55.8 ns | — |
| naive | narrow_range varied_qty | 10,000 | 75% | 73.5 ns | — |
| naive | narrow_range varied_qty | 100,000 | 75% | 96.5 ns | — |
| naive | narrow_range varied_qty | 1,000,000 | 75% | 77.6 ns | — |
| naive | narrow_range fixed_qty | 100 | 25% | 80.2 ns | — |
| naive | narrow_range fixed_qty | 1,000 | 25% | 91.0 ns | — |
| naive | narrow_range fixed_qty | 10,000 | 25% | 163.0 ns | — |
| naive | narrow_range fixed_qty | 100,000 | 25% | 239.0 ns | — |
| naive | narrow_range fixed_qty | 1,000,000 | 25% | 194.0 ns | — |
| naive | narrow_range fixed_qty | 100 | 50% | 66.7 ns | — |
| naive | narrow_range fixed_qty | 1,000 | 50% | 77.6 ns | — |
| naive | narrow_range fixed_qty | 10,000 | 50% | 96.4 ns | — |
| naive | narrow_range fixed_qty | 100,000 | 50% | 139.0 ns | — |
| naive | narrow_range fixed_qty | 1,000,000 | 50% | 101.0 ns | — |
| naive | narrow_range fixed_qty | 100 | 75% | 47.1 ns | — |
| naive | narrow_range fixed_qty | 1,000 | 75% | 49.8 ns | — |
| naive | narrow_range fixed_qty | 10,000 | 75% | 65.2 ns | — |
| naive | narrow_range fixed_qty | 100,000 | 75% | 91.0 ns | — |
| naive | narrow_range fixed_qty | 1,000,000 | 75% | 65.3 ns | — |
| naive | wide_range varied_qty | 100 | 25% | 79.6 ns | — |
| naive | wide_range varied_qty | 1,000 | 25% | 101.0 ns | — |
| naive | wide_range varied_qty | 10,000 | 25% | 163.0 ns | — |
| naive | wide_range varied_qty | 100,000 | 25% | 234.0 ns | — |
| naive | wide_range varied_qty | 1,000,000 | 25% | 368.0 ns | — |
| naive | wide_range varied_qty | 100 | 50% | 70.9 ns | — |
| naive | wide_range varied_qty | 1,000 | 50% | 81.8 ns | — |
| naive | wide_range varied_qty | 10,000 | 50% | 106.0 ns | — |
| naive | wide_range varied_qty | 100,000 | 50% | 176.0 ns | — |
| naive | wide_range varied_qty | 1,000,000 | 50% | 209.0 ns | — |
| naive | wide_range varied_qty | 100 | 75% | 52.5 ns | — |
| naive | wide_range varied_qty | 1,000 | 75% | 55.9 ns | — |
| naive | wide_range varied_qty | 10,000 | 75% | 74.9 ns | — |
| naive | wide_range varied_qty | 100,000 | 75% | 110.0 ns | — |
| naive | wide_range varied_qty | 1,000,000 | 75% | 112.0 ns | — |
| naive | wide_range fixed_qty | 100 | 25% | 79.6 ns | — |
| naive | wide_range fixed_qty | 1,000 | 25% | 89.5 ns | — |
| naive | wide_range fixed_qty | 10,000 | 25% | 161.0 ns | — |
| naive | wide_range fixed_qty | 100,000 | 25% | 235.0 ns | — |
| naive | wide_range fixed_qty | 1,000,000 | 25% | 384.0 ns | — |
| naive | wide_range fixed_qty | 100 | 50% | 66.8 ns | — |
| naive | wide_range fixed_qty | 1,000 | 50% | 75.7 ns | — |
| naive | wide_range fixed_qty | 10,000 | 50% | 102.0 ns | — |
| naive | wide_range fixed_qty | 100,000 | 50% | 167.0 ns | — |
| naive | wide_range fixed_qty | 1,000,000 | 50% | 191.0 ns | — |
| naive | wide_range fixed_qty | 100 | 75% | 48.3 ns | — |
| naive | wide_range fixed_qty | 1,000 | 75% | 51.0 ns | — |
| naive | wide_range fixed_qty | 10,000 | 75% | 69.7 ns | — |
| naive | wide_range fixed_qty | 100,000 | 75% | 106.0 ns | — |
| naive | wide_range fixed_qty | 1,000,000 | 75% | 107.0 ns | — |
| optimized | narrow_range varied_qty | 100 | 25% | 21.1 ns | 4.0× |
| optimized | narrow_range varied_qty | 1,000 | 25% | 19.6 ns | 5.3× |
| optimized | narrow_range varied_qty | 10,000 | 25% | 22.4 ns | 7.1× |
| optimized | narrow_range varied_qty | 100,000 | 25% | 31.6 ns | 7.7× |
| optimized | narrow_range varied_qty | 1,000,000 | 25% | 49.3 ns | 3.8× |
| optimized | narrow_range varied_qty | 100 | 50% | 25.1 ns | 2.8× |
| optimized | narrow_range varied_qty | 1,000 | 50% | 23.6 ns | 3.5× |
| optimized | narrow_range varied_qty | 10,000 | 50% | 25.2 ns | 4.1× |
| optimized | narrow_range varied_qty | 100,000 | 50% | 28.5 ns | 5.0× |
| optimized | narrow_range varied_qty | 1,000,000 | 50% | 46.8 ns | 2.3× |
| optimized | narrow_range varied_qty | 100 | 75% | 26.9 ns | 2.0× |
| optimized | narrow_range varied_qty | 1,000 | 75% | 26.2 ns | 2.1× |
| optimized | narrow_range varied_qty | 10,000 | 75% | 27.2 ns | 2.7× |
| optimized | narrow_range varied_qty | 100,000 | 75% | 35.1 ns | 2.7× |
| optimized | narrow_range varied_qty | 1,000,000 | 75% | 72.5 ns | 1.1× |
| optimized | narrow_range fixed_qty | 100 | 25% | 19.1 ns | 4.2× |
| optimized | narrow_range fixed_qty | 1,000 | 25% | 17.7 ns | 5.1× |
| optimized | narrow_range fixed_qty | 10,000 | 25% | 20.1 ns | 8.1× |
| optimized | narrow_range fixed_qty | 100,000 | 25% | 28.5 ns | 8.4× |
| optimized | narrow_range fixed_qty | 1,000,000 | 25% | 45.8 ns | 4.2× |
| optimized | narrow_range fixed_qty | 100 | 50% | 21.0 ns | 3.2× |
| optimized | narrow_range fixed_qty | 1,000 | 50% | 19.4 ns | 4.0× |
| optimized | narrow_range fixed_qty | 10,000 | 50% | 21.9 ns | 4.4× |
| optimized | narrow_range fixed_qty | 100,000 | 50% | 24.4 ns | 5.7× |
| optimized | narrow_range fixed_qty | 1,000,000 | 50% | 34.4 ns | 2.9× |
| optimized | narrow_range fixed_qty | 100 | 75% | 19.7 ns | 2.4× |
| optimized | narrow_range fixed_qty | 1,000 | 75% | 20.2 ns | 2.5× |
| optimized | narrow_range fixed_qty | 10,000 | 75% | 22.4 ns | 2.9× |
| optimized | narrow_range fixed_qty | 100,000 | 75% | 29.7 ns | 3.1× |
| optimized | narrow_range fixed_qty | 1,000,000 | 75% | 71.4 ns | 0.9× |
| optimized | wide_range varied_qty | 100 | 25% | 23.9 ns | 3.3× |
| optimized | wide_range varied_qty | 1,000 | 25% | 21.5 ns | 4.7× |
| optimized | wide_range varied_qty | 10,000 | 25% | 23.5 ns | 6.9× |
| optimized | wide_range varied_qty | 100,000 | 25% | 44.9 ns | 5.2× |
| optimized | wide_range varied_qty | 1,000,000 | 25% | 64.6 ns | 5.7× |
| optimized | wide_range varied_qty | 100 | 50% | 26.1 ns | 2.7× |
| optimized | wide_range varied_qty | 1,000 | 50% | 24.1 ns | 3.4× |
| optimized | wide_range varied_qty | 10,000 | 50% | 25.9 ns | 4.1× |
| optimized | wide_range varied_qty | 100,000 | 50% | 37.4 ns | 4.7× |
| optimized | wide_range varied_qty | 1,000,000 | 50% | 54.7 ns | 3.8× |
| optimized | wide_range varied_qty | 100 | 75% | 27.4 ns | 1.9× |
| optimized | wide_range varied_qty | 1,000 | 75% | 27.1 ns | 2.1× |
| optimized | wide_range varied_qty | 10,000 | 75% | 28.0 ns | 2.7× |
| optimized | wide_range varied_qty | 100,000 | 75% | 39.5 ns | 2.8× |
| optimized | wide_range varied_qty | 1,000,000 | 75% | 73.3 ns | 1.5× |
| optimized | wide_range fixed_qty | 100 | 25% | 21.7 ns | 3.7× |
| optimized | wide_range fixed_qty | 1,000 | 25% | 19.7 ns | 4.5× |
| optimized | wide_range fixed_qty | 10,000 | 25% | 21.2 ns | 7.6× |
| optimized | wide_range fixed_qty | 100,000 | 25% | 43.7 ns | 5.4× |
| optimized | wide_range fixed_qty | 1,000,000 | 25% | 65.4 ns | 5.9× |
| optimized | wide_range fixed_qty | 100 | 50% | 21.7 ns | 3.1× |
| optimized | wide_range fixed_qty | 1,000 | 50% | 20.2 ns | 3.7× |
| optimized | wide_range fixed_qty | 10,000 | 50% | 22.2 ns | 4.6× |
| optimized | wide_range fixed_qty | 100,000 | 50% | 28.1 ns | 5.9× |
| optimized | wide_range fixed_qty | 1,000,000 | 50% | 50.6 ns | 3.8× |
| optimized | wide_range fixed_qty | 100 | 75% | 19.8 ns | 2.4× |
| optimized | wide_range fixed_qty | 1,000 | 75% | 19.9 ns | 2.6× |
| optimized | wide_range fixed_qty | 10,000 | 75% | 22.8 ns | 3.1× |
| optimized | wide_range fixed_qty | 100,000 | 75% | 32.6 ns | 3.3× |
| optimized | wide_range fixed_qty | 1,000,000 | 75% | 71.8 ns | 1.5× |

</details>

<details>
<summary><code>BM_PlaceOrder_MixedTraffic_AsksResting</code></summary>

| Implementation | Variant | Depth | Match % | Time | Speedup vs naive |
|---|---|---:|---:|---:|---:|
| naive | narrow_range varied_qty | 100 | 25% | 82.3 ns | — |
| naive | narrow_range varied_qty | 1,000 | 25% | 128.0 ns | — |
| naive | narrow_range varied_qty | 10,000 | 25% | 167.0 ns | — |
| naive | narrow_range varied_qty | 100,000 | 25% | 243.0 ns | — |
| naive | narrow_range varied_qty | 1,000,000 | 25% | 183.0 ns | — |
| naive | narrow_range varied_qty | 100 | 50% | 71.5 ns | — |
| naive | narrow_range varied_qty | 1,000 | 50% | 80.2 ns | — |
| naive | narrow_range varied_qty | 10,000 | 50% | 104.0 ns | — |
| naive | narrow_range varied_qty | 100,000 | 50% | 143.0 ns | — |
| naive | narrow_range varied_qty | 1,000,000 | 50% | 108.0 ns | — |
| naive | narrow_range varied_qty | 100 | 75% | 52.7 ns | — |
| naive | narrow_range varied_qty | 1,000 | 75% | 55.6 ns | — |
| naive | narrow_range varied_qty | 10,000 | 75% | 73.8 ns | — |
| naive | narrow_range varied_qty | 100,000 | 75% | 96.7 ns | — |
| naive | narrow_range varied_qty | 1,000,000 | 75% | 78.4 ns | — |
| naive | narrow_range fixed_qty | 100 | 25% | 81.1 ns | — |
| naive | narrow_range fixed_qty | 1,000 | 25% | 97.9 ns | — |
| naive | narrow_range fixed_qty | 10,000 | 25% | 162.0 ns | — |
| naive | narrow_range fixed_qty | 100,000 | 25% | 241.0 ns | — |
| naive | narrow_range fixed_qty | 1,000,000 | 25% | 183.0 ns | — |
| naive | narrow_range fixed_qty | 100 | 50% | 67.0 ns | — |
| naive | narrow_range fixed_qty | 1,000 | 50% | 75.9 ns | — |
| naive | narrow_range fixed_qty | 10,000 | 50% | 100.0 ns | — |
| naive | narrow_range fixed_qty | 100,000 | 50% | 139.0 ns | — |
| naive | narrow_range fixed_qty | 1,000,000 | 50% | 104.0 ns | — |
| naive | narrow_range fixed_qty | 100 | 75% | 46.9 ns | — |
| naive | narrow_range fixed_qty | 1,000 | 75% | 50.3 ns | — |
| naive | narrow_range fixed_qty | 10,000 | 75% | 67.9 ns | — |
| naive | narrow_range fixed_qty | 100,000 | 75% | 91.1 ns | — |
| naive | narrow_range fixed_qty | 1,000,000 | 75% | 69.4 ns | — |
| naive | wide_range varied_qty | 100 | 25% | 104.0 ns | — |
| naive | wide_range varied_qty | 1,000 | 25% | 95.6 ns | — |
| naive | wide_range varied_qty | 10,000 | 25% | 165.0 ns | — |
| naive | wide_range varied_qty | 100,000 | 25% | 231.0 ns | — |
| naive | wide_range varied_qty | 1,000,000 | 25% | 369.0 ns | — |
| naive | wide_range varied_qty | 100 | 50% | 71.9 ns | — |
| naive | wide_range varied_qty | 1,000 | 50% | 80.4 ns | — |
| naive | wide_range varied_qty | 10,000 | 50% | 102.0 ns | — |
| naive | wide_range varied_qty | 100,000 | 50% | 169.0 ns | — |
| naive | wide_range varied_qty | 1,000,000 | 50% | 194.0 ns | — |
| naive | wide_range varied_qty | 100 | 75% | 52.4 ns | — |
| naive | wide_range varied_qty | 1,000 | 75% | 56.6 ns | — |
| naive | wide_range varied_qty | 10,000 | 75% | 72.1 ns | — |
| naive | wide_range varied_qty | 100,000 | 75% | 109.0 ns | — |
| naive | wide_range varied_qty | 1,000,000 | 75% | 111.0 ns | — |
| naive | wide_range fixed_qty | 100 | 25% | 74.9 ns | — |
| naive | wide_range fixed_qty | 1,000 | 25% | 89.1 ns | — |
| naive | wide_range fixed_qty | 10,000 | 25% | 165.0 ns | — |
| naive | wide_range fixed_qty | 100,000 | 25% | 232.0 ns | — |
| naive | wide_range fixed_qty | 1,000,000 | 25% | 375.0 ns | — |
| naive | wide_range fixed_qty | 100 | 50% | 67.2 ns | — |
| naive | wide_range fixed_qty | 1,000 | 50% | 75.8 ns | — |
| naive | wide_range fixed_qty | 10,000 | 50% | 108.0 ns | — |
| naive | wide_range fixed_qty | 100,000 | 50% | 167.0 ns | — |
| naive | wide_range fixed_qty | 1,000,000 | 50% | 191.0 ns | — |
| naive | wide_range fixed_qty | 100 | 75% | 47.2 ns | — |
| naive | wide_range fixed_qty | 1,000 | 75% | 50.3 ns | — |
| naive | wide_range fixed_qty | 10,000 | 75% | 68.8 ns | — |
| naive | wide_range fixed_qty | 100,000 | 75% | 106.0 ns | — |
| naive | wide_range fixed_qty | 1,000,000 | 75% | 108.0 ns | — |
| optimized | narrow_range varied_qty | 100 | 25% | 21.3 ns | 3.9× |
| optimized | narrow_range varied_qty | 1,000 | 25% | 19.9 ns | 6.4× |
| optimized | narrow_range varied_qty | 10,000 | 25% | 22.3 ns | 7.5× |
| optimized | narrow_range varied_qty | 100,000 | 25% | 28.8 ns | 8.4× |
| optimized | narrow_range varied_qty | 1,000,000 | 25% | 49.2 ns | 3.7× |
| optimized | narrow_range varied_qty | 100 | 50% | 25.4 ns | 2.8× |
| optimized | narrow_range varied_qty | 1,000 | 50% | 23.7 ns | 3.4× |
| optimized | narrow_range varied_qty | 10,000 | 50% | 25.7 ns | 4.0× |
| optimized | narrow_range varied_qty | 100,000 | 50% | 27.8 ns | 5.1× |
| optimized | narrow_range varied_qty | 1,000,000 | 50% | 41.6 ns | 2.6× |
| optimized | narrow_range varied_qty | 100 | 75% | 27.5 ns | 1.9× |
| optimized | narrow_range varied_qty | 1,000 | 75% | 26.4 ns | 2.1× |
| optimized | narrow_range varied_qty | 10,000 | 75% | 28.1 ns | 2.6× |
| optimized | narrow_range varied_qty | 100,000 | 75% | 34.0 ns | 2.8× |
| optimized | narrow_range varied_qty | 1,000,000 | 75% | 72.4 ns | 1.1× |
| optimized | narrow_range fixed_qty | 100 | 25% | 19.4 ns | 4.2× |
| optimized | narrow_range fixed_qty | 1,000 | 25% | 17.9 ns | 5.5× |
| optimized | narrow_range fixed_qty | 10,000 | 25% | 20.3 ns | 8.0× |
| optimized | narrow_range fixed_qty | 100,000 | 25% | 26.9 ns | 9.0× |
| optimized | narrow_range fixed_qty | 1,000,000 | 25% | 45.2 ns | 4.0× |
| optimized | narrow_range fixed_qty | 100 | 50% | 21.2 ns | 3.2× |
| optimized | narrow_range fixed_qty | 1,000 | 50% | 19.5 ns | 3.9× |
| optimized | narrow_range fixed_qty | 10,000 | 50% | 22.0 ns | 4.5× |
| optimized | narrow_range fixed_qty | 100,000 | 50% | 23.9 ns | 5.8× |
| optimized | narrow_range fixed_qty | 1,000,000 | 50% | 34.5 ns | 3.0× |
| optimized | narrow_range fixed_qty | 100 | 75% | 20.3 ns | 2.3× |
| optimized | narrow_range fixed_qty | 1,000 | 75% | 19.7 ns | 2.6× |
| optimized | narrow_range fixed_qty | 10,000 | 75% | 23.5 ns | 2.9× |
| optimized | narrow_range fixed_qty | 100,000 | 75% | 29.0 ns | 3.1× |
| optimized | narrow_range fixed_qty | 1,000,000 | 75% | 68.9 ns | 1.0× |
| optimized | wide_range varied_qty | 100 | 25% | 23.9 ns | 4.4× |
| optimized | wide_range varied_qty | 1,000 | 25% | 21.6 ns | 4.4× |
| optimized | wide_range varied_qty | 10,000 | 25% | 23.4 ns | 7.1× |
| optimized | wide_range varied_qty | 100,000 | 25% | 39.5 ns | 5.8× |
| optimized | wide_range varied_qty | 1,000,000 | 25% | 60.2 ns | 6.1× |
| optimized | wide_range varied_qty | 100 | 50% | 26.0 ns | 2.8× |
| optimized | wide_range varied_qty | 1,000 | 50% | 24.2 ns | 3.3× |
| optimized | wide_range varied_qty | 10,000 | 50% | 26.0 ns | 3.9× |
| optimized | wide_range varied_qty | 100,000 | 50% | 29.3 ns | 5.8× |
| optimized | wide_range varied_qty | 1,000,000 | 50% | 48.5 ns | 4.0× |
| optimized | wide_range varied_qty | 100 | 75% | 27.5 ns | 1.9× |
| optimized | wide_range varied_qty | 1,000 | 75% | 26.6 ns | 2.1× |
| optimized | wide_range varied_qty | 10,000 | 75% | 28.1 ns | 2.6× |
| optimized | wide_range varied_qty | 100,000 | 75% | 33.4 ns | 3.3× |
| optimized | wide_range varied_qty | 1,000,000 | 75% | 69.5 ns | 1.6× |
| optimized | wide_range fixed_qty | 100 | 25% | 22.0 ns | 3.4× |
| optimized | wide_range fixed_qty | 1,000 | 25% | 19.5 ns | 4.6× |
| optimized | wide_range fixed_qty | 10,000 | 25% | 21.4 ns | 7.7× |
| optimized | wide_range fixed_qty | 100,000 | 25% | 37.8 ns | 6.1× |
| optimized | wide_range fixed_qty | 1,000,000 | 25% | 58.3 ns | 6.4× |
| optimized | wide_range fixed_qty | 100 | 50% | 22.0 ns | 3.1× |
| optimized | wide_range fixed_qty | 1,000 | 50% | 20.2 ns | 3.8× |
| optimized | wide_range fixed_qty | 10,000 | 50% | 22.6 ns | 4.8× |
| optimized | wide_range fixed_qty | 100,000 | 50% | 26.0 ns | 6.4× |
| optimized | wide_range fixed_qty | 1,000,000 | 50% | 49.1 ns | 3.9× |
| optimized | wide_range fixed_qty | 100 | 75% | 20.6 ns | 2.3× |
| optimized | wide_range fixed_qty | 1,000 | 75% | 19.7 ns | 2.6× |
| optimized | wide_range fixed_qty | 10,000 | 75% | 23.6 ns | 2.9× |
| optimized | wide_range fixed_qty | 100,000 | 75% | 28.2 ns | 3.8× |
| optimized | wide_range fixed_qty | 1,000,000 | 75% | 70.8 ns | 1.5× |

</details>

<details>
<summary><code>BM_CancelBids</code></summary>

| Implementation | Variant | Depth | Time | Speedup vs naive |
|---|---|---:|---:|---:|
| naive | — | 100 | 107.0 ns | — |
| naive | — | 1,000 | 143.0 ns | — |
| naive | — | 10,000 | 168.0 ns | — |
| naive | — | 100,000 | 234.0 ns | — |
| naive | — | 1,000,000 | 1.27 µs | — |
| optimized | — | 100 | 23.6 ns | 4.5× |
| optimized | — | 1,000 | 27.6 ns | 5.2× |
| optimized | — | 10,000 | 40.8 ns | 4.1× |
| optimized | — | 100,000 | 64.7 ns | 3.6× |
| optimized | — | 1,000,000 | 261.0 ns | 4.9× |

</details>

<details>
<summary><code>BM_CancelAsks</code></summary>

| Implementation | Variant | Depth | Time | Speedup vs naive |
|---|---|---:|---:|---:|
| naive | — | 100 | 112.0 ns | — |
| naive | — | 1,000 | 152.0 ns | — |
| naive | — | 10,000 | 184.0 ns | — |
| naive | — | 100,000 | 230.0 ns | — |
| naive | — | 1,000,000 | 1.28 µs | — |
| optimized | — | 100 | 24.0 ns | 4.7× |
| optimized | — | 1,000 | 27.7 ns | 5.5× |
| optimized | — | 10,000 | 40.1 ns | 4.6× |
| optimized | — | 100,000 | 67.1 ns | 3.4× |
| optimized | — | 1,000,000 | 241.0 ns | 5.3× |

</details>

<details>
<summary><code>BM_ModifyQtyDecrease</code></summary>

| Implementation | Variant | Depth | Time | Speedup vs naive |
|---|---|---:|---:|---:|
| naive | — | 100 | 12.2 ns | — |
| naive | — | 1,000 | 25.5 ns | — |
| naive | — | 10,000 | 68.0 ns | — |
| naive | — | 100,000 | 156.0 ns | — |
| naive | — | 1,000,000 | 1.70 µs | — |
| optimized | — | 100 | 2.7 ns | 4.6× |
| optimized | — | 1,000 | 5.1 ns | 5.0× |
| optimized | — | 10,000 | 5.3 ns | 12.9× |
| optimized | — | 100,000 | 12.1 ns | 12.9× |
| optimized | — | 1,000,000 | 52.1 ns | 32.5× |

</details>

<details>
<summary><code>BM_ModifyQtyIncrease</code></summary>

| Implementation | Variant | Depth | Time | Speedup vs naive |
|---|---|---:|---:|---:|
| naive | — | 100 | 34.4 ns | — |
| naive | — | 1,000 | 67.6 ns | — |
| naive | — | 10,000 | 79.9 ns | — |
| naive | — | 100,000 | 98.9 ns | — |
| naive | — | 1,000,000 | 2.43 µs | — |
| optimized | — | 100 | 27.6 ns | 1.2× |
| optimized | — | 1,000 | 36.1 ns | 1.9× |
| optimized | — | 10,000 | 41.4 ns | 1.9× |
| optimized | — | 100,000 | 63.5 ns | 1.6× |
| optimized | — | 1,000,000 | 225.0 ns | 10.8× |

</details>

<details>
<summary><code>BM_ModifyPriceMove</code></summary>

| Implementation | Variant | Depth | Time | Speedup vs naive |
|---|---|---:|---:|---:|
| naive | — | 100 | 93.7 ns | — |
| naive | — | 1,000 | 115.0 ns | — |
| naive | — | 10,000 | 84.1 ns | — |
| naive | — | 100,000 | 101.0 ns | — |
| naive | — | 1,000,000 | 2.44 µs | — |
| optimized | — | 100 | 28.7 ns | 3.3× |
| optimized | — | 1,000 | 38.8 ns | 3.0× |
| optimized | — | 10,000 | 44.4 ns | 1.9× |
| optimized | — | 100,000 | 63.7 ns | 1.6× |
| optimized | — | 1,000,000 | 229.0 ns | 10.6× |

</details>

<details>
<summary><code>BM_ModifyPriceMoveBest</code></summary>

| Implementation | Variant | Depth | Time | Speedup vs naive |
|---|---|---:|---:|---:|
| naive | — | 100 | 58.2 ns | — |
| naive | — | 1,000 | 66.1 ns | — |
| naive | — | 10,000 | 74.8 ns | — |
| naive | — | 100,000 | 74.7 ns | — |
| naive | — | 1,000,000 | 75.0 ns | — |
| optimized | — | 100 | 23.2 ns | 2.5× |
| optimized | — | 1,000 | 23.6 ns | 2.8× |
| optimized | — | 10,000 | 22.7 ns | 3.3× |
| optimized | — | 100,000 | 22.9 ns | 3.3× |
| optimized | — | 1,000,000 | 22.7 ns | 3.3× |

</details>

<details>
<summary><code>BM_ModifyCrossing</code></summary>

| Implementation | Variant | Depth | Time | Speedup vs naive |
|---|---|---:|---:|---:|
| naive | — | 100 | 205.0 ns | — |
| naive | — | 1,000 | 189.0 ns | — |
| naive | — | 10,000 | 196.0 ns | — |
| naive | — | 100,000 | 242.0 ns | — |
| naive | — | 1,000,000 | 529.0 ns | — |
| optimized | — | 100 | 168.0 ns | 1.2× |
| optimized | — | 1,000 | 168.0 ns | 1.1× |
| optimized | — | 10,000 | 167.0 ns | 1.2× |
| optimized | — | 100,000 | 166.0 ns | 1.5× |
| optimized | — | 1,000,000 | 168.0 ns | 3.1× |

</details>

<details>
<summary><code>BM_ModifyMissingId</code></summary>

| Implementation | Variant | Depth | Time | Speedup vs naive |
|---|---|---:|---:|---:|
| naive | — | 100 | 2.9 ns | — |
| naive | — | 1,000 | 2.9 ns | — |
| naive | — | 10,000 | 3.0 ns | — |
| naive | — | 100,000 | 2.5 ns | — |
| naive | — | 1,000,000 | 3.6 ns | — |
| optimized | — | 100 | 3.0 ns | 1.0× |
| optimized | — | 1,000 | 2.9 ns | 1.0× |
| optimized | — | 10,000 | 3.0 ns | 1.0× |
| optimized | — | 100,000 | 2.5 ns | 1.0× |
| optimized | — | 1,000,000 | 2.8 ns | 1.3× |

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
to `std::map` and `std::deque` pointer chasing, and the fact that it must
linearly search a deque each time (O(n) at that price level). It degrades to 
over a microsecond at the lowest depth tested. The optimized version also 
degrades somewhat at low depths due to longer bitmap lookups, but is 
consistently 4-5x faster.

**Modification:** The naive version struggles at low depths for the same
reasons as it did for cancellations. The most dramatic result is in the
`QtyDecrease` operation. Modifications that only decrease an order's quantity
do not affect its time priority, so the order may be amended in-place. The
optimized version benefits greatly from this, as it only needs to fetch the
order from the pool (O(1) operation), and gets to skip checking for matches 
and reorganizing the intrusive linked list. The naive version must still 
perform a linear scan of the deque for the order's price level. The result
is a >30X speedup over the naive version at the lowest book depth. For modify
operations that do lose priority, the optimized version still wins with about
a 10X speedup.

**`AlwaysMatch` Insertion, the one case where naive wins:** when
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
