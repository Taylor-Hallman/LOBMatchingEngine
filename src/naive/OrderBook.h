#pragma once

#include "Order.h"
#include <deque>
#include <map>
#include <unordered_map>

namespace naive {

class OrderBook {
public:
    using OrderType = Order; // naive::Order
private:
    std::map<int64_t, std::deque<Order>, std::greater<int64_t>> m_bids; 
    std::map<int64_t, std::deque<Order>> m_asks; 

    std::unordered_map<uint64_t, int64_t> m_levels;

    uint64_t m_next_sequence{ UINT64_C(0) };

    [[nodiscard]] bool match(Order& incoming);

public:
    void placeOrder(Order& incoming);
    void processMatch(Order& incoming, Order& resting);
    bool modifyOrder(uint64_t id, int64_t newPrice, uint64_t newQty);
    bool cancelOrder(uint64_t id);
    void clear();
    size_t size();
    int64_t getBestBuyPrice();
    int64_t getBestSellPrice();

    std::deque<Order> getBidsAtPrice(int64_t price) const;
    std::deque<Order> getAsksAtPrice(int64_t price) const;
};

}
