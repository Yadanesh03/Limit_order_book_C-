// Fixed-size object pool (slab allocator with an intrusive free list).
//
// Storage is carved out of large chunks allocated up front. create()/destroy()
// just pop/push a free-list node, so the matching hot path never touches the
// general-purpose heap. If the pool is exhausted it grows by one chunk; size
// the initial capacity for the expected number of live orders to avoid that.
#pragma once

#include <cstddef>
#include <memory>
#include <new>
#include <utility>
#include <vector>

namespace lob {

template <class T>
class ObjectPool {
    union Slot {
        Slot* next;
        alignas(T) unsigned char storage[sizeof(T)];
    };

public:
    explicit ObjectPool(std::size_t initial_capacity, std::size_t chunk_size = 0)
        : chunk_size_(chunk_size ? chunk_size : (initial_capacity ? initial_capacity : 1024)) {
        if (initial_capacity) add_chunk(initial_capacity);
    }

    ObjectPool(const ObjectPool&) = delete;
    ObjectPool& operator=(const ObjectPool&) = delete;

    template <class... Args>
    [[nodiscard]] T* create(Args&&... args) {
        if (!free_) add_chunk(chunk_size_);  // cold path
        Slot* s = free_;
        free_ = s->next;
        ++in_use_;
        return ::new (static_cast<void*>(s->storage)) T(std::forward<Args>(args)...);
    }

    void destroy(T* p) noexcept {
        p->~T();
        Slot* s = reinterpret_cast<Slot*>(p);  // storage is at offset 0 of Slot
        s->next = free_;
        free_ = s;
        --in_use_;
    }

    [[nodiscard]] std::size_t capacity() const noexcept { return capacity_; }
    [[nodiscard]] std::size_t in_use() const noexcept { return in_use_; }
    [[nodiscard]] std::size_t growths() const noexcept { return growths_; }

private:
    void add_chunk(std::size_t n) {
        auto chunk = std::make_unique<Slot[]>(n);
        // Thread the new slots onto the free list in address order.
        for (std::size_t i = 0; i + 1 < n; ++i) chunk[i].next = &chunk[i + 1];
        chunk[n - 1].next = free_;
        free_ = &chunk[0];
        chunks_.push_back(std::move(chunk));
        if (capacity_) ++growths_;
        capacity_ += n;
    }

    std::vector<std::unique_ptr<Slot[]>> chunks_;
    Slot*       free_       = nullptr;
    std::size_t chunk_size_ = 0;
    std::size_t capacity_   = 0;
    std::size_t in_use_     = 0;
    std::size_t growths_    = 0;
};

}  // namespace lob
