// Unit, property and allocation tests for the order book.
#include "alloc_counter.hpp"
#include "test_framework.hpp"

#include <algorithm>
#include <cstring>
#include <random>
#include <set>
#include <unordered_map>

#include "lob/flat_map.hpp"
#include "lob/level_bitmap.hpp"
#include "lob/object_pool.hpp"
#include "lob/order_book.hpp"
#include "reference_book.hpp"

using namespace lob;

namespace {

// Records every callback so tests can assert on the exact event stream.
struct Recorder {
    struct Cancel { OrderId id; Qty qty; CancelReason why; };
    struct Reject { OwnerId owner; std::uint64_t tag; OrderId id; RejectReason why; };
    struct Replace { OrderId id; Price old_price, new_price; Qty old_qty, new_qty; };
    struct Level { Side side; Price price; std::uint64_t qty; std::uint32_t count; };

    std::vector<OrderId> accepts;
    std::vector<Reject>  rejects;
    std::vector<Trade>   trades;
    std::vector<Cancel>  cancels;
    std::vector<Replace> replaces;
    std::vector<Level>   levels;

    void on_accept(const Order& o) { accepts.push_back(o.id); }
    void on_reject(OwnerId ow, std::uint64_t tag, OrderId id, RejectReason r) { rejects.push_back({ow, tag, id, r}); }
    void on_trade(const Trade& t) { trades.push_back(t); }
    void on_cancel(const Order& o, Qty q, CancelReason r) { cancels.push_back({o.id, q, r}); }
    void on_replace(const Order& o, Price op, Qty oq) { replaces.push_back({o.id, op, o.price, oq, o.qty}); }
    void on_level(Side s, Price p, std::uint64_t q, std::uint32_t c) { levels.push_back({s, p, q, c}); }

    void clear() { *this = Recorder{}; }
};

// Counts events without storing them (no allocation).
struct Counter {
    std::uint64_t accepts = 0, rejects = 0, trades = 0, cancels = 0, replaces = 0, levels = 0;
    void on_accept(const Order&) { ++accepts; }
    void on_reject(OwnerId, std::uint64_t, OrderId, RejectReason) { ++rejects; }
    void on_trade(const Trade&) { ++trades; }
    void on_cancel(const Order&, Qty, CancelReason) { ++cancels; }
    void on_replace(const Order&, Price, Qty) { ++replaces; }
    void on_level(Side, Price, std::uint64_t, std::uint32_t) { ++levels; }
};

BookConfig small_cfg() {
    BookConfig c;
    c.min_price = 1;
    c.max_price = 1000;
    c.expected_orders = 1024;
    return c;
}

NewOrder limit(Side s, Price p, Qty q, OwnerId owner = 1, TimeInForce tif = TimeInForce::GTC) {
    NewOrder r;
    r.owner = owner;
    r.side = s;
    r.type = OrderType::Limit;
    r.tif = tif;
    r.price = p;
    r.qty = q;
    return r;
}

NewOrder market(Side s, Qty q, OwnerId owner = 1, TimeInForce tif = TimeInForce::IOC) {
    NewOrder r;
    r.owner = owner;
    r.side = s;
    r.type = OrderType::Market;
    r.tif = tif;
    r.qty = q;
    return r;
}

std::vector<OrderId> queue_at(const OrderBook<Recorder>& b, Side s, Price p) {
    std::vector<OrderId> ids;
    b.for_each_order_at(s, p, [&](const Order& o) { ids.push_back(o.id); });
    return ids;
}

}  // namespace

// ---------------------------------------------------------------- data structures

