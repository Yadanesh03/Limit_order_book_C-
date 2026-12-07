// Synthetic order flow so the UI has a live market to trade against.
//
// A "fair value" follows a random walk that is pulled toward the current mid,
// so aggressive user orders genuinely move the market. The simulator posts
// passive quotes around fair value, occasionally crosses the spread, and
// cancels its own stale orders. It has no special privileges: every command
// goes through the same gateway (and therefore the same engine API, latency
// accounting and market-data fan-out) as a browser client.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <random>
#include <vector>

#include "lob/order_book.hpp"

namespace srv {

inline constexpr lob::OwnerId kSimOwner = 0;

// Gateway must provide: OrderId submit(const NewOrder&), bool cancel(OrderId, OwnerId),
// and book() returning a const order book reference.
template <class Gateway>
class MarketSimulator {
public:
    MarketSimulator(Gateway& gw, lob::Price start_price, std::uint64_t seed = 0x5eed)
        : gw_(gw), rng_(seed), fair_(static_cast<double>(start_price)) {
        resting_.reserve(4096);
    }

    // Lay down an initial ladder of liquidity on both sides.
    void seed_book() {
        const auto f = static_cast<lob::Price>(std::llround(fair_));
        for (int k = 1; k <= 40; ++k)
            for (lob::Side s : {lob::Side::Buy, lob::Side::Sell})
                post(s, s == lob::Side::Buy ? f - k : f + k, size(), lob::TimeInForce::GTC);
    }

    // One unit of simulated flow (exactly one engine command).
    void step() {
        drift();
        const lob::Price f = static_cast<lob::Price>(std::llround(fair_));
        const double u = uni_(rng_);

        if (resting_.size() > kMaxResting || (u < 0.30 && !resting_.empty())) {
            cancel_random();
        } else if (u < 0.82) {  // passive quote, mostly 1..8 ticks from fair
            const lob::Side s = coin() ? lob::Side::Buy : lob::Side::Sell;
            const auto off = 1 + static_cast<lob::Price>(std::floor(std::abs(norm_(rng_)) * 4.0));
            post(s, s == lob::Side::Buy ? f - off : f + off, size(), lob::TimeInForce::GTC);
        } else if (u < 0.96) {  // marketable IOC limit
            const lob::Side s = coin() ? lob::Side::Buy : lob::Side::Sell;
            post(s, s == lob::Side::Buy ? f + 2 : f - 2, size(), lob::TimeInForce::IOC);
        } else {  // small market order
            lob::NewOrder r;
            r.owner = kSimOwner;
            r.side = coin() ? lob::Side::Buy : lob::Side::Sell;
            r.type = lob::OrderType::Market;
            r.tif = lob::TimeInForce::IOC;
            r.qty = std::max<lob::Qty>(1, size() / 3);
            gw_.submit(r);
        }
    }

    [[nodiscard]] double fair() const noexcept { return fair_; }

private:
    static constexpr std::size_t kMaxResting = 900;

    bool coin() { return (rng_() & 1) != 0; }

    lob::Qty size() {
        // Log-normal clip sizes: mostly small, occasionally large.
        const double x = std::exp(norm_(rng_) * 0.8 + 2.6);
        return static_cast<lob::Qty>(std::clamp(x, 1.0, 500.0));
    }

    void drift() {
        const auto& book = gw_.book();
        fair_ += norm_(rng_) * 0.35;
        const auto bb = book.best_bid();
        const auto ba = book.best_ask();
        if (bb && ba) fair_ += (static_cast<double>(*bb + *ba) / 2.0 - fair_) * 0.05;
        const auto& c = book.config();
        fair_ = std::clamp(fair_, static_cast<double>(c.min_price + 100), static_cast<double>(c.max_price - 100));
    }

    void post(lob::Side s, lob::Price p, lob::Qty q, lob::TimeInForce tif) {
        const auto& c = gw_.book().config();
        lob::NewOrder r;
        r.owner = kSimOwner;
        r.side = s;
        r.type = lob::OrderType::Limit;
        r.tif = tif;
        r.price = std::clamp(p, c.min_price, c.max_price);
        r.qty = q;
        const lob::OrderId id = gw_.submit(r);
        if (id && tif == lob::TimeInForce::GTC && gw_.book().find(id)) resting_.push_back(id);
    }

    void cancel_random() {
        // Lazily drop ids that were filled since we placed them.
        while (!resting_.empty()) {
            const std::size_t k = rng_() % resting_.size();
            const lob::OrderId id = resting_[k];
            resting_[k] = resting_.back();
            resting_.pop_back();
            if (gw_.book().find(id)) {
                gw_.cancel(id, kSimOwner);
                return;
            }
        }
    }

    Gateway&                               gw_;
    std::mt19937_64                        rng_;
    std::uniform_real_distribution<double> uni_{0.0, 1.0};
    std::normal_distribution<double>       norm_{0.0, 1.0};
    double                                 fair_;
    std::vector<lob::OrderId>              resting_;
};

}  // namespace srv
