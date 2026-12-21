// Phase 8 (docs/engine-kernel.md 6.8): the allocator registry (statistics, budgets, pressure,
// ownership rules) and the managed heap (what is collected and what is not, the write barrier
// during an incremental cycle, weak references, pins, finalisers, deferred reclamation, pauses).
#include "phx/kernel/Gc.hpp"
#include "phx/executive/ObjectManager.hpp"
#include "phx/kernel/Memory.hpp"

#include <cstdio>
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

PHX_EXTERN_C PhxResult PHX_CALL phxOsalStaticQuery(uint32_t requestedMajor, const PhxOsalApi** out);

using namespace phx;
using namespace phx::kernel;

namespace {
int failures = 0;
#define CHECK(...)                                                                                     \
    do {                                                                                               \
        if (!(__VA_ARGS__)) ++failures, std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #__VA_ARGS__); \
    } while (0)

void allocators() {
    const PhxOsalApi* os = nullptr;
    phxOsalStaticQuery(PHX_OSAL_ABI_MAJOR, &os);
    auto& counters = executive::ObjectManager::get().counters(PHX_KIND_ALLOCATOR);
    const auto live = counters.live();
    {
        MemoryManager temporary(os);
        CHECK(counters.live() == live + 1);
    }
    CHECK(counters.live() == live);
    MemoryManager mm(os);
    std::vector<std::string> pressure;
    mm.onPressure([&](const Allocator& a) { pressure.push_back(a.name()); });
    // general: any alignment, counted
    Allocator* g = mm.get(mm.general());
    void* p = g->allocate(100, 256);
    CHECK(p && reinterpret_cast<std::uintptr_t>(p) % 256 == 0 && g->bytes == 100 && g->allocations == 1);
    std::memset(p, 1, 100);
    g->free(p, 100);
    CHECK(g->bytes == 0 && g->allocations == 0 && g->peak >= 100 && g->total == 1);
    CHECK(mm.destroy(mm.general()) == PHX_E_ACCESS); // the runtime's own
    // a pool with a budget: going over it raises pressure once, and it clears when back under
    HAllocator pool{};
    CHECK(mm.create("test.pool", PHX_ALLOCATOR_POOL, 48, 0, "test", &pool) == PHX_OK);
    Allocator* pl = mm.get(pool);
    pl->budget = 48 * 3;
    std::vector<void*> blocks;
    for (int i = 0; i < 4; ++i) blocks.push_back(pl->allocate(40, 8));
    CHECK(blocks[0] && blocks[3] && blocks[0] != blocks[1]);
    CHECK(pressure == std::vector<std::string>{"test.pool"} && pl->overBudget);
    CHECK(mm.destroy(pool) == PHX_E_BUSY); // allocations live
    pl->free(blocks[3], 40);
    CHECK(!pl->overBudget);
    void* again = pl->allocate(40, 8);
    CHECK(again == blocks[3]); // the freed block comes back first
    CHECK(pl->allocate(100, 8) == nullptr); // bigger than a block
    for (void* b : {blocks[0], blocks[1], blocks[2], again}) pl->free(b, 40);
    CHECK(mm.destroy(pool) == PHX_OK && mm.get(pool) == nullptr && mm.destroy(pool) == PHX_E_STALE_HANDLE);
    // an arena: bump allocation, capacity, reset
    HAllocator arena{};
    CHECK(mm.create("test.arena", PHX_ALLOCATOR_ARENA, 0, 1024, "test", &arena) == PHX_OK);
    Allocator* ar = mm.get(arena);
    void* a1 = ar->allocate(100, 16);
    void* a2 = ar->allocate(100, 64);
    CHECK(a1 && a2 && reinterpret_cast<std::uintptr_t>(a2) % 64 == 0 && a2 > a1);
    CHECK(ar->allocate(2000, 8) == nullptr); // past its capacity
    CHECK(ar->reset() && ar->bytes == 0 && ar->allocate(1000, 8) == a1);
    CHECK(mm.destroy(arena) == PHX_OK); // (arenas go whole)
    // pages from the OSAL's virtual memory
    HAllocator pages{};
    CHECK(mm.create("test.pages", PHX_ALLOCATOR_PAGE, 0, 1 << 20, "test", &pages) == PHX_OK);
    Allocator* pg = mm.get(pages);
    auto* q = static_cast<std::byte*>(pg->allocate(10000, 0));
    CHECK(q && pg->bytes >= 10000 && pg->bytes % 4096 == 0);
    std::memset(q, 7, 10000); // committed, writable
    pg->free(q, 10000);
    CHECK(pg->bytes == 0 && pg->allocate(10000, 0) == q); // the run is reused
    CHECK(pg->allocate(2 << 20, 0) == nullptr);              // past the reservation
    pg->free(q, 10000);
    // an external allocator reports through its probe
    HAllocator ext{};
    static uint64_t vram = 123456789;
    CHECK(mm.registerExternal("test.vma", [](void*, uint64_t* b, uint64_t* n) { *b = vram, *n = 42; }, nullptr, "test", &ext) == PHX_OK);
    bool listed = false;
    for (const auto& i : mm.list()) listed = listed || (i.name == "test.vma" && i.bytes == vram && i.allocations == 42 && i.kind == PHX_ALLOCATOR_EXTERNAL);
    CHECK(listed);
    CHECK(mm.destroy(ext) == PHX_OK);
    CHECK(mm.destroy(pages) == PHX_OK);
}

std::vector<int> finalized;
void PHX_CALL fin(void* payload, HManaged) { finalized.push_back(*static_cast<int*>(payload)); }

void gc() {
    ManagedHeap heap;
    const PhxManagedType node = heap.registerType("Node", sizeof(int), 2, fin);
    auto make = [&](int id) {
        HManaged h{};
        heap.create(node, &h);
        *static_cast<int*>(heap.payload(h)) = id;
        return h;
    };
    // a rooted chain survives; an unrooted cycle is collected (both members finalised)
    const HManaged root = make(1), child = make(2), c1 = make(10), c2 = make(11);
    CHECK(heap.setReference(root, 0, child) == PHX_OK);
    heap.removeRoot(child); // (child is kept by root's slot now)
    heap.setReference(c1, 0, c2), heap.setReference(c2, 0, c1);
    heap.removeRoot(c1), heap.removeRoot(c2);
    HManaged weakToCycle{}, weakToChild{};
    CHECK(heap.makeWeak(c1, &weakToCycle) == PHX_OK && heap.makeWeak(child, &weakToChild) == PHX_OK);
    CHECK(heap.collect(0));
    CHECK(heap.payload(root) && heap.payload(child));
    CHECK(!heap.payload(c1) && !heap.payload(c2)); // gone: handles invalid at once
    std::ranges::sort(finalized);
    CHECK(finalized == std::vector<int>{10, 11});
    HManaged t{};
    CHECK(heap.resolveWeak(weakToCycle, &t) == PHX_E_STALE_HANDLE); // weak to a dead object: cleared
    CHECK(heap.resolveWeak(weakToChild, &t) == PHX_OK && t.value == child.value);
    CHECK(heap.setReference(root, 1, c1) == PHX_E_STALE_HANDLE); // no reference to a dead object
    PhxGcStats s = heap.stats();
    CHECK(s.collected == 2 && s.finalized == 2 && s.cycles == 1 && s.reclaimedBytes == 0); // memory waits one cycle
    CHECK(heap.collect(0));
    CHECK(heap.stats().reclaimedBytes > 0); // reclaimed when the next cycle began
    // pins keep an unrooted object; unpinning lets it go
    const HManaged pinned = make(20);
    heap.removeRoot(pinned);
    heap.pin(pinned, true);
    heap.collect(0);
    CHECK(heap.payload(pinned) != nullptr);
    heap.pin(pinned, false);
    heap.collect(0);
    CHECK(heap.payload(pinned) == nullptr);
    // the write barrier: during an incremental mark, an unrooted object stored into an already
    // scanned (black) object must survive the cycle
    finalized.clear();
    std::vector<HManaged> many;
    for (int i = 0; i < 2000; ++i) many.push_back(make(1000 + i)), heap.setReference(many.back(), 0, root); // (all rooted: marking takes several steps)
    const HManaged loose = make(30);
    heap.removeRoot(loose);
    CHECK(!heap.collect(1)); // a tiny budget: the cycle is still running (mark phase)
    CHECK(heap.stats().phase == 1);
    // an object made during the cycle is black (it survives it); storing the white, unrooted
    // `loose` into it is exactly what the barrier is for: without it, `loose` would be swept while
    // reachable from `holder`
    const HManaged holder = make(40);
    CHECK(heap.setReference(holder, 0, loose) == PHX_OK);
    while (!heap.collect(1)) {
    }
    CHECK(heap.payload(holder) != nullptr && heap.payload(loose) != nullptr);
    heap.removeRoot(holder);
    heap.setReference(root, 1, loose); // (keep loose after holder goes)
    const HManaged made = make(31);        // made while idle again: white, rooted
    CHECK(heap.payload(made) != nullptr);
    for (HManaged h : many) heap.removeRoot(h);
    heap.collect(0);
    CHECK(heap.stats().objects == 4); // root, child, loose, made (holder went)
    s = heap.stats();
    CHECK(s.maxPauseNs > 0 && s.maxPauseNs < 50000000); // budgeted steps: well under a frame here
    std::printf("gc: %llu cycles, %llu collected, longest step %.1f us\n", (unsigned long long)s.cycles, (unsigned long long)s.collected, double(s.maxPauseNs) * 1e-3);
}

} // namespace

int main() {
    for (auto [name, fn] : {std::pair{"allocators", allocators}, {"gc", gc}}) {
        const int before = failures;
        fn();
        std::printf("%s %s\n", failures == before ? "ok  " : "FAIL", name);
    }
    std::printf("memory: %d failed\n", failures);
    return failures ? 1 : 0;
}
