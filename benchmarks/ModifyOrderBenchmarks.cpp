// modify_order_benchmarks.cpp
//
// Benchmarks for bool modifyOrder(uint64_t id, Side newSide, int64_t newPrice, uint64_t newQty)
// Follows the same shape as your other benchmarks: BENCHMARK_TEMPLATE over the book type,
// depth as the parameter, each benchmark isolating one behaviour.
//
// ADAPT: includes, makeOrder (your Order constructor), and the price constants if your
// optimized book has a smaller price range than assumed.
//
// What each one isolates:
//   ModifyQtyDecrease     same price, qty goes down        (best case: in-place amend)
//   ModifyQtyIncrease     same price, qty goes up          (loses priority: re-queue at same level)
//   ModifyPriceMove       same side, new price             (unlink from one level, link to another)
//   ModifyPriceMoveBest   modifies the BEST bid to a worse price, then back (best-price recompute)
//   ModifyCrossing        modify that fully matches        (modify + match path)
//   ModifyMissingId       id not in book                   (lookup-miss cost only)
//
// Note on 'decay': with the id->level index added to the naive book, a naive modify should be
// ~cancel + insert. Compare ModifyPriceMove against BM_CancelBids + BM_PlaceOrder_NoMatch at the
// same depth; if modify is much more than their sum, something extra is happening.
#include <benchmark/benchmark.h>

#include <cstdint>
#include <random>
#include <vector>

#include "naive/OrderBook.h"
#include "optimized/OrderBook.h"

namespace {

constexpr int64_t kBidLo = 1'000;   // resting bids spread over [kBidLo, kBidLo + kBidSpan)
constexpr int64_t kBidSpan = 1'000;
constexpr int64_t kAskBase = 5'000; // asks sit well above bids, so nothing crosses by accident
constexpr uint64_t kQty = 100;

// ADAPT: one trait maps each book to its own Order type (naive::Order vs optimized::Order).
template <typename Book> struct BookTraits;
template <> struct BookTraits<naive::OrderBook>     { using OrderT = naive::Order; };
template <> struct BookTraits<optimized::OrderBook> { using OrderT = optimized::Order; };
template <typename Book> using OrderFor = typename BookTraits<Book>::OrderT;

template <typename Book>
OrderFor<Book> makeOrder(Side side, int64_t price, uint64_t qty) {
    return OrderFor<Book>(side, price, qty);  // ADAPT constructor argument order
}

struct Filled {
    std::vector<uint64_t> ids;       // resting bid ids
    std::vector<int64_t> prices;     // their current prices
};

// Fill the book with `depth` non-crossing bids and one far-away ask; fixed seed so naive and
// optimized see identical data. Returns ids/prices so benchmarks can target specific orders.
template <typename Book>
Filled fill(Book& book, int64_t depth, uint64_t qty = kQty) {
    std::mt19937_64 rng(12345);
    std::uniform_int_distribution<int64_t> px(kBidLo, kBidLo + kBidSpan - 2);  // room for +1 moves
    Filled f;
    f.ids.reserve(depth);
    f.prices.reserve(depth);
    for (int64_t i = 0; i < depth; ++i) {
        const int64_t p = px(rng);
        auto o = makeOrder<Book>(Side::Buy, p, qty);
        f.ids.push_back(o.id);
        f.prices.push_back(p);
        book.placeOrder(o);
    }

    std::vector<std::size_t> perm(f.ids.size());
    std::iota(perm.begin(), perm.end(), 0uz);
    std::mt19937_64 shuffleRng(777);
    std::shuffle(perm.begin(), perm.end(), shuffleRng);

    Filled shuffled;
    shuffled.ids.reserve(perm.size());
    shuffled.prices.reserve(perm.size());
    for (auto k : perm) {
        shuffled.ids.push_back(f.ids[k]);
        shuffled.prices.push_back(f.prices[k]);
    }

    auto ask = makeOrder<Book>(Side::Sell, kAskBase, kQty);
    book.placeOrder(ask);
    return shuffled;
}

}  // namespace

// ------------------------------------------------------------------ qty only

// Same price, qty strictly decreasing: lap k sets every order's qty to START - k. START is huge, so
// qty never reaches 0 and every call is a real change that must keep time priority (S4).
template <typename Book>
static void BM_ModifyQtyDecrease(benchmark::State& state) {
    constexpr uint64_t kStart = 1ull << 40;
    Book book;
    Filled f = fill(book, state.range(0), kStart);
    const std::size_t n = f.ids.size();
    uint64_t lap = 1;
    std::size_t i = 0;
    for (auto _ : state) {
        bool ok = book.modifyOrder(f.ids[i], f.prices[i], kStart - lap);
        benchmark::DoNotOptimize(ok);
        if (++i == n) { i = 0; ++lap; }
    }
    state.SetItemsProcessed(state.iterations());
}

template <typename Book>
static void BM_ModifyQtyIncrease(benchmark::State& state) {
    Book book;
    Filled f = fill(book, state.range(0));
    const std::size_t n = f.ids.size();
    uint64_t qty = kQty;
    std::size_t i = 0;  // each lap raises every order's qty by 1: always re-queues (S5)
    for (auto _ : state) {
        bool ok = book.modifyOrder(f.ids[i], f.prices[i], qty + 1);
        benchmark::DoNotOptimize(ok);
        if (++i == n) { i = 0; ++qty; }
    }
    state.SetItemsProcessed(state.iterations());
}

