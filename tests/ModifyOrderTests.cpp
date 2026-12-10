#include <gtest/gtest.h>

#include <cstdint>
#include <vector>

#include "naive/OrderBook.h"
#include "optimized/OrderBook.h"

// ADAPT-BEGIN ---------------------------------------------------------------
using ModifyBookTypes = ::testing::Types<naive::OrderBook, optimized::OrderBook>;

// ADAPT: one trait maps each book to its own Order type (naive::Order vs optimized::Order).
template <typename Book> struct BookTraits;
template <> struct BookTraits<naive::OrderBook>     { using OrderT = naive::Order; };
template <> struct BookTraits<optimized::OrderBook> { using OrderT = optimized::Order; };
template <typename Book> using OrderFor = typename BookTraits<Book>::OrderT;

// Build an order. Your Order takes its id from a global counter in the constructor.
template <typename Book>
OrderFor<Book> makeOrder(Side side, int64_t price, uint64_t qty) {
    return OrderFor<Book>(side, price, qty);  // ADAPT to your constructor's argument order
}

// Order ids resting at (side, price), in queue order (front = first to fill).
// ADAPT to whatever getBidsAtPrice / getAsksAtPrice return.
template <typename Book>
std::vector<uint64_t> idsAt(const Book& book, Side side, int64_t price) {
    std::vector<uint64_t> ids;
    const auto& level = (side == Side::Buy) ? book.getBidsAtPrice(price) : book.getAsksAtPrice(price);
    for (const auto& o : level) ids.push_back(o.id);
    return ids;
}

// Total resting quantity at (side, price).
template <typename Book>
uint64_t qtyAt(const Book& book, Side side, int64_t price) {
    uint64_t total = 0;
    const auto& level = (side == Side::Buy) ? book.getBidsAtPrice(price) : book.getAsksAtPrice(price);
    for (const auto& o : level) total += o.remaining_qty;
    return total;
}
// ADAPT-END -----------------------------------------------------------------

template <typename Book>
class ModifyOrderTest : public ::testing::Test {
protected:
    Book book;

    // Places an order and returns its id.
    uint64_t place(Side side, int64_t price, uint64_t qty) {
        auto o = makeOrder<Book>(side, price, qty);
        const uint64_t id = o.id;
        book.placeOrder(o);
        return id;
    }
};
TYPED_TEST_SUITE(ModifyOrderTest, ModifyBookTypes);

// ============================ failure cases (S1, S2) ========================

TYPED_TEST(ModifyOrderTest, UnknownId_ReturnsFalseAndLeavesBookUnchanged) {
    this->place(Side::Buy, 100, 10);
    EXPECT_FALSE(this->book.modifyOrder(999'999'999, 101, 5));
    EXPECT_EQ(this->book.size(), 1u);
    EXPECT_EQ(this->book.getBestBuyPrice(), 100);
}

TYPED_TEST(ModifyOrderTest, CancelledOrder_ReturnsFalse) {
    const auto id = this->place(Side::Buy, 100, 10);
    ASSERT_TRUE(this->book.cancelOrder(id));
    EXPECT_FALSE(this->book.modifyOrder(id, 101, 5));
    EXPECT_EQ(this->book.size(), 0u);
}

TYPED_TEST(ModifyOrderTest, FullyFilledOrder_ReturnsFalse) {
    const auto id = this->place(Side::Buy, 100, 10);
    this->place(Side::Sell, 100, 10);  // fully fills the buy
    EXPECT_FALSE(this->book.modifyOrder(id, 100, 20));
    EXPECT_EQ(this->book.size(), 0u);
}

TYPED_TEST(ModifyOrderTest, ZeroQty_ReturnsFalseAndLeavesOrderUntouched) {
    const auto id = this->place(Side::Buy, 100, 10);
    EXPECT_FALSE(this->book.modifyOrder(id, 100, 0));
    EXPECT_EQ(this->book.size(), 1u);
    EXPECT_EQ(qtyAt(this->book, Side::Buy, 100), 10u);
}

TYPED_TEST(ModifyOrderTest, DoubleModifyOfUnknownIdIsStable) {
    EXPECT_FALSE(this->book.modifyOrder(12345, 100, 1));
    EXPECT_FALSE(this->book.modifyOrder(12345, 100, 1));
    EXPECT_EQ(this->book.size(), 0u);
}

// ============================ quantity-only changes (S4, S5, S7) ============

