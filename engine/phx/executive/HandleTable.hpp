#pragma once
// Type-specific object storage behind typed handles (docs/engine-kernel.md 6.4): a contiguous
// array of slots, each with a 24-bit generation; a handle names (index, generation, kind). A
// lookup with a handle whose generation no longer matches is a stale access: refused and counted.
// Freed slots are reused (FIFO, so a just-freed slot waits); a slot whose generation would wrap
// is retired for good. Index 0 is never used (handle 0 is the invalid handle).
//
// Not internally synchronised: the owning system decides (most tables are touched by one thread,
// or under the owner's lock). The Object Manager only gets counters (ObjectType), never the data:
// central policy, decentralised storage. Inner loops resolve a handle once and then use the
// pointer or index.
#include "phx/abi/Handle.h"
#include "phx/core/Types.hpp"

#include <atomic>
#include <deque>
#include <optional>
#include <utility>
#include <vector>

namespace phx::executive {

// Counters of one object type, shared by every table of that type (atomics: tables may live on
// different threads). Registered with the Object Manager for diagnostics.
struct ObjectCounters {
    std::atomic<u64> created{0}, destroyed{0}, staleAccesses{0}, retiredSlots{0};
    [[nodiscard]] u64 live() const { return created.load(std::memory_order_relaxed) - destroyed.load(std::memory_order_relaxed); }
};

template <class T> class HandleTable {
public:
    explicit HandleTable(PhxObjectKind kind, ObjectCounters* counters = nullptr) : kind_(kind), counters_(counters) {
        slots_.emplace_back(); // index 0: reserved
    }

    // Stores `value`; returns its handle (PHX_HANDLE_INVALID if every index is used up).
    template <class... A> PhxHandle create(A&&... args) {
        u32 index;
        if (!free_.empty()) {
            index = free_.front();
            free_.pop_front();
        } else {
            if (slots_.size() >= 0xFFFFFFFFull) return PHX_HANDLE_INVALID;
            index = u32(slots_.size());
            slots_.emplace_back();
        }
        Slot& s = slots_[index];
        s.value.emplace(std::forward<A>(args)...);
        ++live_;
        if (counters_) counters_->created.fetch_add(1, std::memory_order_relaxed);
        return phxHandleMake(index, s.generation, kind_);
    }
    // The object, or nullptr (stale, wrong kind, malformed: counted as a stale access). The pointer
    // stays valid until the next create() (the slots may move) or its destroy().
    T* get(PhxHandle h) {
        Slot* s = slot(h);
        return s ? &*s->value : nullptr;
    }
    const T* get(PhxHandle h) const { return const_cast<HandleTable*>(this)->get(h); }
    [[nodiscard]] bool valid(PhxHandle h) const { return const_cast<HandleTable*>(this)->peek(h) != nullptr; }
    // Destroys the object; false if the handle was not live (counted as stale).
    bool destroy(PhxHandle h) {
        Slot* s = slot(h);
        if (!s) return false;
        s->value.reset();
        --live_;
        if (counters_) counters_->destroyed.fetch_add(1, std::memory_order_relaxed);
        if (s->generation >= PHX_HANDLE_GENERATION_MAX) { // would wrap: never reuse this slot
            ++retired_;
            if (counters_) counters_->retiredSlots.fetch_add(1, std::memory_order_relaxed);
        } else {
            ++s->generation;
            free_.push_back(phxHandleIndex(h));
        }
        return true;
    }
    // Every live object: f(handle, T&).
    template <class F> void forEach(F&& f) {
        for (u32 i = 1; i < slots_.size(); ++i)
            if (slots_[i].value) f(phxHandleMake(i, slots_[i].generation, kind_), *slots_[i].value);
    }
    [[nodiscard]] std::size_t live() const { return live_; }
    [[nodiscard]] std::size_t capacity() const { return slots_.size() - 1; }
    [[nodiscard]] std::size_t retired() const { return retired_; }
    [[nodiscard]] PhxObjectKind kind() const { return kind_; }
    // Test hook: the generation the next object in slot `index` will get (exhaustion tests).
    void setGenerationForTest(u32 index, u32 generation) {
        if (index < slots_.size()) slots_[index].generation = generation;
    }

private:
    struct Slot {
        u32 generation = 1; // 0 is never handed out
        std::optional<T> value;
    };
    Slot* peek(PhxHandle h) {
        if (!phxHandleIsWellFormed(h) || phxHandleKind(h) != kind_) return nullptr;
        const u32 i = phxHandleIndex(h);
        if (i >= slots_.size()) return nullptr;
        Slot& s = slots_[i];
        return s.value && s.generation == phxHandleGeneration(h) ? &s : nullptr;
    }
    Slot* slot(PhxHandle h) {
        Slot* s = peek(h);
        if (!s && h != PHX_HANDLE_INVALID && counters_) counters_->staleAccesses.fetch_add(1, std::memory_order_relaxed);
        return s;
    }

    PhxObjectKind kind_;
    ObjectCounters* counters_;
    std::vector<Slot> slots_;
    std::deque<u32> free_;
    std::size_t live_ = 0, retired_ = 0;
};

} // namespace phx::executive
