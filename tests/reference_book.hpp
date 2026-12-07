// A deliberately simple (and slow) order book used as an oracle in tests.
// std::map of price -> std::list FIFO. Same semantics as lob::OrderBook.
#pragma once

#include <functional>
#include <list>
#include <map>
#include <unordered_map>
#include <vector>

#include "lob/order_book.hpp"

namespace ref {

using namespace lob;

struct RefTrade {
    OrderId maker, taker;
    Price   price;
    Qty     qty;
    bool operator==(const RefTrade&) const = default;
};

struct RefOrder {
    OrderId id;
    OwnerId owner;
    Qty     qty;
};

class ReferenceBook {
public:
    ReferenceBook(Price minp, Price maxp) : minp_(minp), maxp_(maxp) {}

    std::vector<RefTrade> trades;

    OrderId submit(const NewOrder& r) {
        if (!valid(r.side) || r.qty == 0) return 0;
        if (r.type == OrderType::Limit && (r.price < minp_ || r.price > maxp_)) return 0;
        const OrderId id = next_id_++;
        const Price limit = r.type == OrderType::Limit ? r.price : (r.side == Side::Buy ? maxp_ : minp_);
        TimeInForce tif = r.tif;
        if (r.type == OrderType::Market && tif == TimeInForce::GTC) tif = TimeInForce::IOC;

        if (tif == TimeInForce::FOK && available(r.side, limit) < r.qty) return id;
        Qty left = match(r.side, id, limit, r.qty);
        if (left > 0 && r.type == OrderType::Limit && tif == TimeInForce::GTC) rest(r.side, r.price, {id, r.owner, left});
        return id;
    }

    bool cancel(OrderId id, OwnerId requester) {
        auto it = where_.find(id);
        if (it == where_.end()) return false;
        auto [side, price] = it->second;
        auto& q = side == Side::Buy ? bids_[price] : asks_[price];
        for (auto o = q.begin(); o != q.end(); ++o) {
            if (o->id == id) {
                if (requester != kAdminOwner && o->owner != requester) return false;
                q.erase(o);
                break;
            }
        }
        cleanup(side, price);
        where_.erase(id);
        return true;
    }

    bool replace(OrderId id, OwnerId requester, Price np, Qty nq) {
        auto it = where_.find(id);
        if (it == where_.end()) return false;
        auto [side, price] = it->second;
        auto& q = side == Side::Buy ? bids_[price] : asks_[price];
        auto o = q.begin();
        while (o->id != id) ++o;
        if (requester != kAdminOwner && o->owner != requester) return false;
        if (nq == 0 || np < minp_ || np > maxp_) return false;
        if (np == price && nq <= o->qty) {
            o->qty = nq;
            return true;
        }
        const OwnerId owner = o->owner;
        q.erase(o);
        cleanup(side, price);
        where_.erase(id);
        Qty left = match(side, id, np, nq);
        if (left > 0) rest(side, np, {id, owner, left});
        return true;
    }

    std::vector<LevelInfo> depth(Side s) const {
        std::vector<LevelInfo> out;
        auto emit = [&](const auto& book) {
            for (const auto& [p, q] : book) {
                std::uint64_t t = 0;
                for (auto& o : q) t += o.qty;
                out.push_back({p, t, static_cast<std::uint32_t>(q.size())});
            }
        };
        if (s == Side::Buy) emit(bids_); else emit(asks_);
        return out;
    }

    std::size_t order_count() const { return where_.size(); }

private:
    template <class Book>
    static std::uint64_t sum_crossing(const Book& book, auto crosses) {
        std::uint64_t a = 0;
        for (const auto& [p, q] : book) {
            if (!crosses(p)) break;
            for (auto& o : q) a += o.qty;
        }
        return a;
    }

    std::uint64_t available(Side taker, Price limit) const {
        if (taker == Side::Buy) return sum_crossing(asks_, [&](Price p) { return p <= limit; });
        return sum_crossing(bids_, [&](Price p) { return p >= limit; });
    }

    template <class Book>
    Qty match_book(Book& book, OrderId taker, Qty qty, auto crosses) {
        while (qty > 0 && !book.empty()) {
            auto lvl = book.begin();
            if (!crosses(lvl->first)) break;
            auto& q = lvl->second;
            while (qty > 0 && !q.empty()) {
                RefOrder& m = q.front();
                Qty f = std::min(qty, m.qty);
                trades.push_back({m.id, taker, lvl->first, f});
                m.qty -= f;
                qty -= f;
                if (m.qty == 0) {
                    where_.erase(m.id);
                    q.pop_front();
                }
            }
            if (q.empty()) book.erase(lvl);
        }
        return qty;
    }

    Qty match(Side side, OrderId id, Price limit, Qty qty) {
        if (side == Side::Buy) return match_book(asks_, id, qty, [&](Price p) { return p <= limit; });
        return match_book(bids_, id, qty, [&](Price p) { return p >= limit; });
    }

    void rest(Side s, Price p, RefOrder o) {
        (s == Side::Buy ? bids_[p] : asks_[p]).push_back(o);
        where_[o.id] = {s, p};
    }

    void cleanup(Side s, Price p) {
        if (s == Side::Buy) { if (bids_[p].empty()) bids_.erase(p); }
        else if (asks_[p].empty()) asks_.erase(p);
    }

    Price minp_, maxp_;
    OrderId next_id_ = 1;
    std::map<Price, std::list<RefOrder>, std::greater<>> bids_;
    std::map<Price, std::list<RefOrder>>                 asks_;
    std::unordered_map<OrderId, std::pair<Side, Price>>  where_;
};

}  // namespace ref
