#pragma once
#include "phx/profile/Profiler.hpp"
// The kernel's memory policy (docs/engine-kernel.md 6.8, phx/abi/Memory.h): allocators as
// Executive objects (HAllocator) in one registry, with statistics, budgets and pressure notices.
// v1 offers general-purpose, arena, pool and page (OSAL virtual memory) allocators and lets
// subsystems register their own (VMA, frame arenas) as external ones that report through a probe.
// The game's existing allocation (the default allocator, VMA, FrameArena) is left as it is.
#include "phx/abi/Memory.h"
#include "phx/executive/HandleTable.hpp"

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace phx::kernel {

class Allocator {
public:
    Allocator(std::string name, PhxAllocatorKind kind, std::string owner) : name_(std::move(name)), owner_(std::move(owner)), kind_(kind) {}
    virtual ~Allocator() = default;
    virtual void* allocate(u64 size, u64 alignment) = 0;
    virtual void free(void* p, u64 size) = 0;
    virtual bool reset() { return false; }
    virtual void probe() {} // external allocators refresh their numbers here
    [[nodiscard]] const std::string& name() const { return name_; }
    [[nodiscard]] const std::string& owner() const { return owner_; }
    [[nodiscard]] PhxAllocatorKind kind() const { return kind_; }
    std::atomic<u64> bytes{0}, peak{0}, allocations{0}, total{0}, budget{0};
    std::atomic<bool> overBudget{false};
    u32 profileName(); // interned on first use (profiler)

protected:
    // Bookkeeping of one allocation / free; returns whether the budget was crossed upwards.
    bool counted(u64 size, const void* at = nullptr);
    void uncounted(u64 size, const void* at = nullptr);

private:
    std::string name_, owner_;
    PhxAllocatorKind kind_;
    std::atomic<u32> profileName_{0};
};

class MemoryManager {
public:
    explicit MemoryManager(const PhxOsalApi* osal); // osal: page allocators (null: none)
    ~MemoryManager();
    PhxResult create(const std::string& name, PhxAllocatorKind kind, u64 blockSize, u64 capacity, const std::string& owner, HAllocator* out);
    PhxResult registerExternal(const std::string& name, PhxExternalProbe probe, void* user, const std::string& owner, HAllocator* out);
    PhxResult destroy(HAllocator a);
    Allocator* get(HAllocator a);
    [[nodiscard]] HAllocator general() const { return general_; }
    // Called (outside the registry's lock) when an allocator goes over its budget.
    void onPressure(std::function<void(const Allocator&)> f) { pressure_ = std::move(f); }
    void notifyPressure(const Allocator& a) {
        if (profile::mode() == PHX_PROFILE_TRACE) profile::instant(PHX_PROFILE_NAME("memory.overBudget"), a.bytes.load());
        if (pressure_) pressure_(a);
    }
    struct Info {
        std::string name, owner;
        PhxAllocatorKind kind;
        u64 bytes, peak, allocations, total, budget;
        bool overBudget;
    };
    [[nodiscard]] std::vector<Info> list();

private:
    const PhxOsalApi* osal_;
    std::mutex mutex_;
    executive::HandleTable<std::unique_ptr<Allocator>> table_;
    HAllocator general_{};
    std::function<void(const Allocator&)> pressure_;
};

} // namespace phx::kernel
