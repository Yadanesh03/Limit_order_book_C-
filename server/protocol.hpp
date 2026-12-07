// Binary wire protocol between the browser and the matching engine.
//
// Every WebSocket binary frame carries one or more messages back to back.
// Each message starts with a 4-byte header:
//
//     u8 type | u8 reserved | u16 length (total message bytes, incl. header)
//
// All integers are little-endian; prices are integer ticks (i64). Fixed-size
// layouts mean decoding is a handful of loads, with no parsing or allocation.
// The JavaScript client (web/app.js) mirrors these layouts exactly.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <vector>

#include "lob/order_book.hpp"

namespace proto {

enum Type : std::uint8_t {
    // client -> server
    kNewOrder    = 0x01,
    kCancel      = 0x02,
    kReplace     = 0x03,
    kSnapshotReq = 0x04,
    // server -> client, private to the order's owner
    kHello     = 0x10,
    kAck       = 0x11,
    kReject    = 0x12,
    kFill      = 0x13,
    kCancelled = 0x14,
    kReplaced  = 0x15,
    // server -> client, public market data
    kTrade    = 0x20,
    kLevel    = 0x21,
    kSnapshot = 0x22,
    kStats    = 0x23,
};

// Fixed message sizes (bytes, including the 4-byte header).
inline constexpr std::size_t kHeaderSize      = 4;
inline constexpr std::size_t kNewOrderSize    = 32;
inline constexpr std::size_t kCancelSize      = 16;
inline constexpr std::size_t kReplaceSize     = 32;
inline constexpr std::size_t kSnapshotReqSize = 8;
inline constexpr std::size_t kHelloSize       = 32;
inline constexpr std::size_t kAckSize         = 40;
inline constexpr std::size_t kRejectSize      = 24;
inline constexpr std::size_t kFillSize        = 40;
inline constexpr std::size_t kCancelledSize   = 24;
inline constexpr std::size_t kReplacedSize    = 32;
inline constexpr std::size_t kTradeSize       = 40;
inline constexpr std::size_t kLevelSize       = 32;
inline constexpr std::size_t kSnapshotHdrSize = 16;
inline constexpr std::size_t kSnapshotEntry   = 24;
inline constexpr std::size_t kStatsSize       = 56;
inline constexpr std::size_t kMaxSnapshotLevels = (0xFFFF - kSnapshotHdrSize) / kSnapshotEntry;  // 2729

enum Liquidity : std::uint8_t { kMaker = 0, kTaker = 1 };

// ------------------------------------------------------------ byte helpers

inline void put_u8(std::uint8_t* p, std::uint8_t v) { p[0] = v; }
inline void put_u16(std::uint8_t* p, std::uint16_t v) {
    p[0] = static_cast<std::uint8_t>(v);
    p[1] = static_cast<std::uint8_t>(v >> 8);
}
inline void put_u32(std::uint8_t* p, std::uint32_t v) {
    for (int i = 0; i < 4; ++i) p[i] = static_cast<std::uint8_t>(v >> (8 * i));
}
inline void put_u64(std::uint8_t* p, std::uint64_t v) {
    for (int i = 0; i < 8; ++i) p[i] = static_cast<std::uint8_t>(v >> (8 * i));
}
inline void put_i64(std::uint8_t* p, std::int64_t v) { put_u64(p, static_cast<std::uint64_t>(v)); }

inline std::uint8_t get_u8(const std::uint8_t* p) { return p[0]; }
inline std::uint16_t get_u16(const std::uint8_t* p) {
    return static_cast<std::uint16_t>(p[0] | (p[1] << 8));
}
inline std::uint32_t get_u32(const std::uint8_t* p) {
    std::uint32_t v = 0;
    for (int i = 3; i >= 0; --i) v = (v << 8) | p[i];
    return v;
}
inline std::uint64_t get_u64(const std::uint8_t* p) {
    std::uint64_t v = 0;
    for (int i = 7; i >= 0; --i) v = (v << 8) | p[i];
    return v;
}
inline std::int64_t get_i64(const std::uint8_t* p) { return static_cast<std::int64_t>(get_u64(p)); }

// Appends a zeroed message with its header filled in; returns a pointer to it.
inline std::uint8_t* begin_msg(std::vector<std::uint8_t>& out, Type t, std::size_t len) {
    const std::size_t off = out.size();
    out.resize(off + len, 0);
    std::uint8_t* p = out.data() + off;
    put_u8(p, t);
    put_u16(p + 2, static_cast<std::uint16_t>(len));
    return p;
}

// ------------------------------------------------------ server -> client

inline void encode_hello(std::vector<std::uint8_t>& out, lob::OwnerId session, lob::Price min_price,
                         lob::Price max_price, std::uint32_t price_decimals) {
    std::uint8_t* p = begin_msg(out, kHello, kHelloSize);
    put_u32(p + 4, session);
    put_i64(p + 8, min_price);
    put_i64(p + 16, max_price);
    put_u32(p + 24, price_decimals);
}

inline void encode_ack(std::vector<std::uint8_t>& out, const lob::Order& o) {
    std::uint8_t* p = begin_msg(out, kAck, kAckSize);
    put_u8(p + 4, static_cast<std::uint8_t>(o.side));
    put_u8(p + 5, static_cast<std::uint8_t>(o.type));
    put_u8(p + 6, static_cast<std::uint8_t>(o.tif));
    put_u64(p + 8, o.tag);
    put_u64(p + 16, o.id);
    put_i64(p + 24, o.price);
    put_u32(p + 32, o.qty);
}

inline void encode_reject(std::vector<std::uint8_t>& out, std::uint64_t tag, lob::OrderId id, lob::RejectReason r) {
    std::uint8_t* p = begin_msg(out, kReject, kRejectSize);
    put_u8(p + 4, static_cast<std::uint8_t>(r));
    put_u64(p + 8, tag);
    put_u64(p + 16, id);
}

inline void encode_fill(std::vector<std::uint8_t>& out, lob::OrderId id, lob::Side side, Liquidity liq,
                        lob::Price price, lob::Qty qty, lob::Qty leaves, lob::TradeId trade_id) {
    std::uint8_t* p = begin_msg(out, kFill, kFillSize);
    put_u8(p + 4, static_cast<std::uint8_t>(side));
    put_u8(p + 5, liq);
    put_u64(p + 8, id);
    put_i64(p + 16, price);
    put_u32(p + 24, qty);
    put_u32(p + 28, leaves);
    put_u64(p + 32, trade_id);
}

inline void encode_cancelled(std::vector<std::uint8_t>& out, lob::OrderId id, lob::Qty qty, lob::CancelReason r) {
    std::uint8_t* p = begin_msg(out, kCancelled, kCancelledSize);
    put_u8(p + 4, static_cast<std::uint8_t>(r));
    put_u64(p + 8, id);
    put_u32(p + 16, qty);
}

inline void encode_replaced(std::vector<std::uint8_t>& out, lob::OrderId id, lob::Side side, lob::Price price, lob::Qty qty) {
    std::uint8_t* p = begin_msg(out, kReplaced, kReplacedSize);
    put_u8(p + 4, static_cast<std::uint8_t>(side));
    put_u64(p + 8, id);
    put_i64(p + 16, price);
    put_u32(p + 24, qty);
}

inline void encode_trade(std::vector<std::uint8_t>& out, lob::TradeId id, lob::Price price, lob::Qty qty,
                         lob::Side aggressor, std::uint64_t ts_ns) {
    std::uint8_t* p = begin_msg(out, kTrade, kTradeSize);
    put_u8(p + 4, static_cast<std::uint8_t>(aggressor));
    put_u64(p + 8, id);
    put_i64(p + 16, price);
    put_u32(p + 24, qty);
    put_u64(p + 32, ts_ns);
}

inline void encode_level(std::vector<std::uint8_t>& out, lob::Side side, lob::Price price, std::uint64_t qty,
                         std::uint32_t count) {
    std::uint8_t* p = begin_msg(out, kLevel, kLevelSize);
    put_u8(p + 4, static_cast<std::uint8_t>(side));
    put_i64(p + 8, price);
    put_u64(p + 16, qty);
    put_u32(p + 24, count);
}

// Full depth of one side (truncated to kMaxSnapshotLevels levels).
inline void encode_snapshot(std::vector<std::uint8_t>& out, lob::Side side, std::span<const lob::LevelInfo> levels) {
    const std::size_t n = levels.size() < kMaxSnapshotLevels ? levels.size() : kMaxSnapshotLevels;
    std::uint8_t* p = begin_msg(out, kSnapshot, kSnapshotHdrSize + n * kSnapshotEntry);
    put_u8(p + 4, static_cast<std::uint8_t>(side));
    put_u16(p + 6, static_cast<std::uint16_t>(n));
    std::uint8_t* e = p + kSnapshotHdrSize;
    for (std::size_t i = 0; i < n; ++i, e += kSnapshotEntry) {
        put_i64(e, levels[i].price);
        put_u64(e + 8, levels[i].qty);
        put_u32(e + 16, levels[i].count);
    }
}

struct Stats {
    std::uint32_t clients = 0;
    std::uint64_t accepted = 0;
    std::uint64_t trades = 0;
    std::uint64_t volume = 0;
    std::uint64_t resting = 0;
    std::uint32_t p50_ns = 0;
    std::uint32_t p99_ns = 0;
    std::uint32_t orders_per_sec = 0;
    std::uint32_t msgs_out_per_sec = 0;
};

inline void encode_stats(std::vector<std::uint8_t>& out, const Stats& s) {
    std::uint8_t* p = begin_msg(out, kStats, kStatsSize);
    put_u32(p + 4, s.clients);
    put_u64(p + 8, s.accepted);
    put_u64(p + 16, s.trades);
    put_u64(p + 24, s.volume);
    put_u64(p + 32, s.resting);
    put_u32(p + 40, s.p50_ns);
    put_u32(p + 44, s.p99_ns);
    put_u32(p + 48, s.orders_per_sec);
    put_u32(p + 52, s.msgs_out_per_sec);
}

// ------------------------------------------------------ client -> server

inline void encode_new_order(std::vector<std::uint8_t>& out, const lob::NewOrder& r) {
    std::uint8_t* p = begin_msg(out, kNewOrder, kNewOrderSize);
    put_u8(p + 4, static_cast<std::uint8_t>(r.side));
    put_u8(p + 5, static_cast<std::uint8_t>(r.type));
    put_u8(p + 6, static_cast<std::uint8_t>(r.tif));
    put_u32(p + 8, r.qty);
    put_i64(p + 16, r.price);
    put_u64(p + 24, r.tag);
}

inline void encode_cancel(std::vector<std::uint8_t>& out, lob::OrderId id) {
    std::uint8_t* p = begin_msg(out, kCancel, kCancelSize);
    put_u64(p + 8, id);
}

inline void encode_replace(std::vector<std::uint8_t>& out, lob::OrderId id, lob::Price price, lob::Qty qty) {
    std::uint8_t* p = begin_msg(out, kReplace, kReplaceSize);
    put_u64(p + 8, id);
    put_i64(p + 16, price);
    put_u32(p + 24, qty);
}

inline void encode_snapshot_req(std::vector<std::uint8_t>& out) { begin_msg(out, kSnapshotReq, kSnapshotReqSize); }

struct ClientMsg {
    Type          type = kNewOrder;
    lob::NewOrder order;      // kNewOrder (owner filled in by the server)
    lob::OrderId  id = 0;     // kCancel, kReplace
    lob::Price    price = 0;  // kReplace
    lob::Qty      qty = 0;    // kReplace
};

enum class Decode { Ok, Incomplete, Invalid };

// Decode one client message from [p, p+n). On Ok, `consumed` is its length.
inline Decode decode_client(const std::uint8_t* p, std::size_t n, ClientMsg& m, std::size_t& consumed) {
    if (n < kHeaderSize) return Decode::Incomplete;
    const std::uint8_t  type = get_u8(p);
    const std::uint16_t len  = get_u16(p + 2);
    std::size_t expect = 0;
    switch (type) {
        case kNewOrder:    expect = kNewOrderSize; break;
        case kCancel:      expect = kCancelSize; break;
        case kReplace:     expect = kReplaceSize; break;
        case kSnapshotReq: expect = kSnapshotReqSize; break;
        default:           return Decode::Invalid;
    }
    if (len != expect) return Decode::Invalid;
    if (n < len) return Decode::Incomplete;

    m = ClientMsg{};
    m.type = static_cast<Type>(type);
    switch (type) {
        case kNewOrder:
            m.order.side  = static_cast<lob::Side>(get_u8(p + 4));
            m.order.type  = static_cast<lob::OrderType>(get_u8(p + 5));
            m.order.tif   = static_cast<lob::TimeInForce>(get_u8(p + 6));
            m.order.qty   = get_u32(p + 8);
            m.order.price = get_i64(p + 16);
            m.order.tag   = get_u64(p + 24);
            break;
        case kCancel:
            m.id = get_u64(p + 8);
            break;
        case kReplace:
            m.id    = get_u64(p + 8);
            m.price = get_i64(p + 16);
            m.qty   = get_u32(p + 24);
            break;
        default:
            break;
    }
    consumed = len;
    return Decode::Ok;
}

}  // namespace proto
