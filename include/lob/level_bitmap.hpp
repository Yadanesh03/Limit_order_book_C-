// Two-level occupancy bitmap over tick indices.
//
// Bit i is set when the price level at tick index i has resting orders.
// A summary word tracks which 64-bit words are non-zero, so finding the next
// best price after a level empties is a handful of count-leading/trailing-zero
// instructions instead of a linear walk over empty ticks.
#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace lob {

class LevelBitmap {
public:
    static constexpr std::size_t npos = static_cast<std::size_t>(-1);

    explicit LevelBitmap(std::size_t nbits)
        : nbits_(nbits), words_((nbits + 63) / 64, 0), summary_((words_.size() + 63) / 64, 0) {}

    [[nodiscard]] std::size_t size() const noexcept { return nbits_; }

    [[nodiscard]] bool test(std::size_t i) const noexcept {
        return (words_[i >> 6] >> (i & 63)) & 1u;
    }

    void set(std::size_t i) noexcept {
        const std::size_t w = i >> 6;
        words_[w] |= bit(i & 63);
        summary_[w >> 6] |= bit(w & 63);
    }

    void clear(std::size_t i) noexcept {
        const std::size_t w = i >> 6;
        words_[w] &= ~bit(i & 63);
        if (words_[w] == 0) summary_[w >> 6] &= ~bit(w & 63);
    }

    // Lowest set index >= i, or npos.
    [[nodiscard]] std::size_t find_next(std::size_t i) const noexcept {
        if (i >= nbits_) return npos;
        std::size_t w = i >> 6;
        std::uint64_t m = words_[w] & (~0ull << (i & 63));
        if (m) return (w << 6) + std::countr_zero(m);

        const std::size_t nw = w + 1;
        if (nw >= words_.size()) return npos;
        std::size_t s = nw >> 6;
        std::uint64_t sm = summary_[s] & (~0ull << (nw & 63));
        while (!sm) {
            if (++s >= summary_.size()) return npos;
            sm = summary_[s];
        }
        w = (s << 6) + std::countr_zero(sm);
        return (w << 6) + std::countr_zero(words_[w]);
    }

    // Highest set index <= i, or npos. (i may be >= size(); it is clamped.)
    [[nodiscard]] std::size_t find_prev(std::size_t i) const noexcept {
        if (nbits_ == 0) return npos;
        if (i >= nbits_) i = nbits_ - 1;
        std::size_t w = i >> 6;
        std::uint64_t m = words_[w] & (~0ull >> (63 - (i & 63)));
        if (m) return (w << 6) + 63 - std::countl_zero(m);

        if (w == 0) return npos;
        const std::size_t pw = w - 1;
        std::size_t s = pw >> 6;
        std::uint64_t sm = summary_[s] & (~0ull >> (63 - (pw & 63)));
        while (!sm) {
            if (s == 0) return npos;
            sm = summary_[--s];
        }
        w = (s << 6) + 63 - std::countl_zero(sm);
        return (w << 6) + 63 - std::countl_zero(words_[w]);
    }

private:
    static constexpr std::uint64_t bit(std::size_t b) noexcept { return 1ull << b; }

    std::size_t                nbits_;
    std::vector<std::uint64_t> words_;
    std::vector<std::uint64_t> summary_;
};

}  // namespace lob