TYPED_TEST(ModifyOrderTest, QtyDecrease_UpdatesQtyInPlace) {
    const auto id = this->place(Side::Buy, 100, 10);
    EXPECT_TRUE(this->book.modifyOrder(id, 100, 4));
    EXPECT_EQ(this->book.size(), 1u);
    EXPECT_EQ(qtyAt(this->book, Side::Buy, 100), 4u);
}

TYPED_TEST(ModifyOrderTest, QtyIncrease_UpdatesQty) {
    const auto id = this->place(Side::Buy, 100, 10);
    EXPECT_TRUE(this->book.modifyOrder(id, 100, 25));
    EXPECT_EQ(this->book.size(), 1u);
    EXPECT_EQ(qtyAt(this->book, Side::Buy, 100), 25u);
}

// [S4]
TYPED_TEST(ModifyOrderTest, QtyDecrease_KeepsTimePriority) {
    const auto a = this->place(Side::Buy, 100, 10);
    const auto b = this->place(Side::Buy, 100, 10);
    const auto c = this->place(Side::Buy, 100, 10);
    ASSERT_TRUE(this->book.modifyOrder(a, 100, 5));
    EXPECT_EQ(idsAt(this->book, Side::Buy, 100), (std::vector<uint64_t>{a, b, c}));
}

// [S5]
TYPED_TEST(ModifyOrderTest, QtyIncrease_LosesTimePriority) {
    const auto a = this->place(Side::Buy, 100, 10);
    const auto b = this->place(Side::Buy, 100, 10);
    const auto c = this->place(Side::Buy, 100, 10);
    ASSERT_TRUE(this->book.modifyOrder(a, 100, 20));
    EXPECT_EQ(idsAt(this->book, Side::Buy, 100), (std::vector<uint64_t>{b, c, a}));
}

// [S7]
TYPED_TEST(ModifyOrderTest, NoOpModify_ReturnsTrueAndKeepsPriority) {
    const auto a = this->place(Side::Buy, 100, 10);
    const auto b = this->place(Side::Buy, 100, 10);
    EXPECT_TRUE(this->book.modifyOrder(a, 100, 10));
    EXPECT_EQ(idsAt(this->book, Side::Buy, 100), (std::vector<uint64_t>{a, b}));
}

TYPED_TEST(ModifyOrderTest, QtyDecrease_ThenMatch_FillsAmendedQty) {
    const auto a = this->place(Side::Sell, 100, 10);
    ASSERT_TRUE(this->book.modifyOrder(a, 100, 4));
    this->place(Side::Buy, 100, 10);  // takes 4, rests 6
    EXPECT_EQ(this->book.size(), 1u);
    EXPECT_EQ(qtyAt(this->book, Side::Buy, 100), 6u);
    EXPECT_EQ(idsAt(this->book, Side::Sell, 100).size(), 0u);
}

// ============================ price changes (S6) ============================

TYPED_TEST(ModifyOrderTest, PriceChange_MovesOrderBetweenLevels) {
    const auto id = this->place(Side::Buy, 100, 10);
    this->place(Side::Buy, 90, 10);  // keeps the book non-empty either way
    EXPECT_TRUE(this->book.modifyOrder(id, 95, 10));
    EXPECT_EQ(this->book.size(), 2u);
    EXPECT_TRUE(idsAt(this->book, Side::Buy, 100).empty());
    EXPECT_EQ(idsAt(this->book, Side::Buy, 95), (std::vector<uint64_t>{id}));
}

// The cached best bid/ask must follow the move.
TYPED_TEST(ModifyOrderTest, BestBid_MovesDownWhenBestOrderModifiedAway) {
    const auto best = this->place(Side::Buy, 100, 10);
    this->place(Side::Buy, 90, 10);
    ASSERT_EQ(this->book.getBestBuyPrice(), 100);
    ASSERT_TRUE(this->book.modifyOrder(best, 80, 10));
    EXPECT_EQ(this->book.getBestBuyPrice(), 90);
}

TYPED_TEST(ModifyOrderTest, BestBid_MovesUpWhenOrderModifiedToNewBest) {
    this->place(Side::Buy, 90, 10);
    const auto id = this->place(Side::Buy, 80, 10);
    ASSERT_TRUE(this->book.modifyOrder(id, 95, 10));
    EXPECT_EQ(this->book.getBestBuyPrice(), 95);
}

TYPED_TEST(ModifyOrderTest, BestAsk_TracksModifies) {
    const auto best = this->place(Side::Sell, 100, 10);
    this->place(Side::Sell, 110, 10);
    ASSERT_EQ(this->book.getBestSellPrice(), 100);
    ASSERT_TRUE(this->book.modifyOrder(best, 120, 10));
    EXPECT_EQ(this->book.getBestSellPrice(), 110);
    ASSERT_TRUE(this->book.modifyOrder(best, 105, 10));
    EXPECT_EQ(this->book.getBestSellPrice(), 105);
}

