/* PHX runtime ABI: typed opaque handles (docs/engine-kernel.md 6.4).
 *
 * A handle is 64 bits: index (32, bits 0–31), generation (24, bits 32–55), kind (8, bits
 * 56–63). 0 is the invalid handle; index 0 and kind 0 are reserved. A slot whose generation
 * would wrap is retired, never reused.
 *
 * Encoding checks (phxHandleIsWellFormed) only look at the bits. Whether the object still
 * lives is the owning table's question (Executive: validate / resolve). Each kind has its own
 * C type so handles of different kinds do not mix; all share this layout. */
#ifndef PHX_ABI_HANDLE_H
#define PHX_ABI_HANDLE_H

#include "phx/abi/Types.h"

typedef uint64_t PhxHandle;

#define PHX_HANDLE_INVALID ((PhxHandle)0)
#define PHX_HANDLE_GENERATION_MAX 0xFFFFFFu

/* Object kinds. 1–63: engine, 64–254: applications, 255 reserved. Values are ABI: never
 * renumbered. */
typedef uint8_t PhxObjectKind;
enum {
    PHX_KIND_NONE = 0,
    PHX_KIND_OBJECT = 1,
    PHX_KIND_MODULE = 2,
    PHX_KIND_SERVICE = 3,
    PHX_KIND_THREAD = 4,
    PHX_KIND_FILE = 5,
    PHX_KIND_SOCKET = 6,
    PHX_KIND_WINDOW = 7,
    PHX_KIND_PORT = 8,
    PHX_KIND_CHANNEL = 9,
    PHX_KIND_RENDERER = 10,
    PHX_KIND_TEXTURE = 11,
    PHX_KIND_MESH = 12,
    PHX_KIND_MATERIAL = 13,
    PHX_KIND_WORLD = 14,
    PHX_KIND_ALLOCATOR = 15,
    PHX_KIND_EVENT = 16,
    PHX_KIND_MANAGED = 17,   /* an object on the managed (GC) heap */
    PHX_KIND_SHARED_BUFFER = 18,
    PHX_KIND_WEAK_REF = 19, /* a weak reference to a managed object */
    PHX_KIND_FIRST_APP = 64,
    PHX_KIND_LAST_APP = 254
};

static inline PhxHandle phxHandleMake(uint32_t index, uint32_t generation, PhxObjectKind kind) {
    return (PhxHandle)index | ((PhxHandle)(generation & PHX_HANDLE_GENERATION_MAX) << 32) | ((PhxHandle)kind << 56);
}
static inline uint32_t phxHandleIndex(PhxHandle h) { return (uint32_t)(h & 0xFFFFFFFFu); }
static inline uint32_t phxHandleGeneration(PhxHandle h) { return (uint32_t)((h >> 32) & PHX_HANDLE_GENERATION_MAX); }
static inline PhxObjectKind phxHandleKind(PhxHandle h) { return (PhxObjectKind)(h >> 56); }
/* The bits could name an object: not 0, index and kind not reserved, generation not 0. */
static inline int phxHandleIsWellFormed(PhxHandle h) {
    return h != PHX_HANDLE_INVALID && phxHandleIndex(h) != 0 && phxHandleKind(h) != PHX_KIND_NONE && phxHandleKind(h) != 255 && phxHandleGeneration(h) != 0;
}

#define PHX_DECLARE_HANDLE(name) \
    typedef struct name {        \
        PhxHandle value;         \
    } name

PHX_DECLARE_HANDLE(HObject);
PHX_DECLARE_HANDLE(HModule);
PHX_DECLARE_HANDLE(HService);
PHX_DECLARE_HANDLE(HThread);
PHX_DECLARE_HANDLE(HFile);
PHX_DECLARE_HANDLE(HSocket);
PHX_DECLARE_HANDLE(HWindow);
PHX_DECLARE_HANDLE(HPort);
PHX_DECLARE_HANDLE(HChannel);
PHX_DECLARE_HANDLE(HRenderer);
PHX_DECLARE_HANDLE(HTexture);
PHX_DECLARE_HANDLE(HMesh);
PHX_DECLARE_HANDLE(HMaterial);
PHX_DECLARE_HANDLE(HWorld);
PHX_DECLARE_HANDLE(HAllocator);
PHX_DECLARE_HANDLE(HEvent);
PHX_DECLARE_HANDLE(HManaged);
PHX_DECLARE_HANDLE(HSharedBuffer);
PHX_DECLARE_HANDLE(HWeakRef);

#endif
