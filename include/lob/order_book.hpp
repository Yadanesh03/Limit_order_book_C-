// Limit order book + matching engine with strict price-time priority.
//
// Data layout
//   * Price levels are tick-indexed: each side owns a flat array with one
//     PriceLevel per tick in [min_price, max_price]. Locating a level is a
//     subtraction, never a tree or hash lookup.
//   * Each PriceLevel is an intrusive FIFO of resting orders (time priority).
//   * A two-level occupancy bitmap per side finds the next best price in a
//     few instructions when the best level empties.
//   * OrderId -> Order* lives in an open-addressing hash map, and every order
//     carries a back-pointer to its level, so cancel/replace are O(1).
//   * Order objects come from a pre-sized slab pool: no heap allocation on the
//     matching hot path.
//
// The engine is single-threaded and deterministic. Every state change is
// reported synchronously to a Listener (static polymorphism, zero overhead
// with NullListener).
#pragma once

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <vector>

#include "flat_map.hpp"
#include "intrusive_list.hpp"
#include "level_bitmap.hpp"
#include "object_pool.hpp"
#include "types.hpp"

namespace lob {

struct PriceLevel;

struct Order {
    // Intrusive FIFO hooks + back-pointer: O(1) unlink on cancel.
    Order*      prev  = nullptr;
    Order*      next  = nullptr;
    PriceLevel* level = nullptr;

    OrderId       id     = 0;
    std::uint64_t tag    = 0;  // client correlation id
    std::uint64_t seq    = 0;  // priority sequence (monotonic; reset on priority loss)
    Price         price  = 0;  // 0 for market orders
    Qty           qty    = 0;  // leaves (open) quantity
    Qty           filled = 0;  // cumulative executed quantity
    OwnerId       owner  = 0;
    Side          side   = Side::Buy;
    OrderType     type   = OrderType::Limit;
    TimeInForce   tif    = TimeInForce::GTC;
};

struct PriceLevel {
    IntrusiveFifo<Order> orders;
    std::uint64_t        total_qty = 0;
    std::uint32_t        count     = 0;
};

struct LevelInfo {
    Price         price = 0;
    std::uint64_t qty   = 0;
    std::uint32_t count = 0;
};

struct BookConfig {
    Price       min_price       = 1;        // lowest valid price, in ticks
    Price       max_price       = 200'000;  // highest valid price, in ticks
    std::size_t expected_orders = 1 << 16;  // pre-sizes the pool and the id index
};

struct BookStats {
    std::uint64_t accepted = 0;
    std::uint64_t rejected = 0;
    std::uint64_t trades   = 0;
    std::uint64_t volume   = 0;
    std::uint64_t cancels  = 0;  // explicit + IOC/FOK/disconnect cancels
    std::uint64_t replaces = 0;
};

// Anything that wants to observe the book implements these callbacks.
template <class L>
concept BookListener = requires(L& l, const Order& o, const Trade& t) {
    l.on_accept(o);
    l.on_reject(OwnerId{}, std::uint64_t{}, OrderId{}, RejectReason{});
    l.on_trade(t);
    l.on_cancel(o, Qty{}, CancelReason{});
    l.on_replace(o, Price{}, Qty{});
    l.on_level(Side{}, Price{}, std::uint64_t{}, std::uint32_t{});
};

struct NullListener {
    void on_accept(const Order&) noexcept {}
    void on_reject(OwnerId, std::uint64_t, OrderId, RejectReason) noexcept {}
    void on_trade(const Trade&) noexcept {}
    void on_cancel(const Order&, Qty, CancelReason) noexcept {}
    void on_replace(const Order&, Price, Qty) noexcept {}
    void on_level(Side, Price, std::uint64_t, std::uint32_t) noexcept {}
};

// Requester id that may cancel/replace any order (admin / risk tooling).
inline constexpr OwnerId kAdminOwner = std::numeric_limits<OwnerId>::max();

template <BookListener Listener = NullListener>
class OrderBook {
    static constexpr std::size_t npos = LevelBitmap::npos;

