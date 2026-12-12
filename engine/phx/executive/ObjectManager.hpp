#pragma once
// The Executive's Object Manager (docs/engine-kernel.md 6.4, phx/abi/Object.h): the registry of
// object types (kind → name, owner, counters) that every typed table reports into, and a generic
// table of reference-counted ABI objects with owners (dependencies) and destructors. Central
// policy and bookkeeping only: each subsystem keeps its own objects in its own HandleTable.
#include "phx/abi/Object.h"
#include "phx/executive/HandleTable.hpp"

#include <array>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace phx::executive {

class ObjectManager {
public:
    static ObjectManager& get(); // the process's

    // Registers kind (idempotent for the same owner); its counters live as long as the process.
    PhxResult registerType(PhxObjectKind kind, std::string name, std::string owner);
    // The counters a table of `kind` reports into (registers the kind as "kind N" if unknown).
    ObjectCounters& counters(PhxObjectKind kind);

    // Generic ABI objects.
    PhxResult create(PhxObjectKind kind, PhxHandle owner, PhxObjectDestructor destructor, void* user, PhxHandle* out);
    PhxResult reference(PhxHandle h);
    PhxResult release(PhxHandle h);
    PhxResult userData(PhxHandle h, void** out);
    bool alive(PhxHandle h);

    struct TypeInfo {
        PhxObjectKind kind;
        std::string name, owner;
        u64 created, destroyed, live, staleAccesses, retiredSlots;
    };
    [[nodiscard]] std::vector<TypeInfo> types() const;
    // Types with live objects (at shutdown: leaks).
    [[nodiscard]] std::vector<TypeInfo> leaks() const;

private:
    struct Type {
        std::string name, owner;
        ObjectCounters counters;
    };
    struct Generic {
        PhxHandle owner = PHX_HANDLE_INVALID;
        PhxObjectDestructor destructor = nullptr;
        void* user = nullptr;
        u32 refs = 1;
    };
    Type& typeLocked(PhxObjectKind kind);
    HandleTable<Generic>& tableLocked(PhxObjectKind kind);

    mutable std::recursive_mutex mutex_; // (a destructor may release other objects)
    std::array<std::unique_ptr<Type>, 256> types_;
    std::array<std::unique_ptr<HandleTable<Generic>>, 256> generic_;
};

} // namespace phx::executive
