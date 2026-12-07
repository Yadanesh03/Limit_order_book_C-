// Binary protocol vs JSON, for the work the C++ server does: decoding
// NEW_ORDER and encoding the two market-data messages it sends most.
// (The browser's side of the same messages is measured by codec_bench.mjs.)
//
// Binary uses the server's real codec (server/protocol.hpp). All formats carry
// the same fields with the same values, and the run fails if any of them does
// not decode back to the original order.
#include "alloc_counter.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <random>
#include <string>
#include <vector>

#include "json_codec.hpp"
#include "protocol.hpp"

using namespace lob;

namespace {

constexpr std::size_t kMsgs = 1024;  // distinct messages, cycled
volatile std::uint64_t g_sink;       // keeps results observable

struct LevelMsg { Side side; Price price; std::uint64_t qty; std::uint32_t count; };

struct Result {
    const char*         name;
    double              bytes;
    std::vector<double> ns;
    double              allocs = 0;
};

// Times fn(i) -> uint64 over all messages, repeated until the sample is long enough.
template <class F>
void sample(Result& r, F&& fn) {
    const std::size_t a0 = alloc_counter::count();
    std::uint64_t sink = 0;
    std::size_t ops = 0;
    const auto t0 = std::chrono::steady_clock::now();
    double secs = 0;
    do {
        for (int k = 0; k < 16; ++k)
            for (std::size_t i = 0; i < kMsgs; ++i) sink += fn(i);
        ops += 16 * kMsgs;
        secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    } while (secs < 0.03);
    g_sink = sink;
    r.allocs = static_cast<double>(alloc_counter::count() - a0) / static_cast<double>(ops);
    r.ns.push_back(secs * 1e9 / static_cast<double>(ops));
}

double median(std::vector<double> v) {
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}

template <class Bin, class Fast, class Dom>
void table(const char* title, double bin_bytes, double json_bytes, Bin bin, Fast fast, Dom dom) {
    Result r[3] = {{"binary", bin_bytes, {}}, {"JSON, hand-written", json_bytes, {}}, {"JSON, generic (builds a tree)", json_bytes, {}}};
    for (int round = 0; round < 15; ++round) {  // formats take turns
        sample(r[0], bin);
        sample(r[1], fast);
        sample(r[2], dom);
    }
    std::printf("\n%s\n  %-32s %7s %9s %10s %11s\n", title, "format", "bytes", "ns/msg", "allocs/msg", "vs binary");
    for (const Result& x : r)
        std::printf("  %-32s %7.1f %9.1f %10.1f %10.1fx\n", x.name, x.bytes, median(x.ns), x.allocs, median(x.ns) / median(r[0].ns));
}

std::uint64_t digest(const NewOrder& o) {
    return o.tag + o.qty + static_cast<std::uint64_t>(o.price) + static_cast<std::uint64_t>(o.side) +
           static_cast<std::uint64_t>(o.type) + static_cast<std::uint64_t>(o.tif);
}
bool same(const NewOrder& a, const NewOrder& b) {
    return a.side == b.side && a.type == b.type && a.tif == b.tif && a.qty == b.qty && a.price == b.price && a.tag == b.tag;
}

}  // namespace

