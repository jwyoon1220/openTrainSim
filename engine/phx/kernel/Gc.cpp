#include "phx/kernel/Gc.hpp"

#include "phx/executive/ObjectManager.hpp"
#include "phx/profile/Profiler.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>

namespace phx::kernel {

namespace {
u64 nowNs() { return u64(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()); }
constexpr u64 kCycleAfterBytes = 8ull << 20; // a cycle after 8 MB of new managed objects
constexpr std::size_t kStepWork = 256;         // objects per locked step (bounds the pause)
} // namespace

ManagedHeap::ManagedHeap()
    : objects_(PHX_KIND_MANAGED, &executive::ObjectManager::get().counters(PHX_KIND_MANAGED)),
      weak_(PHX_KIND_WEAK_REF, &executive::ObjectManager::get().counters(PHX_KIND_WEAK_REF)) {
    executive::ObjectManager::get().registerType(PHX_KIND_MANAGED, "Managed", "kernel");
    executive::ObjectManager::get().registerType(PHX_KIND_WEAK_REF, "WeakRef", "kernel");
}

PhxManagedType ManagedHeap::registerType(std::string name, u64 payload, u32 slots, PhxFinalizer finalizer) {
    std::lock_guard l(mutex_);
    types_.push_back({std::move(name), payload, slots, finalizer});
    return PhxManagedType(types_.size());
}

PhxResult ManagedHeap::create(PhxManagedType type, HManaged* out) {
    if (!out || type == 0) return PHX_E_INVALID_ARGUMENT;
    std::lock_guard l(mutex_);
    if (type > types_.size()) return PHX_E_INVALID_ARGUMENT;
    const Type& t = types_[type - 1];
    Object o;
    o.type = type, o.roots = 1; // the creator's reference
    o.slots.assign(t.slots, PHX_HANDLE_INVALID);
    o.bytes = t.payload + t.slots * sizeof(PhxHandle);
    if (t.payload) {
        o.payload.reset(new (std::nothrow) std::byte[std::size_t(t.payload)]);
        if (!o.payload) return PHX_E_OUT_OF_MEMORY;
        std::memset(o.payload.get(), 0, std::size_t(t.payload));
    }
    o.color = phase_ == Phase::Idle ? Color::White : Color::Black; // made during a cycle: survives it
    bytes_ += o.bytes;
    out->value = objects_.create(std::move(o));
    return out->value ? PHX_OK : PHX_E_EXHAUSTED;
}

void* ManagedHeap::payload(HManaged h) {
    std::lock_guard l(mutex_);
    Object* o = objects_.get(h.value);
    return o ? o->payload.get() : nullptr;
}

void ManagedHeap::shadeLocked(PhxHandle h) {
    Object* o = objects_.get(h);
    if (o && o->color == Color::White) o->color = Color::Grey, grey_.push_back(h);
}

PhxResult ManagedHeap::setReference(HManaged obj, u32 slot, HManaged target) {
    std::lock_guard l(mutex_);
    Object* o = objects_.get(obj.value);
    if (!o) return PHX_E_STALE_HANDLE;
    if (slot >= o->slots.size()) return PHX_E_INVALID_ARGUMENT;
    if (target.value && !objects_.valid(target.value)) return PHX_E_STALE_HANDLE;
    o->slots[slot] = target.value;
    if (phase_ == Phase::Mark && target.value) shadeLocked(target.value); // the write barrier
    return PHX_OK;
}

PhxResult ManagedHeap::getReference(HManaged obj, u32 slot, HManaged* out) {
    std::lock_guard l(mutex_);
    const Object* o = objects_.get(obj.value);
    if (!o) return PHX_E_STALE_HANDLE;
    if (slot >= o->slots.size() || !out) return PHX_E_INVALID_ARGUMENT;
    out->value = objects_.valid(o->slots[slot]) ? o->slots[slot] : PHX_HANDLE_INVALID; // (a slot never points at a dead object, but be safe)
    return PHX_OK;
}

PhxResult ManagedHeap::addRoot(HManaged h) {
    std::lock_guard l(mutex_);
    Object* o = objects_.get(h.value);
    if (!o) return PHX_E_STALE_HANDLE;
    ++o->roots;
    if (phase_ == Phase::Mark) shadeLocked(h.value);
    return PHX_OK;
}

PhxResult ManagedHeap::removeRoot(HManaged h) {
    std::lock_guard l(mutex_);
    Object* o = objects_.get(h.value);
    if (!o) return PHX_E_STALE_HANDLE;
    if (o->roots == 0) return PHX_E_INVALID_ARGUMENT;
    --o->roots;
    return PHX_OK;
}

PhxResult ManagedHeap::pin(HManaged h, bool pinned) {
    std::lock_guard l(mutex_);
    Object* o = objects_.get(h.value);
    if (!o) return PHX_E_STALE_HANDLE;
    o->pinned = pinned;
    if (pinned && phase_ == Phase::Mark) shadeLocked(h.value);
    return PHX_OK;
}

PhxResult ManagedHeap::makeWeak(HManaged target, HManaged* weak) {
    std::lock_guard l(mutex_);
    if (!weak || !objects_.valid(target.value)) return PHX_E_STALE_HANDLE;
    weak->value = weak_.create(target.value);
    return weak->value ? PHX_OK : PHX_E_EXHAUSTED;
}

PhxResult ManagedHeap::resolveWeak(HManaged weak, HManaged* target) {
    std::lock_guard l(mutex_);
    const PhxHandle* t = weak_.get(weak.value);
    if (!t) return PHX_E_STALE_HANDLE;              // (the weak handle itself was released)
    if (!objects_.valid(*t)) return PHX_E_STALE_HANDLE; // the target was collected
    if (target) target->value = *t;
    return PHX_OK;
}

PhxResult ManagedHeap::releaseWeak(HManaged weak) {
    std::lock_guard l(mutex_);
    return weak_.destroy(weak.value) ? PHX_OK : PHX_E_STALE_HANDLE;
}

void ManagedHeap::beginLocked() {
    PHX_PROFILE_SCOPE("gc.roots");
    cycleStartNs_ = nowNs(), cycleCollected_ = collected_, cycleReclaimed_ = reclaimed_;
    // the previous cycle's dead objects: their memory goes now (physical reclamation)
    for (const Dead& d : graveyard_) reclaimed_ += d.bytes;
    graveyard_.clear();
    grey_.clear();
    objects_.forEach([&](PhxHandle h, Object& o) {
        o.color = Color::White;
        if (o.roots > 0 || o.pinned) o.color = Color::Grey, grey_.push_back(h);
    });
    phase_ = Phase::Mark;
    bytesAtLastCycle_ = bytes_;
}

bool ManagedHeap::stepLocked(std::size_t work) {
    if (phase_ == Phase::Idle) beginLocked();
    if (phase_ == Phase::Mark) {
        PHX_PROFILE_SCOPE("gc.mark");
        while (work > 0 && !grey_.empty()) {
            const PhxHandle h = grey_.back();
            grey_.pop_back();
            Object* o = objects_.get(h);
            if (!o) continue;
            for (const PhxHandle t : o->slots)
                if (t) shadeLocked(t);
            o->color = Color::Black;
            --work;
        }
        if (!grey_.empty()) return false;
        // marking done: weak references to white objects are cleared; then sweep
        std::vector<PhxHandle> clear;
        weak_.forEach([&](PhxHandle w, PhxHandle& t) {
            const Object* o = objects_.get(t);
            if (!o || o->color == Color::White) clear.push_back(w);
        });
        for (const PhxHandle w : clear)
            if (PhxHandle* t = weak_.get(w)) *t = PHX_HANDLE_INVALID;
        sweepList_.clear();
        objects_.forEach([&](PhxHandle h, Object&) { sweepList_.push_back(h); });
        sweepAt_ = 0;
        phase_ = Phase::Sweep;
    }
    if (phase_ == Phase::Sweep) {
        PHX_PROFILE_SCOPE("gc.sweep");
        std::vector<std::pair<PhxFinalizer, std::pair<void*, PhxHandle>>> finalize;
        while (work > 0 && sweepAt_ < sweepList_.size()) {
            const PhxHandle h = sweepList_[sweepAt_++];
            Object* o = objects_.get(h);
            --work;
            if (!o) continue;
            if (o->color != Color::White) {
                o->color = Color::White; // (black → white for the next cycle)
                continue;
            }
            // dead: the handle goes now (logical destruction), the memory next cycle
            const Type& t = types_[o->type - 1];
            if (t.finalizer) t.finalizer(o->payload.get(), HManaged{h}), ++finalized_;
            bytes_ -= o->bytes;
            graveyard_.push_back({std::move(o->payload), o->bytes});
            objects_.destroy(h);
            ++collected_;
        }
        if (sweepAt_ < sweepList_.size()) return false;
        phase_ = Phase::Idle;
        ++cycles_;
        lastCycleNs_ = nowNs() - cycleStartNs_;
        if (profile::mode() == PHX_PROFILE_TRACE) // the whole cycle (pauses + the time between steps); arg: collected, arg2: bytes reclaimed so far
            profile::record(PHX_EV_GC, PHX_PROFILE_NAME("cycle"), cycleStartNs_, lastCycleNs_, collected_ - cycleCollected_, reclaimed_ - cycleReclaimed_);
        return true;
    }
    return false;
}

bool ManagedHeap::collect(u64 budgetNs) {
    const u64 start = nowNs();
    for (;;) {
        bool ended;
        {
            std::lock_guard l(mutex_);
            const u64 t0 = nowNs();
            ended = stepLocked(kStepWork);
            lastPauseNs_ = nowNs() - t0;
            if (profile::mode() == PHX_PROFILE_TRACE) profile::record(PHX_EV_GC, PHX_PROFILE_NAME("pause"), t0, lastPauseNs_, grey_.size());
            maxPauseNs_ = std::max(maxPauseNs_, lastPauseNs_);
        }
        if (ended) return true;
        if (budgetNs && nowNs() - start >= budgetNs) return false;
    }
}

bool ManagedHeap::wantsCycle() const {
    std::lock_guard l(mutex_);
    return phase_ != Phase::Idle || bytes_ > bytesAtLastCycle_ + kCycleAfterBytes;
}

PhxGcStats ManagedHeap::stats() const {
    std::lock_guard l(mutex_);
    PhxGcStats s{};
    s.header = {PHX_GC_ABI_VERSION, sizeof(PhxGcStats)};
    s.phase = u32(phase_);
    s.objects = objects_.live(), s.bytes = bytes_, s.weak = weak_.live();
    const_cast<executive::HandleTable<Object>&>(objects_).forEach([&](PhxHandle, Object& o) { s.roots += o.roots > 0, s.pinned += o.pinned; });
    s.cycles = cycles_, s.collected = collected_, s.finalized = finalized_, s.reclaimedBytes = reclaimed_;
    s.lastPauseNs = lastPauseNs_, s.maxPauseNs = maxPauseNs_;
    return s;
}

} // namespace phx::kernel
