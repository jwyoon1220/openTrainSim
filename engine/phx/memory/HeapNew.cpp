// Windows: C++ allocation of a module through the PHX heap. The CRT's malloc is not replaced there
// (each module links its own CRT), so every module — program and DLLs — links this file
// (phx_heap_new): its operator new / delete go to phxHeapAllocate / phxHeapFree. A block that
// another module's CRT made and this module deletes (a third-party library handing over ownership)
// is recognised (phxHeapOwns) and given back to the CRT.
// Linux needs none of this: the heap is the process's malloc (HeapMalloc.cpp) and libstdc++'s
// operator new calls malloc.
#ifdef _WIN32

#include "phx/memory/Heap.h"

#include <cstdlib>
#include <new>

namespace {
void* allocateOrThrow(std::size_t size, std::size_t alignment) {
    void* p = phxHeapAllocate(size ? size : 1, alignment);
    if (!p) throw std::bad_alloc();
    return p;
}
void release(void* p) noexcept {
    if (!p) return;
    if (phxHeapOwns(p)) phxHeapFree(p);
    else std::free(p); // (not ours: the CRT's)
}
} // namespace

void* operator new(std::size_t n) { return allocateOrThrow(n, 16); }
void* operator new[](std::size_t n) { return allocateOrThrow(n, 16); }
void* operator new(std::size_t n, const std::nothrow_t&) noexcept { return phxHeapAllocate(n ? n : 1, 16); }
void* operator new[](std::size_t n, const std::nothrow_t&) noexcept { return phxHeapAllocate(n ? n : 1, 16); }
void* operator new(std::size_t n, std::align_val_t a) { return allocateOrThrow(n, std::size_t(a)); }
void* operator new[](std::size_t n, std::align_val_t a) { return allocateOrThrow(n, std::size_t(a)); }
void* operator new(std::size_t n, std::align_val_t a, const std::nothrow_t&) noexcept { return phxHeapAllocate(n ? n : 1, std::size_t(a)); }
void* operator new[](std::size_t n, std::align_val_t a, const std::nothrow_t&) noexcept { return phxHeapAllocate(n ? n : 1, std::size_t(a)); }

void operator delete(void* p) noexcept { release(p); }
void operator delete[](void* p) noexcept { release(p); }
void operator delete(void* p, std::size_t) noexcept { release(p); }
void operator delete[](void* p, std::size_t) noexcept { release(p); }
void operator delete(void* p, const std::nothrow_t&) noexcept { release(p); }
void operator delete[](void* p, const std::nothrow_t&) noexcept { release(p); }
void operator delete(void* p, std::align_val_t) noexcept { release(p); } // (an aligned CRT block would need _aligned_free: the CRT never hands those over)
void operator delete[](void* p, std::align_val_t) noexcept { release(p); }
void operator delete(void* p, std::size_t, std::align_val_t) noexcept { release(p); }
void operator delete[](void* p, std::size_t, std::align_val_t) noexcept { release(p); }
void operator delete(void* p, std::align_val_t, const std::nothrow_t&) noexcept { release(p); }
void operator delete[](void* p, std::align_val_t, const std::nothrow_t&) noexcept { release(p); }

#endif
