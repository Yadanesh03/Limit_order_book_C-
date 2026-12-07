// Intrusive doubly-linked FIFO queue.
//
// The links live inside the element itself (prev/next members), so pushing,
// popping and unlinking an arbitrary element are O(1) and never allocate.
// This is what gives each price level strict time priority while still
// allowing O(1) cancellation from the middle of the queue.
#pragma once

#include <concepts>
#include <cstddef>

namespace lob {

template <class T>
concept IntrusiveNode = requires(T& n) {
    { n.prev } -> std::convertible_to<T*>;
    { n.next } -> std::convertible_to<T*>;
};

template <IntrusiveNode T>
class IntrusiveFifo {
public:
    IntrusiveFifo() = default;
    IntrusiveFifo(const IntrusiveFifo&) = delete;
    IntrusiveFifo& operator=(const IntrusiveFifo&) = delete;

    [[nodiscard]] bool empty() const noexcept { return head_ == nullptr; }
    [[nodiscard]] T* front() const noexcept { return head_; }
    [[nodiscard]] T* back() const noexcept { return tail_; }

    void push_back(T* n) noexcept {
        n->prev = tail_;
        n->next = nullptr;
        if (tail_) tail_->next = n; else head_ = n;
        tail_ = n;
    }

    // Unlink `n`, which must currently be a member of this list.
    void erase(T* n) noexcept {
        if (n->prev) n->prev->next = n->next; else head_ = n->next;
        if (n->next) n->next->prev = n->prev; else tail_ = n->prev;
        n->prev = nullptr;
        n->next = nullptr;
    }

    T* pop_front() noexcept {
        T* n = head_;
        if (n) erase(n);
        return n;
    }

    template <class F>
    void for_each(F&& f) const {
        for (T* n = head_; n; n = n->next) f(*n);
    }

private:
    T* head_ = nullptr;
    T* tail_ = nullptr;
};

}  // namespace lob
