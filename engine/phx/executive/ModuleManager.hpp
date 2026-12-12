#pragma once
// The Executive's Module Manager (docs/engine-kernel.md 6.5, phx/abi/Module.h): loads native
// modules through the OSAL, checks their ABI, starts them only when the modules they depend on
// are running, drives the lifecycle (initialize → start → stop → drain → shutdown) on the main
// thread, refuses to unload a module others depend on or that did not drain, and stops everything
// in reverse load order at shutdown. Dependencies must be running before a module loads, so a
// cycle cannot form.
#include "phx/abi/Module.h"
#include "phx/executive/HandleTable.hpp"

#include <string>
#include <vector>

namespace phx::executive {

class ModuleManager {
public:
    ModuleManager(const PhxOsalApi& osal, const PhxKernelApi& kernel);
    ~ModuleManager();

    // Loads, initialises and starts; `error` explains a failure.
    // `persistent`: its library stays mapped after it shuts down (the application: GPU driver and
    // other foreign threads may outlive it; the process ends without unmapping it).
    PhxResult load(const std::string& path, HModule* out, std::string* error = nullptr, bool persistent = false);
    PhxResult unload(HModule module, u64 drainTimeoutNs, std::string* error = nullptr);
    void unloadAll(u64 drainTimeoutNs); // reverse load order
    PhxResult find(const std::string& name, HModule* out) const;
    // An application module's run(); PHX_E_UNSUPPORTED if it has none.
    PhxResult run(HModule module, int32_t argc, const char* const* argv, int32_t* exitCode);

    struct Info {
        HModule handle;
        PhxModuleState state;
        u32 version;
        std::string name, path;
    };
    [[nodiscard]] std::vector<Info> list() const; // load order

private:
    struct Module {
        PhxOsalLibrary* library = nullptr;
        const PhxModuleApi* api = nullptr;
        PhxModuleState state = PHX_MODULE_LOADED;
        std::string path;
        bool keepLoaded = false; // drain failed: its code may still run; never close the library
        bool persistent = false; // never close the library (see load)
    };
    bool dependedOn(const std::string& name) const;

    const PhxOsalApi& osal_;
    const PhxKernelApi& kernel_;
    HandleTable<Module> modules_;
    std::vector<PhxHandle> order_; // load order
};

} // namespace phx::executive