int main() {
    std::mt19937_64 rng(7);
    std::vector<NewOrder> orders(kMsgs);
    std::vector<json::TradeMsg> trades(kMsgs);
    std::vector<LevelMsg> levels(kMsgs);
    for (std::size_t i = 0; i < kMsgs; ++i) {
        NewOrder& o = orders[i];
        o.side = rng() & 1 ? Side::Buy : Side::Sell;
        o.type = rng() % 10 ? OrderType::Limit : OrderType::Market;
        o.tif = static_cast<TimeInForce>(rng() % 3);
        o.qty = 1 + static_cast<Qty>(rng() % 500);
        o.price = 9'000 + static_cast<Price>(rng() % 2'000);
        o.tag = 1 + rng() % 1'000'000;
        trades[i] = {1 + rng() % 10'000'000, o.price, o.qty, o.side, 1'765'000'000'000'000'000ull + rng() % 1'000'000'000'000ull};
        levels[i] = {o.side, o.price, 1 + rng() % 5'000, 1 + static_cast<std::uint32_t>(rng() % 30)};
    }

    // Pre-encode the inputs for decoding, and prove every format round-trips.
    std::vector<std::vector<std::uint8_t>> bin_in(kMsgs);
    std::vector<std::string> fast_in(kMsgs), dom_in(kMsgs);
    double json_order = 0, json_trade = 0, json_level = 0;
    for (std::size_t i = 0; i < kMsgs; ++i) {
        proto::encode_new_order(bin_in[i], orders[i]);
        json::fast::encode_new_order(fast_in[i], orders[i]);
        dom_in[i] = json::dom::encode_new_order(orders[i]);
        proto::ClientMsg m;
        std::size_t used = 0;
        NewOrder a, b, c, d;
        const bool ok = proto::decode_client(bin_in[i].data(), bin_in[i].size(), m, used) == proto::Decode::Ok &&
                        same(m.order, orders[i]) && json::fast::decode_new_order(fast_in[i], a) && same(a, orders[i]) &&
                        json::dom::decode_new_order(dom_in[i], b) && same(b, orders[i]) &&
                        // each JSON decoder also reads the other encoder's output
                        json::fast::decode_new_order(dom_in[i], c) && same(c, orders[i]) &&
                        json::dom::decode_new_order(fast_in[i], d) && same(d, orders[i]);
        std::string t, l;
        json::fast::encode_trade(t, trades[i]);
        json::fast::encode_level(l, levels[i].side, levels[i].price, levels[i].qty, levels[i].count);
        if (!ok || t.size() != json::dom::encode_trade(trades[i]).size() ||
            l.size() != json::dom::encode_level(levels[i].side, levels[i].price, levels[i].qty, levels[i].count).size()) {
            std::printf("ROUND-TRIP MISMATCH on message %zu\n", i);
            return 1;
        }
        json_order += static_cast<double>(fast_in[i].size()) / kMsgs;
        json_trade += static_cast<double>(t.size()) / kMsgs;
        json_level += static_cast<double>(l.size()) / kMsgs;
    }
    std::printf("example JSON order: %s\n", fast_in[0].c_str());

    table("Server DECODES a new order", proto::kNewOrderSize, json_order,
          [&](std::size_t i) {
              proto::ClientMsg m;
              std::size_t used = 0;
              proto::decode_client(bin_in[i].data(), bin_in[i].size(), m, used);
              return digest(m.order) + used;
          },
          [&](std::size_t i) { NewOrder o; json::fast::decode_new_order(fast_in[i], o); return digest(o); },
          [&](std::size_t i) { NewOrder o; json::dom::decode_new_order(fast_in[i], o); return digest(o); });

    std::vector<std::uint8_t> bout;
    std::string jout;
    table("Server ENCODES a trade", proto::kTradeSize, json_trade,
          [&](std::size_t i) {
              const auto& t = trades[i];
              bout.clear();
              proto::encode_trade(bout, t.id, t.price, t.qty, t.side, t.ts_ns);
              return std::uint64_t{bout[8]} + bout.size();
          },
          [&](std::size_t i) { jout.clear(); json::fast::encode_trade(jout, trades[i]); return static_cast<std::uint64_t>(jout[30]) + jout.size(); },
          [&](std::size_t i) { const std::string s = json::dom::encode_trade(trades[i]); return static_cast<std::uint64_t>(s[30]) + s.size(); });

    table("Server ENCODES an order book level update", proto::kLevelSize, json_level,
          [&](std::size_t i) {
              const auto& l = levels[i];
              bout.clear();
              proto::encode_level(bout, l.side, l.price, l.qty, l.count);
              return std::uint64_t{bout[8]} + bout.size();
          },
          [&](std::size_t i) { const auto& l = levels[i]; jout.clear(); json::fast::encode_level(jout, l.side, l.price, l.qty, l.count); return static_cast<std::uint64_t>(jout[30]) + jout.size(); },
          [&](std::size_t i) { const auto& l = levels[i]; const std::string s = json::dom::encode_level(l.side, l.price, l.qty, l.count); return static_cast<std::uint64_t>(s[30]) + s.size(); });
    return 0;
}
