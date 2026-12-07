// Simpler order book designs the engine is benchmarked against.
//
// They implement only what the benchmark streams use (limit GTC/IOC, market,
// cancel, replace) and skip validation, ownership and event reporting, which
// the engine does do. Each one folds its trades into the same order-sensitive
// hash, so a benchmark can prove that every design produced identical trades.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iterator>
#include <list>
#include <map>
#include <unordered_map>
#include <vector>

#include "lob/intrusive_list.hpp"
#include "lob/object_pool.hpp"
#include "lob/types.hpp"
#include "reference_book.hpp"

namespace baseline {

using namespace lob;

struct TradeHash {
    std::uint64_t count = 0;
    std::uint64_t hash  = 1;
    void add(OrderId maker, OrderId taker, Price p, Qty q) noexcept {
        ++count;
        hash = (hash ^ (maker * 1000003u + taker * 10007u + static_cast<std::uint64_t>(p) * 101u + q)) * 0x100000001b3ull;
    }
    bool operator==(const TradeHash&) const = default;
};

// 1. PooledMapBook: the strongest std::map design. Orders are pooled and linked
//    intrusively, so only the price tree and the id index are standard containers.
class PooledMapBook {
    struct Level;
    struct Node {
        Node*   prev = nullptr;
        Node*   next = nullptr;
        Level*  level = nullptr;
        OrderId id = 0;
        Price   price = 0;
        Qty     qty = 0;
        Side    side = Side::Buy;
    };
    struct Level { IntrusiveFifo<Node> orders; };

public:
    explicit PooledMapBook(std::size_t expected) : pool_(expected) { index_.reserve(expected); }

    void submit(const NewOrder& r) {
        const OrderId id = next_id_++;
        const bool market = r.type == OrderType::Market;
        Qty q = r.qty;
        run(id, r.side, market, r.price, q);
        if (q && !market && r.tif == TimeInForce::GTC) rest(id, r.side, r.price, q);
    }
    void cancel(OrderId id) {
        if (auto it = index_.find(id); it != index_.end()) remove(it->second);
    }
    void replace(OrderId id, Price p, Qty q) {
        auto it = index_.find(id);
        if (it == index_.end()) return;
        Node* o = it->second;
        if (p == o->price && q <= o->qty) { o->qty = q; return; }
        const Side s = o->side;
        remove(o);
        run(id, s, false, p, q);
        if (q) rest(id, s, p, q);
    }
    [[nodiscard]] TradeHash trades() const { return trades_; }

private:
    void run(OrderId id, Side s, bool market, Price limit, Qty& q) {
        if (s == Side::Buy) match(asks_, id, q, [&](Price p) { return market || p <= limit; });
        else match(bids_, id, q, [&](Price p) { return market || p >= limit; });
    }
    template <class Tree, class Crosses>
    void match(Tree& tree, OrderId taker, Qty& q, Crosses crosses) {
        while (q && !tree.empty()) {
            auto lv = tree.begin();
            if (!crosses(lv->first)) break;
            auto& fifo = lv->second.orders;
            while (q && !fifo.empty()) {
                Node* m = fifo.front();
                const Qty f = std::min(q, m->qty);
                trades_.add(m->id, taker, lv->first, f);
                m->qty -= f;
                q -= f;
                if (m->qty == 0) {
                    fifo.erase(m);
                    index_.erase(m->id);
                    pool_.destroy(m);
                }
            }
            if (fifo.empty()) tree.erase(lv);
        }
    }
    void rest(OrderId id, Side s, Price p, Qty q) {
        Node* o = pool_.create();
        o->id = id; o->price = p; o->qty = q; o->side = s;
        o->level = s == Side::Buy ? &bids_[p] : &asks_[p];
        o->level->orders.push_back(o);
        index_.emplace(id, o);
    }
    void remove(Node* o) {
        o->level->orders.erase(o);
        if (o->level->orders.empty()) {
            if (o->side == Side::Buy) bids_.erase(o->price); else asks_.erase(o->price);
        }
        index_.erase(o->id);
        pool_.destroy(o);
    }

    ObjectPool<Node>                         pool_;
    std::map<Price, Level, std::greater<>>   bids_;
    std::map<Price, Level>                   asks_;
    std::unordered_map<OrderId, Node*>       index_;
    OrderId                                  next_id_ = 1;
    TradeHash                                trades_;
};

// 2. ListMapBook: the textbook design. std::map of std::list, plus an id ->
//    iterator index so a cancel does not have to scan its price level.
class ListMapBook {
    struct Node { OrderId id; Side side; Price price; Qty qty; };
    using Fifo = std::list<Node>;

public:
    explicit ListMapBook(std::size_t expected) { index_.reserve(expected); }

    void submit(const NewOrder& r) {
        const OrderId id = next_id_++;
        const bool market = r.type == OrderType::Market;
        Qty q = r.qty;
        run(id, r.side, market, r.price, q);
        if (q && !market && r.tif == TimeInForce::GTC) rest({id, r.side, r.price, q});
    }
    void cancel(OrderId id) {
        if (auto it = index_.find(id); it != index_.end()) remove(it);
    }
    void replace(OrderId id, Price p, Qty q) {
        auto it = index_.find(id);
        if (it == index_.end()) return;
        Node& o = *it->second;
        if (p == o.price && q <= o.qty) { o.qty = q; return; }
        const Side s = o.side;
        remove(it);
        run(id, s, false, p, q);
        if (q) rest({id, s, p, q});
    }
    [[nodiscard]] TradeHash trades() const { return trades_; }

private:
    using Index = std::unordered_map<OrderId, Fifo::iterator>;

