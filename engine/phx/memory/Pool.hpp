#pragma once
// C++ over the object pools (Pool.h):
//
//   Pool<T>          a pool of its own for T (create / destroy run constructors and destructors)
//   PoolAllocator<T> an allocator for node containers (std::list, std::map, std::unordered_map
//                    nodes): single objects come from the shared pool of their size, arrays
//                    (bucket tables) from the heap
#include "phx/memory/Pool.h"

#include <cstddef>
#include <new>
#include <utility>

namespace phx::mem {

template <class T> class Pool {
    static_assert(sizeof(T) <= 8192, "pools hold blocks up to 8 KiB");
    static_assert(alignof(T) <= 16, "pool blocks are 16-byte aligned");

public:
    explicit Pool(const char* name) : pool_(phxPoolCreate(name, sizeof(T))) {
        if (!pool_) throw std::bad_alloc();
    }
    ~Pool() { phxPoolDestroy(pool_); }
    Pool(const Pool&) = delete;
    Pool& operator=(const Pool&) = delete;

    template <class... A> T* create(A&&... args) {
        void* b = phxPoolAllocate(pool_);
        if (!b) throw std::bad_alloc();
        try {
            return ::new (b) T(std::forward<A>(args)...);
        } catch (...) {
            phxPoolFree(pool_, b);
            throw;
        }
    }
    void destroy(T* p) {
        if (!p) return;
        p->~T();
        phxPoolFree(pool_, p);
    }

private:
    PhxPool* pool_;
};

template <class T> struct PoolAllocator {
    using value_type = T;
    PoolAllocator() noexcept = default;
    template <class U> PoolAllocator(const PoolAllocator<U>&) noexcept {}
    T* allocate(std::size_t n) {
        if (n == 1 && sizeof(T) <= 8192 && alignof(T) <= 16) {
            static PhxPool* const pool = phxPoolForSize(sizeof(T));
            if (void* b = phxPoolAllocate(pool)) return static_cast<T*>(b);
            throw std::bad_alloc();
        }
        void* p = phxHeapAllocate(n * sizeof(T), alignof(T) > 16 ? alignof(T) : 16);
        if (!p) throw std::bad_alloc();
        return static_cast<T*>(p);
    }
    void deallocate(T* p, std::size_t n) noexcept {
        if (n == 1 && sizeof(T) <= 8192 && alignof(T) <= 16) {
            static PhxPool* const pool = phxPoolForSize(sizeof(T));
            phxPoolFree(pool, p);
        } else {
            phxHeapFree(p);
        }
    }
    template <class U> bool operator==(const PoolAllocator<U>&) const noexcept { return true; }
};

} // namespace phx::mem
