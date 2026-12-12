#pragma once
// Frame allocators (docs/engine-kernel.md "프레임 할당자"): memory that lives for a frame, a
// simulation step, a load or a job, handed out by moving a pointer and given back all at once.
//
//   LinearAllocator           chunks from the general-purpose heap (under its tag, e.g.
//                             "frame.render"); allocate is a pointer bump, reset rewinds. After
//                             a reset that needed more than one chunk, the next starts with one
//                             chunk big enough for all of it (it learns the frame's size).
//                             A std::pmr::memory_resource: std::pmr::vector<T> v(&arena) works.
//   BufferedAllocator<N>      N linear allocators taken in turn (next() rewinds the oldest): what
//                             a frame hands to a later one (the render thread reads it a frame
//                             late) lives N - 1 frames longer. DoubleBufferedAllocator: N = 2.
//   scratch() / ScratchScope  a per-thread linear allocator for temporaries of a function or a
//                             job: a scope marks it and rewinds to the mark when it ends.
//
// Rules: one thread at a time; nothing allocated here outlives the reset (no destructors run;
// only trivially destructible values through create / array, or pmr containers that are gone
// before the reset). Debug builds fill rewound memory with 0xCD and count generations: a
// pointer kept across a reset reads garbage at once rather than stale data later.
#include "phx/memory/Heap.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <memory_resource>
#include <new>
#include <span>
#include <type_traits>
#include <utility>

namespace phx::mem {

class LinearAllocator final : public std::pmr::memory_resource {
public:
    // tag: the heap tag its chunks are counted under; chunk: the first chunk's size
    explicit LinearAllocator(const char* tag = "frame", std::size_t chunk = std::size_t(256) << 10) : tag_(phxHeapTagRegister(tag)), chunkSize_(chunk) {}
    ~LinearAllocator() override { releaseAll(); }
    LinearAllocator(const LinearAllocator&) = delete;
    LinearAllocator& operator=(const LinearAllocator&) = delete;

    void* allocate(std::size_t size, std::size_t alignment = alignof(std::max_align_t)) {
        std::uintptr_t at = (cur_ + alignment - 1) & ~std::uintptr_t(alignment - 1);
        if (at + size > end_) [[unlikely]]
            at = grow(size, alignment);
        cur_ = at + size;
        ++allocations_;
        return reinterpret_cast<void*>(at);
    }
    template <class T, class... A> T* create(A&&... args) {
        static_assert(std::is_trivially_destructible_v<T>, "a linear allocator runs no destructors");
        return ::new (allocate(sizeof(T), alignof(T))) T(std::forward<A>(args)...);
    }
    template <class T> std::span<T> array(std::size_t n) {
        static_assert(std::is_trivially_destructible_v<T>, "a linear allocator runs no destructors");
        T* p = static_cast<T*>(allocate(sizeof(T) * n, alignof(T)));
        for (std::size_t i = 0; i < n; ++i) ::new (p + i) T();
        return {p, n};
    }

    // Everything handed out is given back. Chunks are kept (one, big enough for the last use).
    void reset() {
        const std::size_t used = usedTotal();
        if (head_ && head_->next) { // more than one chunk: one that holds it all next time
            const std::size_t want = used + used / 4;
            releaseAll();
            chunkSize_ = want > chunkSize_ ? want : chunkSize_;
            newChunk(chunkSize_);
        } else if (head_) {
#ifndef NDEBUG
            std::memset(head_ + 1, 0xCD, std::size_t(cur_ - reinterpret_cast<std::uintptr_t>(head_ + 1))); // (rewound: garbage, not stale data)
#endif
            cur_ = reinterpret_cast<std::uintptr_t>(head_ + 1);
        }
        peak_ = used > peak_ ? used : peak_;
        allocations_ = 0;
        ++generation_;
    }
    // Chunks too go back to the heap (a load's arena when it is done).
    void releaseAll() {
        while (head_) {
            Chunk* n = head_->next;
            phxHeapFree(head_);
            head_ = n;
        }
        cur_ = end_ = 0;
        retired_ = 0;
    }

