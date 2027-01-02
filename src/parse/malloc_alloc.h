#pragma once

#include <cstddef>
#include <cstdlib>
#include <new>

namespace langwb {

inline void *raw_malloc(size_t n) {
  void *p = std::malloc(n ? n : 1);
  if (!p) std::abort();
  return p;
}

inline void raw_free(void *p) noexcept { std::free(p); }

// STL allocator backed directly by raw `std::malloc` / `std::free`, bypassing
// `-lgccpp`'s global `operator new` (`GC_MALLOC_UNCOLLECTABLE`). Use ONLY for
// data structures that hold zero GC-collected pointers (intern tables, ScopeId
// vectors, memo maps), so Boehm GC does not scan them as roots on every cycle.
template <class T>
struct MallocAlloc {
  using value_type = T;
  using is_always_equal = std::true_type;

  MallocAlloc() noexcept = default;
  template <class U>
  MallocAlloc(const MallocAlloc<U> &) noexcept {}

  T *allocate(size_t n) {
    if (n > static_cast<size_t>(-1) / sizeof(T)) std::abort();
    return static_cast<T *>(raw_malloc(n * sizeof(T)));
  }
  void deallocate(T *p, size_t) noexcept { raw_free(p); }

  template <class U>
  bool operator==(const MallocAlloc<U> &) const noexcept {
    return true;
  }
};

// Allocates a permanent unscanned object via `std::malloc` + placement new.
template <class T, class... Args>
T *malloc_new(Args &&...args) {
  return new (raw_malloc(sizeof(T))) T(std::forward<Args>(args)...);
}

}  // namespace langwb
