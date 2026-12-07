// Throughput / latency benchmark for the matching engine.
//
// A synthetic order stream (limit, marketable, market, cancel, replace) is
// generated up front so RNG cost is excluded from timing. The same stream is
// replayed through:
//   1. the engine, untimed               -> throughput
//   2. the engine, every op timed        -> latency distribution (rdtsc)
//   3. the naive reference book (oracle) -> baseline + trade-count cross-check
#include "alloc_counter.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <string>
#include <vector>

#include "lob/order_book.hpp"
#include "lob/tsc_clock.hpp"
#include "reference_book.hpp"

using namespace lob;

namespace {

struct Op {
    enum Kind : std::uint8_t { New, Cancel, Replace } kind;
    NewOrder order;   // New
    OrderId  id;      // Cancel / Replace
    Price    price;   // Replace
    Qty      qty;     // Replace
};

struct CountingListener {
    std::uint64_t trades = 0, volume = 0, events = 0;
    void on_accept(const Order&) noexcept { ++events; }
    void on_reject(OwnerId, std::uint64_t, OrderId, RejectReason) noexcept { ++events; }
    void on_trade(const Trade& t) noexcept { ++trades; volume += t.qty; }
    void on_cancel(const Order&, Qty, CancelReason) noexcept { ++events; }
    void on_replace(const Order&, Price, Qty) noexcept { ++events; }
    void on_level(Side, Price, std::uint64_t, std::uint32_t) noexcept { ++events; }
};

constexpr Price kMid = 100'000;

BookConfig bench_cfg();

// The generator drives a real engine so that cancels and replaces target
// orders that are actually resting (like real quote churn), and keeps the
// book at a realistic size (~25k resting orders). The recorded stream is then
// replayed on fresh books; the engine is deterministic, so replays see
// exactly the same state.
std::vector<Op> make_stream(std::size_t n, std::uint64_t seed) {
    std::mt19937_64 rng(seed);
    std::normal_distribution<double> nd(0.0, 1.0);
    std::vector<Op> ops;
    ops.reserve(n);
    NullListener null;
    OrderBook<NullListener> book(bench_cfg(), null);
    std::vector<OrderId> live;
    live.reserve(1 << 20);
    double mid = static_cast<double>(kMid);

    // Random resting order id, dropping ids that have since been filled.
    auto pick_live = [&]() -> OrderId {
        while (!live.empty()) {
            const std::size_t k = rng() % live.size();
            const OrderId id = live[k];
            if (book.find(id)) return id;
            live[k] = live.back();
            live.pop_back();
        }
        return 0;
    };

    for (std::size_t i = 0; i < n; ++i) {
        mid += nd(rng) * 0.05;
        const Price m = static_cast<Price>(std::llround(mid));
        const int r = static_cast<int>(rng() % 100);
        Op op{};
        const bool crowded = book.order_count() > 25'000;
        const OrderId target = (r >= 62 || (crowded && r < 75)) ? pick_live() : 0;
        if (target == 0) {
            op.kind = Op::New;
            NewOrder& o = op.order;
            o.owner = 1 + static_cast<OwnerId>(rng() % 64);
            o.side = rng() & 1 ? Side::Buy : Side::Sell;
            o.qty = 1 + static_cast<Qty>(rng() % 200);
            const int t = static_cast<int>(rng() % 100);
            if (t < 3) {
                o.type = OrderType::Market;
                o.tif = TimeInForce::IOC;
            } else {
                o.type = OrderType::Limit;
                o.tif = t < 8 ? TimeInForce::IOC : TimeInForce::GTC;
                // passive quotes 1..~60 ticks away, ~8% priced through the touch
                const Price off = 1 + static_cast<Price>(std::abs(nd(rng)) * 20.0);
                const bool through = rng() % 100 < 8;
                const Price signed_off = (o.side == Side::Buy) != through ? -off : off;
                o.price = m + signed_off;
            }
            const OrderId id = book.submit(o);
            if (book.find(id)) live.push_back(id);
        } else if (r < 94 || crowded) {
            op.kind = Op::Cancel;
            op.id = target;
            book.cancel(op.id, kAdminOwner);
        } else {
            op.kind = Op::Replace;
            op.id = target;
            const Order* cur = book.find(target);
            // half amend in place (qty down, keeps priority), half re-price
            if (rng() & 1) {
                op.price = cur->price;
                op.qty = std::max<Qty>(1, cur->qty / 2);
            } else {
                op.price = m + static_cast<Price>(nd(rng) * 20.0);
                op.qty = 1 + static_cast<Qty>(rng() % 200);
            }
            book.replace(op.id, kAdminOwner, op.price, op.qty);
        }
        ops.push_back(op);
    }
    return ops;
}

BookConfig bench_cfg() {
    BookConfig c;
    c.min_price = 1;
    c.max_price = 200'000;
    c.expected_orders = 1 << 20;
    return c;
}

template <class Book>
inline void apply(Book& b, const Op& op) {
    switch (op.kind) {
        case Op::New: b.submit(op.order); break;
        case Op::Cancel: b.cancel(op.id, kAdminOwner); break;
        case Op::Replace: b.replace(op.id, kAdminOwner, op.price, op.qty); break;
    }
}

}  // namespace

