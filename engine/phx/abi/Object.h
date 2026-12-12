/* PHX runtime ABI: the Executive's Object Manager (docs/engine-kernel.md 6.4).
 *
 * Object types are registered by kind (phx/abi/Handle.h) with a name and an owning module; every
 * table of that kind reports its counters there (created, destroyed, live, stale accesses). The
 * Object Manager also keeps a generic object table for objects that modules hand around through
 * the ABI: reference counted, with an optional owner (a dependency: the owner stays alive until
 * every object it owns is gone) and a destructor called when the last reference goes.
 *
 * Handles are checked by generation: a handle to an object that is gone is refused
 * (PHX_E_STALE_HANDLE) and counted, never confused with a newer object in the same slot. */
#ifndef PHX_ABI_OBJECT_H
#define PHX_ABI_OBJECT_H

#include "phx/abi/Kernel.h"

#define PHX_OBJECT_ABI_VERSION PHX_VERSION(1, 0)

typedef void(PHX_CALL* PhxObjectDestructor)(void* user, PhxHandle self);

typedef struct PhxObjectTypeInfo {
    PhxAbiHeader header;
    uint32_t kind;
    uint32_t reserved;
    uint64_t created, destroyed, live, staleAccesses, retiredSlots;
    char name[48];
    char owner[48]; /* the registering module's name, "kernel" for the runtime's own */
} PhxObjectTypeInfo;

struct PhxObjectApi {
    PhxAbiHeader header;
    /* A kind's name and owner (once per kind; PHX_E_BUSY if another owner registered it). */
    PhxResult(PHX_CALL* registerType)(uint32_t kind, PhxStringView name, HModule owner);
    /* A generic object of `kind` holding `user`; `owner` (0: none) is referenced until it is gone.
     * One reference belongs to the caller. */
    PhxResult(PHX_CALL* create)(uint32_t kind, PhxHandle owner, PhxObjectDestructor destructor, void* user, PhxHandle* out);
    PhxResult(PHX_CALL* reference)(PhxHandle object);
    /* Drops a reference; the last runs the destructor and releases the owner. */
    PhxResult(PHX_CALL* release)(PhxHandle object);
    PhxResult(PHX_CALL* userData)(PhxHandle object, void** out);
    uint32_t(PHX_CALL* isAlive)(PhxHandle object);
    /* Reports a stale access a module detected in its own table of `kind` (diagnostics). */
    void(PHX_CALL* reportStale)(uint32_t kind);
    uint32_t(PHX_CALL* typeCount)(void);
    PhxResult(PHX_CALL* describeType)(uint32_t index, PhxObjectTypeInfo* out);
};

#endif
