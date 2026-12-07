// Low-overhead timestamp source for latency measurement.
// Uses the CPU time-stamp counter on x86-64 (calibrated against steady_clock),
// falling back to std::chrono::steady_clock elsewhere.
#pragma once

#include <chrono>
#include <cstdint>

#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
#include <intrin.h>
#define LOB_HAS_TSC 1
#elif (defined(__GNUC__) || defined(__clang__)) && (defined(__x86_64__) || defined(__i386__))
#include <x86intrin.h>
#define LOB_HAS_TSC 1
#else
#define LOB_HAS_TSC 0
#endif

namespace lob {

class TscClock {
public:
    TscClock() { calibrate(); }

    [[nodiscard]] static std::uint64_t ticks() noexcept {
#if LOB_HAS_TSC
        return __rdtsc();
#else
        return static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
#endif
    }

    [[nodiscard]] double to_ns(std::uint64_t dticks) const noexcept { return static_cast<double>(dticks) * ns_per_tick_; }
    [[nodiscard]] double ns_per_tick() const noexcept { return ns_per_tick_; }

private:
    void calibrate() {
#if LOB_HAS_TSC
        using namespace std::chrono;
        const auto t0 = steady_clock::now();
        const std::uint64_t c0 = ticks();
        while (steady_clock::now() - t0 < milliseconds(50)) {}
        const auto t1 = steady_clock::now();
        const std::uint64_t c1 = ticks();
        ns_per_tick_ = static_cast<double>(duration_cast<nanoseconds>(t1 - t0).count()) / static_cast<double>(c1 - c0);
#else
        using P = std::chrono::steady_clock::period;
        ns_per_tick_ = 1e9 * static_cast<double>(P::num) / static_cast<double>(P::den);
#endif
    }

    double ns_per_tick_ = 1.0;
};

}  // namespace lob
