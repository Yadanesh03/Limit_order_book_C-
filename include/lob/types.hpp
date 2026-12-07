// Core vocabulary types for the limit order book.
#pragma once

#include <cstdint>
#include <string_view>

namespace lob {

using Price   = std::int64_t;   // integer price in ticks (never floating point)
using Qty     = std::uint32_t;  // quantity per order
using OrderId = std::uint64_t;  // engine-assigned, starts at 1 (0 == invalid)
using OwnerId = std::uint32_t;  // session / participant id
using TradeId = std::uint64_t;

inline constexpr OrderId kInvalidOrderId = 0;

enum class Side : std::uint8_t { Buy = 0, Sell = 1 };
enum class OrderType : std::uint8_t { Limit = 0, Market = 1 };
enum class TimeInForce : std::uint8_t {
    GTC = 0,  // good-till-cancel: remainder rests on the book
    IOC = 1,  // immediate-or-cancel: remainder is cancelled
    FOK = 2,  // fill-or-kill: fully filled immediately or not at all
};

enum class RejectReason : std::uint8_t {
    None = 0,
    InvalidQty,
    InvalidPrice,      // outside the book's configured tick range
    InvalidSide,
    InvalidType,
    InvalidTif,
    UnknownOrder,
    NotOwner,
};

enum class CancelReason : std::uint8_t {
    User = 0,          // explicit cancel request
    IocRemainder,      // unfilled part of an IOC / market order
    FokKill,           // FOK order that could not be fully filled
    Disconnect,        // owner disconnected (cancel-on-disconnect)
};

[[nodiscard]] constexpr Side opposite(Side s) noexcept {
    return s == Side::Buy ? Side::Sell : Side::Buy;
}

[[nodiscard]] constexpr bool valid(Side s) noexcept {
    return s == Side::Buy || s == Side::Sell;
}

[[nodiscard]] constexpr std::string_view to_string(Side s) noexcept {
    return s == Side::Buy ? "BUY" : "SELL";
}

[[nodiscard]] constexpr std::string_view to_string(RejectReason r) noexcept {
    switch (r) {
        case RejectReason::None:         return "None";
        case RejectReason::InvalidQty:   return "InvalidQty";
        case RejectReason::InvalidPrice: return "InvalidPrice";
        case RejectReason::InvalidSide:  return "InvalidSide";
        case RejectReason::InvalidType:  return "InvalidType";
        case RejectReason::InvalidTif:   return "InvalidTif";
        case RejectReason::UnknownOrder: return "UnknownOrder";
        case RejectReason::NotOwner:     return "NotOwner";
    }
    return "?";
}

// A new-order request as submitted by a participant.
struct NewOrder {
    OwnerId       owner = 0;
    std::uint64_t tag   = 0;  // opaque client correlation id, echoed back
    Side          side  = Side::Buy;
    OrderType     type  = OrderType::Limit;
    TimeInForce   tif   = TimeInForce::GTC;
    Price         price = 0;  // ignored for market orders
    Qty           qty   = 0;
};

// One execution between a resting (maker) and an incoming (taker) order.
struct Trade {
    TradeId id          = 0;
    OrderId maker_id    = 0;
    OrderId taker_id    = 0;
    OwnerId maker_owner = 0;
    OwnerId taker_owner = 0;
    Price   price       = 0;  // always the maker's (resting) price
    Qty     qty         = 0;
    Qty     maker_leaves = 0; // maker quantity still open after this fill
    Qty     taker_leaves = 0; // taker quantity still open after this fill
    Side    aggressor   = Side::Buy;
};

}  // namespace lob
