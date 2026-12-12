/* PHX object pools (docs/engine-kernel.md "객체 할당자"): fixed-size blocks for objects made and
 * dropped in numbers (events, messages, requests, nodes). A pool keeps its own 64 KiB slabs from
 * the general-purpose heap, so objects of one kind sit together and never share memory with other
 * kinds (a freed object's memory only ever holds the same kind again).
 *
 *   thread caches   allocate and free touch no lock until a thread's cache (per pool, 32 blocks)
 *                   runs empty or full; then half of it moves to or from the pool's slabs at once.
 *                   A block freed on another thread joins that thread's cache (it goes back to its
 *                   slab when that cache flushes): no remote-free list is needed.
 *   hardening       a bit per block in the slab header (out of band) says it is live: a double or
 *                   invalid free aborts; free lists are safe-linked with the heap's secret.
 *   empty slabs     go back to the heap once empty for a second (phxPoolMaintain, the mem thread).
 *
 * Pools are process-wide (this library is loaded once): every module sees the same pools. */
#ifndef PHX_MEMORY_POOL_H
#define PHX_MEMORY_POOL_H

#include "phx/memory/Heap.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct PhxPool PhxPool;

typedef struct PhxPoolStats {
    const char* name;
    uint32_t blockSize, blocksPerSlab;
    uint64_t slabs, emptySlabs;
    uint64_t live;        /* blocks handed out (including those in thread caches: not yet back) */
    uint64_t allocations; /* since the start */
} PhxPoolStats;

/* blockSize: rounded up to 16 (at least 16); at most 8 KiB. name: kept (a literal or longer-lived). */
PHX_HEAP_API PhxPool* phxPoolCreate(const char* name, uint32_t blockSize);
/* The pool shared by everyone for a block size (C++ PoolAllocator<T>): "pool.<size>". */
PHX_HEAP_API PhxPool* phxPoolForSize(uint32_t blockSize);
/* All blocks must be back (else they leak, and are reported). */
PHX_HEAP_API void phxPoolDestroy(PhxPool* pool);
PHX_HEAP_API void* phxPoolAllocate(PhxPool* pool); /* NULL: out of memory */
PHX_HEAP_API void phxPoolFree(PhxPool* pool, void* block);
/* Empty slabs idle past the decay go back to the heap (called by phxHeapMaintain). */
PHX_HEAP_API void phxPoolMaintain(void);
/* The calling thread's cached blocks back to their slabs (also done when a thread ends). */
PHX_HEAP_API void phxPoolFlushThread(void);
PHX_HEAP_API uint32_t phxPoolStatsAll(PhxPoolStats* out, uint32_t max);

#ifdef __cplusplus
}
#endif

#endif
