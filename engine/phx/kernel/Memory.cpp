#include "phx/kernel/Memory.hpp"
#include "phx/memory/Pool.h"
#include "phx/profile/Profiler.hpp"

#include "phx/executive/ObjectManager.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <new>
#include <cstdlib>

namespace phx::kernel {

namespace {
const bool kAllocTrace = [] { const char* e = std::getenv("PHX_PROFILE_ALLOC"); return e && *e == '1'; }(); // detailed allocation events (costly: opt in)
}

u32 Allocator::profileName() {
    u32 n = profileName_.load(std::memory_order_relaxed);
    if (!n) profileName_.store(n = profile::intern(name_.c_str()), std::memory_order_relaxed);
    return n;
}

bool Allocator::counted(u64 size, const void* at) {
    if (kAllocTrace && profile::mode() == PHX_PROFILE_TRACE) profile::record(PHX_EV_ALLOC, profileName(), profile::now(), 0, size, u64(reinterpret_cast<std::uintptr_t>(at)));
    const u64 now = bytes.fetch_add(size, std::memory_order_relaxed) + size;
    u64 p = peak.load(std::memory_order_relaxed);
    while (now > p && !peak.compare_exchange_weak(p, now, std::memory_order_relaxed)) {
    }
    allocations.fetch_add(1, std::memory_order_relaxed), total.fetch_add(1, std::memory_order_relaxed);
    const u64 b = budget.load(std::memory_order_relaxed);
    if (b && now > b && !overBudget.exchange(true)) return true;
    return false;
}
void Allocator::uncounted(u64 size, const void* at) {
    if (kAllocTrace && profile::mode() == PHX_PROFILE_TRACE) profile::record(PHX_EV_FREE, profileName(), profile::now(), 0, size, u64(reinterpret_cast<std::uintptr_t>(at)));
    const u64 now = bytes.fetch_sub(size, std::memory_order_relaxed) - size;
    allocations.fetch_sub(1, std::memory_order_relaxed);
    const u64 b = budget.load(std::memory_order_relaxed);
    if (overBudget.load(std::memory_order_relaxed) && (!b || now <= b)) overBudget = false;
}

namespace {

// General purpose: the C++ allocator, aligned, with statistics.
class General final : public Allocator {
public:
    General(std::string name, std::string owner, MemoryManager& mm) : Allocator(std::move(name), PHX_ALLOCATOR_GENERAL, std::move(owner)), mm_(mm) {}
    // any alignment: the block starts after a header holding what malloc returned
    void* allocate(u64 size, u64 alignment) override {
        const u64 a = std::max<u64>(alignment, alignof(std::max_align_t));
        void* raw = std::malloc(std::size_t(size + a + sizeof(void*)));
        if (!raw) return nullptr;
        const std::uintptr_t at = (reinterpret_cast<std::uintptr_t>(raw) + sizeof(void*) + a - 1) / a * a;
        reinterpret_cast<void**>(at)[-1] = raw;
        if (counted(size, reinterpret_cast<void*>(at))) mm_.notifyPressure(*this);
        return reinterpret_cast<void*>(at);
    }
    void free(void* p, u64 size) override {
        if (!p) return;
        uncounted(size, p);
        std::free(static_cast<void**>(p)[-1]);
    }

private:
    MemoryManager& mm_;
};

// Arena: bump allocation in one block; free does nothing, reset frees everything at once.
class Arena final : public Allocator {
public:
    Arena(std::string name, std::string owner, u64 capacity, MemoryManager& mm)
        : Allocator(std::move(name), PHX_ALLOCATOR_ARENA, std::move(owner)), mm_(mm), block_(new (std::nothrow) std::byte[std::size_t(capacity)]), capacity_(capacity) {}
    void* allocate(u64 size, u64 alignment) override {
        std::lock_guard l(mutex_);
        if (!block_) return nullptr;
        const u64 a = std::max<u64>(alignment, 1), at = (used_ + a - 1) / a * a;
        if (at + size > capacity_) return nullptr;
        used_ = at + size;
        if (counted(size, block_.get() + at)) mm_.notifyPressure(*this);
        return block_.get() + at;
    }
    void free(void*, u64) override {}
    bool reset() override {
        std::lock_guard l(mutex_);
        used_ = 0;
        bytes = 0, allocations = 0, overBudget = false;
        return true;
    }

private:
    MemoryManager& mm_;
    std::mutex mutex_;
    std::unique_ptr<std::byte[]> block_;
    u64 capacity_, used_ = 0;
};

// Pool: fixed-size blocks — the PHX object pools (phx/memory/Pool.h: per-thread caches, slabs of
// their own, out-of-band live bits; no global lock). Blocks over the pools' 8 KiB come from the heap.
class Pool final : public Allocator {
public:
    Pool(std::string name, std::string owner, u64 blockSize, MemoryManager& mm)
        : Allocator(std::move(name), PHX_ALLOCATOR_POOL, std::move(owner)), mm_(mm), block_(std::max<u64>((blockSize + 15) / 16 * 16, 16)),
          pool_(block_ <= 8192 ? phxPoolCreate(this->name().c_str(), u32(block_)) : nullptr) {}
    ~Pool() override { phxPoolDestroy(pool_); }
    void* allocate(u64 size, u64 alignment) override {
        if (size > block_ || alignment > 16) return nullptr;
        void* p = pool_ ? phxPoolAllocate(pool_) : phxHeapAllocate(std::size_t(block_), 16);
        if (!p) return nullptr;
        if (counted(block_, p)) mm_.notifyPressure(*this);
        return p;
    }
    void free(void* p, u64) override {
        if (!p) return;
        uncounted(block_, p);
        if (pool_) phxPoolFree(pool_, p);
        else phxHeapFree(p);
    }

private:
    MemoryManager& mm_;
    u64 block_;
    PhxPool* pool_;
};

// Pages: a reservation from the OSAL's virtual memory, committed as it is used; freed runs of
// pages are kept per size for reuse.
class Pages final : public Allocator {
public:
    Pages(std::string name, std::string owner, u64 capacity, const PhxOsalApi& os, MemoryManager& mm)
        : Allocator(std::move(name), PHX_ALLOCATOR_PAGE, std::move(owner)), os_(os), mm_(mm) {
        PhxOsalInfo info{};
        info.header.size = sizeof info;
        os.getInfo(&info);
        page_ = std::max<u64>(info.allocationGranularity, info.pageSize);
        capacity_ = (capacity + page_ - 1) / page_ * page_;
        if (os.memoryReserve(capacity_, &base_) != PHX_OK) base_ = nullptr;
    }
    ~Pages() override {
        if (base_) os_.memoryRelease(base_, capacity_);
    }
    void* allocate(u64 size, u64) override {
        const u64 n = (std::max<u64>(size, 1) + page_ - 1) / page_ * page_;
        std::lock_guard l(mutex_);
        void* p = nullptr;
        if (auto it = std::ranges::find_if(free_, [&](const auto& f) { return f.second == n; }); it != free_.end()) {
            p = it->first;
            free_.erase(it);
        } else {
            if (!base_ || used_ + n > capacity_) return nullptr;
            p = static_cast<std::byte*>(base_) + used_;
            used_ += n;
        }
        if (os_.memoryCommit(p, n) != PHX_OK) return nullptr;
        if (counted(n, p)) mm_.notifyPressure(*this);
        return p;
    }
    void free(void* p, u64 size) override {
        if (!p) return;
        const u64 n = (std::max<u64>(size, 1) + page_ - 1) / page_ * page_;
        std::lock_guard l(mutex_);
        os_.memoryDecommit(p, n);
        free_.emplace_back(p, n);
        uncounted(n, p);
    }

private:
    const PhxOsalApi& os_;
    MemoryManager& mm_;
    std::mutex mutex_;
    void* base_ = nullptr;
    u64 page_ = 4096, capacity_ = 0, used_ = 0;
    std::vector<std::pair<void*, u64>> free_;
};

// External: someone else's allocator, reporting through a probe.
class External final : public Allocator {
public:
    External(std::string name, std::string owner, PhxExternalProbe probe, void* user)
        : Allocator(std::move(name), PHX_ALLOCATOR_EXTERNAL, std::move(owner)), probe_(probe), user_(user) {}
    void* allocate(u64, u64) override { return nullptr; }
    void free(void*, u64) override {}
    void probe() override {
        uint64_t b = 0, n = 0;
        if (probe_) probe_(user_, &b, &n);
        bytes = b, allocations = n;
        if (b > peak) peak = b;
        const u64 bud = budget.load();
        overBudget = bud && b > bud;
    }

private:
    PhxExternalProbe probe_;
    void* user_;
};

} // namespace

MemoryManager::MemoryManager(const PhxOsalApi* osal) : osal_(osal), table_(PHX_KIND_ALLOCATOR, &executive::ObjectManager::get().counters(PHX_KIND_ALLOCATOR)) {
    executive::ObjectManager::get().registerType(PHX_KIND_ALLOCATOR, "Allocator", "kernel");
    general_.value = table_.create(std::make_unique<General>("general", "kernel", *this));
}

MemoryManager::~MemoryManager() {
    // The general allocator is registry-owned. Leave outstanding allocations
    // visible to the Executive's shutdown leak check.
    if (auto* g = table_.get(general_.value); g && !(*g)->allocations.load()) table_.destroy(general_.value);
}

PhxResult MemoryManager::create(const std::string& name, PhxAllocatorKind kind, u64 blockSize, u64 capacity, const std::string& owner, HAllocator* out) {
    if (!out || name.empty()) return PHX_E_INVALID_ARGUMENT;
    std::unique_ptr<Allocator> a;
    switch (kind) {
    case PHX_ALLOCATOR_GENERAL: a = std::make_unique<General>(name, owner, *this); break;
    case PHX_ALLOCATOR_ARENA:
        if (!capacity) return PHX_E_INVALID_ARGUMENT;
        a = std::make_unique<Arena>(name, owner, capacity, *this);
        break;
    case PHX_ALLOCATOR_POOL:
        if (!blockSize) return PHX_E_INVALID_ARGUMENT;
        a = std::make_unique<Pool>(name, owner, blockSize, *this);
        break;
    case PHX_ALLOCATOR_PAGE:
        if (!osal_ || !capacity) return osal_ ? PHX_E_INVALID_ARGUMENT : PHX_E_UNSUPPORTED;
        a = std::make_unique<Pages>(name, owner, capacity, *osal_, *this);
        break;
    default: return PHX_E_INVALID_ARGUMENT;
    }
    std::lock_guard l(mutex_);
    out->value = table_.create(std::move(a));
    return out->value ? PHX_OK : PHX_E_EXHAUSTED;
}

PhxResult MemoryManager::registerExternal(const std::string& name, PhxExternalProbe probe, void* user, const std::string& owner, HAllocator* out) {
    if (!out || !probe || name.empty()) return PHX_E_INVALID_ARGUMENT;
    std::lock_guard l(mutex_);
    out->value = table_.create(std::make_unique<External>(name, owner, probe, user));
    return out->value ? PHX_OK : PHX_E_EXHAUSTED;
}

PhxResult MemoryManager::destroy(HAllocator a) {
    std::lock_guard l(mutex_);
    auto* p = table_.get(a.value);
    if (!p) return PHX_E_STALE_HANDLE;
    if (a.value == general_.value) return PHX_E_ACCESS;
    if ((*p)->kind() != PHX_ALLOCATOR_ARENA && (*p)->kind() != PHX_ALLOCATOR_EXTERNAL && (*p)->allocations.load() > 0) return PHX_E_BUSY;
    table_.destroy(a.value);
    return PHX_OK;
}

Allocator* MemoryManager::get(HAllocator a) {
    std::lock_guard l(mutex_);
    auto* p = table_.get(a.value);
    return p ? p->get() : nullptr;
}

std::vector<MemoryManager::Info> MemoryManager::list() {
    std::lock_guard l(mutex_);
    std::vector<Info> out;
    table_.forEach([&](PhxHandle, std::unique_ptr<Allocator>& a) {
        a->probe();
        out.push_back({a->name(), a->owner(), a->kind(), a->bytes.load(), a->peak.load(), a->allocations.load(), a->total.load(), a->budget.load(), a->overBudget.load()});
    });
    return out;
}

} // namespace phx::kernel
