// The heap as the process's malloc (Linux, glibc): the C library's allocation functions defined
// here are the ones every library of the process binds to (this library is linked before the C
// library). operator new / delete of libstdc++ call malloc / free, so C++ comes here too.
//
// Pointers the heap did not make — allocated before it was in place, or by the C library's own
// functions called directly (__libc_malloc) — are recognised (Heap.h phxHeapOwns) and handed
// back to the C library.
//
// PHX_HEAP=system in the environment (read once, at the first call): everything goes to the
// C library instead (A/B comparisons without a rebuild). Ignored under a locked policy (Release).
#include <cstddef> // (__GLIBC__ is defined by the C library's headers)

#if defined(__linux__) && defined(__GLIBC__) && defined(PHX_HEAP_REPLACE_MALLOC)

#include "phx/memory/Heap.h"

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <malloc.h>

namespace phx::heap {
void* allocate(std::size_t size, std::size_t alignment, bool zero);
bool release(void* p);
std::size_t usableSize(const void* p);
void* reallocate(void* p, std::size_t size);
void noteForeignFree();
} // namespace phx::heap

extern "C" {
void* __libc_malloc(size_t);
void __libc_free(void*);
void* __libc_calloc(size_t, size_t);
void* __libc_realloc(void*, size_t);
void* __libc_memalign(size_t, size_t);
}

namespace {
// 0 unknown, 1 the heap, 2 the C library
int gMode = 0;
inline bool useSystem() {
    if (__builtin_expect(gMode == 0, 0)) {
        const char* e = std::getenv("PHX_HEAP"); // (getenv does not allocate)
#ifdef PHX_HEAP_POLICY_LOCKED
        (void)e;
        gMode = 1; // (a locked policy: the hardened heap cannot be switched off from outside)
#else
        gMode = e && std::strcmp(e, "system") == 0 ? 2 : 1;
#endif
    }
    return gMode == 2;
}
inline bool overflow(size_t a, size_t b, size_t* out) { return __builtin_mul_overflow(a, b, out); }
} // namespace

namespace phx::heap {
bool replacingMalloc() { return !useSystem(); }
} // namespace phx::heap

#define PHX_MALLOC_API extern "C" __attribute__((visibility("default")))

PHX_MALLOC_API void* malloc(size_t size) {
    if (useSystem()) return __libc_malloc(size);
    void* p = phx::heap::allocate(size, 16, false);
    if (!p) errno = ENOMEM;
    return p;
}

PHX_MALLOC_API void free(void* p) {
    if (!p) return;
    if (useSystem() || !phx::heap::release(p)) {
        if (!useSystem()) phx::heap::noteForeignFree();
        __libc_free(p);
    }
}

PHX_MALLOC_API void* calloc(size_t n, size_t size) {
    size_t total;
    if (overflow(n, size, &total)) {
        errno = ENOMEM;
        return nullptr;
    }
    if (useSystem()) return __libc_calloc(n, size);
    void* p = phx::heap::allocate(total, 16, true);
    if (!p) errno = ENOMEM;
    return p;
}

PHX_MALLOC_API void* realloc(void* p, size_t size) {
    if (useSystem()) return __libc_realloc(p, size);
    if (p && !phxHeapOwns(p)) return __libc_realloc(p, size); // (the C library's: it moves it)
    if (p && size == 0) {
        free(p);
        return nullptr;
    }
    void* q = phx::heap::reallocate(p, size);
    if (!q) errno = ENOMEM;
    return q;
}

PHX_MALLOC_API void* reallocarray(void* p, size_t n, size_t size) {
    size_t total;
    if (overflow(n, size, &total)) {
        errno = ENOMEM;
        return nullptr;
    }
    return realloc(p, total);
}

PHX_MALLOC_API void* memalign(size_t alignment, size_t size) {
    if (useSystem()) return __libc_memalign(alignment, size);
    if (alignment & (alignment - 1)) {
        errno = EINVAL;
        return nullptr;
    }
    void* p = phx::heap::allocate(size, alignment, false);
    if (!p) errno = ENOMEM;
    return p;
}

PHX_MALLOC_API int posix_memalign(void** out, size_t alignment, size_t size) {
    if (alignment < sizeof(void*) || (alignment & (alignment - 1))) return EINVAL;
    void* p = useSystem() ? __libc_memalign(alignment, size) : phx::heap::allocate(size, alignment, false);
    if (!p) return ENOMEM;
    *out = p;
    return 0;
}

PHX_MALLOC_API void* aligned_alloc(size_t alignment, size_t size) { return memalign(alignment, size); }
PHX_MALLOC_API void* valloc(size_t size) { return memalign(4096, size); }
PHX_MALLOC_API void* pvalloc(size_t size) { return memalign(4096, (size + 4095) & ~size_t(4095)); }

PHX_MALLOC_API size_t malloc_usable_size(void* p) {
    if (!p) return 0;
    if (!useSystem() && phxHeapOwns(p)) return phx::heap::usableSize(p);
    // the C library's block: its own answer
    using Fn = size_t (*)(void*);
    static Fn libc = reinterpret_cast<Fn>(dlsym(RTLD_NEXT, "malloc_usable_size"));
    return libc ? libc(p) : 0;
}

#endif