TEST("bitmap: find_next / find_prev agree with a naive scan") {
    std::mt19937_64 rng(7);
    for (std::size_t n : {1u, 63u, 64u, 65u, 4095u, 4096u, 4097u, 300'001u}) {
        LevelBitmap bm(n);
        std::vector<bool> naive(n, false);
        for (int step = 0; step < 4000; ++step) {
            std::size_t i = rng() % n;
            if (rng() % 3) { bm.set(i); naive[i] = true; }
            else { bm.clear(i); naive[i] = false; }
            std::size_t q = rng() % (n + 2);
            std::size_t want_next = LevelBitmap::npos, want_prev = LevelBitmap::npos;
            for (std::size_t k = q; k < n; ++k) if (naive[k]) { want_next = k; break; }
            for (std::size_t k = std::min(q, n - 1) + 1; k-- > 0;) if (naive[k]) { want_prev = k; break; }
            if (bm.find_next(q) != want_next || bm.find_prev(q) != want_prev) {
                CHECK(false);
                return;
            }
        }
    }
    CHECK(true);
}

TEST("flat map: randomized insert/find/erase vs std::unordered_map") {
    std::mt19937_64 rng(11);
    U64FlatMap<std::uint64_t> m(8);
    std::unordered_map<std::uint64_t, std::uint64_t> ref;
    for (int i = 0; i < 200'000; ++i) {
        std::uint64_t k = 1 + rng() % 5000;  // small key space -> lots of collisions & deletes
        switch (rng() % 3) {
            case 0: CHECK_EQ(m.insert(k, i), ref.insert_or_assign(k, i).second); break;
            case 1: CHECK_EQ(m.erase(k), ref.erase(k) == 1); break;
            default: {
                auto* v = m.find(k);
                auto it = ref.find(k);
                CHECK_EQ(v != nullptr, it != ref.end());
                if (v && it != ref.end()) CHECK_EQ(*v, it->second);
            }
        }
    }
    CHECK_EQ(m.size(), ref.size());
}

TEST("object pool: recycles slots and only grows when exhausted") {
    ObjectPool<Order> pool(4, 4);
    std::vector<Order*> v;
    for (int i = 0; i < 4; ++i) v.push_back(pool.create());
    CHECK_EQ(pool.growths(), 0u);
    Order* a = v.back();
    pool.destroy(a);
    v.pop_back();
    Order* b = pool.create();
    CHECK(a == b);  // LIFO free list reuses the hot slot
    v.push_back(b);
    v.push_back(pool.create());  // 5th live object -> grow
    CHECK_EQ(pool.growths(), 1u);
    CHECK_EQ(pool.capacity(), 8u);
    CHECK_EQ(pool.in_use(), 5u);
    for (auto* o : v) pool.destroy(o);
    CHECK_EQ(pool.in_use(), 0u);
}

// ----------------------------------------------------------------- order book

TEST("limit orders rest and set best bid / ask") {
    Recorder r;
    OrderBook<Recorder> b(small_cfg(), r);
    CHECK(!b.best_bid() && !b.best_ask());
    b.submit(limit(Side::Buy, 100, 10));
    b.submit(limit(Side::Buy, 101, 5));
    b.submit(limit(Side::Sell, 105, 7));
    b.submit(limit(Side::Sell, 104, 3));
    CHECK_EQ(*b.best_bid(), 101);
    CHECK_EQ(*b.best_ask(), 104);
    CHECK_EQ(b.order_count(), 4u);
    CHECK(r.trades.empty());
    CHECK_EQ(b.level(Side::Buy, 100).qty, 10u);
    CHECK(b.check_invariants() == nullptr);
}

TEST("price priority: better prices fill first, at the maker's price") {
    Recorder r;
    OrderBook<Recorder> b(small_cfg(), r);
    OrderId a1 = b.submit(limit(Side::Sell, 103, 5));
    OrderId a2 = b.submit(limit(Side::Sell, 101, 5));
    OrderId a3 = b.submit(limit(Side::Sell, 102, 5));
    b.submit(limit(Side::Buy, 103, 12));
    REQUIRE(r.trades.size() == 3);
    CHECK_EQ(r.trades[0].maker_id, a2); CHECK_EQ(r.trades[0].price, 101);
    CHECK_EQ(r.trades[1].maker_id, a3); CHECK_EQ(r.trades[1].price, 102);
    CHECK_EQ(r.trades[2].maker_id, a1); CHECK_EQ(r.trades[2].price, 103);
    CHECK_EQ(r.trades[2].qty, 2u);
    CHECK_EQ(r.trades[2].maker_leaves, 3u);
    CHECK_EQ(*b.best_ask(), 103);
    CHECK(!b.best_bid());
    CHECK(b.check_invariants() == nullptr);
}

TEST("time priority: FIFO within a price level") {
    Recorder r;
    OrderBook<Recorder> b(small_cfg(), r);
    OrderId x = b.submit(limit(Side::Buy, 100, 4, 1));
    OrderId y = b.submit(limit(Side::Buy, 100, 4, 2));
    OrderId z = b.submit(limit(Side::Buy, 100, 4, 3));
    CHECK(queue_at(b, Side::Buy, 100) == (std::vector<OrderId>{x, y, z}));
    b.submit(limit(Side::Sell, 100, 6, 9));
    REQUIRE(r.trades.size() == 2);
    CHECK_EQ(r.trades[0].maker_id, x); CHECK_EQ(r.trades[0].qty, 4u);
    CHECK_EQ(r.trades[1].maker_id, y); CHECK_EQ(r.trades[1].qty, 2u);
    CHECK_EQ(r.trades[1].aggressor == Side::Sell, true);
    // y keeps its place at the front with 2 left
    CHECK(queue_at(b, Side::Buy, 100) == (std::vector<OrderId>{y, z}));
    CHECK_EQ(b.find(y)->qty, 2u);
    CHECK_EQ(b.find(y)->filled, 2u);
    CHECK_EQ(b.level(Side::Buy, 100).qty, 6u);
    CHECK(b.check_invariants() == nullptr);
}

TEST("aggressive limit partially fills then rests the remainder") {
    Recorder r;
    OrderBook<Recorder> b(small_cfg(), r);
    b.submit(limit(Side::Sell, 100, 5));
    OrderId t = b.submit(limit(Side::Buy, 101, 8));
    REQUIRE(r.trades.size() == 1);
    CHECK_EQ(r.trades[0].price, 100);
    CHECK_EQ(r.trades[0].taker_leaves, 3u);
    CHECK_EQ(*b.best_bid(), 101);
    CHECK_EQ(b.find(t)->qty, 3u);
    CHECK(!b.best_ask());
    CHECK(b.check_invariants() == nullptr);
}

TEST("market order sweeps levels and never rests") {
    Recorder r;
    OrderBook<Recorder> b(small_cfg(), r);
    b.submit(limit(Side::Sell, 100, 5));
    b.submit(limit(Side::Sell, 110, 5));
    b.submit(limit(Side::Sell, 900, 5));
    OrderId m = b.submit(market(Side::Buy, 12));
    REQUIRE(r.trades.size() == 3);
    CHECK_EQ(r.trades[2].price, 900);
    CHECK_EQ(r.trades[2].qty, 2u);
    CHECK(b.find(m) == nullptr);
    CHECK(r.cancels.empty());
    // remainder against an empty side is cancelled, not rested
    r.clear();
    OrderId m2 = b.submit(market(Side::Buy, 10));
    REQUIRE(r.trades.size() == 1);
    REQUIRE(r.cancels.size() == 1);
    CHECK_EQ(r.cancels[0].id, m2);
    CHECK_EQ(r.cancels[0].qty, 7u);
    CHECK(r.cancels[0].why == CancelReason::IocRemainder);
    CHECK_EQ(b.order_count(), 0u);
    CHECK(b.check_invariants() == nullptr);
}

TEST("market order on an empty book is accepted then cancelled") {
    Recorder r;
    OrderBook<Recorder> b(small_cfg(), r);
    OrderId m = b.submit(market(Side::Sell, 5, 1, TimeInForce::GTC));
    CHECK(m != kInvalidOrderId);
    CHECK_EQ(r.accepts.size(), 1u);
    REQUIRE(r.cancels.size() == 1);
    CHECK_EQ(r.cancels[0].qty, 5u);
    CHECK_EQ(b.order_count(), 0u);
}

TEST("IOC limit: fills what crosses, cancels the rest") {
    Recorder r;
    OrderBook<Recorder> b(small_cfg(), r);
    b.submit(limit(Side::Sell, 100, 3));
    b.submit(limit(Side::Sell, 102, 3));
    OrderId t = b.submit(limit(Side::Buy, 101, 10, 1, TimeInForce::IOC));
    REQUIRE(r.trades.size() == 1);
    REQUIRE(r.cancels.size() == 1);
    CHECK_EQ(r.cancels[0].id, t);
    CHECK_EQ(r.cancels[0].qty, 7u);
    CHECK(!b.best_bid());
    CHECK_EQ(*b.best_ask(), 102);
}

TEST("FOK: killed when not fully fillable, filled when it is") {
    Recorder r;
    OrderBook<Recorder> b(small_cfg(), r);
    b.submit(limit(Side::Sell, 100, 3));
    b.submit(limit(Side::Sell, 101, 3));
    b.submit(limit(Side::Sell, 105, 3));
    OrderId k = b.submit(limit(Side::Buy, 101, 7, 1, TimeInForce::FOK));
    CHECK(r.trades.empty());
    REQUIRE(r.cancels.size() == 1);
    CHECK(r.cancels[0].id == k && r.cancels[0].why == CancelReason::FokKill);
    CHECK_EQ(b.level(Side::Sell, 100).qty, 3u);  // book untouched

    r.clear();
    b.submit(limit(Side::Buy, 101, 6, 1, TimeInForce::FOK));
    CHECK_EQ(r.trades.size(), 2u);
    CHECK(r.cancels.empty());
    CHECK_EQ(*b.best_ask(), 105);
    CHECK(b.check_invariants() == nullptr);
}

TEST("cancel: O(1) removal from the middle of a queue, best price updates") {
    Recorder r;
    OrderBook<Recorder> b(small_cfg(), r);
    OrderId a = b.submit(limit(Side::Buy, 100, 1));
    OrderId m = b.submit(limit(Side::Buy, 100, 2));
    OrderId z = b.submit(limit(Side::Buy, 100, 3));
    OrderId top = b.submit(limit(Side::Buy, 105, 4));
    CHECK(b.cancel(m, 1));
    CHECK(queue_at(b, Side::Buy, 100) == (std::vector<OrderId>{a, z}));
    CHECK_EQ(b.level(Side::Buy, 100).qty, 4u);
    CHECK_EQ(*b.best_bid(), 105);
    CHECK(b.cancel(top, 1));
    CHECK_EQ(*b.best_bid(), 100);  // next best found via bitmap
    CHECK(!b.cancel(top, 1));      // already gone
    REQUIRE(!r.rejects.empty());
    CHECK(r.rejects.back().why == RejectReason::UnknownOrder);
    CHECK(b.cancel(a, 1) && b.cancel(z, 1));
    CHECK(!b.best_bid());
    CHECK_EQ(b.order_count(), 0u);
    CHECK(b.check_invariants() == nullptr);
}

TEST("cancel / replace by a non-owner is rejected") {
    Recorder r;
    OrderBook<Recorder> b(small_cfg(), r);
    OrderId a = b.submit(limit(Side::Buy, 100, 1, /*owner*/ 7));
    CHECK(!b.cancel(a, 8));
    CHECK(!b.replace(a, 8, 101, 1));
    CHECK(r.rejects.size() == 2 && r.rejects[0].why == RejectReason::NotOwner);
    CHECK(b.find(a) != nullptr);
    CHECK(b.cancel(a, kAdminOwner));
}

TEST("replace: reducing qty at the same price keeps queue priority") {
    Recorder r;
    OrderBook<Recorder> b(small_cfg(), r);
    OrderId x = b.submit(limit(Side::Sell, 200, 10));
    OrderId y = b.submit(limit(Side::Sell, 200, 10));
    CHECK(b.replace(x, 1, 200, 4));
    CHECK(queue_at(b, Side::Sell, 200) == (std::vector<OrderId>{x, y}));
    CHECK_EQ(b.level(Side::Sell, 200).qty, 14u);
    REQUIRE(r.replaces.size() == 1);
    CHECK_EQ(r.replaces[0].old_qty, 10u);
    CHECK_EQ(r.replaces[0].new_qty, 4u);
    CHECK(b.check_invariants() == nullptr);
}

TEST("replace: increasing qty loses priority (moves to back, same id)") {
    Recorder r;
    OrderBook<Recorder> b(small_cfg(), r);
    OrderId x = b.submit(limit(Side::Sell, 200, 10));
    OrderId y = b.submit(limit(Side::Sell, 200, 10));
    CHECK(b.replace(x, 1, 200, 11));
    CHECK(queue_at(b, Side::Sell, 200) == (std::vector<OrderId>{y, x}));
    CHECK_EQ(b.level(Side::Sell, 200).qty, 21u);
    CHECK(b.check_invariants() == nullptr);
}

TEST("replace: price change moves the order and may trade immediately") {
    Recorder r;
    OrderBook<Recorder> b(small_cfg(), r);
    OrderId bid = b.submit(limit(Side::Buy, 100, 5));
    OrderId ask = b.submit(limit(Side::Sell, 110, 8));
    CHECK(b.replace(bid, 1, 105, 5));  // move up, still passive
    CHECK_EQ(*b.best_bid(), 105);
    CHECK_EQ(b.level(Side::Buy, 100).count, 0u);
    CHECK(r.trades.empty());
    CHECK(b.replace(bid, 1, 112, 5));  // now crosses the ask
    REQUIRE(r.trades.size() == 1);
    CHECK_EQ(r.trades[0].taker_id, bid);
    CHECK_EQ(r.trades[0].maker_id, ask);
    CHECK_EQ(r.trades[0].price, 110);
    CHECK(b.find(bid) == nullptr);  // fully filled
    CHECK_EQ(b.find(ask)->qty, 3u);
    CHECK(!b.replace(ask, 1, 0, 3));  // invalid price
    CHECK(!b.replace(ask, 1, 110, 0));  // invalid qty
    CHECK(b.check_invariants() == nullptr);
}

TEST("validation rejects bad requests without consuming order ids") {
    Recorder r;
    OrderBook<Recorder> b(small_cfg(), r);
    CHECK_EQ(b.submit(limit(Side::Buy, 100, 0)), kInvalidOrderId);
    CHECK_EQ(b.submit(limit(Side::Buy, 0, 5)), kInvalidOrderId);
    CHECK_EQ(b.submit(limit(Side::Buy, 1001, 5)), kInvalidOrderId);
    NewOrder bad = limit(Side::Buy, 100, 5);
    bad.side = static_cast<Side>(9);
    CHECK_EQ(b.submit(bad), kInvalidOrderId);
    bad = limit(Side::Buy, 100, 5);
    bad.tif = static_cast<TimeInForce>(9);
    CHECK_EQ(b.submit(bad), kInvalidOrderId);
    CHECK_EQ(r.rejects.size(), 5u);
    CHECK(r.rejects[0].why == RejectReason::InvalidQty);
    CHECK(r.rejects[1].why == RejectReason::InvalidPrice);
    CHECK_EQ(b.submit(limit(Side::Buy, 1000, 5)), 1u);  // boundary price ok, first id
}

TEST("cancel_all removes only the owner's orders") {
    Recorder r;
    OrderBook<Recorder> b(small_cfg(), r);
    for (int i = 0; i < 10; ++i) b.submit(limit(Side::Buy, 100 + i, 1, i % 2 ? 1 : 2));
    CHECK_EQ(b.cancel_all(1), 5u);
    CHECK_EQ(b.order_count(), 5u);
    b.for_each_level(Side::Buy, 100, [&](const LevelInfo& li) { CHECK(li.price % 2 == 0); });
    CHECK(b.check_invariants() == nullptr);
}

TEST("level events report aggregated qty/count after each change") {
    Recorder r;
    OrderBook<Recorder> b(small_cfg(), r);
    b.submit(limit(Side::Sell, 50, 5));
    b.submit(limit(Side::Sell, 50, 5));
    r.clear();
    b.submit(market(Side::Buy, 7));
    REQUIRE(r.levels.size() == 1);  // one update per level touched by the sweep
    CHECK(r.levels[0].side == Side::Sell);
    CHECK_EQ(r.levels[0].qty, 3u);
    CHECK_EQ(r.levels[0].count, 1u);
}

TEST("depth iteration walks levels best-first") {
    Recorder r;
    OrderBook<Recorder> b(small_cfg(), r);
    for (Price p : {10, 500, 7, 599, 64, 65, 128}) b.submit(limit(Side::Buy, p, 1));
    for (Price p : {1000, 600, 601, 700}) b.submit(limit(Side::Sell, p, 1));
    auto bids = b.depth(Side::Buy, 100);
    auto asks = b.depth(Side::Sell, 2);
    std::vector<Price> bp, ap;
    for (auto& l : bids) bp.push_back(l.price);
    for (auto& l : asks) ap.push_back(l.price);
    CHECK(r.trades.empty());
    CHECK(bp == (std::vector<Price>{599, 500, 128, 65, 64, 10, 7}));
    CHECK(ap == (std::vector<Price>{600, 601}));
}

// ------------------------------------------------- randomized differential test

TEST("differential: random flow matches the reference book exactly") {
    struct TradeLog {
        std::vector<ref::RefTrade> trades;
        void on_accept(const Order&) {}
        void on_reject(OwnerId, std::uint64_t, OrderId, RejectReason) {}
        void on_trade(const Trade& t) { trades.push_back({t.maker_id, t.taker_id, t.price, t.qty}); }
        void on_cancel(const Order&, Qty, CancelReason) {}
        void on_replace(const Order&, Price, Qty) {}
        void on_level(Side, Price, std::uint64_t, std::uint32_t) {}
    };

    for (std::uint64_t seed : {1ull, 2ull, 3ull, 42ull}) {
        BookConfig cfg;
        cfg.min_price = 1;
        cfg.max_price = 300;
        cfg.expected_orders = 64;  // deliberately small: exercises pool growth + rehash
        TradeLog log;
        OrderBook<TradeLog> book(cfg, log);
        ref::ReferenceBook model(cfg.min_price, cfg.max_price);
        std::mt19937_64 rng(seed);
        std::vector<OrderId> ids;
        bool ok = true;

        for (int step = 0; step < 20'000 && ok; ++step) {
            const int op = static_cast<int>(rng() % 100);
            const OwnerId owner = 1 + static_cast<OwnerId>(rng() % 3);
            if (op < 60) {
                NewOrder r;
                r.owner = owner;
                r.side = rng() % 2 ? Side::Buy : Side::Sell;
                r.type = rng() % 12 == 0 ? OrderType::Market : OrderType::Limit;
                r.tif = static_cast<TimeInForce>(rng() % 10 < 7 ? 0 : 1 + rng() % 2);
                r.price = static_cast<Price>(rng() % 320);  // some out of range
                r.qty = static_cast<Qty>(rng() % 25);       // some zero
                OrderId a = book.submit(r);
                OrderId b = model.submit(r);
                if (a != b) { ok = false; break; }
                if (a) ids.push_back(a);
            } else if (op < 85 && !ids.empty()) {
                OrderId id = ids[rng() % ids.size()];
                OwnerId who = rng() % 10 == 0 ? kAdminOwner : owner;
                ok = book.cancel(id, who) == model.cancel(id, who);
            } else if (!ids.empty()) {
                OrderId id = ids[rng() % ids.size()];
                Price np = static_cast<Price>(rng() % 310);
                Qty nq = static_cast<Qty>(rng() % 30);
                if (const Order* o = book.find(id); o && rng() % 2) np = o->price;  // exercise in-place path
                ok = book.replace(id, owner, np, nq) == model.replace(id, owner, np, nq);
            }
            if (log.trades != model.trades) ok = false;
            if (step % 97 == 0) {
                for (Side s : {Side::Buy, Side::Sell}) {
                    auto x = book.depth(s, 1'000'000);
                    auto y = model.depth(s);
                    if (x.size() != y.size()) { ok = false; break; }
                    for (std::size_t i = 0; i < x.size(); ++i)
                        if (x[i].price != y[i].price || x[i].qty != y[i].qty || x[i].count != y[i].count) ok = false;
                }
                if (const char* err = book.check_invariants()) {
                    std::printf("  invariant violated: %s\n", err);
                    ok = false;
                }
            }
            if (book.order_count() != model.order_count()) ok = false;
            if (!ok) std::printf("  diverged at seed %llu step %d\n", static_cast<unsigned long long>(seed), step);
        }
        CHECK(ok);
        CHECK(log.trades.size() > 1000);  // the flow actually traded
    }
}

// ------------------------------------------------------- allocation discipline

TEST("hot path performs zero heap allocations once warmed up") {
    BookConfig cfg;
    cfg.min_price = 1;
    cfg.max_price = 20'000;
    cfg.expected_orders = 1 << 16;
    Counter c;
    OrderBook<Counter> book(cfg, c);
    std::mt19937_64 rng(99);

    std::vector<OrderId> live;
    live.reserve(1 << 20);

    auto step = [&] {
        const int op = static_cast<int>(rng() % 100);
        if (op < 65) {
            NewOrder r;
            r.owner = 1;
            r.side = rng() % 2 ? Side::Buy : Side::Sell;
            r.type = rng() % 20 == 0 ? OrderType::Market : OrderType::Limit;
            r.tif = rng() % 10 == 0 ? TimeInForce::IOC : TimeInForce::GTC;
            r.price = 10'000 + static_cast<Price>(rng() % 200) - 100;
            r.qty = 1 + static_cast<Qty>(rng() % 100);
            if (OrderId id = book.submit(r)) live.push_back(id);
        } else if (op < 92 && !live.empty()) {
            std::size_t k = rng() % live.size();
            book.cancel(live[k], 1);
            live[k] = live.back();
            live.pop_back();
        } else if (!live.empty()) {
            book.replace(live[rng() % live.size()], 1, 10'000 + static_cast<Price>(rng() % 200) - 100,
                         1 + static_cast<Qty>(rng() % 100));
        }
    };

    for (int i = 0; i < 100'000; ++i) step();  // warm-up
    const std::size_t pool_before = book.pool_capacity();
    const std::size_t index_before = book.index_capacity();
    const std::size_t allocs_before = alloc_counter::count();
    for (int i = 0; i < 500'000; ++i) step();
    const std::size_t allocs = alloc_counter::count() - allocs_before;

    std::printf("  500k ops: %zu heap allocations, %llu trades, %zu resting\n", allocs,
                static_cast<unsigned long long>(c.trades), book.order_count());
    CHECK_EQ(allocs, 0u);
    CHECK_EQ(book.pool_capacity(), pool_before);
    CHECK_EQ(book.index_capacity(), index_before);
    CHECK(c.trades > 10'000);
    CHECK(book.check_invariants() == nullptr);
}

// Protocol / WebSocket tests live in test_protocol.cpp and self-register.
int main(int argc, char** argv) { return tf::run_all(argc > 1 ? argv[1] : nullptr); }