    struct BookSide {
        explicit BookSide(std::size_t n) : levels(std::make_unique<PriceLevel[]>(n)), bitmap(n) {}
        std::unique_ptr<PriceLevel[]> levels;
        LevelBitmap                   bitmap;
        std::size_t                   best = npos;  // tick index of best level
    };

public:
    explicit OrderBook(const BookConfig& cfg, Listener& listener)
        : cfg_(validated(cfg)),
          nticks_(static_cast<std::size_t>(cfg_.max_price - cfg_.min_price + 1)),
          listener_(listener),
          bids_(nticks_),
          asks_(nticks_),
          pool_(cfg_.expected_orders),
          index_(cfg_.expected_orders) {}

    OrderBook(const OrderBook&) = delete;
    OrderBook& operator=(const OrderBook&) = delete;

    // ---------------------------------------------------------------- commands

    // Submit a new limit or market order. Returns the assigned order id, or
    // kInvalidOrderId if the request was rejected.
    OrderId submit(const NewOrder& r) {
        if (!valid(r.side)) return reject(r.owner, r.tag, 0, RejectReason::InvalidSide);
        if (r.type != OrderType::Limit && r.type != OrderType::Market)
            return reject(r.owner, r.tag, 0, RejectReason::InvalidType);
        if (r.tif != TimeInForce::GTC && r.tif != TimeInForce::IOC && r.tif != TimeInForce::FOK)
            return reject(r.owner, r.tag, 0, RejectReason::InvalidTif);
        if (r.qty == 0) return reject(r.owner, r.tag, 0, RejectReason::InvalidQty);
        if (r.type == OrderType::Limit && !in_range(r.price))
            return reject(r.owner, r.tag, 0, RejectReason::InvalidPrice);

        // The incoming order lives on the stack while it matches; it only takes
        // a pool slot if a remainder actually rests on the book.
        Order taker;
        taker.id    = next_order_id_++;
        taker.tag   = r.tag;
        taker.seq   = next_seq_++;
        taker.price = r.type == OrderType::Limit ? r.price : 0;
        taker.qty   = r.qty;
        taker.owner = r.owner;
        taker.side  = r.side;
        taker.type  = r.type;
        taker.tif   = r.type == OrderType::Market && r.tif == TimeInForce::GTC ? TimeInForce::IOC : r.tif;

        ++stats_.accepted;
        listener_.on_accept(taker);

        const Price limit = r.type == OrderType::Limit
                                ? r.price
                                : (r.side == Side::Buy ? cfg_.max_price : cfg_.min_price);

        if (taker.tif == TimeInForce::FOK && !fillable(taker.side, limit, taker.qty)) {
            kill(taker, CancelReason::FokKill);
            return taker.id;
        }

        match(taker, limit);

        if (taker.qty > 0) {
            if (taker.type == OrderType::Limit && taker.tif == TimeInForce::GTC) {
                Order* o = pool_.create(taker);
                index_.insert(o->id, o);
                link(o);
            } else {
                kill(taker, CancelReason::IocRemainder);
            }
        }
        return taker.id;
    }

    // Cancel a resting order. O(1).
    bool cancel(OrderId id, OwnerId requester) {
        Order* o = lookup(id, requester);
        if (!o) return false;
        cancel_resting(o, CancelReason::User);
        return true;
    }