    // A position to rewind to (scratch use: everything after it is given back).
    struct Marker {
        void* chunk;
        std::uintptr_t at;
    };
    [[nodiscard]] Marker mark() const { return {head_, cur_}; }
    void rewind(Marker m) {
        // chunks added after the mark go back — but the oldest one stays (a scope over an empty
        // allocator would otherwise take and free a chunk every time)
        while (head_ && head_ != m.chunk && head_->next) {
            Chunk* n = head_->next;
            phxHeapFree(head_);
            head_ = n;
            retired_ -= head_->used; // (it is the current one again)
        }
        if (!head_) return;
        end_ = reinterpret_cast<std::uintptr_t>(head_ + 1) + head_->size;
        if (head_ == m.chunk) {
            cur_ = m.at;
        } else { // (the mark was before any chunk: the kept one, empty)
            cur_ = reinterpret_cast<std::uintptr_t>(head_ + 1);
            retired_ = 0;
        }
    }

    [[nodiscard]] std::size_t used() const { return usedTotal(); }
    [[nodiscard]] std::size_t peak() const { return peak_; }
    [[nodiscard]] std::size_t allocations() const { return allocations_; }
    [[nodiscard]] std::uint32_t generation() const { return generation_; }

private:
    struct alignas(64) Chunk {
        Chunk* next;
        std::size_t size; // bytes after the header
        std::size_t used; // bytes used when a newer chunk took over
    };
    void* do_allocate(std::size_t size, std::size_t alignment) override { return allocate(size, alignment); }
    void do_deallocate(void*, std::size_t, std::size_t) override {} // (given back at reset)
    bool do_is_equal(const std::pmr::memory_resource& o) const noexcept override { return this == &o; }

    std::size_t usedTotal() const {
        return head_ ? retired_ + std::size_t(cur_ - reinterpret_cast<std::uintptr_t>(head_ + 1)) : 0;
    }
    void newChunk(std::size_t size) {
        const std::uint32_t old = phxHeapTagSet(tag_); // (the chunk is this allocator's memory)
        auto* c = static_cast<Chunk*>(phxHeapAllocate(sizeof(Chunk) + size, 64));
        phxHeapTagSet(old);
        if (!c) throw std::bad_alloc();
        c->next = head_, c->size = size, c->used = 0;
        if (head_) head_->used = std::size_t(cur_ - reinterpret_cast<std::uintptr_t>(head_ + 1)), retired_ += head_->used;
        head_ = c;
        cur_ = reinterpret_cast<std::uintptr_t>(c + 1);
        end_ = cur_ + size;
    }
    std::uintptr_t grow(std::size_t size, std::size_t alignment) {
        const std::size_t need = size + alignment;
        newChunk(need > chunkSize_ ? need : chunkSize_);
        return (cur_ + alignment - 1) & ~std::uintptr_t(alignment - 1);
    }

    std::uint32_t tag_;
    std::size_t chunkSize_;
    Chunk* head_ = nullptr; // the current chunk (newest first)
    std::uintptr_t cur_ = 0, end_ = 0;
    std::size_t retired_ = 0; // bytes used in the older chunks
    std::size_t peak_ = 0, allocations_ = 0;
    std::uint32_t generation_ = 0;
};

// N linear allocators in turn: next() moves to the oldest and rewinds it.
template <unsigned N> class BufferedAllocator {
    static_assert(N >= 2);

public:
    explicit BufferedAllocator(const char* tag = "frame", std::size_t chunk = std::size_t(256) << 10) {
        for (auto& b : buffers_) b = std::make_unique<LinearAllocator>(tag, chunk);
    }
    LinearAllocator& current() { return *buffers_[index_]; }
    LinearAllocator& next() {
        index_ = (index_ + 1) % N;
        buffers_[index_]->reset();
        return *buffers_[index_];
    }

private:
    std::unique_ptr<LinearAllocator> buffers_[N];
    unsigned index_ = 0;
};
using DoubleBufferedAllocator = BufferedAllocator<2>;

// The calling thread's scratch allocator (temporaries of a function or a job).
inline LinearAllocator& scratch() {
    thread_local LinearAllocator s("scratch", std::size_t(64) << 10);
    return s;
}
class ScratchScope {
public:
    ScratchScope() : arena_(scratch()), mark_(arena_.mark()) {}
    ~ScratchScope() { arena_.rewind(mark_); }
    ScratchScope(const ScratchScope&) = delete;
    ScratchScope& operator=(const ScratchScope&) = delete;
    LinearAllocator& arena() { return arena_; }
    std::pmr::memory_resource* resource() { return &arena_; }

private:
    LinearAllocator& arena_;
    LinearAllocator::Marker mark_;
};

} // namespace phx::mem