    void run(OrderId id, Side s, bool market, Price limit, Qty& q) {
        if (s == Side::Buy) match(asks_, id, q, [&](Price p) { return market || p <= limit; });
        else match(bids_, id, q, [&](Price p) { return market || p >= limit; });
    }
    template <class Tree, class Crosses>
    void match(Tree& tree, OrderId taker, Qty& q, Crosses crosses) {
        while (q && !tree.empty()) {
            auto lv = tree.begin();
            if (!crosses(lv->first)) break;
            Fifo& fifo = lv->second;
            while (q && !fifo.empty()) {
                Node& m = fifo.front();
                const Qty f = std::min(q, m.qty);
                trades_.add(m.id, taker, lv->first, f);
                m.qty -= f;
                q -= f;
                if (m.qty == 0) {
                    index_.erase(m.id);
                    fifo.pop_front();
                }
            }
            if (fifo.empty()) tree.erase(lv);
        }
    }
    void rest(const Node& n) {
        Fifo& fifo = n.side == Side::Buy ? bids_[n.price] : asks_[n.price];
        fifo.push_back(n);
        index_.emplace(n.id, std::prev(fifo.end()));
    }
    template <class Tree>
    static void erase_from(Tree& tree, Fifo::iterator o) {
        auto lv = tree.find(o->price);
        lv->second.erase(o);
        if (lv->second.empty()) tree.erase(lv);
    }
    void remove(Index::iterator it) {
        const Fifo::iterator o = it->second;
        index_.erase(it);
        if (o->side == Side::Buy) erase_from(bids_, o); else erase_from(asks_, o);
    }

    std::map<Price, Fifo, std::greater<>> bids_;
    std::map<Price, Fifo>                 asks_;
    Index                                 index_;
    OrderId                               next_id_ = 1;
    TradeHash                             trades_;
};

// 3. ScanCancelBook: the test oracle. std::map of std::list; a cancel scans its level.
class ScanCancelBook {
public:
    explicit ScanCancelBook(std::size_t expected) : book_(1, 200'000) { book_.trades.reserve(expected * 4); }
    void submit(const NewOrder& r) { book_.submit(r); }
    void cancel(OrderId id) { book_.cancel(id, kAdminOwner); }
    void replace(OrderId id, Price p, Qty q) { book_.replace(id, kAdminOwner, p, q); }
    [[nodiscard]] TradeHash trades() const {
        TradeHash h;
        for (const auto& t : book_.trades) h.add(t.maker, t.taker, t.price, t.qty);
        return h;
    }

private:
    ref::ReferenceBook book_;
};

// 4. VectorBook: the most basic design. One vector per side in arrival order;
//    finding the best price, or an order by id, scans everything.
class VectorBook {
    struct Node { OrderId id; Price price; Qty qty; };

public:
    explicit VectorBook(std::size_t expected) { for (auto& v : side_) v.reserve(expected); }

    void submit(const NewOrder& r) {
        const OrderId id = next_id_++;
        const bool market = r.type == OrderType::Market;
        Qty q = r.qty;
        match(id, r.side, market, r.price, q);
        if (q && !market && r.tif == TimeInForce::GTC) mine(r.side).push_back({id, r.price, q});
    }
    void cancel(OrderId id) {
        for (auto& v : side_)
            if (auto it = find(v, id); it != v.end()) { v.erase(it); return; }
    }
    void replace(OrderId id, Price p, Qty q) {
        for (Side s : {Side::Buy, Side::Sell}) {
            auto& v = mine(s);
            auto it = find(v, id);
            if (it == v.end()) continue;
            if (p == it->price && q <= it->qty) { it->qty = q; return; }
            v.erase(it);
            match(id, s, false, p, q);
            if (q) v.push_back({id, p, q});
            return;
        }
    }
    [[nodiscard]] TradeHash trades() const { return trades_; }

private:
    std::vector<Node>& mine(Side s) { return side_[static_cast<std::size_t>(s)]; }
    static std::vector<Node>::iterator find(std::vector<Node>& v, OrderId id) {
        return std::find_if(v.begin(), v.end(), [&](const Node& n) { return n.id == id; });
    }
    void match(OrderId taker, Side s, bool market, Price limit, Qty& q) {
        auto& v = mine(opposite(s));
        const bool buy = s == Side::Buy;
        while (q && !v.empty()) {
            // min_element returns the first (oldest) of equal prices: time priority.
            auto best = std::min_element(v.begin(), v.end(), [&](const Node& a, const Node& b) {
                return buy ? a.price < b.price : a.price > b.price;
            });
            if (!market && (buy ? best->price > limit : best->price < limit)) break;
            const Qty f = std::min(q, best->qty);
            trades_.add(best->id, taker, best->price, f);
            best->qty -= f;
            q -= f;
            if (best->qty == 0) v.erase(best);
        }
    }

    std::vector<Node> side_[2];
    OrderId           next_id_ = 1;
    TradeHash         trades_;
};

}  // namespace baseline
