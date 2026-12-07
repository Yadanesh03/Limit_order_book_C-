// Matching-engine benchmark: throughput and latency against simpler designs.
//
// Order streams are generated up front, so RNG cost is never timed. Within one
// table every design replays exactly the same orders, and the run fails unless
// they all produce identical trades. Designs take turns (one run each per
// round) so that thermal throttling affects all of them alike; the table shows
// the median round.
//
//   lob_bench [ops]     ops in the realistic stream (default 2,000,000)
#include "alloc_counter.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <random>
#include <string>
#include <vector>

#include "baselines.hpp"
#include "lob/order_book.hpp"
#include "lob/tsc_clock.hpp"

using namespace lob;
using baseline::TradeHash;

namespace {

struct Op {
    enum Kind : std::uint8_t { New, Cancel, Replace } kind;
    NewOrder order;   // New
    OrderId  id;      // Cancel / Replace
    Price    price;   // Replace
    Qty      qty;     // Replace
};

constexpr Price       kMid      = 100'000;
constexpr std::size_t kExpected = 1 << 16;  // pre-sizing given to every design

BookConfig bench_cfg() {
    BookConfig c;
    c.min_price = 1;
    c.max_price = 200'000;
    c.expected_orders = kExpected;
    return c;
}

// ---------------------------------------------------------------- order streams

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

// A tiny, hot book: 60% limit, 10% market, 30% cancel, prices within a few
// ticks of the mid, so only a handful of levels and orders are ever live.
// Cancels may name orders that have already been filled.
std::vector<Op> make_small_book_stream(std::size_t n, std::uint64_t seed) {
    std::mt19937_64 rng(seed);
    std::lognormal_distribution<double> offset(0.0, 0.3);
    std::uniform_real_distribution<double> uni(0.0, 1.0);
    std::vector<Op> ops;
    ops.reserve(n);
    std::vector<OrderId> candidates;
    OrderId next_id = 1;
    for (std::size_t i = 0; i < n; ++i) {
        const double r = uni(rng);
        Op op{};
        if (r >= 0.7 && !candidates.empty()) {
            op.kind = Op::Cancel;
            const std::size_t k = rng() % candidates.size();
            op.id = candidates[k];
            candidates[k] = candidates.back();
            candidates.pop_back();
        } else {
            op.kind = Op::New;
            NewOrder& o = op.order;
            o.owner = 1;
            o.side = rng() & 1 ? Side::Buy : Side::Sell;
            o.qty = 1 + static_cast<Qty>(rng() % 100);
            if (r >= 0.6 && r < 0.7) {
                o.type = OrderType::Market;
                o.tif = TimeInForce::IOC;
            } else {
                const Price d = std::max<Price>(1, std::llround(offset(rng)));
                o.price = kMid + (rng() & 1 ? d : -d);
                candidates.push_back(next_id);
            }
            ++next_id;
        }
        ops.push_back(op);
    }
    return ops;
}

// ------------------------------------------------------------------ harness

struct HashingListener : NullListener {
    TradeHash h;
    void on_trade(const Trade& t) noexcept { h.add(t.maker_id, t.taker_id, t.price, t.qty); }
};

class Engine {
public:
    explicit Engine(std::size_t) {}
    void submit(const NewOrder& r) { book_.submit(r); }
    void cancel(OrderId id) { book_.cancel(id, kAdminOwner); }
    void replace(OrderId id, Price p, Qty q) { book_.replace(id, kAdminOwner, p, q); }
    [[nodiscard]] TradeHash trades() const { return listener_.h; }
    [[nodiscard]] const OrderBook<HashingListener>& book() const { return book_; }

private:
    HashingListener            listener_;
    OrderBook<HashingListener> book_{bench_cfg(), listener_};
};

template <class Book>
inline void apply(Book& b, const Op& op) {
    switch (op.kind) {
        case Op::New: b.submit(op.order); break;
        case Op::Cancel: b.cancel(op.id); break;
        case Op::Replace: b.replace(op.id, op.price, op.qty); break;
    }
}

double median(std::vector<double> v) {
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}

struct Result {
    const char*         name;
    std::vector<double> mops, p50, p99, p999;
    double              allocs_per_op = 0;
    TradeHash           trades;
};

template <class Book>
void run_once(Result& r, const std::vector<Op>& ops, const TscClock& clock) {
    const double n = static_cast<double>(ops.size());
    {   // throughput: no per-op timing
        auto book = std::make_unique<Book>(kExpected);
        const std::size_t a0 = alloc_counter::count();
        const auto t0 = std::chrono::steady_clock::now();
        for (const Op& op : ops) apply(*book, op);
        const auto t1 = std::chrono::steady_clock::now();
        r.allocs_per_op = static_cast<double>(alloc_counter::count() - a0) / n;
        r.mops.push_back(n / std::chrono::duration<double>(t1 - t0).count() / 1e6);
        r.trades = book->trades();
    }
    {   // latency: every op timed (figures include ~10-20 ns of timer overhead)
        auto book = std::make_unique<Book>(kExpected);
        std::vector<std::uint64_t> lat;
        lat.reserve(ops.size());
        for (const Op& op : ops) {
            const std::uint64_t a = TscClock::ticks();
            apply(*book, op);
            lat.push_back(TscClock::ticks() - a);
        }
        std::sort(lat.begin(), lat.end());
        auto pct = [&](double q) { return clock.to_ns(lat[static_cast<std::size_t>(q * (n - 1))]); };
        r.p50.push_back(pct(0.50));
        r.p99.push_back(pct(0.99));
        r.p999.push_back(pct(0.999));
    }
}

// Runs every design on `ops`, prints a table, returns false on a trade mismatch.
template <class... Books>
bool compare(const char* title, const std::vector<Op>& ops, int rounds, const TscClock& clock,
             std::vector<Result> results) {
    for (int k = 0; k < rounds; ++k) {
        std::size_t i = 0;
        (run_once<Books>(results[i++], ops, clock), ...);
    }
    std::printf("\n%s\n%zu ops, %llu trades, median of %d rounds\n", title, ops.size(),
                static_cast<unsigned long long>(results[0].trades.count), rounds);
    std::printf("  %-38s %8s %15s %8s %8s %8s %9s %8s\n", "design", "M ops/s", "(min-max)", "p50 ns", "p99 ns",
                "p99.9 ns", "allocs/op", "engine");
    bool ok = true;
    for (const Result& r : results) {
        // Ratio per round, then the median: each pair ran back to back.
        std::vector<double> ratio;
        for (std::size_t k = 0; k < r.mops.size(); ++k) ratio.push_back(results[0].mops[k] / r.mops[k]);
        char range[32];
        std::snprintf(range, sizeof range, "(%.2f-%.2f)", *std::min_element(r.mops.begin(), r.mops.end()),
                      *std::max_element(r.mops.begin(), r.mops.end()));
        const bool same = r.trades == results[0].trades;
        ok = ok && same;
        std::printf("  %-38s %8.2f %15s %8.0f %8.0f %8.0f %9.2f %7.1fx%s\n", r.name, median(r.mops), range,
                    median(r.p50), median(r.p99), median(r.p999), r.allocs_per_op, median(ratio),
                    same ? "" : "  TRADES DIFFER");
    }
    return ok;
}

}  // namespace