    // Cancel/replace a resting order. `new_qty` is the new open quantity.
    //   * same price and qty not increased -> amended in place, keeps queue priority
    //   * price change or qty increase     -> loses priority; re-enters as an
    //     aggressor at the new price (may trade immediately), same order id
    bool replace(OrderId id, OwnerId requester, Price new_price, Qty new_qty) {
        Order* o = lookup(id, requester);
        if (!o) return false;
        if (new_qty == 0) { reject(requester, o->tag, id, RejectReason::InvalidQty); return false; }
        if (!in_range(new_price)) { reject(requester, o->tag, id, RejectReason::InvalidPrice); return false; }

        ++stats_.replaces;
        const Price old_price = o->price;
        const Qty   old_qty   = o->qty;

        if (new_price == old_price && new_qty <= old_qty) {
            PriceLevel& lvl = *o->level;
            lvl.total_qty -= (old_qty - new_qty);
            o->qty = new_qty;
            listener_.on_replace(*o, old_price, old_qty);
            listener_.on_level(o->side, o->price, lvl.total_qty, lvl.count);
            return true;
        }

        unlink(o);
        o->price = new_price;
        o->qty   = new_qty;
        o->seq   = next_seq_++;
        listener_.on_replace(*o, old_price, old_qty);

        match(*o, new_price);
        if (o->qty > 0) {
            link(o);
        } else {
            index_.erase(o->id);
            pool_.destroy(o);
        }
        return true;
    }

    // Cancel every resting order belonging to `owner` (cancel-on-disconnect).
    // Not on the hot path: walks the id index.
    std::size_t cancel_all(OwnerId owner, CancelReason reason = CancelReason::Disconnect) {
        std::vector<Order*> victims;
        index_.for_each([&](std::uint64_t, Order* o) {
            if (o->owner == owner) victims.push_back(o);
        });
        for (Order* o : victims) cancel_resting(o, reason);
        return victims.size();
    }

    // ----------------------------------------------------------------- queries

    [[nodiscard]] std::optional<Price> best_bid() const noexcept {
        return bids_.best == npos ? std::nullopt : std::optional<Price>(price_of(bids_.best));
    }
    [[nodiscard]] std::optional<Price> best_ask() const noexcept {
        return asks_.best == npos ? std::nullopt : std::optional<Price>(price_of(asks_.best));
    }

    [[nodiscard]] LevelInfo level(Side s, Price p) const noexcept {
        if (!in_range(p)) return {p, 0, 0};
        const PriceLevel& l = side(s).levels[index_of(p)];
        return {p, l.total_qty, l.count};
    }

    // Visit up to `max_levels` non-empty levels from the best price outward.
    template <class F>
    void for_each_level(Side s, std::size_t max_levels, F&& f) const {
        const BookSide& bs = side(s);
        std::size_t i = bs.best;
        for (std::size_t n = 0; i != npos && n < max_levels; ++n) {
            const PriceLevel& l = bs.levels[i];
            f(LevelInfo{price_of(i), l.total_qty, l.count});
            i = next_worse(s, i);
        }
    }

    [[nodiscard]] std::vector<LevelInfo> depth(Side s, std::size_t max_levels) const {
        std::vector<LevelInfo> out;
        for_each_level(s, max_levels, [&](const LevelInfo& li) { out.push_back(li); });
        return out;
    }

    // Visit resting orders at one price level in time-priority order.
    template <class F>
    void for_each_order_at(Side s, Price p, F&& f) const {
        if (!in_range(p)) return;
        side(s).levels[index_of(p)].orders.for_each(f);
    }

    [[nodiscard]] const Order* find(OrderId id) const noexcept {
        Order* const* pp = index_.find(id);
        return pp ? *pp : nullptr;
    }

    [[nodiscard]] std::size_t order_count() const noexcept { return index_.size(); }
    [[nodiscard]] const BookStats& stats() const noexcept { return stats_; }
    [[nodiscard]] const BookConfig& config() const noexcept { return cfg_; }
    [[nodiscard]] std::size_t pool_capacity() const noexcept { return pool_.capacity(); }
    [[nodiscard]] std::size_t pool_growths() const noexcept { return pool_.growths(); }
    [[nodiscard]] std::size_t index_capacity() const noexcept { return index_.capacity(); }
    [[nodiscard]] bool in_range(Price p) const noexcept {
        return p >= cfg_.min_price && p <= cfg_.max_price;
    }

