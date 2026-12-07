// Replaces global operator new/delete to count heap allocations.
// Include in exactly ONE translation unit of an executable.
#pragma once

#include <cstddef>
#include <cstdlib>
#include <new>

namespace alloc_counter {
inline std::size_t g_allocations = 0;
inline std::size_t count() noexcept { return g_allocations; }
}  // namespace alloc_counter

void* operator new(std::size_t n) {
    ++alloc_counter::g_allocations;
    if (void* p = std::malloc(n ? n : 1)) return p;
    throw std::bad_alloc();
}
void* operator new[](std::size_t n) {
    ++alloc_counter::g_allocations;
    if (void* p = std::malloc(n ? n : 1)) return p;
    throw std::bad_alloc();
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }
