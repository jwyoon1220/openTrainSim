// PHX object pools (Pool.h): 64 KiB slabs of one block size, per-thread caches, out-of-band live
// bits, safe-linked free lists, empty slabs returned after a delay.
#define PHX_HEAP_BUILD 1
#include "phx/memory/Pool.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <sched.h>
#endif

namespace phx::heap {
std::uint64_t poolSecret();                              // (Heap.cpp: the heap's secret)
[[noreturn]] void poolCorruption(const char* what, const void* at); // (Heap.cpp)
} // namespace phx::heap

namespace {

using u8 = std::uint8_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using uptr = std::uintptr_t;

constexpr std::size_t kSlabSize = std::size_t(64) << 10;
constexpr u32 kMaxBlock = 8192;
constexpr u32 kCacheCap = 32;
constexpr u32 kMaxThreads = 256;
constexpr u32 kMaxPools = 1024;
constexpr u64 kSlabMagic = 0x50485853'4C4142ull; // "PHXSLAB"
constexpr u64 kDecayNs = 1000000000ull;

u64 nowNs() { return u64(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()); }

class Lock {
public:
    void lock() {
        while (flag_.exchange(true, std::memory_order_acquire))
            while (flag_.load(std::memory_order_relaxed)) {
#ifdef _WIN32
                SwitchToThread();
#else
                sched_yield();
#endif
            }
    }
    void unlock() { flag_.store(false, std::memory_order_release); }

private:
    std::atomic<bool> flag_{false};
};
struct Guard {
    explicit Guard(Lock& l) : l_(l) { l_.lock(); }
    ~Guard() { l_.unlock(); }
    Lock& l_;
};

struct Slab {
    u64 magic;
    PhxPool* pool;
    Slab* next; // the pool's partial or empty list
    Slab* prev;
    void* freelist;      // safe-linked
    u32 freeCount, bump; // free blocks (list + never used), blocks handed out from the tail so far
    u64 emptySince;
    u8* blocks;
    std::atomic<u64> live[kSlabSize / 16 / 64]; // a bit per block: handed out
};

struct Cache {
    void* items[kCacheCap];
    u32 count;
};

} // namespace

struct PhxPool {
    const char* name;
    u32 blockSize, blocksPerSlab, index;
    Lock lock;
    Slab* partial = nullptr; // slabs with free blocks (not all free)
    Slab* empty = nullptr;   // all free (kept for the decay)
    u64 slabs = 0, emptySlabs = 0;
    std::atomic<u64> live{0}, allocations{0};
    Cache* caches[kMaxThreads] = {};
    bool shared = false;
};

