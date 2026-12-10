#include "OrderBook.h"
#include "Order.h"
#include <cstdint>
#include <print>
#include <algorithm>

namespace naive {

// returns true if the incoming order should be inserted into the order book
[[nodiscard]] bool OrderBook::match(Order& incoming) {
    auto crosses = incoming.side == Side::Buy
        ? [](const int64_t incomingPrice, const int64_t restingPrice) { return incomingPrice >= restingPrice; }
        : [](const int64_t incomingPrice, const int64_t restingPrice) { return incomingPrice <= restingPrice; };

    auto getRestingSize = [&] { return incoming.side == Side::Buy ? m_asks.size() : m_bids.size(); };
    auto getBestRestingPrice = [&] { return incoming.side == Side::Buy ? m_asks.begin()->first : m_bids.begin()->first; };
    auto getBestRestingLevel = [&] -> std::deque<Order>& { return incoming.side == Side::Buy ? m_asks.begin()->second : m_bids.begin()->second; };
    auto popBestResting = [&] {
        if (incoming.side == Side::Buy)
            m_asks.erase(m_asks.begin());
        else
            m_bids.erase(m_bids.begin());
    };

    while (getRestingSize() && crosses(incoming.price, getBestRestingPrice())) {
        Order& match{ getBestRestingLevel().front() };

        auto amt{ std::min(incoming.remaining_qty, match.remaining_qty) };
        auto temp{ incoming.remaining_qty };
        incoming.remaining_qty = std::max(INT64_C(0), incoming.remaining_qty - match.remaining_qty);
        match.remaining_qty = std::max(INT64_C(0), match.remaining_qty - temp);

        if (!match.remaining_qty) {
            m_levels.erase(match.id);
            getBestRestingLevel().pop_front();
            if (!getBestRestingLevel().size())
                popBestResting();
        }
        if (!incoming.remaining_qty)
            return false;
    }
    return true;
}

void OrderBook::placeOrder(Order& incoming) {
    incoming.sequence = m_next_sequence++;
    if (match(incoming)) {
        m_levels[incoming.id] = incoming.price;
        if (incoming.side == Side::Buy)
            m_bids[incoming.price].push_back(incoming);
        else
            m_asks[incoming.price].push_back(incoming);
    }
}

void OrderBook::processMatch(Order& incoming, Order& resting) {
    auto amt{ std::min(incoming.remaining_qty, resting.remaining_qty) };
    auto temp{ incoming.remaining_qty };
    incoming.remaining_qty = std::max(INT64_C(0), incoming.remaining_qty - resting.remaining_qty);
    resting.remaining_qty = std::max(INT64_C(0), resting.remaining_qty - temp);
    /*std::println("Matched order {0} with order {1}. Traded {2} options for ${3}.{4}", 
            incoming.id,
            resting.id,
            amt,
            (amt * resting.price) / INT64_C(100),
            (amt * resting.price) % INT64_C(100)
        );
    incoming.LogRemainingQty();
    resting.LogRemainingQty();*/
}

bool OrderBook::modifyOrder(uint64_t id, int64_t newPrice, uint64_t newQty) {
    if (!m_levels.contains(id) || !newQty)
        return false;
    auto level{ m_levels.at(id) };

    auto isThisOrder = [&id](const Order& order) { return order.id == id; };

    auto modify = [&](std::deque<Order>& orders) {
        auto it{ std::ranges::find_if(orders, isThisOrder) };
        if (it != orders.end()) {
            bool keepsPriority{ newPrice == it->price && newQty <= it->quantity };
            it->quantity = it->remaining_qty = newQty;
            if (!keepsPriority) {
                auto oldPrice{ it->price };
                it->price = newPrice;
                it->sequence = m_next_sequence++;
                Order tmp{ *it };
                m_levels[id] = newPrice;
                orders.erase(it);
                if (it->side == Side::Buy) {
                    if (match(tmp))
                        m_bids[newPrice].push_back(tmp);
                    if (orders.empty())
                        m_bids.erase(oldPrice);
                }
                else {
                    if (match(tmp))
                        m_asks[newPrice].push_back(tmp);
                    if (orders.empty())
                        m_asks.erase(oldPrice);
                }
            }
        }
    };

    if (m_bids.contains(level)) {
        auto& orders{ m_bids.at(level) };
        modify(orders);
    }
    else if (m_asks.contains(level)) {
        auto& orders{ m_asks.at(level) };
        modify(orders);
    }
    return true;
}

bool OrderBook::cancelOrder(uint64_t id) {
    if (!m_levels.contains(id))
        return false;
    auto level{ m_levels.at(id) };
    std::size_t amtErased{};
    if (m_bids.contains(level)) {
        auto& orders{ m_bids.at(level) };
        amtErased += std::erase_if(orders, [&id](const Order& order) { return order.id == id; });
        if (orders.empty())
            m_bids.erase(level);
    }
    if (m_asks.contains(level)) {
        auto& orders{ m_asks.at(level) };
        amtErased += std::erase_if(m_asks.at(level), [&id](const Order& order) { return order.id == id; });
        if (orders.empty())
            m_asks.erase(level);
    }

    m_levels.erase(id);

    return amtErased != 0;
}

void OrderBook::clear() {
    m_bids.clear();
    m_asks.clear();
}

size_t OrderBook::size() {
    auto bidsSize{ 0uz }, asksSize{ 0uz };
    for (auto& [price, bidsDeque] : m_bids)
        bidsSize += bidsDeque.size();
    for (auto& [price, asksDeque] : m_asks)
        asksSize += asksDeque.size();
    return bidsSize + asksSize;
}

int64_t OrderBook::getBestBuyPrice() {
    if (m_bids.size())
        return m_bids.begin()->first;
    return -1;
}

int64_t OrderBook::getBestSellPrice() {
    if (m_asks.size())
        return m_asks.begin()->first;
    return -1;
}

std::deque<Order> OrderBook::getBidsAtPrice(int64_t price) const {
    if (!m_bids.contains(price))
        return {};
    return m_bids.at(price);
}

std::deque<Order> OrderBook::getAsksAtPrice(int64_t price) const {
    if (!m_asks.contains(price))
        return {};
    return m_asks.at(price);
}

}
