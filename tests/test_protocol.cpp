// Wire protocol + WebSocket codec tests.
#include "test_framework.hpp"

#include <cstring>
#include <string>
#include <vector>

#include "event_queue.hpp"
#include "protocol.hpp"
#include "websocket.hpp"

using namespace lob;

namespace {
std::string hex(const std::array<std::uint8_t, 20>& d) {
    static const char* h = "0123456789abcdef";
    std::string s;
    for (auto b : d) { s += h[b >> 4]; s += h[b & 15]; }
    return s;
}
}  // namespace

TEST("sha1 known vectors") {
    CHECK(hex(ws::sha1("")) == "da39a3ee5e6b4b0d3255bfef95601890afd80709");
    CHECK(hex(ws::sha1("abc")) == "a9993e364706816aba3e25717850c26c9cd0d89d");
    CHECK(hex(ws::sha1("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq")) ==
          "84983e441c3bd26ebaae4aa1f95129e5e54670f1");
    CHECK(hex(ws::sha1(std::string(1000, 'a'))) == "291e9a6c66994949b57ba5e650361e98fc36b1ba");
}

TEST("websocket accept key matches RFC 6455 example") {
    // RFC 6455 section 1.3
    CHECK(ws::accept_key("dGhlIHNhbXBsZSBub25jZQ==") == "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=");
    const std::uint8_t b[] = {'f', 'o', 'o', 'b', 'a'};
    CHECK(ws::base64(b, 5) == "Zm9vYmE=");
    CHECK(ws::base64(b, 4) == "Zm9vYg==");
    CHECK(ws::base64(b, 3) == "Zm9v");
}

TEST("websocket frames round-trip for 7/16/64-bit lengths, masked") {
    for (std::size_t n : {0u, 5u, 125u, 126u, 1000u, 65535u, 65536u, 70000u}) {
        std::vector<std::uint8_t> payload(n);
        for (std::size_t i = 0; i < n; ++i) payload[i] = static_cast<std::uint8_t>(i * 31 + 7);
        const std::uint8_t mask[4] = {0x12, 0x34, 0x56, 0x78};
        std::vector<std::uint8_t> frame;
        ws::write_masked_frame(frame, ws::kBinary, payload.data(), n, mask);

        ws::FrameHeader h;
        // every strict prefix of the header is "incomplete"
        bool prefixes_ok = true;
        for (std::size_t k = 0; k < 2; ++k)
            if (ws::parse_header(frame.data(), k, h, 1 << 20) != ws::Parse::Incomplete) prefixes_ok = false;
        CHECK(prefixes_ok);
        REQUIRE(ws::parse_header(frame.data(), frame.size(), h, 1 << 20) == ws::Parse::Ok);
        CHECK(h.fin && h.masked && h.opcode == ws::kBinary);
        CHECK_EQ(h.payload_len, n);
        CHECK_EQ(h.header_len + n, frame.size());
        ws::unmask(frame.data() + h.header_len, n, h.mask);
        CHECK(std::memcmp(frame.data() + h.header_len, payload.data(), n) == 0);
    }
}

TEST("websocket parser rejects oversized payloads and bad control frames") {
    std::vector<std::uint8_t> big(200);
    std::vector<std::uint8_t> f;
    ws::write_frame(f, ws::kBinary, big.data(), big.size());
    ws::FrameHeader h;
    CHECK(ws::parse_header(f.data(), f.size(), h, 100) == ws::Parse::Error);
    f.clear();
    ws::write_frame(f, ws::kPing, big.data(), 126);  // control frames are <= 125 bytes
    CHECK(ws::parse_header(f.data(), f.size(), h, 1 << 20) == ws::Parse::Error);
    const std::uint8_t rsv[] = {0xC2, 0x00};  // RSV1 set (compression not negotiated)
    CHECK(ws::parse_header(rsv, 2, h, 1 << 20) == ws::Parse::Error);
}

