#pragma once
// ECS allocator (docs/engine-kernel.md "ECS 할당자"): entities of one archetype — the same set of
// components — kept in 16 KiB chunks, each component an array of its own (SoA): a system reading
// two components of a thousand entities walks two dense arrays, not a thousand objects.
//
//   Archetype<C...>   create(C...) → Entity, destroy(Entity), get<T>(Entity), alive(Entity)
//                     forEach(f)       f(Entity, C&...) in slot order — fixed by the sequence of
//                                      creates and destroys alone, whatever the chunk layout
//                                      (deterministic: what a simulation needs)
//                     chunkCount(), forChunk(i, f)  f(count, T*...) per chunk: independent
//                                      chunks, so a job system can take them in parallel
//   Entity            32 bits: a slot index (20) and a generation (12); a destroyed entity's
//                     handle stays stale after its slot is reused (until the generation wraps,
//                     4096 reuses of one slot later).
//
// Removal moves the chunk's last entity into the hole (arrays stay dense). Chunks come from the
// general-purpose heap under the tag "ecs.<name>"; an emptied last chunk is given back.
#include "phx/memory/Heap.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <new>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

namespace phx::mem {

struct Entity {
    std::uint32_t value = 0; // 0: none
    [[nodiscard]] std::uint32_t index() const { return (value & 0xFFFFFu) - 1; }
    [[nodiscard]] std::uint32_t generation() const { return value >> 20; }
    explicit operator bool() const { return value != 0; }
    friend bool operator==(Entity, Entity) = default;
};

template <class... C> class Archetype {
    static_assert(sizeof...(C) > 0);
    static_assert((std::is_nothrow_move_constructible_v<C> && ...), "components move when an entity is removed");

public:
    static constexpr std::size_t kChunkBytes = 16384;
    // entities per chunk: their components and their handle fit in a chunk
    static constexpr std::uint32_t kPerChunk = std::uint32_t((kChunkBytes - 64 * (sizeof...(C) + 1)) / ((sizeof(C) + ...) + sizeof(std::uint32_t)));
    static_assert(kPerChunk >= 1, "components too large for a chunk");

    explicit Archetype(const char* name = "ecs") : tag_(phxHeapTagRegister(name)) {}
    ~Archetype() { clear(); }
    Archetype(const Archetype&) = delete;
    Archetype& operator=(const Archetype&) = delete;

    Entity create(C... values) {
        if (chunks_.empty() || chunks_.back()->count == kPerChunk) addChunk();
        Chunk& ch = *chunks_.back();
        const std::uint32_t row = ch.count++;
        std::uint32_t slot;
        if (!freeSlots_.empty()) slot = freeSlots_.back(), freeSlots_.pop_back();
        else slot = std::uint32_t(slots_.size()), slots_.push_back({});
        Slot& s = slots_[slot];
        s.chunk = std::uint32_t(chunks_.size() - 1), s.row = row, s.live = true;
        construct(ch, row, std::index_sequence_for<C...>(), std::move(values)...);
        ch.handle()[row] = slot;
        ++size_;
        return Entity{((s.generation & 0xFFFu) << 20) | (slot + 1)};
    }

    void destroy(Entity e) {
        if (!alive(e)) return;
        Slot& s = slots_[e.index()];
        Chunk& ch = *chunks_[s.chunk];
        const std::uint32_t last = ch.count - 1;
        if (s.row != last) { // the chunk's last entity into the hole
            moveRow(ch, last, s.row, std::index_sequence_for<C...>());
            const std::uint32_t moved = ch.handle()[last];
            ch.handle()[s.row] = moved;
            slots_[moved].row = s.row;
        } else {
            destroyRow(ch, last, std::index_sequence_for<C...>());
        }
        --ch.count;
        s.live = false, ++s.generation;
        freeSlots_.push_back(e.index());
        --size_;
        // emptied chunks at the end go back; holes in earlier ones stay until compact()
        // (creations go to the last chunk)
        while (!chunks_.empty() && chunks_.back()->count == 0) {
            freeChunk(chunks_.back());
            chunks_.pop_back();
        }
    }

    [[nodiscard]] bool alive(Entity e) const {
        if (!e || e.index() >= slots_.size()) return false;
        const Slot& s = slots_[e.index()];
        return s.live && (s.generation & 0xFFFu) == e.generation();
    }
    template <class T> T& get(Entity e) {
        const Slot& s = slots_[e.index()];
        return array<T>(*chunks_[s.chunk])[s.row];
    }
    template <class T> const T& get(Entity e) const { return const_cast<Archetype*>(this)->get<T>(e); }

    // Every live entity in creation-slot order (deterministic): f(Entity, C&...).
    template <class F> void forEach(F&& f) {
        for (std::uint32_t i = 0; i < slots_.size(); ++i) {
            const Slot& s = slots_[i];
            if (!s.live) continue;
            Chunk& ch = *chunks_[s.chunk];
            f(Entity{((s.generation & 0xFFFu) << 20) | (i + 1)}, array<C>(ch)[s.row]...);
        }
    }
    // Chunk by chunk: f(count, C*...) — the dense arrays (order within them is not stable).
    [[nodiscard]] std::size_t chunkCount() const { return chunks_.size(); }
    template <class F> void forChunk(std::size_t i, F&& f) {
        Chunk& ch = *chunks_[i];
        f(std::size_t(ch.count), array<C>(ch)...);
    }
    template <class F> void forEachChunk(F&& f) {
        for (std::size_t i = 0; i < chunks_.size(); ++i) forChunk(i, f);
    }

    // Fills holes left in earlier chunks by moving entities from the last ones (handles stay valid).
    void compact() {
        for (std::size_t c = 0; c + 1 < chunks_.size(); ++c) {
            Chunk& dst = *chunks_[c];
            while (dst.count < kPerChunk && chunks_.size() > c + 1) {
                Chunk& src = *chunks_.back();
                const std::uint32_t from = src.count - 1, to = dst.count++;
                moveAcross(src, from, dst, to, std::index_sequence_for<C...>());
                const std::uint32_t h = src.handle()[from];
                dst.handle()[to] = h;
                slots_[h].chunk = std::uint32_t(c), slots_[h].row = to;
                if (--src.count == 0) freeChunk(chunks_.back()), chunks_.pop_back();
            }
        }
    }

    void clear() {
        for (Chunk* ch : chunks_) {
            for (std::uint32_t r = 0; r < ch->count; ++r) destroyRow(*ch, r, std::index_sequence_for<C...>());
            freeChunk(ch);
        }
        chunks_.clear(), slots_.clear(), freeSlots_.clear();
        size_ = 0;
    }
    [[nodiscard]] std::size_t size() const { return size_; }

private:
    struct Chunk {
        std::uint32_t count = 0;
        std::size_t offset[sizeof...(C) + 1]; // each array's start in data
        alignas(64) unsigned char data[kChunkBytes];
        std::uint32_t* handle() { return reinterpret_cast<std::uint32_t*>(data + offset[sizeof...(C)]); }
    };
    struct Slot {
        std::uint32_t chunk = 0, row = 0, generation = 0;
        bool live = false;
    };
    template <class T> static constexpr std::size_t indexOf() {
        std::size_t i = 0, found = sizeof...(C);
        ((std::is_same_v<T, C> ? (found = i, ++i) : ++i), ...);
        return found;
    }
    template <class T> static T* array(Chunk& ch) {
        constexpr std::size_t k = indexOf<T>();
        static_assert(k < sizeof...(C), "not a component of this archetype");
        return std::launder(reinterpret_cast<T*>(ch.data + ch.offset[k]));
    }
    void addChunk() {
        const std::uint32_t old = phxHeapTagSet(tag_);
        void* m = phxHeapAllocate(sizeof(Chunk), alignof(Chunk));
        phxHeapTagSet(old);
        if (!m) throw std::bad_alloc();
        Chunk* ch = ::new (m) Chunk();
        std::size_t at = 0, k = 0;
        ((at = (at + alignof(C) - 1) / alignof(C) * alignof(C), ch->offset[k++] = at, at += sizeof(C) * kPerChunk), ...);
        ch->offset[k] = (at + 3) / 4 * 4;
        chunks_.push_back(ch);
    }
    void freeChunk(Chunk* ch) {
        ch->~Chunk();
        phxHeapFree(ch);
    }
    template <std::size_t... I> void construct(Chunk& ch, std::uint32_t row, std::index_sequence<I...>, C&&... v) {
        (::new (array<C>(ch) + row) C(std::move(v)), ...);
    }
    template <std::size_t... I> void moveRow(Chunk& ch, std::uint32_t from, std::uint32_t to, std::index_sequence<I...>) {
        ((array<C>(ch)[to] = std::move(array<C>(ch)[from]), array<C>(ch)[from].~C()), ...);
    }
    template <std::size_t... I> void moveAcross(Chunk& src, std::uint32_t from, Chunk& dst, std::uint32_t to, std::index_sequence<I...>) {
        ((::new (array<C>(dst) + to) C(std::move(array<C>(src)[from])), array<C>(src)[from].~C()), ...);
    }
    template <std::size_t... I> void destroyRow(Chunk& ch, std::uint32_t row, std::index_sequence<I...>) { (array<C>(ch)[row].~C(), ...); }

    std::uint32_t tag_;
    std::vector<Chunk*> chunks_;
    std::vector<Slot> slots_;
    std::vector<std::uint32_t> freeSlots_;
    std::size_t size_ = 0;
};

} // namespace phx::mem
