/* PHX general-purpose heap (docs/engine-kernel.md "범용 힙"): the process's malloc, after
 * jemalloc's design — size classes (four per doubling), arenas of 32 MiB segments split into
 * 4 KiB pages, per-size-class bins of slabs, thread caches filled and flushed in batches, page
 * runs coalesced when freed and their physical memory given back after a delay (decay purging).
 * Memory comes from the OSAL's virtual memory (phx/osal/VirtualMemory: mmap / VirtualAlloc).
 *
 * Where the heap replaces the C library's malloc (Linux, PHX_HEAP=phx), every malloc / free /
 * operator new of the process goes here; pointers it did not make (allocated before it, or by
 * another allocator) are recognised and handed back to the C library.
 *
 * C API: also used where the heap is not the process's malloc (an explicit heap). */
#ifndef PHX_MEMORY_HEAP_H
#define PHX_MEMORY_HEAP_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(_WIN32)
#if defined(PHX_HEAP_BUILD)
#define PHX_HEAP_API __declspec(dllexport)
#else
#define PHX_HEAP_API __declspec(dllimport)
#endif
#else
#define PHX_HEAP_API __attribute__((visibility("default")))
#endif

typedef struct PhxHeapStats {
    uint64_t mapped;          /* reserved and committed for the heap (segments + huge) */
    uint64_t active;          /* in pages handed out (slabs, large runs, huge) */
    uint64_t dirty;           /* free pages still holding memory (not purged yet) */
    uint64_t purged;          /* bytes given back to the system so far */
    uint64_t smallAllocated;  /* bytes of small objects outside the bins (in thread caches or in use) */
    uint64_t largeAllocated;  /* bytes of large runs in use */
    uint64_t hugeAllocated;   /* bytes of huge allocations in use */
    uint64_t allocations;     /* calls, since the start */
    uint64_t frees;
    uint64_t foreignFrees;    /* frees of pointers the heap did not make (handed to the C library) */
    uint32_t arenas, segments, threads;
    uint32_t replacesMalloc;  /* 1: this is the process's malloc */
    uint32_t hardenLevel;     /* 0 off, 1 canaries / live bits / safe links / guard pages, 2 + quarantine and poison */
    uint32_t tracking;        /* 0 off, 1 counters, 2 full */
    uint32_t policyLocked;    /* 1: environment switches cannot weaken it (Release) */
    uint64_t tcacheHits, tcacheMisses; /* small allocations served by the thread cache / from the bins */
    uint64_t lockContended;   /* lock acquisitions (bins, arenas, metadata) that had to wait */
    uint64_t classBumps;      /* small allocations a size class up because of the canary's 8 bytes */
} PhxHeapStats;

PHX_HEAP_API void* phxHeapAllocate(size_t size, size_t alignment); /* alignment: power of two (0: 16) */
PHX_HEAP_API void* phxHeapAllocateZeroed(size_t size);
PHX_HEAP_API void* phxHeapReallocate(void* p, size_t size);
PHX_HEAP_API void phxHeapFree(void* p);
PHX_HEAP_API size_t phxHeapUsableSize(const void* p);
PHX_HEAP_API int phxHeapOwns(const void* p);
/* Housekeeping (the mem thread): purges free pages idle longer than the decay time, releases
 * deferred huge allocations; at most about budgetNs of work (0: everything due). */
PHX_HEAP_API void phxHeapMaintain(uint64_t budgetNs);
/* deferred = 1: freed huge allocations and purges wait for phxHeapMaintain (a frame thread then
 * never makes the system calls); 0 (the default): done at once. */
PHX_HEAP_API void phxHeapSetDeferred(int deferred);
/* How long free pages keep their memory before they are purged (default 1000 ms). */
PHX_HEAP_API void phxHeapSetDecayMs(uint32_t ms);
/* The calling thread's cached objects back to the arenas (a thread about to idle for long). */
PHX_HEAP_API void phxHeapFlushThread(void);
PHX_HEAP_API void phxHeapStats(PhxHeapStats* out);
/* The calling thread allocates from arena `slot` (0..3) from now on: the threads of the busiest
 * roles (game, render, simulation, audio) each have one of their own, the rest share the others
 * round robin. No effect with 8 arenas or fewer (few CPUs: all shared). */
PHX_HEAP_API void phxHeapBindArena(uint32_t slot);

/* ---- tracking (the memory debugger; docs/engine-kernel.md "메모리 디버거")
 * Levels: 0 off, 1 counters (per tag: allocations, bytes, frees, live; the default), 2 full (every
 * live allocation with its call stack: leaks, largest sites). PHX_MEM_TRACK=off|counters|full in
 * the environment sets the starting level. Live numbers per tag need hardening on (the tag rides
 * in the canary) or full tracking. */
typedef struct PhxHeapTagStats {
    uint32_t tag;
    uint32_t reserved;
    const char* name;
    uint64_t allocations, bytes;   /* since the start (bytes: usable sizes) */
    uint64_t frees, freedBytes;
    uint64_t liveCount, liveBytes; /* allocations - frees */
} PhxHeapTagStats;
#define PHX_HEAP_STACK 14
typedef struct PhxHeapSite {
    uint32_t tag, frames;
    uint64_t count, bytes;         /* live allocations made here */
    void* stack[PHX_HEAP_STACK];   /* return addresses, innermost first */
} PhxHeapSite;
PHX_HEAP_API void phxHeapSetTracking(int level);
PHX_HEAP_API int phxHeapTracking(void);
/* Tags: up to 255 names (the same name gives the same tag; 0 = untagged, also when full). */
PHX_HEAP_API uint32_t phxHeapTagRegister(const char* name);
PHX_HEAP_API uint32_t phxHeapTagSet(uint32_t tag); /* the calling thread's tag; returns the previous one */
PHX_HEAP_API uint32_t phxHeapTagCurrent(void);
PHX_HEAP_API const char* phxHeapTagName(uint32_t tag);
PHX_HEAP_API uint32_t phxHeapTagStats(PhxHeapTagStats* out, uint32_t max); /* tags with activity; returns how many written */
PHX_HEAP_API uint32_t phxHeapTopSites(PhxHeapSite* out, uint32_t max);      /* full tracking: live allocations by site, largest first */
PHX_HEAP_API void phxHeapTrackedTotals(uint64_t* count, uint64_t* bytes);    /* full tracking: allocations in the table */
/* full tracking: the sites that allocated most often since it began (every 64th allocation of a
 * thread sampled; count and bytes are estimates), most first. */
PHX_HEAP_API uint32_t phxHeapHotSites(PhxHeapSite* out, uint32_t max);
PHX_HEAP_API void phxHeapHotReset(void); /* start counting hot spots afresh (e.g. after loading) */

#ifdef __cplusplus
}
#endif

#endif