// ---------------------------------------------------------------- price moves

// Each order alternates between its original price and price+1 on successive laps, so every call
// moves it to a different level. Cycling through ids (not the same one repeatedly) keeps the
// access pattern cache-unfriendly at large depth, like real traffic.
template <typename Book>
static void BM_ModifyPriceMove(benchmark::State& state) {
    Book book;
    Filled f = fill(book, state.range(0));
    const std::size_t n = f.ids.size();
    std::size_t i = 0;
    bool up = true;
    for (auto _ : state) {
        const int64_t target = f.prices[i] + (up ? 1 : 0);
        bool ok = book.modifyOrder(f.ids[i], target, kQty);
        benchmark::DoNotOptimize(ok);
        if (++i == n) { i = 0; up = !up; }
    }
    state.SetItemsProcessed(state.iterations());
}

// Worst case for the cached best price: the best bid is moved down and back up. The first move
// forces a re-search for the next best level (bitmap scan in optimized, begin() in naive map).
template <typename Book>
static void BM_ModifyPriceMoveBest(benchmark::State& state) {
    Book book;
    Filled f = fill(book, state.range(0));
    auto best = makeOrder<Book>(Side::Buy, kBidLo + kBidSpan + 10, kQty);  // strictly best bid
    const uint64_t id = best.id;
    book.placeOrder(best);
    const int64_t bestPx = kBidLo + kBidSpan + 10;
    bool down = true;
    for (auto _ : state) {
        bool ok = book.modifyOrder(id, down ? kBidLo - 500 : bestPx, kQty);
        benchmark::DoNotOptimize(ok);
        down = !down;
    }
    state.SetItemsProcessed(state.iterations());
}

// ------------------------------------------------------------------- crossing

// Per iteration: (untimed) rest an ask and a non-crossing bid with equal qty; (timed) modify the
// bid up to the ask's price so it fully matches. Book depth is unchanged between iterations.
// PauseTiming/ResumeTiming carry ~100s of ns of their own overhead, which is excluded from the
// timed region but makes the whole run slow; use a fixed --benchmark_min_time if needed.
template <typename Book>
static void BM_ModifyCrossing(benchmark::State& state) {
    Book book;
    fill(book, state.range(0));
    for (auto _ : state) {
        state.PauseTiming();
        auto ask = makeOrder<Book>(Side::Sell, kAskBase - 1, kQty);
        auto bid = makeOrder<Book>(Side::Buy, kBidLo, kQty);
        const uint64_t bidId = bid.id;
        book.placeOrder(ask);
        book.placeOrder(bid);
        state.ResumeTiming();
        bool ok = book.modifyOrder(bidId, kAskBase - 1, kQty);
        benchmark::DoNotOptimize(ok);
    }
    state.SetItemsProcessed(state.iterations());
}

// ------------------------------------------------------------------ miss path

template <typename Book>
static void BM_ModifyMissingId(benchmark::State& state) {
    Book book;
    fill(book, state.range(0));
    uint64_t id = 1ull << 60;  // far above any id handed out by the order counter
    for (auto _ : state) {
        bool ok = book.modifyOrder(id++, kBidLo, kQty);
        benchmark::DoNotOptimize(ok);
    }
    state.SetItemsProcessed(state.iterations());
}

// --------------------------------------------------------------- registration

#define MODIFY_ARGS ->ArgName("depth")->Arg(100)->Arg(1'000)->Arg(10'000)->Arg(100'000)->Arg(1'000'000)

BENCHMARK_TEMPLATE(BM_ModifyQtyDecrease, naive::OrderBook) MODIFY_ARGS;
BENCHMARK_TEMPLATE(BM_ModifyQtyDecrease, optimized::OrderBook) MODIFY_ARGS;
BENCHMARK_TEMPLATE(BM_ModifyQtyIncrease, naive::OrderBook) MODIFY_ARGS;
BENCHMARK_TEMPLATE(BM_ModifyQtyIncrease, optimized::OrderBook) MODIFY_ARGS;
BENCHMARK_TEMPLATE(BM_ModifyPriceMove, naive::OrderBook) MODIFY_ARGS;
BENCHMARK_TEMPLATE(BM_ModifyPriceMove, optimized::OrderBook) MODIFY_ARGS;
BENCHMARK_TEMPLATE(BM_ModifyPriceMoveBest, naive::OrderBook) MODIFY_ARGS;
BENCHMARK_TEMPLATE(BM_ModifyPriceMoveBest, optimized::OrderBook) MODIFY_ARGS;
BENCHMARK_TEMPLATE(BM_ModifyCrossing, naive::OrderBook) MODIFY_ARGS;
BENCHMARK_TEMPLATE(BM_ModifyCrossing, optimized::OrderBook) MODIFY_ARGS;
BENCHMARK_TEMPLATE(BM_ModifyMissingId, naive::OrderBook) MODIFY_ARGS;
BENCHMARK_TEMPLATE(BM_ModifyMissingId, optimized::OrderBook) MODIFY_ARGS;
