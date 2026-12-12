// PHX general-purpose heap (Heap.h). The layout, after jemalloc:
//
//   segment  32 MiB, aligned to 32 MiB, reserved and committed from the OSAL at once (the
//            physical memory comes on first touch). Its first pages hold its metadata: one page
//            descriptor per 4 KiB page. A pointer's segment is the pointer rounded down; a
//            registry (two levels, one byte per 32 MiB of address space) tells the heap's own
//            segments and huge mappings from everything else.
//   span     a run of pages: free (in size bins, coalesced with free neighbours), a slab of one
//            size class, or a large allocation.
//   arena    segments, free spans, and a bin per small size class; threads are spread over the
//            arenas round robin. Locks: a bin's, then its arena's (never the other way).
//   tcache   per thread, per small size class, a stack of objects: malloc and free of small sizes
//            touch no lock until it runs empty (filled from the arena's bin, half its capacity at
//            once) or full (half of it flushed back to the bins the objects came from).
//   huge     beyond 8 MiB: a mapping of its own, aligned like a segment (header in its first page).
//   decay    freed pages keep their memory for the decay time (1 s) and are then purged (memory
//            back to the system, pages kept), oldest first, by phxHeapMaintain (the mem thread),
//            or now and then on the freeing thread when nobody maintains the heap.
//
// Hardening (PHX_HEAP_HARDEN=0|1|2, default 1; Release builds ignore values below the default),
// against heap overflows and use of freed memory; the secret comes from the system's CSPRNG:
//   canaries     each small object and large run ends in 8 bytes: 40 bits from the secret and
//                its address (low bytes: an overflow's first byte lands there), 16 bits slack,
//                8 bits tag. The slack — between the requested size and the canary — is filled
//                with a secret byte; free checks both, so even one byte past the requested end is
//                caught. The freed mark it leaves catches a second free.
//   live bits    out of band: a bit per 16 bytes of each segment (in its metadata pages) says
//                whether an allocation starts there; free of a pointer whose bit is clear (double
//                or invalid free) aborts without trusting anything inside the object.
//   random order objects handed to a thread cache are shuffled (the next address is not the
//                neighbour of the last one).
//   level 2      quarantine and poisoning: freed small objects are filled with a secret byte and
//                held in a per-thread FIFO (256 objects / 1 MiB) before reuse; leaving it, the
//                poison is checked (a write after free aborts).
//   safe links   the next pointer a free object holds is mixed with the secret and its own
//                address, and checked to lie in its slab on an object boundary when taken
//                (forged free lists cannot hand out arbitrary memory).
//   guard pages  inaccessible pages between a segment's metadata and its data, at its end, and
//                after every huge allocation: running off them faults at once.
//   checks       free of an interior pointer, of a large run already freed, of metadata: abort.
// Metadata (page descriptors, bins) never sits next to user data.
//
// Tracking (the memory debugger, PHX_MEM_TRACK=off|counters|full, default counters):
//   tags         a thread's current tag (phxHeapTagSet: by default its thread role, narrowed by
//                scopes such as "route.load") goes into the low byte of each allocation's canary,
//                so a free knows the tag it was made under, whichever thread frees it.
//   counters     per tag: allocations, bytes, frees and freed bytes, counted in the thread cache
//                (no shared cache line), summed when asked.
//   full         also every live allocation in a table (address, size, tag, call stack walked
//                through frame pointers): leaks and the largest allocation sites.
#define PHX_HEAP_BUILD 1
#include "phx/memory/Heap.h"
#include "phx/memory/Pool.h"

#include "phx/osal/SecureRandom.hpp"
#include "phx/osal/VirtualMemory.hpp"

#include <atomic>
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
#include <dlfcn.h>
#include <link.h>
#include <unwind.h>
#include <pthread.h>
#include <time.h>
#include <unistd.h>
#endif
#include <cstdlib>

