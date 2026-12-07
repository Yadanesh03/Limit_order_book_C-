// Open-addressing hash map keyed by non-zero 64-bit integers.
//
// Used as the OrderId -> Order* index. Linear probing over one contiguous
// array (cache friendly, no per-node allocation) with backward-shift deletion
// (no tombstones, so probe lengths don't degrade under heavy cancel traffic).
// Key 0 is reserved as the empty marker; OrderIds start at 1.
#pragma once

#include <algorithm>
#include <bit>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace lob {

template <class V>
class U64FlatMap {
    struct Slot {
        std::uint64_t key = 0;
        V             value{};
    };

public:
    explicit U64FlatMap(std::size_t expected_size = 1024) { rehash(capacity_for(expected_size)); }

    [[nodiscard]] std::size_t size() const noexcept { return size_; }
    [[nodiscard]] bool empty() const noexcept { return size_ == 0; }
    [[nodiscard]] std::size_t capacity() const noexcept { return slots_.size(); }

    // Make sure `n` elements fit without a rehash.
    void reserve(std::size_t n) {
        const std::size_t cap = capacity_for(n);
        if (cap > slots_.size()) rehash(cap);
    }

    [[nodiscard]] V* find(std::uint64_t key) noexcept {
        assert(key != 0);
        for (std::size_t i = home(key);; i = (i + 1) & mask_) {
            Slot& s = slots_[i];
            if (s.key == key) return &s.value;
            if (s.key == 0) return nullptr;
        }
    }
    [[nodiscard]] const V* find(std::uint64_t key) const noexcept {
        return const_cast<U64FlatMap*>(this)->find(key);
    }

    // Insert or overwrite. Returns true if a new key was inserted.
    bool insert(std::uint64_t key, const V& value) {
        assert(key != 0);
        if ((size_ + 1) * 2 > slots_.size()) rehash(slots_.size() * 2);  // keep load <= 50%
        for (std::size_t i = home(key);; i = (i + 1) & mask_) {
            Slot& s = slots_[i];
            if (s.key == key) { s.value = value; return false; }
            if (s.key == 0) { s.key = key; s.value = value; ++size_; return true; }
        }
    }

    bool erase(std::uint64_t key) noexcept {
        assert(key != 0);
        std::size_t i = home(key);
        while (slots_[i].key != key) {
            if (slots_[i].key == 0) return false;
            i = (i + 1) & mask_;
        }
        // Backward-shift deletion: pull later members of the probe run into the hole.
        std::size_t j = i;
        for (;;) {
            j = (j + 1) & mask_;
            if (slots_[j].key == 0) break;
            const std::size_t h = home(slots_[j].key);
            // Slot j may move to hole i iff its home is NOT cyclically within (i, j].
            const bool movable = (j > i) ? (h <= i || h > j) : (h <= i && h > j);
            if (movable) {
                slots_[i] = slots_[j];
                i = j;
            }
        }
        slots_[i].key = 0;
        slots_[i].value = V{};
        --size_;
        return true;
    }

    template <class F>
    void for_each(F&& f) const {
        for (const Slot& s : slots_)
            if (s.key) f(s.key, s.value);
    }

    void clear() noexcept {
        for (Slot& s : slots_) s = Slot{};
        size_ = 0;
    }

private:
    static std::size_t capacity_for(std::size_t n) {
        return std::bit_ceil(std::max<std::size_t>(16, n * 2));
    }

    // Fibonacci hashing: spreads sequential ids evenly across the table.
    [[nodiscard]] std::size_t home(std::uint64_t key) const noexcept {
        return static_cast<std::size_t>((key * 0x9E3779B97F4A7C15ull) >> shift_);
    }

    void rehash(std::size_t new_cap) {
        std::vector<Slot> old;
        old.swap(slots_);
        slots_.assign(new_cap, Slot{});
        mask_ = new_cap - 1;
        shift_ = 64 - std::countr_zero(new_cap);
        size_ = 0;
        for (const Slot& s : old)
            if (s.key) insert(s.key, s.value);
    }

    std::vector<Slot> slots_;
    std::size_t       mask_  = 0;
    int               shift_ = 64;
    std::size_t       size_  = 0;
};

}  // namespace lob