namespace {

Lock gRegistry;
PhxPool* gPools[kMaxPools];
u32 gPoolCount = 0;
std::atomic<PhxPool*> gBySize[kMaxBlock / 16 + 1];

// thread indices (a cache slot per pool), reused after a thread ends
Lock gIndexLock;
bool gIndexUsed[kMaxThreads];

void flushCache(PhxPool* p, Cache* c, u32 keep);

struct ThreadSlot {
    int index = -1;
    ~ThreadSlot() { // the thread ends: its cached blocks back to their slabs, the index free
        if (index < 0) return;
        Guard r(gRegistry);
        for (u32 i = 0; i < gPoolCount; ++i)
            if (PhxPool* p = gPools[i])
                if (Cache* c = p->caches[index]) {
                    flushCache(p, c, 0);
                    p->caches[index] = nullptr;
                    phxHeapFree(c);
                }
        Guard l(gIndexLock);
        gIndexUsed[index] = false;
        index = -1;
    }
};
thread_local ThreadSlot tSlot;

int threadIndex() {
    if (tSlot.index >= 0) return tSlot.index;
    Guard l(gIndexLock);
    for (u32 i = 0; i < kMaxThreads; ++i)
        if (!gIndexUsed[i]) {
            gIndexUsed[i] = true;
            return tSlot.index = int(i);
        }
    return -1; // (more threads than slots: straight to the slabs)
}

inline Slab* slabOf(const void* b) { return reinterpret_cast<Slab*>(uptr(b) & ~uptr(kSlabSize - 1)); }
inline uptr link(const void* next, const void* at) { return uptr(next) ^ (uptr(at) >> 12) ^ phx::heap::poolSecret(); }
inline void* unlink(uptr v, const void* at) { return reinterpret_cast<void*>(v ^ (uptr(at) >> 12) ^ phx::heap::poolSecret()); }

void listRemove(Slab*& head, Slab* s) {
    if (s->prev) s->prev->next = s->next;
    else head = s->next;
    if (s->next) s->next->prev = s->prev;
    s->next = s->prev = nullptr;
}
void listPush(Slab*& head, Slab* s) {
    s->prev = nullptr, s->next = head;
    if (head) head->prev = s;
    head = s;
}

Slab* newSlab(PhxPool* p) {
    const u32 old = phxHeapTagSet(phxHeapTagRegister("pool"));
    auto* s = static_cast<Slab*>(phxHeapAllocate(kSlabSize, kSlabSize));
    phxHeapTagSet(old);
    if (!s) return nullptr;
    std::memset(static_cast<void*>(s), 0, sizeof(Slab));
    s->magic = kSlabMagic, s->pool = p;
    s->blocks = reinterpret_cast<u8*>(s) + ((sizeof(Slab) + 63) & ~std::size_t(63));
    s->freeCount = p->blocksPerSlab;
    ++p->slabs;
    return s;
}

// Up to want blocks from the slabs (pool locked).
u32 take(PhxPool* p, void** out, u32 want) {
    u32 n = 0;
    while (n < want) {
        Slab* s = p->partial;
        if (!s) {
            if ((s = p->empty)) listRemove(p->empty, s), --p->emptySlabs;
            else if (!(s = newSlab(p))) break;
            listPush(p->partial, s);
        }
        u8* const end = s->blocks + std::size_t(p->blocksPerSlab) * p->blockSize;
        while (n < want && s->freeCount) {
            void* b;
            if (s->freelist) {
                b = s->freelist;
                uptr v;
                std::memcpy(&v, b, sizeof v);
                void* next = unlink(v, b);
                if (next && (static_cast<u8*>(next) < s->blocks || static_cast<u8*>(next) >= end || std::size_t(static_cast<u8*>(next) - s->blocks) % p->blockSize))
                    phx::heap::poolCorruption("pool free list corrupted (use after free or overflow) at", b);
                s->freelist = next;
            } else {
                b = s->blocks + std::size_t(s->bump++) * p->blockSize;
            }
            --s->freeCount;
            out[n++] = b;
        }
        if (!s->freeCount) listRemove(p->partial, s);
    }
    return n;
}

// Blocks back to their slabs (pool locked).
void give(PhxPool* p, void* const* blocks, u32 n) {
    for (u32 i = 0; i < n; ++i) {
        void* b = blocks[i];
        Slab* s = slabOf(b);
        const uptr v = link(s->freelist, b);
        std::memcpy(b, &v, sizeof v);
        s->freelist = b;
        if (s->freeCount++ == 0) listPush(p->partial, s);
        if (s->freeCount == p->blocksPerSlab) {
            listRemove(p->partial, s);
            s->emptySince = nowNs();
            listPush(p->empty, s), ++p->emptySlabs;
        }
    }
}

void flushCache(PhxPool* p, Cache* c, u32 keep) {
    if (c->count <= keep) return;
    const u32 out = c->count - keep;
    Guard l(p->lock);
    give(p, c->items, out);
    std::memmove(c->items, c->items + out, keep * sizeof(void*));
    c->count = keep;
}

inline void markLive(PhxPool* p, void* b) {
    Slab* s = slabOf(b);
    const std::size_t i = std::size_t(static_cast<u8*>(b) - s->blocks) / p->blockSize;
    s->live[i >> 6].fetch_or(u64(1) << (i & 63), std::memory_order_relaxed);
}
inline void checkAndClear(PhxPool* p, void* b) {
    Slab* s = slabOf(b);
    if (s->magic != kSlabMagic || s->pool != p) phx::heap::poolCorruption("pool free of a block not from this pool at", b);
    const std::size_t off = std::size_t(static_cast<u8*>(b) - s->blocks);
    if (static_cast<u8*>(b) < s->blocks || off % p->blockSize || off / p->blockSize >= p->blocksPerSlab) phx::heap::poolCorruption("pool free of a pointer inside a block at", b);
    const std::size_t i = off / p->blockSize;
    const u64 m = u64(1) << (i & 63);
    if (!(s->live[i >> 6].fetch_and(~m, std::memory_order_relaxed) & m)) phx::heap::poolCorruption("pool double free at", b);
}

} // namespace

