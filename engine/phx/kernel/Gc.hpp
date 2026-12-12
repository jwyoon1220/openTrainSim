#pragma once
// The managed heap (docs/engine-kernel.md 6.8, phx/abi/Memory.h): optional and separate from all
// other memory. Objects have a type (payload bytes + reference slots); references live only in
// slots (setReference applies the write barrier). Collection is incremental, non-moving tri-colour
// mark-and-sweep:
//
//   Idle → begin: everything white; roots and pinned objects grey
//   Mark: take grey objects, grey their white targets, blacken them — in budgeted steps; a store
//         of a white target into any slot greys it (Dijkstra insertion barrier); objects made
//         during the cycle start black; roots added during it are greyed
//   (end of mark) weak references to white objects are cleared
//   Sweep: white objects die — the handle is invalid at once and the finaliser runs (logical
//         destruction); their memory waits in a graveyard freed when the next cycle begins
//         (physical reclamation); black objects turn white for the next cycle
//
// One lock for the heap: mutators and collection steps take turns (each step is short and
// budgeted; the longest is reported as the maximum pause). Simulation state must not live here.
#include "phx/abi/Memory.h"
#include "phx/executive/HandleTable.hpp"

#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace phx::kernel {

class ManagedHeap {
public:
    ManagedHeap();
    PhxManagedType registerType(std::string name, u64 payload, u32 slots, PhxFinalizer finalizer);
    PhxResult create(PhxManagedType type, HManaged* out);
    void* payload(HManaged h);
    PhxResult setReference(HManaged obj, u32 slot, HManaged target);
    PhxResult getReference(HManaged obj, u32 slot, HManaged* out);
    PhxResult addRoot(HManaged h);
    PhxResult removeRoot(HManaged h);
    PhxResult pin(HManaged h, bool pinned);
    PhxResult makeWeak(HManaged target, HManaged* weak);
    PhxResult resolveWeak(HManaged weak, HManaged* target);
    PhxResult releaseWeak(HManaged weak);
    // Collection work for at most budgetNs (0: until the cycle ends); true when a cycle ended.
    bool collect(u64 budgetNs);
    // Whether enough was allocated since the last cycle to start another (the GC thread asks).
    [[nodiscard]] bool wantsCycle() const;
    PhxGcStats stats() const;

private:
    enum class Color : u8 { White, Grey, Black };
    struct Type {
        std::string name;
        u64 payload;
        u32 slots;
        PhxFinalizer finalizer;
    };
    struct Object {
        PhxManagedType type;
        Color color = Color::White;
        u32 roots = 0;
        bool pinned = false;
        std::vector<PhxHandle> slots;
        std::unique_ptr<std::byte[]> payload;
        u64 bytes = 0;
    };
    enum class Phase : u8 { Idle, Mark, Sweep };
    void beginLocked();
    void shadeLocked(PhxHandle h);
    bool stepLocked(std::size_t work); // true: the cycle ended

    mutable std::mutex mutex_;
    std::vector<Type> types_;
    executive::HandleTable<Object> objects_;
    executive::HandleTable<PhxHandle> weak_;
    Phase phase_ = Phase::Idle;
    std::vector<PhxHandle> grey_, sweepList_;
    std::size_t sweepAt_ = 0;
    struct Dead {
        std::unique_ptr<std::byte[]> payload;
        u64 bytes;
    };
    std::vector<Dead> graveyard_;
    u64 bytes_ = 0, bytesAtLastCycle_ = 0, cycles_ = 0, collected_ = 0, finalized_ = 0, reclaimed_ = 0, lastPauseNs_ = 0, maxPauseNs_ = 0;
    u64 cycleStartNs_ = 0, cycleCollected_ = 0, cycleReclaimed_ = 0, lastCycleNs_ = 0; // (profiler)
};

} // namespace phx::kernel
