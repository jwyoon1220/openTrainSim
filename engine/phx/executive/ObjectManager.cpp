#include "phx/executive/ObjectManager.hpp"

#include <format>

namespace phx::executive {

ObjectManager& ObjectManager::get() {
    static ObjectManager m;
    return m;
}

ObjectManager::Type& ObjectManager::typeLocked(PhxObjectKind kind) {
    auto& t = types_[kind];
    if (!t) {
        t = std::make_unique<Type>();
        t->name = std::format("kind {}", kind);
    }
    return *t;
}

HandleTable<ObjectManager::Generic>& ObjectManager::tableLocked(PhxObjectKind kind) {
    auto& t = generic_[kind];
    if (!t) t = std::make_unique<HandleTable<Generic>>(kind, &typeLocked(kind).counters);
    return *t;
}

PhxResult ObjectManager::registerType(PhxObjectKind kind, std::string name, std::string owner) {
    if (kind == PHX_KIND_NONE || kind == 255) return PHX_E_INVALID_ARGUMENT;
    std::lock_guard lock(mutex_);
    Type& t = typeLocked(kind);
    if (!t.owner.empty() && t.owner != owner) return PHX_E_BUSY;
    t.name = std::move(name), t.owner = std::move(owner);
    return PHX_OK;
}

ObjectCounters& ObjectManager::counters(PhxObjectKind kind) {
    std::lock_guard lock(mutex_);
    return typeLocked(kind).counters;
}

PhxResult ObjectManager::create(PhxObjectKind kind, PhxHandle owner, PhxObjectDestructor destructor, void* user, PhxHandle* out) {
    if (!out || kind == PHX_KIND_NONE || kind == 255) return PHX_E_INVALID_ARGUMENT;
    std::lock_guard lock(mutex_);
    if (owner != PHX_HANDLE_INVALID) {
        Generic* o = tableLocked(phxHandleKind(owner)).get(owner);
        if (!o) return PHX_E_STALE_HANDLE;
        ++o->refs; // the owner outlives what it owns
    }
    const PhxHandle h = tableLocked(kind).create(Generic{owner, destructor, user, 1});
    if (h == PHX_HANDLE_INVALID) return PHX_E_EXHAUSTED;
    *out = h;
    return PHX_OK;
}

PhxResult ObjectManager::reference(PhxHandle h) {
    std::lock_guard lock(mutex_);
    Generic* g = phxHandleIsWellFormed(h) ? tableLocked(phxHandleKind(h)).get(h) : nullptr;
    if (!g) return PHX_E_STALE_HANDLE;
    ++g->refs;
    return PHX_OK;
}

PhxResult ObjectManager::release(PhxHandle h) {
    std::lock_guard lock(mutex_);
    if (!phxHandleIsWellFormed(h)) return PHX_E_INVALID_ARGUMENT;
    auto& table = tableLocked(phxHandleKind(h));
    Generic* g = table.get(h);
    if (!g) return PHX_E_STALE_HANDLE;
    if (--g->refs > 0) return PHX_OK;
    const Generic dead = *g;
    table.destroy(h); // logical destruction first: the handle is dead before the destructor runs
    if (dead.destructor) dead.destructor(dead.user, h);
    if (dead.owner != PHX_HANDLE_INVALID) release(dead.owner);
    return PHX_OK;
}

PhxResult ObjectManager::userData(PhxHandle h, void** out) {
    std::lock_guard lock(mutex_);
    Generic* g = phxHandleIsWellFormed(h) ? tableLocked(phxHandleKind(h)).get(h) : nullptr;
    if (!g) return PHX_E_STALE_HANDLE;
    *out = g->user;
    return PHX_OK;
}

bool ObjectManager::alive(PhxHandle h) {
    std::lock_guard lock(mutex_);
    return phxHandleIsWellFormed(h) && tableLocked(phxHandleKind(h)).valid(h);
}

std::vector<ObjectManager::TypeInfo> ObjectManager::types() const {
    std::lock_guard lock(mutex_);
    std::vector<TypeInfo> out;
    for (std::size_t k = 0; k < types_.size(); ++k)
        if (const auto& t = types_[k])
            out.push_back({PhxObjectKind(k), t->name, t->owner, t->counters.created.load(), t->counters.destroyed.load(), t->counters.live(),
                           t->counters.staleAccesses.load(), t->counters.retiredSlots.load()});
    return out;
}

std::vector<ObjectManager::TypeInfo> ObjectManager::leaks() const {
    std::vector<TypeInfo> all = types();
    std::erase_if(all, [](const TypeInfo& t) { return t.live == 0; });
    return all;
}

} // namespace phx::executive