extern "C" {

PHX_HEAP_API PhxPool* phxPoolCreate(const char* name, uint32_t blockSize) {
    if (!blockSize || blockSize > kMaxBlock) return nullptr;
    auto* p = static_cast<PhxPool*>(phxHeapAllocate(sizeof(PhxPool), 64));
    if (!p) return nullptr;
    ::new (p) PhxPool();
    p->name = name ? name : "pool";
    p->blockSize = (blockSize + 15) & ~u32(15);
    p->blocksPerSlab = u32((kSlabSize - ((sizeof(Slab) + 63) & ~std::size_t(63))) / p->blockSize);
    Guard r(gRegistry);
    if (gPoolCount == kMaxPools) {
        p->~PhxPool();
        phxHeapFree(p);
        return nullptr;
    }
    p->index = gPoolCount;
    gPools[gPoolCount++] = p;
    return p;
}

PHX_HEAP_API PhxPool* phxPoolForSize(uint32_t blockSize) {
    if (!blockSize || blockSize > kMaxBlock) return nullptr;
    const u32 k = (blockSize + 15) / 16;
    if (PhxPool* p = gBySize[k].load(std::memory_order_acquire)) return p;
    static Lock make;
    Guard l(make);
    if (PhxPool* p = gBySize[k].load(std::memory_order_relaxed)) return p;
    static char names[kMaxBlock / 16 + 1][16];
    std::snprintf(names[k], sizeof names[k], "pool.%u", k * 16);
    PhxPool* p = phxPoolCreate(names[k], k * 16);
    if (p) p->shared = true;
    gBySize[k].store(p, std::memory_order_release);
    return p;
}

PHX_HEAP_API void phxPoolDestroy(PhxPool* p) {
    if (!p || p->shared) return;
    {
        Guard r(gRegistry);
        for (u32 t = 0; t < kMaxThreads; ++t)
            if (Cache* c = p->caches[t]) flushCache(p, c, 0), p->caches[t] = nullptr, phxHeapFree(c);
        gPools[p->index] = gPools[--gPoolCount];
        gPools[p->index]->index = p->index;
    }
    if (const u64 live = p->live.load()) std::fprintf(stderr, "phx pool %s: %llu block(s) still live when destroyed (leaked)\n", p->name, (unsigned long long)live);
    for (Slab* s = p->empty; s;) {
        Slab* n = s->next;
        phxHeapFree(s);
        s = n;
    }
    // (slabs still holding leaked blocks stay: pointers to them stay valid)
    p->~PhxPool();
    phxHeapFree(p);
}

PHX_HEAP_API void* phxPoolAllocate(PhxPool* p) {
    void* b = nullptr;
    const int t = threadIndex();
    if (t >= 0) {
        Cache* c = p->caches[t];
        if (!c) {
            c = static_cast<Cache*>(phxHeapAllocate(sizeof(Cache), 64));
            if (!c) return nullptr;
            c->count = 0;
            Guard r(gRegistry); // (published under the registry: thread exits and destroy walk it)
            p->caches[t] = c;
        }
        if (!c->count) {
            Guard l(p->lock);
            c->count = take(p, c->items, kCacheCap / 2);
        }
        if (c->count) b = c->items[--c->count];
    } else {
        Guard l(p->lock);
        if (!take(p, &b, 1)) b = nullptr;
    }
    if (!b) return nullptr;
    markLive(p, b);
    p->live.fetch_add(1, std::memory_order_relaxed);
    p->allocations.fetch_add(1, std::memory_order_relaxed);
    return b;
}

PHX_HEAP_API void phxPoolFree(PhxPool* p, void* b) {
    if (!b) return;
    checkAndClear(p, b);
    p->live.fetch_sub(1, std::memory_order_relaxed);
    const int t = threadIndex();
    Cache* c = t >= 0 ? p->caches[t] : nullptr;
    if (!c) {
        Guard l(p->lock);
        give(p, &b, 1);
        return;
    }
    if (c->count == kCacheCap) flushCache(p, c, kCacheCap / 2);
    c->items[c->count++] = b;
}

PHX_HEAP_API void phxPoolMaintain(void) {
    const u64 now = nowNs();
    Guard r(gRegistry);
    for (u32 i = 0; i < gPoolCount; ++i) {
        PhxPool* p = gPools[i];
        Slab* drop = nullptr;
        {
            Guard l(p->lock);
            for (Slab* s = p->empty; s;) {
                Slab* n = s->next;
                if (now - s->emptySince > kDecayNs && p->emptySlabs > 1) { // (one kept: it would be made again at once)
                    listRemove(p->empty, s), --p->emptySlabs, --p->slabs;
                    s->next = drop, drop = s;
                }
                s = n;
            }
        }
        while (drop) {
            Slab* n = drop->next;
            phxHeapFree(drop);
            drop = n;
        }
    }
}

PHX_HEAP_API void phxPoolFlushThread(void) {
    if (tSlot.index < 0) return;
    Guard r(gRegistry);
    for (u32 i = 0; i < gPoolCount; ++i)
        if (PhxPool* p = gPools[i])
            if (Cache* c = p->caches[tSlot.index]) flushCache(p, c, 0);
}

PHX_HEAP_API uint32_t phxPoolStatsAll(PhxPoolStats* out, uint32_t max) {
    Guard r(gRegistry);
    u32 k = 0;
    for (u32 i = 0; i < gPoolCount && k < max; ++i) {
        PhxPool* p = gPools[i];
        if (!p->allocations.load()) continue;
        Guard l(p->lock);
        out[k++] = {p->name, p->blockSize, p->blocksPerSlab, p->slabs, p->emptySlabs, p->live.load(), p->allocations.load()};
    }
    return k;
}

} // extern "C"