int main(int argc, char** argv) {
    const std::size_t n = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 5'000'000;
    std::printf("generating %zu ops...\n", n);
    const auto ops = make_stream(n, 2024);
    std::size_t news = 0, cancels = 0, replaces = 0;
    for (const auto& o : ops) (o.kind == Op::New ? news : o.kind == Op::Cancel ? cancels : replaces)++;
    std::printf("mix: %.1f%% new, %.1f%% cancel, %.1f%% replace\n\n", 100.0 * news / n, 100.0 * cancels / n,
                100.0 * replaces / n);

    TscClock clock;

    // 1. Throughput.
    double engine_mops = 0;
    std::uint64_t engine_trades = 0;
    {
        CountingListener l;
        OrderBook<CountingListener> book(bench_cfg(), l);
        const std::size_t allocs0 = alloc_counter::count();
        const auto t0 = std::chrono::steady_clock::now();
        for (const auto& op : ops) apply(book, op);
        const auto t1 = std::chrono::steady_clock::now();
        const std::size_t allocs = alloc_counter::count() - allocs0;
        const double secs = std::chrono::duration<double>(t1 - t0).count();
        engine_mops = static_cast<double>(n) / secs / 1e6;
        engine_trades = l.trades;
        std::printf("[engine] throughput      %8.2f M ops/s   (%.1f ns/op avg, %.3f s total)\n", engine_mops,
                    secs * 1e9 / static_cast<double>(n), secs);
        std::printf("[engine] trades          %8llu   volume %llu   resting at end %zu\n",
                    static_cast<unsigned long long>(l.trades), static_cast<unsigned long long>(l.volume),
                    book.order_count());
        std::printf("[engine] heap allocs     %8zu   (pool growths %zu)\n", allocs, book.pool_growths());
        if (const char* err = book.check_invariants()) {
            std::printf("INVARIANT VIOLATION: %s\n", err);
            return 1;
        }
    }

    // 2. Per-op latency.
    {
        CountingListener l;
        OrderBook<CountingListener> book(bench_cfg(), l);
        std::vector<std::uint32_t> lat;
        lat.reserve(n);
        for (const auto& op : ops) {
            const std::uint64_t a = TscClock::ticks();
            apply(book, op);
            const std::uint64_t b = TscClock::ticks();
            lat.push_back(static_cast<std::uint32_t>(std::min<std::uint64_t>(b - a, 0xFFFFFFFFu)));
        }
        std::sort(lat.begin(), lat.end());
        auto pct = [&](double q) {
            return clock.to_ns(lat[std::min(lat.size() - 1, static_cast<std::size_t>(q * static_cast<double>(lat.size())))]);
        };
        std::printf("[engine] latency (ns)    p50 %.0f   p90 %.0f   p99 %.0f   p99.9 %.0f   max %.0f\n", pct(0.50),
                    pct(0.90), pct(0.99), pct(0.999), clock.to_ns(lat.back()));
    }

    // 3. Baseline: std::map + std::list + unordered_map reference book.
    {
        const std::size_t m = std::min<std::size_t>(n, 1'000'000);
        ref::ReferenceBook book(1, 200'000);
        book.trades.reserve(m);
        const auto t0 = std::chrono::steady_clock::now();
        for (std::size_t i = 0; i < m; ++i) apply(book, ops[i]);
        const auto t1 = std::chrono::steady_clock::now();
        const double secs = std::chrono::duration<double>(t1 - t0).count();
        const double mops = static_cast<double>(m) / secs / 1e6;
        std::printf("\n[naive reference book: std::map + std::list, linear cancel]  %.2f M ops/s on first %zu ops"
                    "  (engine %.1fx)\n", mops, m, engine_mops / mops);

        // Cross-check: same number of trades over the same prefix.
        CountingListener l;
        OrderBook<CountingListener> eb(bench_cfg(), l);
        for (std::size_t i = 0; i < m; ++i) apply(eb, ops[i]);
        std::printf("[cross-check] trades over prefix: engine %llu, reference %zu  %s\n",
                    static_cast<unsigned long long>(l.trades), book.trades.size(),
                    l.trades == book.trades.size() ? "(match)" : "(MISMATCH)");
        if (l.trades != book.trades.size()) return 1;
    }
    (void)engine_trades;
    return 0;
}