namespace phx::heap {
namespace {

using u8 = std::uint8_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using uptr = std::uintptr_t;
namespace vm = phx::osal::vm;

constexpr u32 kPageShift = 12;
constexpr std::size_t kPage = std::size_t(1) << kPageShift;
constexpr u32 kSegShift = 25;
constexpr std::size_t kSegSize = std::size_t(1) << kSegShift;
constexpr uptr kSegMask = kSegSize - 1;
constexpr u32 kSegPages = u32(kSegSize >> kPageShift); // 8192
constexpr u32 kClasses = 36;                           // 16 B … 16 KiB, four per doubling
constexpr std::size_t kSmallMax = 16384;
constexpr std::size_t kLargeMax = std::size_t(8) << 20; // beyond: huge
constexpr u32 kSpanBins = 256;                          // exact page counts 1…256, then one list
constexpr u32 kMaxArenas = 64;
constexpr u32 kTcacheMax = 64;
constexpr u32 kRoleArenas = 4; // arenas 0…3 for the threads that bind one (the game, render, simulation, audio threads)

// ---------------------------------------------------------------- size classes

constexpr std::size_t classSize(u32 c) {
    if (c < 8) return std::size_t(c + 1) * 16;
    const u32 g = (c - 8) / 4, i = (c - 8) % 4;
    const std::size_t base = std::size_t(128) << g;
    return base + std::size_t(i + 1) * (base / 4);
}
inline u32 classOf(std::size_t s) {
    if (s <= 128) return s ? u32((s + 15) >> 4) - 1 : 0;
    const u32 lg = 63u - u32(__builtin_clzll(u64(s - 1))); // s ∈ (2^lg, 2^(lg+1)]
    return 8 + (lg - 7) * 4 + u32(((s - 1) >> (lg - 2)) & 3);
}
static_assert(classSize(35) == kSmallMax);

struct ClassInfo {
    u32 size, slabPages, objects, tcacheCap;
};
ClassInfo gClass[kClasses];

void initClasses() {
    for (u32 c = 0; c < kClasses; ++c) {
        const std::size_t sz = classSize(c);
        // the slab size (1…16 pages) that wastes least of its tail; the smallest among good ones
        u32 best = 1;
        double bestWaste = 1.0;
        for (u32 k = 1; k <= 16; ++k) {
            const std::size_t bytes = k * kPage;
            if (bytes < sz) continue;
            const double waste = double(bytes % sz) / double(bytes);
            if (waste < bestWaste - 1e-9) best = k, bestWaste = waste;
            if (bestWaste < 1.0 / 32.0) break;
        }
        gClass[c].size = u32(sz);
        gClass[c].slabPages = best;
        gClass[c].objects = u32(best * kPage / sz);
        gClass[c].tcacheCap = sz <= 256 ? 64 : sz <= 1024 ? 32 : sz <= 4096 ? 16 : 8;
    }
}

// ---------------------------------------------------------------- time, locks

u64 nowNs() {
#ifdef _WIN32
    static LARGE_INTEGER f = [] {
        LARGE_INTEGER x;
        QueryPerformanceFrequency(&x);
        return x;
    }();
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return u64(double(c.QuadPart) * 1e9 / double(f.QuadPart));
#else
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return u64(t.tv_sec) * 1000000000ull + u64(t.tv_nsec);
#endif
}

// A small spin-then-yield lock: never allocates, constant-initialised (usable before main).
std::atomic<u64> gContended{0}; // (statistics) lock acquisitions that found it held

class Lock {
public:
    void lock() {
        if (!flag_.exchange(true, std::memory_order_acquire)) return;
        gContended.fetch_add(1, std::memory_order_relaxed);
        for (int spin = 0; flag_.exchange(true, std::memory_order_acquire); ++spin) {
            while (flag_.load(std::memory_order_relaxed)) {
                if (++spin > 64) {
#ifdef _WIN32
                    SwitchToThread();
#else
                    sched_yield();
#endif
                    spin = 0;
                }
            }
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

// ---------------------------------------------------------------- metadata memory (never freed)

class Base {
public:
    void* allocate(std::size_t size) {
        size = (size + 63) & ~std::size_t(63);
        Guard g(lock_);
        if (!cur_ || used_ + size > cap_) {
            const std::size_t chunk = size > (std::size_t(4) << 20) ? (size + kPage - 1) & ~(kPage - 1) : (std::size_t(4) << 20);
            void* p = vm::reserve(chunk);
            if (!p || !vm::commit(p, chunk)) return nullptr;
            cur_ = static_cast<u8*>(p), used_ = 0, cap_ = chunk;
            mapped += chunk;
        }
        void* p = cur_ + used_;
        used_ += size;
        return p;
    }
    std::atomic<u64> mapped{0};

private:
    Lock lock_;
    u8* cur_ = nullptr;
    std::size_t used_ = 0, cap_ = 0;
};
Base gBase;

// ---------------------------------------------------------------- the registry of our address ranges

enum : u8 { kNone = 0, kSegment = 1, kHuge = 2 };
constexpr u32 kTopBits = 11, kLeafBits = 12; // 2^23 keys of 32 MiB: 48-bit addresses
std::atomic<u8*> gTop[std::size_t(1) << kTopBits];

u8 regionKind(const void* p) {
    const uptr key = uptr(p) >> kSegShift;
    if (key >> (kTopBits + kLeafBits)) return kNone;
    const u8* leaf = gTop[key >> kLeafBits].load(std::memory_order_acquire);
    return leaf ? reinterpret_cast<const std::atomic<u8>*>(leaf)[key & ((1u << kLeafBits) - 1)].load(std::memory_order_acquire) : u8(kNone);
}
bool setRegion(const void* p, u8 kind) {
    const uptr key = uptr(p) >> kSegShift;
    if (key >> (kTopBits + kLeafBits)) return false;
    std::atomic<u8*>& slot = gTop[key >> kLeafBits];
    u8* leaf = slot.load(std::memory_order_acquire);
    if (!leaf) {
        u8* fresh = static_cast<u8*>(gBase.allocate(std::size_t(1) << kLeafBits));
        if (!fresh) return false;
        std::memset(fresh, 0, std::size_t(1) << kLeafBits);
        if (!slot.compare_exchange_strong(leaf, fresh)) { /* another thread made it: use that one (ours is leaked metadata) */
        } else {
            leaf = fresh;
        }
    }
    reinterpret_cast<std::atomic<u8>*>(leaf)[key & ((1u << kLeafBits) - 1)].store(kind, std::memory_order_release);
    return true;
}

// ---------------------------------------------------------------- segments and pages

enum : u8 { kPageMeta = 0, kPageFree = 1, kPageSlab = 2, kPageLarge = 3, kPageBusy = 4 };

struct PageDesc {
    u8 kind, sizeClass, dirty, arena;
    u32 head;  // the span's first page (every page of an allocated span; head and tail of a free one)
    u32 pages; // the span's length (head; and tail of a free span)
    u32 nfree; // slab: objects free (in the free list or never used)
    u32 bump;  // slab: objects handed out so far from the never-used tail
    u32 pad;
    union {
        struct {
            void* freelist;
            PageDesc* next; // the bin's slabs with free objects
            PageDesc* prev;
        } slab;
        struct {
            PageDesc* next; // free spans of one size bin
            PageDesc* prev;
            PageDesc* dnext; // dirty spans, oldest first
            PageDesc* dprev;
            u64 freedAt;
        } span;
    } u;
};

struct Arena;
struct Segment {
    u64 magic;
    Arena* arena;
    Segment* next;
    u32 metaPages, index;
    PageDesc desc[kSegPages];
    std::atomic<u64> live[(kSegSize >> 4) / 64]; // (hardening) a bit per 16 bytes: an allocation starts here
};
constexpr u64 kSegMagic = 0x50485848454150ull; // "PHXHEAP"
constexpr u32 kMetaPages = u32((sizeof(Segment) + kPage - 1) / kPage);

inline Segment* segmentOf(const void* p) { return reinterpret_cast<Segment*>(uptr(p) & ~kSegMask); }
inline u32 pageOf(const Segment* s, const void* p) { return u32((uptr(p) - uptr(s)) >> kPageShift); }
inline u8* pageAddress(Segment* s, u32 page) { return reinterpret_cast<u8*>(s) + (std::size_t(page) << kPageShift); }
inline Segment* segmentOfDesc(const PageDesc* d) { return segmentOf(d); } // (descriptors live in their segment)
inline u32 indexOfDesc(const PageDesc* d) { return u32(d - segmentOfDesc(d)->desc); }
inline void liveSet(void* p) {
    Segment* s = segmentOf(p);
    const uptr bit = (uptr(p) - uptr(s)) >> 4;
    s->live[bit >> 6].fetch_or(u64(1) << (bit & 63), std::memory_order_relaxed);
}
// false: it was not live (double or invalid free)
inline bool liveClear(void* p) {
    Segment* s = segmentOf(p);
    const uptr bit = (uptr(p) - uptr(s)) >> 4;
    const u64 m = u64(1) << (bit & 63);
    return s->live[bit >> 6].fetch_and(~m, std::memory_order_relaxed) & m;
}

// ---------------------------------------------------------------- arenas

struct Bin {
    Lock lock;
    PageDesc* nonfull = nullptr; // slabs with free objects
};

struct Arena {
    u32 index = 0;
    Lock lock; // segments, free spans, the dirty list
    PageDesc* spanBins[kSpanBins + 1] = {};
    PageDesc* dirtyHead = nullptr;
    PageDesc* dirtyTail = nullptr;
    Segment* segments = nullptr;
    u32 segmentCount = 0;
    u32 freesSinceMaintain = 0;
    Bin bins[kClasses];
};

struct Global {
    std::atomic<int> state{0}; // 0 uninitialised, 1 initialising, 2 ready
    u32 arenaCount = 1;
    std::atomic<Arena*> arenas[kMaxArenas] = {};
    std::atomic<u32> nextArena{0};
    std::atomic<bool> deferred{false};
    std::atomic<u64> decayNs{1000000000ull};
    // statistics
    std::atomic<u64> mapped{0}, activePages{0}, dirtyPages{0}, purged{0};
    std::atomic<u64> small{0}, large{0}, huge{0}, allocs{0}, frees{0}, foreign{0};
    std::atomic<u64> hits{0}, misses{0}, bumps{0};
    std::atomic<u32> segments{0}, threads{0};
    // huge allocations freed while deferred (released by phxHeapMaintain)
    std::atomic<void*> deferredHuge{nullptr};
    Lock arenaInit;
};
Global g;

// ---- hardening
u64 gSecret = 0;
bool gHarden = true;    // level ≥ 1
int gHardenLevel = 1;   // 0 off, 1 canaries / live bits / safe links / guard pages / random order, 2 + quarantine and poison
u8 gSlackByte = 0xA5, gPoisonByte = 0x5A;
constexpr std::size_t kCanary = 8; // bytes at the end of every object / large run

[[noreturn]] void corruption(const char* what, const void* at) {
    char msg[160];
    const char* prefix = "phx heap: ";
    std::size_t n = 0;
    for (const char* c = prefix; *c && n < sizeof msg - 40; ++c) msg[n++] = *c;
    for (const char* c = what; *c && n < sizeof msg - 40; ++c) msg[n++] = *c;
    msg[n++] = ' ', msg[n++] = '0', msg[n++] = 'x';
    for (int sh = 60; sh >= 0; sh -= 4) msg[n++] = "0123456789abcdef"[(uptr(at) >> sh) & 15];
    msg[n++] = '\n';
#ifdef _WIN32
    DWORD w;
    WriteFile(GetStdHandle(STD_ERROR_HANDLE), msg, DWORD(n), &w, nullptr);
#else
    if (write(2, msg, n) < 0) {}
#endif
    std::abort();
}
// Every byte of [p, p + n) is gSlackByte: 8 at a time (a large run's slack is up to a page).
inline bool slackIntact(const u8* p, std::size_t n) {
    const u64 pattern = u64(gSlackByte) * 0x0101010101010101ull;
    std::size_t i = 0;
    for (; i < n && (uptr(p + i) & 7); ++i)
        if (p[i] != gSlackByte) return false;
    for (; i + 8 <= n; i += 8) {
        u64 w;
        std::memcpy(&w, p + i, 8);
        if (w != pattern) return false;
    }
    for (; i < n; ++i)
        if (p[i] != gSlackByte) return false;
    return true;
}

// The canary (last 8 bytes of a slot): bits 0-39 from the secret and the slot's address, 40-55 the
// slack (bytes between the requested end and the canary, filled with gSlackByte), 56-63 the tag.
constexpr u64 kSecretBits = (u64(1) << 40) - 1;
inline u64 canaryOf(const void* slot) { return (gSecret ^ (u64(uptr(slot)) * 0x9E3779B97F4A7C15ull)) & kSecretBits; }
inline u64 freedMark(const void* slot) { return ~canaryOf(slot) & kSecretBits; }
// room: bytes before the canary; size: requested
inline void writeCanary(u8* slot, std::size_t room, std::size_t size, u8 tag) {
    const std::size_t slack = room - size; // (< 65536: at most a page or a quarter of a class)
    std::memset(slot + size, gSlackByte, slack);
    const u64 c = canaryOf(slot) | (u64(slack) << 40) | (u64(tag) << 56);
    std::memcpy(slot + room, &c, 8);
}
inline u64 readCanary(const u8* slot, std::size_t room) {
    u64 v;
    std::memcpy(&v, slot + room, 8);
    return v;
}
// At free: overflowed (canary or slack changed) or freed twice → abort; then marked freed.
// Returns the canary (slack and tag in its high bits).
inline u64 checkCanary(u8* slot, std::size_t room) {
    const u64 v = readCanary(slot, room);
    if ((v & kSecretBits) != canaryOf(slot)) corruption((v & kSecretBits) == freedMark(slot) ? "double free" : "heap overflow (canary overwritten) at", slot);
    const std::size_t slack = std::size_t(v >> 40) & 0xFFFF;
    if (slack > room) corruption("heap overflow (canary overwritten) at", slot);
    if (!slackIntact(slot + room - slack, slack)) corruption("heap overflow (past the requested size) at", slot);
    const u64 f = freedMark(slot);
    std::memcpy(slot + room, &f, 8);
    return v;
}
inline u8 canaryTag(u64 v) { return u8(v >> 56); }
inline std::size_t canarySlack(u64 v) { return std::size_t(v >> 40) & 0xFFFF; }

// Out-of-band live bits (a bit per 16 bytes of a segment).
inline void liveSet(void* p);
inline bool liveClear(void* p);
// safe linking: the next pointer stored in a free object
inline uptr encodeLink(const void* next, const void* at) { return uptr(next) ^ (uptr(at) >> 12) ^ gSecret; }
inline void* decodeLink(uptr v, const void* at) { return reinterpret_cast<void*>(v ^ (uptr(at) >> 12) ^ gSecret); }

void initialise();
inline void ensureInit() {
    if (g.state.load(std::memory_order_acquire) != 2) initialise();
}

Arena* arenaAt(u32 i) {
    Arena* a = g.arenas[i].load(std::memory_order_acquire);
    if (a) return a;
    Guard l(g.arenaInit);
    a = g.arenas[i].load(std::memory_order_relaxed);
    if (!a) {
        void* m = gBase.allocate(sizeof(Arena));
        if (!m) return nullptr;
        a = new (m) Arena();
        a->index = i;
        g.arenas[i].store(a, std::memory_order_release);
    }
    return a;
}

// ---- free spans (arena lock held)

u32 spanBin(u32 pages) { return pages <= kSpanBins ? pages - 1 : kSpanBins; }

void binInsert(Arena& a, PageDesc* d) {
    PageDesc*& head = a.spanBins[spanBin(d->pages)];
    d->u.span.prev = nullptr, d->u.span.next = head;
    if (head) head->u.span.prev = d;
    head = d;
}
void binRemove(Arena& a, PageDesc* d) {
    if (d->u.span.prev) d->u.span.prev->u.span.next = d->u.span.next;
    else a.spanBins[spanBin(d->pages)] = d->u.span.next;
    if (d->u.span.next) d->u.span.next->u.span.prev = d->u.span.prev;
}
void dirtyAppend(Arena& a, PageDesc* d) {
    d->u.span.dnext = nullptr, d->u.span.dprev = a.dirtyTail;
    if (a.dirtyTail) a.dirtyTail->u.span.dnext = d;
    else a.dirtyHead = d;
    a.dirtyTail = d;
}
void dirtyRemove(Arena& a, PageDesc* d) {
    if (d->u.span.dprev) d->u.span.dprev->u.span.dnext = d->u.span.dnext;
    else a.dirtyHead = d->u.span.dnext;
    if (d->u.span.dnext) d->u.span.dnext->u.span.dprev = d->u.span.dprev;
    else a.dirtyTail = d->u.span.dprev;
}
// a free span [head, head + pages) of segment s: marked, put in its bin (and the dirty list)
void placeFree(Arena& a, Segment* s, u32 head, u32 pages, bool dirty, u64 freedAt) {
    PageDesc* h = &s->desc[head];
    PageDesc* t = &s->desc[head + pages - 1];
    h->kind = kPageFree, h->head = head, h->pages = pages, h->dirty = dirty, h->arena = u8(a.index);
    h->u.span.freedAt = freedAt;
    if (t != h) t->kind = kPageFree, t->head = head, t->pages = pages, t->dirty = dirty;
    binInsert(a, h);
    if (dirty) dirtyAppend(a, h), g.dirtyPages += pages;
}
void takeFree(Arena& a, PageDesc* h) {
    binRemove(a, h);
    if (h->dirty) dirtyRemove(a, h), g.dirtyPages -= h->pages;
}
// frees [head, head + pages), merging with free neighbours of the same state (not those being
// purged): dirty with dirty, clean with clean, as jemalloc keeps its extents — a dirty span merged
// into a segment's fresh remainder would count (and later purge) all of it as dirty
void freeSpanLocked(Arena& a, Segment* s, u32 head, u32 pages, bool dirty, u64 now) {
    if (head > s->metaPages) {
        PageDesc* p = &s->desc[head - 1];
        if (p->kind == kPageFree && s->desc[p->head].dirty == dirty) {
            PageDesc* ph = &s->desc[p->head];
            takeFree(a, ph);
            pages += ph->pages, head = p->head;
        }
    }
    if (head + pages < kSegPages) {
        PageDesc* n = &s->desc[head + pages];
        if (n->kind == kPageFree && n->head == head + pages && n->dirty == dirty) {
            takeFree(a, n);
            pages += n->pages;
        }
    }
    placeFree(a, s, head, pages, dirty, now);
}

bool growArena(Arena& a) {
    void* p = vm::reserveAligned(kSegSize, kSegSize);
    if (!p) return false;
    if (!vm::commit(p, kSegSize)) {
        vm::release(p, kSegSize);
        return false;
    }
    Segment* s = static_cast<Segment*>(p);
    // guard pages (hardening): after the metadata and at the end, never handed out
    const u32 meta = kMetaPages + (gHarden ? 1 : 0);
    s->magic = kSegMagic, s->arena = &a, s->metaPages = meta, s->index = a.segmentCount++;
    s->next = a.segments, a.segments = s;
    for (u32 i = 0; i < meta; ++i) s->desc[i].kind = kPageMeta;
    const u32 end = gHarden ? kSegPages - 1 : kSegPages;
    if (gHarden) {
        s->desc[kSegPages - 1].kind = kPageMeta;
        vm::protect(pageAddress(s, kMetaPages), kPage, 0);
        vm::protect(pageAddress(s, kSegPages - 1), kPage, 0);
    }
    if (!setRegion(s, kSegment)) {
        vm::release(p, kSegSize);
        return false;
    }
    g.mapped += kSegSize, ++g.segments;
    placeFree(a, s, meta, end - meta, false, 0); // (fresh pages: zero, nothing to purge)
    return true;
}

// A span of `pages` (its start a multiple of `alignPages` pages); arena lock held. Its pages are
// marked kind / head; the caller sets the rest. null: out of memory.
PageDesc* allocSpanLocked(Arena& a, u32 pages, u32 alignPages, u8 kind, bool* wasDirty) {
    const u32 need = pages + (alignPages > 1 ? alignPages - 1 : 0);
    for (int attempt = 0; attempt < 2; ++attempt) {
        PageDesc* found = nullptr;
        for (u32 b = spanBin(need); b < kSpanBins && !found; ++b) found = a.spanBins[b];
        if (!found) // the big list: the smallest that fits
            for (PageDesc* d = a.spanBins[kSpanBins]; d; d = d->u.span.next)
                if (d->pages >= need && (!found || d->pages < found->pages)) found = d;
        if (found) {
            Segment* s = segmentOfDesc(found);
            u32 head = indexOfDesc(found), len = found->pages;
            const bool dirty = found->dirty;
            const u64 freedAt = found->u.span.freedAt;
            takeFree(a, found);
            if (alignPages > 1) { // the unaligned lead back to the free spans
                const uptr addr = uptr(pageAddress(s, head)), aligned = (addr + (std::size_t(alignPages) << kPageShift) - 1) & ~((std::size_t(alignPages) << kPageShift) - 1);
                const u32 lead = u32((aligned - addr) >> kPageShift);
                if (lead) placeFree(a, s, head, lead, dirty, freedAt), head += lead, len -= lead;
            }
            if (len > pages) placeFree(a, s, head + pages, len - pages, dirty, freedAt);
            for (u32 i = head; i < head + pages; ++i) s->desc[i].head = head, s->desc[i].kind = kind;
            PageDesc* d = &s->desc[head];
            d->pages = pages, d->arena = u8(a.index), d->dirty = 0;
            if (wasDirty) *wasDirty = dirty;
            g.activePages += pages;
            return d;
        }
        if (!growArena(a)) return nullptr;
    }
    return nullptr;
}

void purgeDue(Arena& a, u64 now, u64 deadline);

void freeSpan(Arena& a, PageDesc* d) {
    Segment* s = segmentOfDesc(d);
    const u32 head = indexOfDesc(d), pages = d->pages;
    g.activePages -= pages;
    const u64 now = nowNs();
    bool maintain = false;
    {
        Guard l(a.lock);
        freeSpanLocked(a, s, head, pages, true, now);
        maintain = !g.deferred.load(std::memory_order_relaxed) && ++a.freesSinceMaintain >= 256;
        if (maintain) a.freesSinceMaintain = 0;
    }
    if (maintain) purgeDue(a, now, now + 200000); // (nobody maintains the heap: a little now and then)
}

// Purges dirty spans freed before now − decay, oldest first, until `deadline`. A span being
// purged is out of the free lists (and marked busy, so no neighbour merges with it): the system
// call runs without the arena's lock.
void purgeDue(Arena& a, u64 now, u64 deadline) {
    const u64 decay = g.decayNs.load(std::memory_order_relaxed);
    for (;;) {
        Segment* s;
        u32 head, pages;
        {
            Guard l(a.lock);
            PageDesc* d = a.dirtyHead;
            if (!d || d->u.span.freedAt + decay > now) return;
            takeFree(a, d);
            s = segmentOfDesc(d), head = indexOfDesc(d), pages = d->pages;
            d->kind = kPageBusy;
            s->desc[head + pages - 1].kind = kPageBusy;
        }
        // whole system pages only (they may be larger than ours)
        const std::size_t sys = vm::pageSize();
        uptr from = uptr(pageAddress(s, head)), to = uptr(pageAddress(s, head + pages));
        from = (from + sys - 1) & ~(sys - 1), to &= ~(sys - 1);
        if (to > from && vm::purge(reinterpret_cast<void*>(from), std::size_t(to - from))) g.purged += to - from;
        {
            Guard l(a.lock);
            freeSpanLocked(a, s, head, pages, false, now);
        }
        if (nowNs() > deadline) return;
    }
}

// ---------------------------------------------------------------- small objects: slabs in bins

PageDesc* newSlab(Arena& a, u32 c) {
    const ClassInfo& ci = gClass[c];
    PageDesc* d;
    {
        Guard l(a.lock);
        d = allocSpanLocked(a, ci.slabPages, 1, kPageSlab, nullptr);
    }
    if (!d) return nullptr;
    d->sizeClass = u8(c), d->nfree = ci.objects, d->bump = 0;
    d->u.slab.freelist = nullptr, d->u.slab.next = d->u.slab.prev = nullptr;
    return d;
}
void slabLink(Bin& b, PageDesc* d) {
    d->u.slab.prev = nullptr, d->u.slab.next = b.nonfull;
    if (b.nonfull) b.nonfull->u.slab.prev = d;
    b.nonfull = d;
}
void slabUnlink(Bin& b, PageDesc* d) {
    if (d->u.slab.prev) d->u.slab.prev->u.slab.next = d->u.slab.next;
    else b.nonfull = d->u.slab.next;
    if (d->u.slab.next) d->u.slab.next->u.slab.prev = d->u.slab.prev;
    d->u.slab.next = d->u.slab.prev = nullptr;
}

// Up to `want` objects of class c into out; returns how many.
u32 binTake(Arena& a, u32 c, void** out, u32 want) {
    Bin& b = a.bins[c];
    const u32 size = gClass[c].size;
    u32 n = 0;
    Guard l(b.lock);
    while (n < want) {
        PageDesc* s = b.nonfull;
        if (!s) {
            if (!(s = newSlab(a, c))) break;
            slabLink(b, s);
        }
        u8* base = pageAddress(segmentOfDesc(s), indexOfDesc(s));
        u8* const limit = base + std::size_t(gClass[c].objects) * size;
        while (n < want && s->nfree) {
            void* o;
            if (s->u.slab.freelist) {
                o = s->u.slab.freelist;
                uptr link;
                std::memcpy(&link, o, sizeof link);
                void* next = gHarden ? decodeLink(link, o) : reinterpret_cast<void*>(link);
                // a forged link (overwritten free object) would point anywhere: only this slab's objects
                if (next && (static_cast<u8*>(next) < base || static_cast<u8*>(next) >= limit || std::size_t(static_cast<u8*>(next) - base) % size))
                    corruption("free list corrupted (use after free or overflow) at", o);
                s->u.slab.freelist = next;
            } else {
                o = base + std::size_t(s->bump++) * size;
            }
            --s->nfree;
            out[n++] = o;
        }
        if (!s->nfree) slabUnlink(b, s);
    }
    g.small += u64(n) * size;
    return n;
}

// Objects of class c, all of arena a, back to their slabs; slabs left empty go back to the spans
// unless they are their bin's only slab with room (it would be made again at once).
void binReturn(Arena& a, u32 c, void* const* objs, u32 n) {
    const u32 objects = gClass[c].objects;
    Bin& b = a.bins[c];
    PageDesc* emptied[kTcacheMax];
    u32 emptyCount = 0;
    {
        Guard l(b.lock);
        for (u32 i = 0; i < n; ++i) {
            void* o = objs[i];
            Segment* s = segmentOf(o);
            PageDesc* d = &s->desc[s->desc[pageOf(s, o)].head];
            const uptr link = gHarden ? encodeLink(d->u.slab.freelist, o) : uptr(d->u.slab.freelist);
            std::memcpy(o, &link, sizeof link);
            d->u.slab.freelist = o;
            if (d->nfree++ == 0) slabLink(b, d);
            if (d->nfree == objects && (b.nonfull != d || d->u.slab.next)) slabUnlink(b, d), emptied[emptyCount++] = d;
        }
    }
    g.small -= u64(n) * gClass[c].size;
    for (u32 k = 0; k < emptyCount; ++k) freeSpan(a, emptied[k]);
}

// ---------------------------------------------------------------- thread caches

constexpr u32 kTags = 256;
struct Tcache {
    u32 count[kClasses];
    void* items[kClasses][kTcacheMax];
    Arena* arena;
    u64 allocs, frees;
    u64 hits, misses, bumps; // (statistics) small allocations served by the cache / not; a class up for the canary
    u64 tagAllocs[kTags], tagBytes[kTags], tagFrees[kTags], tagFreed[kTags]; // (tracking: counters)
    uptr stackLo, stackHi;                                                     // (tracking: full; 0 unknown yet)
    u64 rng;                                                                   // (hardening: shuffles)
    static constexpr u32 kQuarantine = 256;
    void* quarantine[kQuarantine]; // (level 2) freed small objects, oldest at qHead
    u32 qHead, qCount;
    u64 qBytes;
    Tcache* nextLive;
    Tcache* prevLive;
    Tcache* nextFree;
};
Lock gTcacheLock;
Tcache* gLive = nullptr;
Tcache* gFreeTcaches = nullptr;

#if defined(_WIN32)
#define PHX_TLS __declspec(thread)
#else
#define PHX_TLS __thread __attribute__((tls_model("initial-exec")))
#endif
PHX_TLS Tcache* tTcache = nullptr;
PHX_TLS u8 tState = 0; // 0 none yet, 1 live, 2 gone (thread exiting)
PHX_TLS u8 tTag = 0;   // the thread's current allocation tag (0: untagged)
PHX_TLS u8 tInTrack = 0; // inside the tracking table (no recursion into it)

// ---------------------------------------------------------------- tracking

std::atomic<int> gTrack{1}; // 0 off, 1 counters, 2 full
char gTagNames[kTags][40];
std::atomic<u32> gTagCount{1};
Lock gTagLock;
std::atomic<u64> gTagAllocs[kTags], gTagBytes[kTags], gTagFrees[kTags], gTagFreed[kTags]; // (exited threads)

constexpr u32 kStack = 14, kStripes = 256, kBucketBits = 20;
struct TrackEntry {
    void* p;
    TrackEntry* next;
    u64 size;
    u32 tag, frames;
    void* stack[kStack];
};
struct alignas(64) Stripe {
    Lock lock;
    TrackEntry* free = nullptr;
};
Stripe gStripes[kStripes];
std::atomic<TrackEntry**> gBuckets{nullptr};
std::atomic<u64> gTracked{0}, gTrackedBytes{0};
uptr gHeapTextLo = 0, gHeapTextHi = 0; // (frames inside the heap are left out of stacks)

inline u32 bucketOf(const void* p) { return u32((u64(uptr(p)) >> 4) * 0x9E3779B97F4A7C15ull >> (64 - kBucketBits)); }

#ifndef _WIN32
int findHeapText(dl_phdr_info* info, size_t, void*) {
    const uptr me = reinterpret_cast<uptr>(&findHeapText);
    for (int i = 0; i < info->dlpi_phnum; ++i) {
        const auto& ph = info->dlpi_phdr[i];
        if (ph.p_type != PT_LOAD || !(ph.p_flags & PF_X)) continue;
        const uptr lo = info->dlpi_addr + ph.p_vaddr, hi = lo + ph.p_memsz;
        if (me >= lo && me < hi) {
            gHeapTextLo = lo, gHeapTextHi = hi;
            return 1;
        }
    }
    return 0;
}
#endif

// The calling thread's stack bounds (for walking frame pointers safely); asked once per thread.
void stackBounds(Tcache* t) {
#ifdef _WIN32
    ULONG_PTR lo, hi;
    GetCurrentThreadStackLimits(&lo, &hi);
    t->stackLo = lo, t->stackHi = hi;
#else
    pthread_attr_t a;
    if (pthread_getattr_np(pthread_self(), &a) == 0) { // (allocates: tInTrack keeps that out of the table)
        void* base;
        size_t size;
        if (pthread_attr_getstack(&a, &base, &size) == 0) t->stackLo = uptr(base), t->stackHi = uptr(base) + size;
        pthread_attr_destroy(&a);
    }
    if (!t->stackHi) t->stackLo = 1, t->stackHi = 1; // (unknown: no stacks on this thread)
#endif
}

// Return addresses up the frame-pointer chain, inside the stack's bounds only, without the heap's frames.
__attribute__((noinline)) u32 captureStack(Tcache* t, void** out) {
    if (!t->stackHi) stackBounds(t);
    const uptr lo = uptr(__builtin_frame_address(0)), hi = t->stackHi;
    if (hi < 32 || lo < t->stackLo || lo >= hi) return 0;
    auto* fp = reinterpret_cast<const uptr*>(lo);
    u32 n = 0;
    for (u32 depth = 0; n < kStack && depth < 64; ++depth) {
        if ((uptr(fp) & 7) || uptr(fp) < lo || uptr(fp) > hi - 16) break; // (hi - 16: fp + 16 would wrap for a garbage fp near the top)
        const uptr next = fp[0], ret = fp[1];
        if (!ret) break;
        if (ret < gHeapTextLo || ret >= gHeapTextHi) out[n++] = reinterpret_cast<void*>(ret);
        if (next <= uptr(fp)) break;
        fp = reinterpret_cast<const uptr*>(next);
    }
    return n;
}

TrackEntry** buckets() {
    TrackEntry** b = gBuckets.load(std::memory_order_acquire);
    if (b) return b;
    void* m = gBase.allocate(sizeof(TrackEntry*) << kBucketBits);
    if (!m) return nullptr;
    std::memset(m, 0, sizeof(TrackEntry*) << kBucketBits);
    TrackEntry** expect = nullptr;
    if (!gBuckets.compare_exchange_strong(expect, static_cast<TrackEntry**>(m))) return expect; // (lost a race: leaked metadata)
    return static_cast<TrackEntry**>(m);
}

void trackInsert(void* p, u64 size, u8 tag) {
    Tcache* t = tTcache;
    if (!t || tInTrack) return;
    tInTrack = 1;
    TrackEntry** bk = buckets();
    if (bk) {
        TrackEntry e;
        e.p = p, e.size = size, e.tag = tag;
        e.frames = captureStack(t, e.stack);
        const u32 b = bucketOf(p);
        Stripe& st = gStripes[b & (kStripes - 1)];
        TrackEntry* slot = nullptr;
        {
            Guard l(st.lock);
            if (!st.free) {
                constexpr u32 kBatch = 64;
                auto* chunk = static_cast<TrackEntry*>(gBase.allocate(sizeof(TrackEntry) * kBatch));
                if (chunk)
                    for (u32 i = 0; i < kBatch; ++i) chunk[i].next = st.free, st.free = &chunk[i];
            }
            if ((slot = st.free)) {
                st.free = slot->next;
                *slot = e;
                slot->next = bk[b], bk[b] = slot;
            }
        }
        if (slot) ++gTracked, gTrackedBytes += size;
    }
    tInTrack = 0;
}

// Removes p's entry; false if it has none (allocated before full tracking began).
bool trackRemove(void* p, u64* size, u8* tag) {
    TrackEntry** bk = gBuckets.load(std::memory_order_acquire);
    if (!bk) return false;
    const u32 b = bucketOf(p);
    Stripe& st = gStripes[b & (kStripes - 1)];
    Guard l(st.lock);
    for (TrackEntry** at = &bk[b]; *at; at = &(*at)->next)
        if ((*at)->p == p) {
            TrackEntry* e = *at;
            *at = e->next;
            *size = e->size, *tag = u8(e->tag);
            e->next = st.free, st.free = e;
            --gTracked, gTrackedBytes -= e->size;
            return true;
        }
    return false;
}

// Hot spots (full tracking): every kSample-th allocation of a thread, its call stack counted in a
// table of sites since tracking began (where the churn comes from, not what is live).
constexpr u32 kSample = 64, kHotBits = 15;
struct HotSite {
    u64 hash, count, bytes;
    u32 tag, frames;
    void* stack[kStack];
};
std::atomic<HotSite*> gHot{nullptr};
Lock gHotLock;
PHX_TLS u32 tSampleCountdown = 0;

#ifndef _WIN32
// DWARF unwinding (works through code built without frame pointers, e.g. libstdc++): slow, so
// only for the sampled hot spots.
struct UnwindState {
    void** out;
    u32 n, skip;
};
_Unwind_Reason_Code unwindStep(_Unwind_Context* ctx, void* arg) {
    auto* st = static_cast<UnwindState*>(arg);
    const uptr ip = _Unwind_GetIP(ctx);
    if (!ip) return _URC_END_OF_STACK;
    if (ip >= gHeapTextLo && ip < gHeapTextHi) return _URC_NO_REASON; // (the heap's own frames)
    st->out[st->n++] = reinterpret_cast<void*>(ip);
    return st->n >= kStack ? _URC_END_OF_STACK : _URC_NO_REASON;
}
#endif
u32 captureStackSlow(Tcache* t, void** out) {
#ifndef _WIN32
    UnwindState st{out, 0, 0};
    _Unwind_Backtrace(unwindStep, &st);
    if (st.n) return st.n;
#endif
    return captureStack(t, out);
}

void hotSample(Tcache* t, u64 bytes, u8 tag) {
    if (tInTrack) return;
    tInTrack = 1;
    HotSite* hot = gHot.load(std::memory_order_acquire);
    if (!hot) {
        Guard l(gHotLock);
        if (!(hot = gHot.load(std::memory_order_relaxed))) {
            hot = static_cast<HotSite*>(gBase.allocate(sizeof(HotSite) << kHotBits));
            if (hot) std::memset(hot, 0, sizeof(HotSite) << kHotBits);
            gHot.store(hot, std::memory_order_release);
        }
    }
    if (hot) {
        void* stack[kStack];
        const u32 frames = captureStackSlow(t, stack);
        u64 h = (tag + 1) * 0x9E3779B97F4A7C15ull;
        for (u32 i = 0; i < frames; ++i) h = (h ^ u64(uptr(stack[i]))) * 0x100000001B3ull;
        h |= 1;
        Guard l(gHotLock);
        for (u32 at = u32(h >> (64 - kHotBits)), probes = 0; probes < 64; at = (at + 1) & ((1u << kHotBits) - 1), ++probes) {
            HotSite& st = hot[at];
            if (!st.hash) {
                st.hash = h, st.tag = tag, st.frames = frames;
                std::memcpy(st.stack, stack, frames * sizeof(void*));
            } else if (st.hash != h) {
                continue;
            }
            st.count += kSample, st.bytes += bytes * kSample; // (scaled: one sample stands for kSample)
            break;
        }
    }
    tInTrack = 0;
}

inline void noteAlloc(void* p, u64 bytes, u8 tag) {
    const int tr = gTrack.load(std::memory_order_relaxed);
    if (!tr) return;
    Tcache* t = tTcache;
    if (t) ++t->tagAllocs[tag], t->tagBytes[tag] += bytes;
    else gTagAllocs[tag].fetch_add(1, std::memory_order_relaxed), gTagBytes[tag].fetch_add(bytes, std::memory_order_relaxed);
    if (tr == 2) {
        trackInsert(p, bytes, tag);
        if (t && ++tSampleCountdown >= kSample) tSampleCountdown = 0, hotSample(t, bytes, tag);
    }
}
// known: the tag came from the allocation itself (its canary or header)
inline void noteFree(void* p, u64 bytes, u8 tag, bool known) {
    const int tr = gTrack.load(std::memory_order_relaxed);
    if (!tr) return;
    if (gBuckets.load(std::memory_order_relaxed)) {
        u64 sz;
        u8 tg;
        if (trackRemove(p, &sz, &tg)) tag = tg, known = true;
    }
    if (!known) return; // (not attributable: hardening off and not in the table)
    if (Tcache* t = tTcache) ++t->tagFrees[tag], t->tagFreed[tag] += bytes;
    else gTagFrees[tag].fetch_add(1, std::memory_order_relaxed), gTagFreed[tag].fetch_add(bytes, std::memory_order_relaxed);
}

void flushClass(Tcache* t, u32 c, u32 keep) {
    const u32 n = t->count[c];
    if (n <= keep) return;
    // the oldest (bottom) go back; the newest stay (likely still in the cache lines)
    const u32 out = n - keep;
    void* tmp[kTcacheMax];
    std::memcpy(tmp, t->items[c], out * sizeof(void*));
    std::memmove(t->items[c], t->items[c] + out, keep * sizeof(void*));
    t->count[c] = keep;
    for (u32 i = 0; i < out;) { // runs of one arena (mostly one run: the thread's own)
        Arena* a = segmentOf(tmp[i])->arena;
        u32 j = i + 1;
        while (j < out && segmentOf(tmp[j])->arena == a) ++j;
        binReturn(*a, c, tmp + i, j - i);
        i = j;
    }
}

// (level 2) Poison of a quarantined object: every byte before its canary (the first 8 hold
// nothing else while it is quarantined). Checked whole up to 256 bytes, else its first and last 128.
inline void checkPoison(const u8* p, std::size_t room) {
    auto bad = [&](std::size_t from, std::size_t to) {
        for (std::size_t i = from; i < to; ++i)
            if (p[i] != gPoisonByte) return true;
        return false;
    };
    if (room <= 256 ? bad(0, room) : bad(0, 128) || bad(room - 128, room)) corruption("write after free at", p);
}
// An object leaving the quarantine (or freed without one) into the cache, or its bin when full.
void cacheObject(Tcache* t, void* p, u32 c) {
    if (t->count[c] >= gClass[c].tcacheCap) flushClass(t, c, gClass[c].tcacheCap / 2);
    t->items[c][t->count[c]++] = p;
}
void quarantinePush(Tcache* t, void* p, u32 c) {
    const std::size_t room = gClass[c].size - kCanary;
    std::memset(p, gPoisonByte, room);
    if (t->qCount == Tcache::kQuarantine || t->qBytes > (std::size_t(1) << 20)) { // the oldest leaves
        void* o = t->quarantine[t->qHead];
        t->qHead = (t->qHead + 1) % Tcache::kQuarantine, --t->qCount;
        Segment* s = segmentOf(o);
        const u32 oc = s->desc[s->desc[pageOf(s, o)].head].sizeClass;
        checkPoison(static_cast<u8*>(o), gClass[oc].size - kCanary);
        t->qBytes -= gClass[oc].size;
        cacheObject(t, o, oc);
    }
    t->quarantine[(t->qHead + t->qCount) % Tcache::kQuarantine] = p;
    ++t->qCount, t->qBytes += gClass[c].size;
}
void quarantineDrain(Tcache* t) {
    while (t->qCount) {
        void* o = t->quarantine[t->qHead];
        t->qHead = (t->qHead + 1) % Tcache::kQuarantine, --t->qCount;
        Segment* s = segmentOf(o);
        const u32 oc = s->desc[s->desc[pageOf(s, o)].head].sizeClass;
        checkPoison(static_cast<u8*>(o), gClass[oc].size - kCanary);
        cacheObject(t, o, oc);
    }
    t->qBytes = 0;
}

void destroyTcache(Tcache* t) {
    quarantineDrain(t);
    for (u32 c = 0; c < kClasses; ++c) flushClass(t, c, 0);
    Guard l(gTcacheLock);
    if (t->prevLive) t->prevLive->nextLive = t->nextLive;
    else gLive = t->nextLive;
    if (t->nextLive) t->nextLive->prevLive = t->prevLive;
    g.allocs += t->allocs, g.frees += t->frees;
    g.hits += t->hits, g.misses += t->misses, g.bumps += t->bumps;
    for (u32 i = 0; i < kTags; ++i) {
        if (!t->tagAllocs[i] && !t->tagFrees[i]) continue;
        gTagAllocs[i] += t->tagAllocs[i], gTagBytes[i] += t->tagBytes[i], gTagFrees[i] += t->tagFrees[i], gTagFreed[i] += t->tagFreed[i];
    }
    t->nextFree = gFreeTcaches, gFreeTcaches = t;
    --g.threads;
}

#ifdef _WIN32
DWORD gFls = FLS_OUT_OF_INDEXES;
void WINAPI onThreadExit(void* p) {
    if (p) destroyTcache(static_cast<Tcache*>(p));
    tTcache = nullptr, tState = 2;
}
#else
pthread_key_t gKey;
void onThreadExit(void* p) {
    if (p) destroyTcache(static_cast<Tcache*>(p));
    tTcache = nullptr, tState = 2;
}
#endif

Tcache* tcache() {
    if (tTcache) return tTcache;
    if (tState == 2) return nullptr; // (an exiting thread: no cache, straight to the bins)
    Tcache* t;
    {
        Guard l(gTcacheLock);
        t = gFreeTcaches;
        if (t) gFreeTcaches = t->nextFree;
    }
    if (!t) {
        void* m = gBase.allocate(sizeof(Tcache));
        if (!m) return nullptr;
        t = static_cast<Tcache*>(m);
    }
    std::memset(t, 0, sizeof(Tcache));
    // round robin over the arenas not reserved for a thread role (bindArena)
    {
        const u32 reserved = g.arenaCount > 2 * kRoleArenas ? kRoleArenas : 0;
        t->arena = arenaAt(reserved + g.nextArena.fetch_add(1, std::memory_order_relaxed) % (g.arenaCount - reserved));
    }
    t->rng = (gSecret ^ u64(uptr(t))) | 1;
    if (!t->arena) return nullptr;
    {
        Guard l(gTcacheLock);
        t->nextLive = gLive;
        if (gLive) gLive->prevLive = t;
        gLive = t;
    }
    ++g.threads;
    tTcache = t, tState = 1;
#ifdef _WIN32
    if (gFls != FLS_OUT_OF_INDEXES) FlsSetValue(gFls, t);
#else
    pthread_setspecific(gKey, t);
#endif
    return t;
}

Arena* threadArena() {
    if (Tcache* t = tcache()) return t->arena;
    return arenaAt(0);
}

void initialise() {
    int expected = 0;
    if (g.state.compare_exchange_strong(expected, 1, std::memory_order_acq_rel)) {
        initClasses();
        // hardening level: PHX_HEAP_HARDEN=0|1|2 (default 1). A locked policy (Release builds,
        // PHX_HEAP_POLICY_LOCKED) takes only values that raise it.
        if (const char* e = std::getenv("PHX_HEAP_HARDEN"); e && e[0] >= '0' && e[0] <= '2' && !e[1]) {
            const int want = e[0] - '0';
#ifdef PHX_HEAP_POLICY_LOCKED
            if (want > gHardenLevel) gHardenLevel = want;
#else
            gHardenLevel = want;
#endif
        }
        gHarden = gHardenLevel >= 1;
        // the secret, the slack and poison bytes: from the system's CSPRNG only (no weak fallback)
        u64 seed[2];
        if (!phx::osal::secureRandom(seed, sizeof seed)) corruption("no secure random source for the heap secret", nullptr);
        gSecret = seed[0];
        gSlackByte = u8(seed[1]) | 0x80, gPoisonByte = u8(seed[1] >> 8) & 0x7F; // (never equal, never zero)
        gSecret |= 1; // (never zero)
        if (const char* e = std::getenv("PHX_MEM_TRACK")) gTrack = e[0] == 'o' ? 0 : e[0] == 'f' ? 2 : 1;
        std::memcpy(gTagNames[0], "untagged", 9);
#ifndef _WIN32
        dl_iterate_phdr(findHeapText, nullptr);
#endif
#ifdef _WIN32
        SYSTEM_INFO si;
        GetSystemInfo(&si);
        const u32 cpus = si.dwNumberOfProcessors;
        gFls = FlsAlloc(onThreadExit);
#else
        const long n = sysconf(_SC_NPROCESSORS_ONLN);
        const u32 cpus = n > 0 ? u32(n) : 1;
        pthread_key_create(&gKey, onThreadExit);
#endif
        g.arenaCount = cpus < 1 ? 1 : cpus > kMaxArenas ? kMaxArenas : cpus;
        g.state.store(2, std::memory_order_release);
        return;
    }
    while (g.state.load(std::memory_order_acquire) != 2) {
#ifdef _WIN32
        SwitchToThread();
#else
        sched_yield();
#endif
    }
}

// ---------------------------------------------------------------- huge

struct HugeHeader {
    u64 magic;
    std::size_t mapSize, userSize, offset, guard;
    u64 tag;
    HugeHeader* nextDeferred;
};
constexpr u64 kHugeMagic = 0x50485848554745ull; // "PHXHUGE"
constexpr u64 kHugeFreed = 0x50485846524545ull; // "PHXFREE": a huge allocation freed (deferred)

void* hugeAllocate(std::size_t size, std::size_t alignment, bool zero) {
    const std::size_t offset = alignment > kPage ? alignment : kPage;
    const std::size_t guard = gHarden ? kPage : 0; // an inaccessible page right after it
    const std::size_t map = ((size + offset + kPage - 1) & ~(kPage - 1)) + guard;
    void* p = vm::reserveAligned(map, kSegSize);
    if (!p) return nullptr;
    if (!vm::commit(p, map - guard) || !setRegion(p, kHuge)) {
        vm::release(p, map);
        return nullptr;
    }
    auto* h = static_cast<HugeHeader*>(p);
    h->magic = kHugeMagic, h->mapSize = map, h->userSize = size, h->offset = offset, h->nextDeferred = nullptr;
    h->guard = guard, h->tag = tTag;
    if (gHarden) std::memset(static_cast<u8*>(p) + offset + size, gSlackByte, map - guard - offset - size);
    noteAlloc(static_cast<u8*>(p) + offset, gHarden ? size : map - offset - guard, tTag);
    g.mapped += map, g.huge += map;
    (void)zero; // (fresh mappings are zero)
    return static_cast<u8*>(p) + offset;
}
HugeHeader* hugeHeader(const void* p) { return reinterpret_cast<HugeHeader*>(uptr(p) & ~kSegMask); }
void hugeRelease(HugeHeader* h) {
    const std::size_t map = h->mapSize;
    setRegion(h, kNone);
    g.mapped -= map, g.huge -= map;
    vm::release(h, map);
}
void hugeFree(void* p) {
    HugeHeader* h = hugeHeader(p);
    if (h->magic != kHugeMagic || static_cast<u8*>(p) != reinterpret_cast<u8*>(h) + h->offset)
        corruption(h->magic == kHugeFreed ? "double free" : "invalid free of a huge allocation", p);
    if (gHarden && !slackIntact(static_cast<u8*>(p) + h->userSize, std::size_t(reinterpret_cast<u8*>(h) + h->mapSize - h->guard - (static_cast<u8*>(p) + h->userSize))))
        corruption("heap overflow (past the requested size) at", p);
    h->magic = kHugeFreed;
    noteFree(p, gHarden ? h->userSize : h->mapSize - h->offset - h->guard, u8(h->tag), true);
    if (g.deferred.load(std::memory_order_relaxed)) { // the mem thread makes the system call
        void* head = g.deferredHuge.load(std::memory_order_relaxed);
        do h->nextDeferred = static_cast<HugeHeader*>(head);
        while (!g.deferredHuge.compare_exchange_weak(head, h, std::memory_order_release, std::memory_order_relaxed));
        return;
    }
    hugeRelease(h);
}

// ---------------------------------------------------------------- the paths

inline std::size_t largePages(std::size_t size) { return (size + kPage - 1) >> kPageShift; }

void* allocateSmallSlow(u32 c) {
    Tcache* t = tcache();
    Arena* a = t ? t->arena : arenaAt(0);
    if (!a) return nullptr;
    if (!t) { // no cache (an exiting thread): one object straight from the bin
        void* o = nullptr;
        return binTake(*a, c, &o, 1) ? o : nullptr;
    }
    const u32 want = gClass[c].tcacheCap / 2;
    const u32 got = binTake(*a, c, t->items[c], want);
    if (!got) return nullptr;
    if (gHarden) // (random order: the next object is not predictably the neighbour of the last)
        for (u32 i = got - 1; i > 0; --i) {
            t->rng ^= t->rng << 13, t->rng ^= t->rng >> 7, t->rng ^= t->rng << 17;
            const u32 j = u32(t->rng % (i + 1));
            void* x = t->items[c][i];
            t->items[c][i] = t->items[c][j], t->items[c][j] = x;
        }
    t->count[c] = got - 1;
    return t->items[c][got - 1];
}

void* allocateLarge(std::size_t size, std::size_t alignment, bool zero) {
    Arena* a = threadArena();
    if (!a) return nullptr;
    const u32 pages = u32(largePages(size + (gHarden ? kCanary : 0)));
    const u32 alignPages = alignment > kPage ? u32(alignment >> kPageShift) : 1;
    if (gHarden && (std::size_t(pages) << kPageShift) - kCanary - size > 0xFFFF) return nullptr; // (never: the slack is under a page)
    bool dirty = true;
    PageDesc* d;
    {
        Guard l(a->lock);
        d = allocSpanLocked(*a, pages, alignPages, kPageLarge, &dirty);
    }
    if (!d) return nullptr;
    g.large += std::size_t(pages) << kPageShift;
    void* p = pageAddress(segmentOfDesc(d), indexOfDesc(d));
    if (zero && (dirty || !vm::purgeZeroes())) std::memset(p, 0, std::size_t(pages) << kPageShift);
    if (gHarden) {
        writeCanary(static_cast<u8*>(p), (std::size_t(pages) << kPageShift) - kCanary, size, tTag);
        liveSet(p);
    }
    noteAlloc(p, gHarden ? size : std::size_t(pages) << kPageShift, tTag);
    return p;
}

} // namespace

// ---------------------------------------------------------------- the operations

bool replacingMalloc();

void* allocate(std::size_t size, std::size_t alignment, bool zero) {
    ensureInit();
    if (alignment < 16) alignment = 16;
    if (size == 0) size = 1;
    const std::size_t need = size + (gHarden ? kCanary : 0); // (the canary after the object)
    if (need <= kSmallMax && alignment <= kPage) {
        u32 c = classOf(need);
        while (c < kClasses && (gClass[c].size & (alignment - 1))) ++c; // (a class whose objects keep the alignment)
        if (c < kClasses) {
            Tcache* t = tTcache;
            void* p;
            if (t && t->count[c]) {
                p = t->items[c][--t->count[c]];
                ++t->hits;
            } else {
                if (!(p = allocateSmallSlow(c))) return nullptr;
                if (Tcache* tc = tTcache) ++tc->misses;
            }
            if (gHarden)
                if (Tcache* tc = tTcache; tc && classOf(size) != c) ++tc->bumps; // (the canary's 8 bytes took it up a class)
            if (Tcache* tc = tTcache) ++tc->allocs;
            else ++g.allocs;
            const std::size_t room = gClass[c].size - (gHarden ? kCanary : 0);
            if (zero) std::memset(p, 0, gHarden ? size : room);
            if (gHarden) {
                writeCanary(static_cast<u8*>(p), room, size, tTag);
                liveSet(p);
            }
            noteAlloc(p, gHarden ? size : room, tTag);
            return p;
        }
    }
    void* p = size <= kLargeMax && alignment <= (std::size_t(1) << 20) ? allocateLarge(size, alignment, zero) : hugeAllocate(size, alignment, zero);
    if (p) {
        if (Tcache* tc = tTcache) ++tc->allocs;
        else ++g.allocs;
    }
    return p;
}

bool owns(const void* p) { return p && regionKind(p) != kNone; }

// A slot's room: the bytes before its canary (hardening) or all of it.
inline std::size_t roomOf(const PageDesc* d) {
    return (d->kind == kPageSlab ? gClass[d->sizeClass].size : std::size_t(d->pages) << kPageShift) - (gHarden ? kCanary : 0);
}

// What the caller may use: the requested size when hardened (the slack is checked), else the slot.
std::size_t usableSize(const void* p) {
    switch (regionKind(p)) {
    case kSegment: {
        Segment* s = segmentOf(p);
        const PageDesc* d = &s->desc[s->desc[pageOf(s, p)].head];
        const std::size_t room = roomOf(d);
        return gHarden ? room - canarySlack(readCanary(static_cast<const u8*>(p), room)) : room;
    }
    case kHuge: {
        const HugeHeader* h = hugeHeader(p);
        return gHarden ? h->userSize : h->mapSize - h->offset - h->guard;
    }
    default: return 0;
    }
}

// false: not the heap's (the caller hands it to whoever made it)
bool release(void* p) {
    const u8 kind = regionKind(p);
    if (kind == kNone) return false;
    if (Tcache* tc = tTcache) ++tc->frees;
    else ++g.frees;
    if (kind == kHuge) {
        hugeFree(p);
        return true;
    }
    Segment* s = segmentOf(p);
    if ((uptr(p) & 15) || pageOf(s, p) < s->metaPages) corruption("free of memory not allocated (invalid pointer)", p);
    const PageDesc* pd = &s->desc[pageOf(s, p)];
    if (pd->kind != kPageSlab && pd->kind != kPageLarge) corruption("free of memory not allocated (double free or invalid pointer)", p);
    // out of band first: nothing inside the object is trusted before its live bit says it is one
    if (gHarden && !liveClear(p)) corruption("double free or free of a pointer never allocated at", p);
    PageDesc* d = &s->desc[pd->head];
    const std::size_t room = roomOf(d);
    if (d->kind == kPageSlab) {
        const u32 c = d->sizeClass;
        const std::size_t size = gClass[c].size;
        u8* base = pageAddress(s, pd->head);
        const std::size_t off = std::size_t(static_cast<u8*>(p) - base);
        if (off % size || off / size >= gClass[c].objects) corruption("free of a pointer inside an object", p);
        if (gHarden) {
            const u64 v = checkCanary(static_cast<u8*>(p), room);
            noteFree(p, room - canarySlack(v), canaryTag(v), true);
        } else {
            noteFree(p, room, 0, false);
        }
        if (Tcache* t = tcache()) {
            if (gHardenLevel >= 2) quarantinePush(t, p, c);
            else cacheObject(t, p, c);
        } else {
            binReturn(*s->arena, c, &p, 1);
        }
        return true;
    }
    if (static_cast<u8*>(p) != pageAddress(s, pd->head)) corruption("free of a pointer inside an allocation", p);
    if (gHarden) {
        const u64 v = checkCanary(static_cast<u8*>(p), room);
        noteFree(p, room - canarySlack(v), canaryTag(v), true);
    } else {
        noteFree(p, room, 0, false);
    }
    g.large -= std::size_t(d->pages) << kPageShift;
    freeSpan(*s->arena, d);
    return true;
}

void* reallocate(void* p, std::size_t size) {
    if (!p) return allocate(size, 16, false);
    if (!size) size = 1;
    const std::size_t have = usableSize(p);
    // In place when it still fits its slot and would not waste more than half of it: hardened,
    // the canary moves to the new requested end (same tag).
    if (regionKind(p) == kSegment) {
        Segment* s = segmentOf(p);
        const PageDesc* d = &s->desc[s->desc[pageOf(s, p)].head];
        const std::size_t room = roomOf(d);
        if (size <= room && (size >= room / 2 || room <= 16)) {
            if (gHarden) {
                const u64 v = checkCanary(static_cast<u8*>(p), room); // (an overflow so far is still caught)
                writeCanary(static_cast<u8*>(p), room, size, canaryTag(v));
            }
            return p;
        }
    } else if (!gHarden && size <= have && size >= have / 2) {
        return p;
    }
    void* q = allocate(size, 16, false);
    if (!q) return nullptr;
    std::memcpy(q, p, size < have ? size : have);
    release(p);
    return q;
}

void maintain(u64 budgetNs) {
    ensureInit();
    const u64 now = nowNs(), deadline = budgetNs ? now + budgetNs : ~u64(0);
    // huge allocations freed meanwhile
    for (void* h = g.deferredHuge.exchange(nullptr, std::memory_order_acquire); h;) {
        HugeHeader* hh = static_cast<HugeHeader*>(h);
        h = hh->nextDeferred;
        hugeRelease(hh);
    }
    for (u32 i = 0; i < g.arenaCount && nowNs() < deadline; ++i)
        if (Arena* a = g.arenas[i].load(std::memory_order_acquire)) purgeDue(*a, now, deadline);
}

void stats(PhxHeapStats& o) {
    ensureInit();
    std::memset(&o, 0, sizeof o);
    o.mapped = g.mapped + gBase.mapped;
    o.active = g.activePages.load() << kPageShift;
    o.dirty = g.dirtyPages.load() << kPageShift;
    o.purged = g.purged, o.smallAllocated = g.small, o.largeAllocated = g.large, o.hugeAllocated = g.huge;
    o.allocations = g.allocs, o.frees = g.frees, o.foreignFrees = g.foreign;
    {
        Guard l(gTcacheLock);
        o.tcacheHits = g.hits, o.tcacheMisses = g.misses, o.classBumps = g.bumps;
        for (const Tcache* t = gLive; t; t = t->nextLive)
            o.allocations += t->allocs, o.frees += t->frees, o.tcacheHits += t->hits, o.tcacheMisses += t->misses, o.classBumps += t->bumps;
        o.lockContended = gContended.load(std::memory_order_relaxed);
    }
    for (u32 i = 0; i < g.arenaCount; ++i)
        if (g.arenas[i].load()) ++o.arenas;
    o.segments = g.segments, o.threads = g.threads;
    o.replacesMalloc = replacingMalloc() ? 1 : 0;
    o.hardenLevel = u32(gHardenLevel), o.tracking = u32(gTrack.load());
#ifdef PHX_HEAP_POLICY_LOCKED
    o.policyLocked = 1;
#endif
}

void noteForeignFree() { ++g.foreign; }
#if defined(PHX_HEAP_REPLACE_MALLOC) && defined(__linux__) && defined(__GLIBC__)
bool replacingMalloc(); // (HeapMalloc.cpp)
#else
bool replacingMalloc() { return false; }
#endif
void setDeferred(bool on) { g.deferred.store(on, std::memory_order_relaxed); }
void setDecayMs(u32 ms) { g.decayNs.store(u64(ms) * 1000000ull, std::memory_order_relaxed); }
void flushThread() {
    if (Tcache* t = tTcache) {
        quarantineDrain(t);
        for (u32 c = 0; c < kClasses; ++c) flushClass(t, c, 0);
    }
}

// A thread of its own role takes arena `slot` (0…kRoleArenas−1) for what it allocates from now on;
// what it holds goes back to wherever it came from (a cache's objects know their arena).
void bindArena(u32 slot) {
    ensureInit();
    Tcache* t = tcache();
    if (!t || g.arenaCount <= 2 * kRoleArenas) return; // (few arenas: all shared)
    if (Arena* a = arenaAt(slot % kRoleArenas)) t->arena = a;
}

// ---- for the pools (Pool.cpp, the same library)
std::uint64_t poolSecret() { return gSecret; }
[[noreturn]] void poolCorruption(const char* what, const void* at) { corruption(what, at); }

// ---- tracking
void setTracking(int level) {
    ensureInit();
    gTrack.store(level < 0 ? 0 : level > 2 ? 2 : level, std::memory_order_relaxed);
}
int tracking() { return gTrack.load(std::memory_order_relaxed); }
u32 tagRegister(const char* name) {
    if (!name || !*name) return 0;
    ensureInit();
    Guard l(gTagLock);
    const u32 n = gTagCount.load(std::memory_order_relaxed);
    for (u32 i = 1; i < n; ++i)
        if (std::strncmp(gTagNames[i], name, sizeof gTagNames[i] - 1) == 0) return i;
    if (n >= kTags) return 0;
    std::strncpy(gTagNames[n], name, sizeof gTagNames[n] - 1);
    gTagCount.store(n + 1, std::memory_order_release);
    return n;
}
u32 tagSet(u32 tag) {
    const u32 old = tTag;
    tTag = u8(tag < kTags ? tag : 0);
    return old;
}
u32 tagCurrent() { return tTag; }
u32 tagStats(PhxHeapTagStats* out, u32 max) {
    ensureInit();
    const u32 n = gTagCount.load(std::memory_order_acquire);
    u64 a[kTags], b[kTags], f[kTags], fb[kTags];
    for (u32 i = 0; i < n; ++i) a[i] = gTagAllocs[i], b[i] = gTagBytes[i], f[i] = gTagFrees[i], fb[i] = gTagFreed[i];
    {
        Guard l(gTcacheLock);
        for (const Tcache* t = gLive; t; t = t->nextLive)
            for (u32 i = 0; i < n; ++i) a[i] += t->tagAllocs[i], b[i] += t->tagBytes[i], f[i] += t->tagFrees[i], fb[i] += t->tagFreed[i];
    }
    u32 k = 0;
    for (u32 i = 0; i < n && k < max; ++i) {
        if (!a[i] && !f[i]) continue;
        PhxHeapTagStats& o = out[k++];
        o.tag = i, o.name = gTagNames[i];
        o.allocations = a[i], o.bytes = b[i], o.frees = f[i], o.freedBytes = fb[i];
        o.liveBytes = b[i] > fb[i] ? b[i] - fb[i] : 0;
        o.liveCount = a[i] > f[i] ? a[i] - f[i] : 0;
    }
    return k;
}
const char* tagName(u32 tag) { return tag < gTagCount.load(std::memory_order_acquire) ? gTagNames[tag] : ""; }

// Live allocations grouped by tag and call stack, largest first (full tracking).
u32 topSites(PhxHeapSite* out, u32 max) {
    TrackEntry** bk = gBuckets.load(std::memory_order_acquire);
    if (!bk || !max) return 0;
    // an open-addressed table of sites in pages of its own (no malloc while holding a stripe)
    constexpr u32 kSiteBits = 16;
    const std::size_t bytes = sizeof(PhxHeapSite) << kSiteBits;
    auto* sites = static_cast<PhxHeapSite*>(vm::reserve(bytes));
    if (!sites || !vm::commit(sites, bytes)) return 0;
    std::memset(sites, 0, bytes);
    u32 used = 0;
    const u8 inTrack = tInTrack;
    tInTrack = 1;
    for (u32 sIdx = 0; sIdx < kStripes; ++sIdx) {
        Guard l(gStripes[sIdx].lock);
        for (u32 b = sIdx; b < (1u << kBucketBits); b += kStripes)
            for (const TrackEntry* e = bk[b]; e; e = e->next) {
                u64 h = e->tag * 0x9E3779B97F4A7C15ull;
                for (u32 i = 0; i < e->frames; ++i) h = (h ^ u64(uptr(e->stack[i]))) * 0x100000001B3ull;
                u32 at = u32(h >> (64 - kSiteBits));
                for (;;) {
                    PhxHeapSite& st = sites[at];
                    if (!st.count) {
                        if (used >= (1u << kSiteBits) - 1) break; // (full: the rest uncounted)
                        ++used;
                        st.tag = e->tag, st.frames = e->frames;
                        for (u32 i = 0; i < e->frames; ++i) st.stack[i] = e->stack[i];
                    } else if (st.tag != e->tag || st.frames != e->frames || std::memcmp(st.stack, e->stack, e->frames * sizeof(void*))) {
                        at = (at + 1) & ((1u << kSiteBits) - 1);
                        continue;
                    }
                    ++st.count, st.bytes += e->size;
                    break;
                }
            }
    }
    tInTrack = inTrack;
    // the largest max of them
    u32 k = 0;
    for (u32 i = 0; i < (1u << kSiteBits); ++i) {
        if (!sites[i].count) continue;
        if (k < max) {
            out[k++] = sites[i];
        } else {
            u32 m = 0;
            for (u32 j = 1; j < k; ++j)
                if (out[j].bytes < out[m].bytes) m = j;
            if (sites[i].bytes > out[m].bytes) out[m] = sites[i];
        }
    }
    for (u32 i = 1; i < k; ++i) // (insertion sort, largest first)
        for (u32 j = i; j && out[j].bytes > out[j - 1].bytes; --j) {
            const PhxHeapSite x = out[j];
            out[j] = out[j - 1], out[j - 1] = x;
        }
    vm::release(sites, bytes);
    return k;
}
void trackedTotals(u64* count, u64* bytes) { *count = gTracked, *bytes = gTrackedBytes; }

void hotReset() {
    if (HotSite* hot = gHot.load(std::memory_order_acquire)) {
        Guard l(gHotLock);
        std::memset(hot, 0, sizeof(HotSite) << kHotBits);
    }
}

// The sites that allocated most often since full tracking began (sampled; counts are estimates).
u32 hotSites(PhxHeapSite* out, u32 max) {
    HotSite* hot = gHot.load(std::memory_order_acquire);
    if (!hot || !max) return 0;
    u32 k = 0;
    Guard l(gHotLock);
    for (u32 i = 0; i < (1u << kHotBits); ++i) {
        const HotSite& h = hot[i];
        if (!h.hash) continue;
        u32 slot = k;
        if (k < max) ++k;
        else {
            slot = 0;
            for (u32 j = 1; j < k; ++j)
                if (out[j].count < out[slot].count) slot = j;
            if (h.count <= out[slot].count) continue;
        }
        out[slot].tag = h.tag, out[slot].frames = h.frames, out[slot].count = h.count, out[slot].bytes = h.bytes;
        std::memcpy(out[slot].stack, h.stack, h.frames * sizeof(void*));
    }
    for (u32 i = 1; i < k; ++i)
        for (u32 j = i; j && out[j].count > out[j - 1].count; --j) {
            const PhxHeapSite x = out[j];
            out[j] = out[j - 1], out[j - 1] = x;
        }
    return k;
}

} // namespace phx::heap

// ---------------------------------------------------------------- C API

extern "C" {
PHX_HEAP_API void* phxHeapAllocate(size_t size, size_t alignment) { return phx::heap::allocate(size, alignment, false); }
PHX_HEAP_API void* phxHeapAllocateZeroed(size_t size) { return phx::heap::allocate(size, 16, true); }
PHX_HEAP_API void* phxHeapReallocate(void* p, size_t size) { return phx::heap::reallocate(p, size); }
PHX_HEAP_API void phxHeapFree(void* p) {
    if (p) phx::heap::release(p);
}
PHX_HEAP_API size_t phxHeapUsableSize(const void* p) { return p ? phx::heap::usableSize(p) : 0; }
PHX_HEAP_API int phxHeapOwns(const void* p) { return phx::heap::owns(p) ? 1 : 0; }
PHX_HEAP_API void phxHeapMaintain(uint64_t budgetNs) {
    phx::heap::maintain(budgetNs);
    phxPoolMaintain(); // (the pools' empty slabs past the decay)
}
PHX_HEAP_API void phxHeapSetDeferred(int deferred) { phx::heap::setDeferred(deferred != 0); }
PHX_HEAP_API void phxHeapSetDecayMs(uint32_t ms) { phx::heap::setDecayMs(ms); }
PHX_HEAP_API void phxHeapFlushThread(void) {
    phxPoolFlushThread();
    phx::heap::flushThread();
}
PHX_HEAP_API void phxHeapStats(PhxHeapStats* out) {
    if (out) phx::heap::stats(*out);
}
PHX_HEAP_API void phxHeapSetTracking(int level) { phx::heap::setTracking(level); }
PHX_HEAP_API void phxHeapBindArena(uint32_t slot) { phx::heap::bindArena(slot); }
PHX_HEAP_API int phxHeapTracking(void) { return phx::heap::tracking(); }
PHX_HEAP_API uint32_t phxHeapTagRegister(const char* name) { return phx::heap::tagRegister(name); }
PHX_HEAP_API uint32_t phxHeapTagSet(uint32_t tag) { return phx::heap::tagSet(tag); }
PHX_HEAP_API uint32_t phxHeapTagCurrent(void) { return phx::heap::tagCurrent(); }
PHX_HEAP_API const char* phxHeapTagName(uint32_t tag) { return phx::heap::tagName(tag); }
PHX_HEAP_API uint32_t phxHeapTagStats(PhxHeapTagStats* out, uint32_t max) { return out ? phx::heap::tagStats(out, max) : 0; }
PHX_HEAP_API uint32_t phxHeapTopSites(PhxHeapSite* out, uint32_t max) { return out ? phx::heap::topSites(out, max) : 0; }
PHX_HEAP_API uint32_t phxHeapHotSites(PhxHeapSite* out, uint32_t max) { return out ? phx::heap::hotSites(out, max) : 0; }
PHX_HEAP_API void phxHeapHotReset(void) { phx::heap::hotReset(); }
PHX_HEAP_API void phxHeapTrackedTotals(uint64_t* count, uint64_t* bytes) {
    uint64_t c, b;
    phx::heap::trackedTotals(&c, &b);
    if (count) *count = c;
    if (bytes) *bytes = b;
}
}
