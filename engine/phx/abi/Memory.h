/* PHX runtime ABI: memory and the managed heap (docs/engine-kernel.md 6.8).
 *
 * Memory: allocators are Executive objects (HAllocator) under one policy — a registry with
 * per-allocator statistics, optional budgets and memory-pressure notices (diagnostics event and the
 * IPC topic "phx.memory.pressure"). The kernel offers general-purpose, arena, pool and page (OSAL
 * virtual memory) allocators; subsystems with their own (VMA, frame arenas) register them as
 * external allocators that report usage through a probe. Ownership: memory goes back to the
 * allocator it came from; an allocator is destroyed by the module that created it.
 *
 * GC: an optional managed heap, separate from all other memory. Objects have a registered type (a
 * payload size and a number of reference slots); references between managed objects live only in
 * those slots, set through setReference (which applies the write barrier). Roots: references held
 * from outside (addRoot/removeRoot), pinned objects. Weak references are cleared when their target
 * is collected. The collector is incremental, non-moving tri-colour mark and sweep, run in budgeted
 * steps on a GC-role thread (or explicitly); finalisers run after an object is found dead
 * (logical destruction), its memory is reclaimed one cycle later (physical reclamation). Files,
 * sockets, threads and GPU resources are never managed here; simulation state must not live here
 * (collection timing must not affect it). */
#ifndef PHX_ABI_MEMORY_H
#define PHX_ABI_MEMORY_H

#include "phx/abi/Kernel.h"

#define PHX_MEMORY_ABI_VERSION PHX_VERSION(1, 0)
#define PHX_GC_ABI_VERSION PHX_VERSION(1, 0)

typedef enum PhxAllocatorKind {
    PHX_ALLOCATOR_GENERAL = 0,
    PHX_ALLOCATOR_ARENA = 1,   /* bump allocation, freed all at once by reset */
    PHX_ALLOCATOR_POOL = 2,    /* fixed-size blocks */
    PHX_ALLOCATOR_PAGE = 3,    /* whole pages from the OSAL's virtual memory */
    PHX_ALLOCATOR_EXTERNAL = 4 /* someone else's (VMA, frame arenas): usage through a probe */
} PhxAllocatorKind;

typedef struct PhxAllocatorStats {
    PhxAbiHeader header;
    uint64_t bytes;       /* in use */
    uint64_t peak;
    uint64_t allocations; /* live allocations */
    uint64_t total;       /* allocations ever */
    uint64_t budget;      /* 0: none */
    uint32_t kind;
    uint32_t overBudget;  /* 1 while bytes > budget */
} PhxAllocatorStats;

typedef void(PHX_CALL* PhxExternalProbe)(void* user, uint64_t* bytes, uint64_t* allocations);

struct PhxMemoryApi {
    PhxAbiHeader header;
    /* blockSize: pools only; capacity: arenas and page allocators (bytes reserved up front). */
    PhxResult(PHX_CALL* createAllocator)(PhxStringView name, uint32_t kind, uint64_t blockSize, uint64_t capacity, HModule owner, HAllocator* out);
    PhxResult(PHX_CALL* registerExternal)(PhxStringView name, PhxExternalProbe probe, void* user, HModule owner, HAllocator* out);
    PhxResult(PHX_CALL* destroyAllocator)(HAllocator allocator); /* PHX_E_BUSY while allocations live (arenas: never; reset first) */
    void*(PHX_CALL* allocate)(HAllocator allocator, uint64_t size, uint64_t alignment); /* NULL: out of memory / capacity */
    void(PHX_CALL* free)(HAllocator allocator, void* pointer, uint64_t size);
    PhxResult(PHX_CALL* reset)(HAllocator allocator); /* arenas */
    PhxResult(PHX_CALL* setBudget)(HAllocator allocator, uint64_t bytes);
    PhxResult(PHX_CALL* stats)(HAllocator allocator, PhxAllocatorStats* out);
    HAllocator(PHX_CALL* general)(void); /* the runtime's general-purpose allocator */
};

/* ---- the managed heap */
typedef uint32_t PhxManagedType; /* 0: none */
typedef void(PHX_CALL* PhxFinalizer)(void* payload, HManaged self);

typedef struct PhxGcStats {
    PhxAbiHeader header;
    uint32_t phase;    /* 0 idle, 1 mark, 2 sweep */
    uint32_t reserved;
    uint64_t objects, bytes, roots, pinned, weak;
    uint64_t cycles, collected, finalized, reclaimedBytes;
    uint64_t lastPauseNs, maxPauseNs; /* the longest single step */
} PhxGcStats;

struct PhxGcApi {
    PhxAbiHeader header;
    PhxManagedType(PHX_CALL* registerType)(PhxStringView name, uint64_t payloadSize, uint32_t referenceSlots, PhxFinalizer finalizer);
    /* A new object, rooted once (the caller's reference: removeRoot when done with it). */
    PhxResult(PHX_CALL* create)(PhxManagedType type, HManaged* out);
    void*(PHX_CALL* payload)(HManaged object); /* NULL if dead; valid until the object is collected */
    PhxResult(PHX_CALL* setReference)(HManaged object, uint32_t slot, HManaged target); /* target 0: clear; with the write barrier */
    PhxResult(PHX_CALL* getReference)(HManaged object, uint32_t slot, HManaged* out);
    PhxResult(PHX_CALL* addRoot)(HManaged object);
    PhxResult(PHX_CALL* removeRoot)(HManaged object);
    PhxResult(PHX_CALL* pin)(HManaged object, uint32_t pinned);
    PhxResult(PHX_CALL* makeWeak)(HManaged target, HManaged* weak);   /* a weak reference handle */
    PhxResult(PHX_CALL* resolveWeak)(HManaged weak, HManaged* target); /* PHX_E_STALE_HANDLE once collected */
    PhxResult(PHX_CALL* releaseWeak)(HManaged weak);
    /* Runs collection steps for at most budgetNs (0: a full cycle); returns 1 when a cycle ended. */
    uint32_t(PHX_CALL* collect)(uint64_t budgetNs);
    void(PHX_CALL* requestCycle)(void); /* the GC thread starts one */
    PhxResult(PHX_CALL* stats)(PhxGcStats* out);
};

#endif