int main(int argc, char** argv) {
    const std::size_t n = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 2'000'000;
    if (n < 1000) {
        std::fprintf(stderr, "usage: lob_bench [ops >= 1000]\n");
        return 2;
    }
    const TscClock clock;
    const std::vector<Op> ops = make_stream(n, 2024);
    std::size_t news = 0, cancels = 0;
    for (const Op& o : ops) {
        news += o.kind == Op::New;
        cancels += o.kind == Op::Cancel;
    }
    const double total = static_cast<double>(n);
    std::printf("realistic stream: %.0f%% new, %.0f%% cancel, %.0f%% replace\n", 100.0 * static_cast<double>(news) / total,
                100.0 * static_cast<double>(cancels) / total, 100.0 * static_cast<double>(n - news - cancels) / total);
    {
        Engine e(kExpected);
        for (const Op& op : ops) apply(e, op);
        if (const char* err = e.book().check_invariants()) {
            std::printf("INVARIANT VIOLATION: %s\n", err);
            return 1;
        }
        std::printf("resting orders at the end: %zu\n", e.book().order_count());
    }

    using namespace baseline;
    bool ok = compare<Engine, PooledMapBook, ListMapBook, ScanCancelBook>(
        "REALISTIC BOOK (up to ~25k resting orders)", ops, 5, clock,
        {{"engine"}, {"std::map + pooled intrusive orders"}, {"std::map + std::list + iterator index"},
         {"std::map + std::list, scanning cancel"}});

    const std::vector<Op> prefix(ops.begin(), ops.begin() + static_cast<std::ptrdiff_t>(std::min<std::size_t>(n, 200'000)));
    ok &= compare<Engine, VectorBook>("REALISTIC BOOK, first orders only (the vector design is too slow for more)", prefix, 3,
                                      clock, {{"engine"}, {"unsorted vector, scans everything"}});

    ok &= compare<Engine, PooledMapBook, ListMapBook>(
        "SMALL HOT BOOK (6 or so price levels, <100 resting orders)", make_small_book_stream(100'000, 12345), 41, clock,
        {{"engine"}, {"std::map + pooled intrusive orders"}, {"std::map + std::list + iterator index"}});

    std::printf("\ntrades: %s\n", ok ? "identical across all designs" : "MISMATCH");
    return ok ? 0 : 1;
}
