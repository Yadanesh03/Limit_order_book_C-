// Book listener that captures engine events into a pre-reserved buffer.
// The matching engine never touches the network: the server drains this
// queue after each command and encodes the events into per-client batches.
#pragma once

#include <cstdint>
#include <vector>

#include "lob/order_book.hpp"

namespace srv {

enum class EvKind : std::uint8_t { Accept, Reject, Trade, Cancel, Replace, Level };

struct Event {
    EvKind           kind   = EvKind::Accept;
    lob::Side        side   = lob::Side::Buy;
    std::uint8_t     reason = 0;
    lob::OwnerId     owner  = 0;  // trade: maker owner
    lob::OwnerId     owner2 = 0;  // trade: taker owner
    lob::OrderId     id     = 0;  // trade: maker id
    lob::OrderId     id2    = 0;  // trade: taker id
    std::uint64_t    tag    = 0;
    lob::Price       price  = 0;
    lob::Qty         qty    = 0;
    lob::Qty         leaves = 0;   // trade: maker leaves
    lob::Qty         leaves2 = 0;  // trade: taker leaves
    std::uint64_t    total  = 0;   // level: aggregate qty
    std::uint32_t    count  = 0;   // level: order count
    lob::TradeId     trade_id = 0;
    lob::Order       order{};      // accept: full order snapshot
};

class EventQueue {
public:
    explicit EventQueue(std::size_t reserve = 1 << 14) { events_.reserve(reserve); }

    void on_accept(const lob::Order& o) {
        Event& e = push(EvKind::Accept);
        e.order = o;
        e.order.prev = e.order.next = nullptr;
        e.order.level = nullptr;
    }
    void on_reject(lob::OwnerId owner, std::uint64_t tag, lob::OrderId id, lob::RejectReason r) {
        Event& e = push(EvKind::Reject);
        e.owner = owner;
        e.tag = tag;
        e.id = id;
        e.reason = static_cast<std::uint8_t>(r);
    }
    void on_trade(const lob::Trade& t) {
        Event& e = push(EvKind::Trade);
        e.trade_id = t.id;
        e.id = t.maker_id;
        e.id2 = t.taker_id;
        e.owner = t.maker_owner;
        e.owner2 = t.taker_owner;
        e.price = t.price;
        e.qty = t.qty;
        e.leaves = t.maker_leaves;
        e.leaves2 = t.taker_leaves;
        e.side = t.aggressor;
    }
    void on_cancel(const lob::Order& o, lob::Qty q, lob::CancelReason r) {
        Event& e = push(EvKind::Cancel);
        e.owner = o.owner;
        e.id = o.id;
        e.qty = q;
        e.side = o.side;
        e.reason = static_cast<std::uint8_t>(r);
    }
    void on_replace(const lob::Order& o, lob::Price, lob::Qty) {
        Event& e = push(EvKind::Replace);
        e.owner = o.owner;
        e.id = o.id;
        e.side = o.side;
        e.price = o.price;
        e.qty = o.qty;
    }
    void on_level(lob::Side s, lob::Price p, std::uint64_t total, std::uint32_t count) {
        Event& e = push(EvKind::Level);
        e.side = s;
        e.price = p;
        e.total = total;
        e.count = count;
    }

    [[nodiscard]] const std::vector<Event>& events() const noexcept { return events_; }
    void clear() noexcept { events_.clear(); }

private:
    Event& push(EvKind k) {
        Event& e = events_.emplace_back();
        e.kind = k;
        return e;
    }
    std::vector<Event> events_;
};

}  // namespace srv