TYPED_TEST(ModifyOrderTest, ModifyingNonBestOrder_DoesNotChangeBest) {
    this->place(Side::Buy, 100, 10);
    const auto other = this->place(Side::Buy, 90, 10);
    ASSERT_TRUE(this->book.modifyOrder(other, 85, 10));
    EXPECT_EQ(this->book.getBestBuyPrice(), 100);
}

// [S6]
TYPED_TEST(ModifyOrderTest, PriceChange_GoesToBackOfNewLevel) {
    const auto a = this->place(Side::Buy, 100, 10);
    const auto b = this->place(Side::Buy, 95, 10);
    const auto c = this->place(Side::Buy, 95, 10);
    ASSERT_TRUE(this->book.modifyOrder(a, 95, 10));
    EXPECT_EQ(idsAt(this->book, Side::Buy, 95), (std::vector<uint64_t>{b, c, a}));
}

// Round trip: moving away and back must not leave stale state at either level.
TYPED_TEST(ModifyOrderTest, PriceChange_RoundTrip) {
    const auto id = this->place(Side::Buy, 100, 10);
    ASSERT_TRUE(this->book.modifyOrder(id, 90, 10));
    ASSERT_TRUE(this->book.modifyOrder(id, 100, 10));
    EXPECT_EQ(this->book.size(), 1u);
    EXPECT_EQ(this->book.getBestBuyPrice(), 100);
    EXPECT_TRUE(idsAt(this->book, Side::Buy, 90).empty());
    EXPECT_EQ(idsAt(this->book, Side::Buy, 100), (std::vector<uint64_t>{id}));
}

// Linked-list integrity: pull orders out of the head, middle and tail of a chain.
TYPED_TEST(ModifyOrderTest, ModifyHeadMiddleTail_LeavesRestOfLevelIntact) {
    const auto a = this->place(Side::Buy, 100, 10);
    const auto b = this->place(Side::Buy, 100, 10);
    const auto c = this->place(Side::Buy, 100, 10);
    const auto d = this->place(Side::Buy, 100, 10);
    ASSERT_TRUE(this->book.modifyOrder(b, 90, 10));  // middle
    ASSERT_TRUE(this->book.modifyOrder(a, 91, 10));  // head
    ASSERT_TRUE(this->book.modifyOrder(d, 92, 10));  // tail
    EXPECT_EQ(idsAt(this->book, Side::Buy, 100), (std::vector<uint64_t>{c}));
    EXPECT_EQ(this->book.size(), 4u);
    // and the survivor still matches correctly
    this->place(Side::Sell, 100, 10);
    EXPECT_TRUE(idsAt(this->book, Side::Buy, 100).empty());
    EXPECT_EQ(this->book.size(), 3u);
}

// ============================ modifies that cross (S8) ======================

TYPED_TEST(ModifyOrderTest, ModifyAcrossSpread_FullFill_RemovesBothOrders) {
    const auto buy = this->place(Side::Buy, 90, 10);
    this->place(Side::Sell, 100, 10);
    EXPECT_TRUE(this->book.modifyOrder(buy, 100, 10));
    EXPECT_EQ(this->book.size(), 0u);
}

TYPED_TEST(ModifyOrderTest, FilledByOwnModify_IdIsGone) {
    const auto buy = this->place(Side::Buy, 90, 10);
    this->place(Side::Sell, 100, 10);
    ASSERT_TRUE(this->book.modifyOrder(buy, 100, 10));
    EXPECT_FALSE(this->book.cancelOrder(buy));
    EXPECT_FALSE(this->book.modifyOrder(buy, 100, 10));
}

TYPED_TEST(ModifyOrderTest, ModifyAcrossSpread_PartialFill_RestsRemainder) {
    const auto buy = this->place(Side::Buy, 90, 10);
    this->place(Side::Sell, 100, 4);
    EXPECT_TRUE(this->book.modifyOrder(buy, 100, 10));
    EXPECT_EQ(this->book.size(), 1u);
    EXPECT_EQ(qtyAt(this->book, Side::Buy, 100), 6u);
    EXPECT_EQ(this->book.getBestBuyPrice(), 100);
}

