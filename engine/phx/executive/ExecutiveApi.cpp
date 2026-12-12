// The ABI tables of the Executive (phx/abi/Object.h, phx/abi/Module.h) over the C++ managers.
// No exception leaves these functions.
#include "phx/abi/Object.h"
#include "phx/executive/ModuleManager.hpp"
#include "phx/executive/ObjectManager.hpp"
#include "phx/executive/ServiceManager.hpp"
#include "phx/kernel/Kernel.hpp"

#include <algorithm>
#include <cstring>

namespace phx::executive {

namespace {

std::string str(PhxStringView s) { return s.data ? std::string(s.data, std::size_t(s.length)) : std::string(); }
void copy(char* dst, std::size_t cap, const std::string& s) {
    const std::size_t n = std::min(s.size(), cap - 1);
    std::memcpy(dst, s.data(), n);
    dst[n] = 0;
}
ModuleManager& modules() { return kernel::Kernel::get().modules(); }

// ---- objects
std::string moduleName(HModule m) {
    for (const auto& i : modules().list())
        if (i.handle.value == m.value) return i.name;
    return m.value ? "module" : "kernel";
}
PhxResult PHX_CALL registerType(uint32_t kind, PhxStringView name, HModule owner) {
    try {
        return kind > 254 ? PHX_E_INVALID_ARGUMENT : ObjectManager::get().registerType(PhxObjectKind(kind), str(name), moduleName(owner));
    } catch (...) {
        return PHX_E_INTERNAL;
    }
}
PhxResult PHX_CALL create(uint32_t kind, PhxHandle owner, PhxObjectDestructor destructor, void* user, PhxHandle* out) {
    try {
        return kind > 254 ? PHX_E_INVALID_ARGUMENT : ObjectManager::get().create(PhxObjectKind(kind), owner, destructor, user, out);
    } catch (...) {
        return PHX_E_INTERNAL;
    }
}
PhxResult PHX_CALL reference(PhxHandle h) { return ObjectManager::get().reference(h); }
PhxResult PHX_CALL release(PhxHandle h) {
    try {
        return ObjectManager::get().release(h);
    } catch (...) {
        return PHX_E_INTERNAL;
    }
}
PhxResult PHX_CALL userData(PhxHandle h, void** out) { return out ? ObjectManager::get().userData(h, out) : PHX_E_INVALID_ARGUMENT; }
uint32_t PHX_CALL isAlive(PhxHandle h) { return ObjectManager::get().alive(h); }
void PHX_CALL reportStale(uint32_t kind) {
    if (kind <= 254) ObjectManager::get().counters(PhxObjectKind(kind)).staleAccesses.fetch_add(1, std::memory_order_relaxed);
}
uint32_t PHX_CALL typeCount() { return uint32_t(ObjectManager::get().types().size()); }
PhxResult PHX_CALL describeType(uint32_t index, PhxObjectTypeInfo* out) {
    if (!out || out->header.size < sizeof(PhxObjectTypeInfo)) return PHX_E_INVALID_ARGUMENT;
    const auto all = ObjectManager::get().types();
    if (index >= all.size()) return PHX_E_NOT_FOUND;
    const auto& t = all[index];
    out->header = {PHX_OBJECT_ABI_VERSION, sizeof(PhxObjectTypeInfo)};
    out->kind = t.kind, out->reserved = 0;
    out->created = t.created, out->destroyed = t.destroyed, out->live = t.live, out->staleAccesses = t.staleAccesses, out->retiredSlots = t.retiredSlots;
    copy(out->name, sizeof out->name, t.name), copy(out->owner, sizeof out->owner, t.owner);
    return PHX_OK;
}
const PhxObjectApi kObjects = {{PHX_OBJECT_ABI_VERSION, sizeof(PhxObjectApi)}, registerType, create, reference, release, userData, isAlive, reportStale, typeCount, describeType};

// ---- modules (main thread only: the lifecycle is not re-entrant)
PhxResult PHX_CALL moduleLoad(PhxStringView path, HModule* out) {
    try {
        std::string error;
        const PhxResult r = modules().load(str(path), out, &error);
        if (r != PHX_OK) PHX_KLOG(PHX_LOG_ERROR, "modules", "{}", error);
        return r;
    } catch (...) {
        return PHX_E_INTERNAL;
    }
}
PhxResult PHX_CALL moduleUnload(HModule m, uint64_t timeoutNs) {
    try {
        std::string error;
        const PhxResult r = modules().unload(m, timeoutNs, &error);
        if (r != PHX_OK) PHX_KLOG(PHX_LOG_WARN, "modules", "{}", error);
        return r;
    } catch (...) {
        return PHX_E_INTERNAL;
    }
}
PhxResult PHX_CALL moduleFind(PhxStringView name, HModule* out) { return modules().find(str(name), out); }
uint32_t PHX_CALL moduleCount() { return uint32_t(modules().list().size()); }
PhxResult PHX_CALL moduleInfo(uint32_t index, PhxModuleInfo* out) {
    if (!out || out->header.size < sizeof(PhxModuleInfo)) return PHX_E_INVALID_ARGUMENT;
    const auto all = modules().list();
    if (index >= all.size()) return PHX_E_NOT_FOUND;
    const auto& m = all[index];
    out->header = {PHX_MODULE_MANAGER_ABI_VERSION, sizeof(PhxModuleInfo)};
    out->handle = m.handle, out->state = m.state, out->version = m.version;
    copy(out->name, sizeof out->name, m.name), copy(out->path, sizeof out->path, m.path);
    return PHX_OK;
}
const PhxModuleManagerApi kModules = {{PHX_MODULE_MANAGER_ABI_VERSION, sizeof(PhxModuleManagerApi)}, moduleLoad, moduleUnload, moduleFind, moduleCount, moduleInfo};

// ---- services
PhxResult PHX_CALL serviceRegister(HModule owner, PhxStringView name, uint32_t version, const void* table, HService* out) {
    try {
        return ServiceManager::get().add(owner, str(name), version, table, out);
    } catch (...) {
        return PHX_E_INTERNAL;
    }
}
PhxResult PHX_CALL serviceUnregister(HService s) { return ServiceManager::get().remove(s); }
PhxResult PHX_CALL serviceFind(PhxStringView name, uint32_t minVersion, const void** table, HService* out) {
    try {
        return ServiceManager::get().find(str(name), minVersion, table, out);
    } catch (...) {
        return PHX_E_INTERNAL;
    }
}
uint32_t PHX_CALL serviceCount() { return uint32_t(ServiceManager::get().list().size()); }
PhxResult PHX_CALL serviceDescribe(uint32_t index, char* name, uint64_t capacity, uint32_t* version, HModule* owner) {
    const auto all = ServiceManager::get().list();
    if (index >= all.size()) return PHX_E_NOT_FOUND;
    if (name && capacity) copy(name, std::size_t(capacity), all[index].name);
    if (version) *version = all[index].version;
    if (owner) *owner = all[index].owner;
    return PHX_OK;
}
const PhxServiceApi kServices = {{PHX_SERVICE_ABI_VERSION, sizeof(PhxServiceApi)}, serviceRegister, serviceUnregister, serviceFind, serviceCount, serviceDescribe};

} // namespace

const PhxObjectApi* objectApi() { return &kObjects; }
const PhxModuleManagerApi* moduleManagerApi() { return &kModules; }
const PhxServiceApi* serviceApi() { return &kServices; }

} // namespace phx::executive