    // Exhaustive consistency check (O(price range)); for tests and debugging.
    // Returns nullptr when consistent, otherwise a description of the problem.
    [[nodiscard]] const char* check_invariants() const {
        std::size_t resting = 0;
        for (Side s : {Side::Buy, Side::Sell}) {
            const BookSide& bs = side(s);
            std::size_t best = npos;
            for (std::size_t i = 0; i < nticks_; ++i) {
                const PriceLevel& l = bs.levels[i];
                std::uint64_t q = 0;
                std::uint32_t c = 0;
                std::uint64_t last_seq = 0;
                for (const Order* o = l.orders.front(); o; o = o->next) {
                    if (o->level != &l) return "order back-pointer mismatch";
                    if (o->side != s) return "order on wrong side";
                    if (index_of(o->price) != i) return "order at wrong level";
                    if (o->qty == 0) return "zero-qty order resting";
                    if (o->seq <= last_seq) return "FIFO not in sequence order";
                    if (find(o->id) != o) return "order missing from index";
                    last_seq = o->seq;
                    q += o->qty;
                    ++c;
                }
                if (q != l.total_qty) return "level total_qty mismatch";
                if (c != l.count) return "level count mismatch";
                if ((c > 0) != bs.bitmap.test(i)) return "bitmap mismatch";
                if (c > 0) {
                    if (s == Side::Buy) best = i;                  // highest wins
                    else if (best == npos) best = i;               // lowest wins
                }
                resting += c;
            }
            if (best != bs.best) return "best price index mismatch";
        }
        if (resting != index_.size()) return "index size != resting orders";
        if (resting != pool_.in_use()) return "pool in_use != resting orders";
        if (bids_.best != npos && asks_.best != npos && bids_.best >= asks_.best) return "book is crossed";
        return nullptr;
    }

private:
    static BookConfig validated(const BookConfig& c) {
        if (c.min_price < 1 || c.max_price < c.min_price)
            throw std::invalid_argument("BookConfig: need 1 <= min_price <= max_price");
        if (c.max_price - c.min_price > 50'000'000)
            throw std::invalid_argument("BookConfig: price range too large");
        return c;
    }

    [[nodiscard]] std::size_t index_of(Price p) const noexcept { return static_cast<std::size_t>(p - cfg_.min_price); }
    [[nodiscard]] Price price_of(std::size_t i) const noexcept { return cfg_.min_price + static_cast<Price>(i); }
    [[nodiscard]] BookSide& side(Side s) noexcept { return s == Side::Buy ? bids_ : asks_; }
    [[nodiscard]] const BookSide& side(Side s) const noexcept { return s == Side::Buy ? bids_ : asks_; }

    // Next level away from the top of book, or npos.
    [[nodiscard]] std::size_t next_worse(Side s, std::size_t i) const noexcept {
        if (s == Side::Buy) return i == 0 ? npos : bids_.bitmap.find_prev(i - 1);
        return asks_.bitmap.find_next(i + 1);
    }

    OrderId reject(OwnerId owner, std::uint64_t tag, OrderId id, RejectReason why) {
        ++stats_.rejected;
        listener_.on_reject(owner, tag, id, why);
        return kInvalidOrderId;
    }

    Order* lookup(OrderId id, OwnerId requester) {
        Order* const* pp = id ? index_.find(id) : nullptr;
        if (!pp) { reject(requester, 0, id, RejectReason::UnknownOrder); return nullptr; }
        Order* o = *pp;
        if (requester != kAdminOwner && o->owner != requester) {
            reject(requester, o->tag, id, RejectReason::NotOwner);
            return nullptr;
        }
        return o;
    }

