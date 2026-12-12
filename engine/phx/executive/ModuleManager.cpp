#include "phx/executive/ModuleManager.hpp"
#include "phx/memory/Heap.h"

#include "phx/executive/ObjectManager.hpp"
#include "phx/executive/ServiceManager.hpp"

#include <algorithm>
#include <format>

namespace phx::executive {

namespace {
std::string lastError(const PhxOsalApi& os) {
    char b[512];
    uint64_t n = 0;
    return os.lastError(b, sizeof b, &n) == PHX_OK ? std::string(b) : std::string();
}
void set(std::string* error, std::string text) {
    if (error) *error = std::move(text);
}
} // namespace

ModuleManager::ModuleManager(const PhxOsalApi& osal, const PhxKernelApi& kernel)
    : osal_(osal), kernel_(kernel), modules_(PHX_KIND_MODULE, &ObjectManager::get().counters(PHX_KIND_MODULE)) {
    ObjectManager::get().registerType(PHX_KIND_MODULE, "Module", "kernel");
}

ModuleManager::~ModuleManager() { unloadAll(1000000000ull); }

PhxResult ModuleManager::find(const std::string& name, HModule* out) const {
    for (PhxHandle h : order_)
        if (const Module* m = modules_.get(h); m && m->api && name == m->api->name) {
            if (out) out->value = h;
            return PHX_OK;
        }
    return PHX_E_NOT_FOUND;
}

bool ModuleManager::dependedOn(const std::string& name) const {
    for (PhxHandle h : order_) {
        const Module* m = modules_.get(h);
        if (!m || m->state != PHX_MODULE_RUNNING) continue;
        for (u32 i = 0; i < m->api->dependencyCount; ++i)
            if (name == m->api->dependencies[i]) return true;
    }
    return false;
}

PhxResult ModuleManager::load(const std::string& path, HModule* out, std::string* error, bool persistent) {
    PhxOsalLibrary* lib = nullptr;
    if (osal_.libraryOpen({path.data(), path.size()}, &lib) != PHX_OK) return set(error, std::format("cannot load {}: {}", path, lastError(osal_))), PHX_E_NOT_FOUND;
    void* sym = nullptr;
    const PhxModuleApi* api = nullptr;
    if (osal_.librarySymbol(lib, phxStr(PHX_MODULE_QUERY_SYMBOL), &sym) != PHX_OK) {
        osal_.libraryClose(lib);
        return set(error, path + " is not a PHX module (no " PHX_MODULE_QUERY_SYMBOL ")"), PHX_E_NOT_FOUND;
    }
    if (reinterpret_cast<PhxModuleQueryFn>(sym)(PHX_KERNEL_ABI_MAJOR, &api) != PHX_OK || !api ||
        !phxAbiAccepts(&api->header, PHX_MODULE_ABI_MAJOR, sizeof(PhxModuleApi)) || !api->name || !*api->name) {
        osal_.libraryClose(lib);
        return set(error, std::format("{}: not a module for module ABI {} / kernel ABI {}", path, PHX_MODULE_ABI_MAJOR, PHX_KERNEL_ABI_MAJOR)), PHX_E_VERSION_MISMATCH;
    }
    // (everything api points to is in the library: copy what messages need before closing it)
    const std::string name = api->name;
    if (find(name, nullptr) == PHX_OK) {
        osal_.libraryClose(lib);
        return set(error, std::format("{}: module {} is loaded already", path, name)), PHX_E_BUSY;
    }
    for (u32 i = 0; i < api->dependencyCount; ++i) {
        HModule dep{};
        const Module* d = find(api->dependencies[i], &dep) == PHX_OK ? modules_.get(dep.value) : nullptr;
        if (!d || d->state != PHX_MODULE_RUNNING) {
            const std::string missing = api->dependencies[i];
            osal_.libraryClose(lib);
            return set(error, std::format("{}: needs module {} running first", name, missing)), PHX_E_NOT_FOUND;
        }
    }
    const PhxHandle h = modules_.create(Module{lib, api, PHX_MODULE_LOADED, path, false, persistent});
    order_.push_back(h);
    Module* m = modules_.get(h);
    if (api->initialize && api->initialize(&kernel_, HModule{h}) != PHX_OK) {
        // a failing initialize unloads the module
        m->state = PHX_MODULE_FAILED;
        ServiceManager::get().removeAll(HModule{h});
        osal_.libraryClose(lib);
        modules_.destroy(h);
        std::erase(order_, h);
        return set(error, std::format("{}: initialize failed", name)), PHX_E_INTERNAL;
    }
    m->state = PHX_MODULE_INITIALIZED;
    if (api->start && api->start() != PHX_OK) {
        if (api->shutdown) api->shutdown(); // a failing start goes to shutdown
        m->state = PHX_MODULE_SHUT_DOWN;
        ServiceManager::get().removeAll(HModule{h});
        osal_.libraryClose(lib);
        modules_.destroy(h);
        std::erase(order_, h);
        return set(error, std::format("{}: start failed", name)), PHX_E_INTERNAL;
    }
    m->state = PHX_MODULE_RUNNING;
    if (out) out->value = h;
    return PHX_OK;
}

PhxResult ModuleManager::unload(HModule module, u64 drainTimeoutNs, std::string* error) {
    Module* m = modules_.get(module.value);
    if (!m) return set(error, "no such module (stale handle)"), PHX_E_STALE_HANDLE;
    if (dependedOn(m->api->name)) return set(error, std::format("{}: other running modules depend on it", m->api->name)), PHX_E_BUSY;
    if (m->state == PHX_MODULE_RUNNING) {
        if (m->api->stop) m->api->stop();
        m->state = PHX_MODULE_STOPPED;
    }
    ServiceManager::get().removeAll(module); // its tables go with it
    if (m->state == PHX_MODULE_STOPPED) {
        const PhxResult r = m->api->drain ? m->api->drain(drainTimeoutNs) : PHX_OK;
        if (r != PHX_OK) {
            m->keepLoaded = true; // outstanding work may still call into it: never unmap its code
            return set(error, std::format("{}: did not drain ({}); kept loaded until exit", m->api->name, r)), r == PHX_E_TIMEOUT ? PHX_E_TIMEOUT : PHX_E_BUSY;
        }
        m->state = PHX_MODULE_DRAINED;
    }
    if (m->api->shutdown) m->api->shutdown();
    m->state = PHX_MODULE_SHUT_DOWN;
    // (full heap tracking keeps libraries mapped: the leak report at shutdown names their functions)
    if (!m->persistent && phxHeapTracking() < 2) osal_.libraryClose(m->library);
    modules_.destroy(module.value);
    std::erase(order_, module.value);
    return PHX_OK;
}

void ModuleManager::unloadAll(u64 drainTimeoutNs) {
    // reverse load order: dependents first; a module that will not unload is left (and kept mapped)
    for (bool progress = true; progress && !order_.empty();) {
        progress = false;
        for (auto it = order_.rbegin(); it != order_.rend(); ++it) {
            const Module* m = modules_.get(*it);
            if (!m || m->keepLoaded) continue;
            if (unload(HModule{*it}, drainTimeoutNs) == PHX_OK) {
                progress = true;
                break;
            }
        }
    }
}

PhxResult ModuleManager::run(HModule module, int32_t argc, const char* const* argv, int32_t* exitCode) {
    Module* m = modules_.get(module.value);
    if (!m) return PHX_E_STALE_HANDLE;
    if (!m->api->run) return PHX_E_UNSUPPORTED;
    if (m->state != PHX_MODULE_RUNNING) return PHX_E_BUSY;
    const int32_t code = m->api->run(argc, argv);
    if (exitCode) *exitCode = code;
    return PHX_OK;
}

std::vector<ModuleManager::Info> ModuleManager::list() const {
    std::vector<Info> out;
    for (PhxHandle h : order_)
        if (const Module* m = modules_.get(h)) out.push_back({HModule{h}, m->state, m->api->version, m->api->name, m->path});
    return out;
}

} // namespace phx::executive