TEST("client messages encode/decode round-trip, batched back to back") {
    std::vector<std::uint8_t> buf;
    NewOrder o;
    o.side = Side::Sell;
    o.type = OrderType::Limit;
    o.tif = TimeInForce::FOK;
    o.price = 123456789012345;
    o.qty = 4000000000u;
    o.tag = 0xDEADBEEFCAFEBABEull;
    proto::encode_new_order(buf, o);
    proto::encode_cancel(buf, 77);
    proto::encode_replace(buf, 88, -5, 9);
    proto::encode_snapshot_req(buf);
    CHECK_EQ(buf.size(), proto::kNewOrderSize + proto::kCancelSize + proto::kReplaceSize + proto::kSnapshotReqSize);

    std::size_t off = 0, used = 0;
    proto::ClientMsg m;
    REQUIRE(proto::decode_client(buf.data(), buf.size(), m, used) == proto::Decode::Ok);
    CHECK(m.type == proto::kNewOrder && m.order.side == Side::Sell && m.order.tif == TimeInForce::FOK);
    CHECK_EQ(m.order.price, 123456789012345);
    CHECK_EQ(m.order.qty, 4000000000u);
    CHECK(m.order.tag == 0xDEADBEEFCAFEBABEull);
    off += used;
    REQUIRE(proto::decode_client(buf.data() + off, buf.size() - off, m, used) == proto::Decode::Ok);
    CHECK(m.type == proto::kCancel && m.id == 77);
    off += used;
    REQUIRE(proto::decode_client(buf.data() + off, buf.size() - off, m, used) == proto::Decode::Ok);
    CHECK(m.type == proto::kReplace && m.id == 88 && m.price == -5 && m.qty == 9);
    off += used;
    REQUIRE(proto::decode_client(buf.data() + off, buf.size() - off, m, used) == proto::Decode::Ok);
    CHECK(m.type == proto::kSnapshotReq);
    off += used;
    CHECK_EQ(off, buf.size());

    // truncated / malformed input
    CHECK(proto::decode_client(buf.data(), 3, m, used) == proto::Decode::Incomplete);
    CHECK(proto::decode_client(buf.data(), 20, m, used) == proto::Decode::Incomplete);
    std::vector<std::uint8_t> bad = {0x7F, 0, 8, 0, 0, 0, 0, 0};
    CHECK(proto::decode_client(bad.data(), bad.size(), m, used) == proto::Decode::Invalid);
    bad = {proto::kCancel, 0, 99, 0};  // wrong length for type
    CHECK(proto::decode_client(bad.data(), bad.size(), m, used) == proto::Decode::Invalid);
}

TEST("server messages have the documented sizes and little-endian fields") {
    std::vector<std::uint8_t> b;
    proto::encode_level(b, Side::Sell, 10050, 1234, 3);
    REQUIRE(b.size() == proto::kLevelSize);
    CHECK(b[0] == proto::kLevel && proto::get_u16(&b[2]) == proto::kLevelSize);
    CHECK(b[4] == 1);
    CHECK_EQ(proto::get_i64(&b[8]), 10050);
    CHECK(b[8] == 0x42 && b[9] == 0x27);  // 10050 = 0x2742, little-endian
    CHECK_EQ(proto::get_u64(&b[16]), 1234u);
    CHECK_EQ(proto::get_u32(&b[24]), 3u);

    b.clear();
    std::vector<LevelInfo> lv = {{100, 5, 1}, {99, 7, 2}};
    proto::encode_snapshot(b, Side::Buy, lv);
    CHECK_EQ(b.size(), proto::kSnapshotHdrSize + 2 * proto::kSnapshotEntry);
    CHECK_EQ(proto::get_u16(&b[6]), 2u);
    CHECK_EQ(proto::get_i64(&b[16 + 24]), 99);

    b.clear();
    Order o;
    o.id = 5; o.tag = 6; o.price = 7; o.qty = 8; o.side = Side::Sell;
    proto::encode_ack(b, o);
    proto::encode_fill(b, 1, Side::Buy, proto::kTaker, 2, 3, 4, 5);
    proto::encode_cancelled(b, 1, 2, CancelReason::User);
    proto::encode_replaced(b, 1, Side::Buy, 2, 3);
    proto::encode_trade(b, 1, 2, 3, Side::Sell, 4);
    proto::encode_reject(b, 1, 2, RejectReason::NotOwner);
    proto::encode_hello(b, 1, 1, 2, 2);
    proto::encode_stats(b, proto::Stats{});
    CHECK_EQ(b.size(), proto::kAckSize + proto::kFillSize + proto::kCancelledSize + proto::kReplacedSize +
                           proto::kTradeSize + proto::kRejectSize + proto::kHelloSize + proto::kStatsSize);
    // walk the stream using only the per-message length header
    std::size_t off = 0, count = 0;
    while (off + 4 <= b.size()) { off += proto::get_u16(&b[off + 2]); ++count; }
    CHECK_EQ(off, b.size());
    CHECK_EQ(count, 8u);
}

TEST("event queue captures engine events in order") {
    srv::EventQueue q;
    BookConfig cfg;
    cfg.max_price = 1000;
    cfg.expected_orders = 64;
    OrderBook<srv::EventQueue> book(cfg, q);
    NewOrder r;
    r.owner = 3; r.side = Side::Sell; r.price = 100; r.qty = 10; r.tag = 42;
    book.submit(r);
    r.owner = 4; r.side = Side::Buy; r.qty = 4;
    book.submit(r);
    const auto& ev = q.events();
    // sell: accept, level ; buy: accept, trade, level(ask)
    REQUIRE(ev.size() == 5);
    CHECK(ev[0].kind == srv::EvKind::Accept && ev[0].order.tag == 42 && ev[0].order.owner == 3);
    CHECK(ev[1].kind == srv::EvKind::Level && ev[1].total == 10);
    CHECK(ev[3].kind == srv::EvKind::Trade && ev[3].owner == 3 && ev[3].owner2 == 4 && ev[3].leaves == 6);
    CHECK(ev[4].kind == srv::EvKind::Level && ev[4].total == 6 && ev[4].side == Side::Sell);
}