    // Can `qty` be filled immediately against the opposite side at `limit` or better?
    [[nodiscard]] bool fillable(Side taker_side, Price limit, Qty qty) const noexcept {
        const Side       ms = opposite(taker_side);
        const BookSide&  bs = side(ms);
        std::uint64_t    avail = 0;
        for (std::size_t i = bs.best; i != npos; i = next_worse(ms, i)) {
            const Price p = price_of(i);
            if (taker_side == Side::Buy ? p > limit : p < limit) break;
            avail += bs.levels[i].total_qty;
            if (avail >= qty) return true;
        }
        return false;
    }

    // The matching loop: consume opposite-side liquidity best price first,
    // FIFO within a price, until the taker is filled or no longer crosses.
    void match(Order& taker, Price limit) {
        const Side maker_side = opposite(taker.side);
        BookSide&  book       = side(maker_side);

        while (taker.qty > 0 && book.best != npos) {
            const std::size_t idx = book.best;
            const Price       px  = price_of(idx);
            if (taker.side == Side::Buy ? px > limit : px < limit) break;

            PriceLevel& lvl = book.levels[idx];
            while (taker.qty > 0 && !lvl.orders.empty()) {
                Order*    maker = lvl.orders.front();
                const Qty q     = taker.qty < maker->qty ? taker.qty : maker->qty;

                maker->qty    -= q;
                maker->filled += q;
                taker.qty     -= q;
                taker.filled  += q;
                lvl.total_qty -= q;

                ++stats_.trades;
                stats_.volume += q;
                listener_.on_trade(Trade{next_trade_id_++, maker->id, taker.id, maker->owner, taker.owner,
                                         px, q, maker->qty, taker.qty, taker.side});

                if (maker->qty == 0) {
                    lvl.orders.erase(maker);
                    --lvl.count;
                    index_.erase(maker->id);
                    pool_.destroy(maker);
                }
            }
            listener_.on_level(maker_side, px, lvl.total_qty, lvl.count);
            if (lvl.count == 0) level_emptied(maker_side, idx);
        }
    }

    void link(Order* o) {
        BookSide&         bs  = side(o->side);
        const std::size_t idx = index_of(o->price);
        PriceLevel&       lvl = bs.levels[idx];
        if (lvl.count == 0) {
            bs.bitmap.set(idx);
            if (bs.best == npos || (o->side == Side::Buy ? idx > bs.best : idx < bs.best)) bs.best = idx;
        }
        lvl.orders.push_back(o);
        lvl.total_qty += o->qty;
        ++lvl.count;
        o->level = &lvl;
        listener_.on_level(o->side, o->price, lvl.total_qty, lvl.count);
    }

    void unlink(Order* o) {
        PriceLevel& lvl = *o->level;
        lvl.orders.erase(o);
        lvl.total_qty -= o->qty;
        --lvl.count;
        o->level = nullptr;
        listener_.on_level(o->side, o->price, lvl.total_qty, lvl.count);
        if (lvl.count == 0) level_emptied(o->side, index_of(o->price));
    }

    void level_emptied(Side s, std::size_t idx) {
        BookSide& bs = side(s);
        bs.bitmap.clear(idx);
        if (idx == bs.best)
            bs.best = s == Side::Buy ? bs.bitmap.find_prev(idx) : bs.bitmap.find_next(idx);
    }

    void cancel_resting(Order* o, CancelReason why) {
        ++stats_.cancels;
        listener_.on_cancel(*o, o->qty, why);
        unlink(o);
        index_.erase(o->id);
        pool_.destroy(o);
    }

    // Cancel the unfilled remainder of an order that never rested.
    void kill(Order& o, CancelReason why) {
        ++stats_.cancels;
        listener_.on_cancel(o, o.qty, why);
        o.qty = 0;
    }

    BookConfig          cfg_;
    std::size_t         nticks_;
    Listener&           listener_;
    BookSide            bids_;
    BookSide            asks_;
    ObjectPool<Order>   pool_;
    U64FlatMap<Order*>  index_;
    OrderId             next_order_id_ = 1;
    TradeId             next_trade_id_ = 1;
    std::uint64_t       next_seq_      = 1;
    BookStats           stats_;
};

}  // namespace lob
