// The memory and managed-heap ABI tables (phx/abi/Memory.h) over the kernel's MemoryManager and
// ManagedHeap.
#include "phx/executive/ModuleManager.hpp"
#include "phx/kernel/Gc.hpp"
#include "phx/kernel/Kernel.hpp"
#include "phx/kernel/Memory.hpp"

namespace phx::kernel {

namespace {
std::string str(PhxStringView s) { return s.data ? std::string(s.data, std::size_t(s.length)) : std::string(); }
std::string owner(HModule m) {
    for (const auto& i : Kernel::get().modules().list())
        if (i.handle.value == m.value) return i.name;
    return "kernel";
}
MemoryManager& mm() { return Kernel::get().memory(); }
ManagedHeap& heap() { return Kernel::get().heap(); }

PhxResult PHX_CALL createAllocator(PhxStringView name, uint32_t kind, uint64_t block, uint64_t capacity, HModule m, HAllocator* out) {
    try {
        return mm().create(str(name), PhxAllocatorKind(kind), block, capacity, owner(m), out);
    } catch (...) {
        return PHX_E_INTERNAL;
    }
}
PhxResult PHX_CALL registerExternal(PhxStringView name, PhxExternalProbe probe, void* user, HModule m, HAllocator* out) {
    try {
        return mm().registerExternal(str(name), probe, user, owner(m), out);
    } catch (...) {
        return PHX_E_INTERNAL;
    }
}
PhxResult PHX_CALL destroyAllocator(HAllocator a) { return mm().destroy(a); }
void* PHX_CALL allocate(HAllocator a, uint64_t size, uint64_t align) {
    Allocator* p = mm().get(a);
    return p ? p->allocate(size, align) : nullptr;
}
void PHX_CALL freeMemory(HAllocator a, void* ptr, uint64_t size) {
    if (Allocator* p = mm().get(a)) p->free(ptr, size);
}
PhxResult PHX_CALL reset(HAllocator a) {
    Allocator* p = mm().get(a);
    return !p ? PHX_E_STALE_HANDLE : p->reset() ? PHX_OK : PHX_E_UNSUPPORTED;
}
PhxResult PHX_CALL setBudget(HAllocator a, uint64_t b) {
    Allocator* p = mm().get(a);
    if (!p) return PHX_E_STALE_HANDLE;
    p->budget = b;
    return PHX_OK;
}
PhxResult PHX_CALL stats(HAllocator a, PhxAllocatorStats* out) {
    if (!out || out->header.size < sizeof(PhxAllocatorStats)) return PHX_E_INVALID_ARGUMENT;
    Allocator* p = mm().get(a);
    if (!p) return PHX_E_STALE_HANDLE;
    p->probe();
    *out = {{PHX_MEMORY_ABI_VERSION, sizeof(PhxAllocatorStats)}, p->bytes, p->peak, p->allocations, p->total, p->budget, uint32_t(p->kind()), p->overBudget};
    return PHX_OK;
}
HAllocator PHX_CALL general() { return mm().general(); }
const PhxMemoryApi kMemory = {{PHX_MEMORY_ABI_VERSION, sizeof(PhxMemoryApi)}, createAllocator, registerExternal, destroyAllocator, allocate, freeMemory, reset, setBudget, stats, general};

PhxManagedType PHX_CALL registerType(PhxStringView name, uint64_t payload, uint32_t slots, PhxFinalizer f) { return heap().registerType(str(name), payload, slots, f); }
PhxResult PHX_CALL create(PhxManagedType t, HManaged* out) { return heap().create(t, out); }
void* PHX_CALL payload(HManaged h) { return heap().payload(h); }
PhxResult PHX_CALL setReference(HManaged o, uint32_t s, HManaged t) { return heap().setReference(o, s, t); }
PhxResult PHX_CALL getReference(HManaged o, uint32_t s, HManaged* out) { return heap().getReference(o, s, out); }
PhxResult PHX_CALL addRoot(HManaged h) { return heap().addRoot(h); }
PhxResult PHX_CALL removeRoot(HManaged h) { return heap().removeRoot(h); }
PhxResult PHX_CALL pin(HManaged h, uint32_t p) { return heap().pin(h, p != 0); }
PhxResult PHX_CALL makeWeak(HManaged t, HManaged* w) { return heap().makeWeak(t, w); }
PhxResult PHX_CALL resolveWeak(HManaged w, HManaged* t) { return heap().resolveWeak(w, t); }
PhxResult PHX_CALL releaseWeak(HManaged w) { return heap().releaseWeak(w); }
uint32_t PHX_CALL collect(uint64_t budget) { return heap().collect(budget); }
void PHX_CALL requestCycle() { Kernel::get().requestGcCycle(); }
PhxResult PHX_CALL gcStats(PhxGcStats* out) {
    if (!out || out->header.size < sizeof(PhxGcStats)) return PHX_E_INVALID_ARGUMENT;
    *out = heap().stats();
    return PHX_OK;
}
const PhxGcApi kGc = {{PHX_GC_ABI_VERSION, sizeof(PhxGcApi)}, registerType, create, payload, setReference, getReference, addRoot, removeRoot, pin, makeWeak,
                      resolveWeak, releaseWeak, collect, requestCycle, gcStats};
} // namespace

const PhxMemoryApi* memoryApi() { return &kMemory; }
const PhxGcApi* gcApi() { return &kGc; }

} // namespace phx::kernel