// Trades at the RESTING order's price, not the modified order's limit price.
TYPED_TEST(ModifyOrderTest, ModifyAcrossSpread_SweepsMultipleLevelsInPriceOrder) {
    const auto buy = this->place(Side::Buy, 90, 25);
    this->place(Side::Sell, 100, 10);
    this->place(Side::Sell, 101, 10);
    this->place(Side::Sell, 105, 10);
    EXPECT_TRUE(this->book.modifyOrder(buy, 103, 25));
    // 10 @100, 10 @101, 5 @ rest: 103 < 105 so remaining 5 rests as a bid
    EXPECT_EQ(this->book.getBestSellPrice(), 105);
    EXPECT_EQ(qtyAt(this->book, Side::Buy, 103), 5u);
    EXPECT_EQ(this->book.size(), 2u);
}

TYPED_TEST(ModifyOrderTest, ModifyAcrossSpread_RespectsTimePriorityOfResting) {
    const auto buy = this->place(Side::Buy, 90, 10);
    const auto s1 = this->place(Side::Sell, 100, 10);
    const auto s2 = this->place(Side::Sell, 100, 10);
    ASSERT_TRUE(this->book.modifyOrder(buy, 100, 10));
    EXPECT_EQ(idsAt(this->book, Side::Sell, 100), (std::vector<uint64_t>{s2}));
    (void)s1;
}

TYPED_TEST(ModifyOrderTest, SideFlip_Crossing_Matches) {
    const auto sell = this->place(Side::Sell, 110, 10);
    this->place(Side::Buy, 100, 10);
    // flip my sell to a sell at 100: crosses the resting bid at 100
    EXPECT_TRUE(this->book.modifyOrder(sell, 100, 10));
    EXPECT_EQ(this->book.size(), 0u);
}

// Modify that makes a price level the new best AND crosses must not leave a stale best.
TYPED_TEST(ModifyOrderTest, BestPricesConsistentAfterCrossingModify) {
    const auto buy = this->place(Side::Buy, 90, 10);
    this->place(Side::Buy, 80, 10);
    this->place(Side::Sell, 100, 10);
    this->place(Side::Sell, 110, 10);
    ASSERT_TRUE(this->book.modifyOrder(buy, 100, 10));  // consumes the 100 ask
    EXPECT_EQ(this->book.getBestSellPrice(), 110);
    EXPECT_EQ(this->book.getBestBuyPrice(), 80);
    EXPECT_EQ(this->book.size(), 2u);
}

// ============================ identity & lifecycle (S3) =====================

TYPED_TEST(ModifyOrderTest, ModifiedOrder_StillCancellableById) {
    const auto id = this->place(Side::Buy, 100, 10);
    ASSERT_TRUE(this->book.modifyOrder(id, 95, 7));
    EXPECT_TRUE(this->book.cancelOrder(id));
    EXPECT_EQ(this->book.size(), 0u);
    EXPECT_FALSE(this->book.cancelOrder(id));
}

TYPED_TEST(ModifyOrderTest, ModifiedOrder_StillModifiableById) {
    const auto id = this->place(Side::Buy, 100, 10);
    for (int i = 0; i < 10; ++i)
        ASSERT_TRUE(this->book.modifyOrder(id, 100 - i, 10 + i));
    EXPECT_EQ(this->book.size(), 1u);
    EXPECT_EQ(this->book.getBestBuyPrice(), 91);
    EXPECT_EQ(qtyAt(this->book, Side::Buy, 91), 19u);
}

// Resource-leak check. A modify implemented as "cancel + place" must give its pool
// slot back every time; the optimized book would otherwise exhaust or grow its pool.
TYPED_TEST(ModifyOrderTest, ManyModifies_DoNotLeakOrGrowBook) {
    std::vector<uint64_t> ids;
    for (int i = 0; i < 100; ++i) ids.push_back(this->place(Side::Buy, 100 + i, 10));
    for (int round = 0; round < 2000; ++round)
        for (std::size_t i = 0; i < ids.size(); ++i)
            ASSERT_TRUE(this->book.modifyOrder(ids[i], 100 + static_cast<int64_t>((i + round) % 100), 10));
    EXPECT_EQ(this->book.size(), 100u);
}

// Modify interleaved with matching: an order modified out of the way is not matched.
TYPED_TEST(ModifyOrderTest, ModifiedAwayOrder_IsNotMatchedAtOldPrice) {
    const auto id = this->place(Side::Sell, 100, 10);
    ASSERT_TRUE(this->book.modifyOrder(id, 120, 10));
    this->place(Side::Buy, 110, 10);  // must NOT trade: ask is now 120
    EXPECT_EQ(this->book.size(), 2u);
    EXPECT_EQ(this->book.getBestSellPrice(), 120);
    EXPECT_EQ(this->book.getBestBuyPrice(), 110);
}
