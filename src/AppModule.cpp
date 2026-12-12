// openTrainSim as a PHX application module (docs/engine-kernel.md 7): phxboot loads the OSAL and
// the kernel, the kernel loads this module and calls run() on the main thread. From initialize on,
// the game reaches the host through the kernel's OSAL (phx::host), runs its jobs on the kernel's
// scheduler (ThreadPool), registers its threads with the kernel, and offers its subsystems as
// services (game/RuntimeServices).
#include "game/RuntimeServices.hpp"
#include "phx/abi/Module.h"
#include "phx/abi/Scheduler.h"
#include "phx/host/Host.hpp"
#include "phx/kernel/ThreadManager.hpp"
#include "phx/core/Log.hpp"

int otsAppMain(int argc, const char* const* argv); // src/Main.cpp

namespace {

const PhxKernelApi* gKernel = nullptr;
HModule gSelf{};

PhxResult PHX_CALL initialize(const PhxKernelApi* kernel, HModule self) {
    if (!kernel || !phxAbiAccepts(&kernel->header, PHX_KERNEL_ABI_MAJOR, sizeof(PhxKernelApi))) return PHX_E_VERSION_MISMATCH;
    gKernel = kernel, gSelf = self;
    phx::host::attach(kernel);
    phx::kernel::ThreadManager::get().forwardTo(kernel->threads); // our threads show in the kernel's registry
    phx::log::setThreadRegistrar([] { phx::kernel::ThreadManager::get().registerCurrent(phx::jobs::ThreadRole::Logging, "log"); }); // (this module's log copy)
    return PHX_OK;
}
PhxResult PHX_CALL start() {
    ots::runtime::registerServices(*gKernel, gSelf);
    ots::runtime::registerDiagnostics(*gKernel, gSelf);
    return PHX_OK;
}
int32_t PHX_CALL run(int32_t argc, const char* const* argv) { return otsAppMain(argc, argv); }
PhxResult PHX_CALL stop() {
    ots::runtime::unregisterDiagnostics(*gKernel);
    ots::runtime::unregisterServices(*gKernel);
    return PHX_OK;
}
PhxResult PHX_CALL drain(uint64_t) { return PHX_OK; } // (run() has returned: the game is gone)
PhxResult PHX_CALL shutdown() {
    phx::kernel::ThreadManager::get().forwardTo(nullptr);
    return PHX_OK;
}

const PhxModuleApi kModule = {{PHX_MODULE_ABI_VERSION, sizeof(PhxModuleApi)}, "opentrainsim", PHX_VERSION(1, 0), 0, nullptr, initialize, start, stop, drain, shutdown, run};

} // namespace

PHX_EXTERN_C PHX_EXPORT PhxResult PHX_CALL phxModuleQuery(uint32_t kernelAbiMajor, const PhxModuleApi** out) {
    if (kernelAbiMajor != PHX_KERNEL_ABI_MAJOR) return PHX_E_VERSION_MISMATCH;
    *out = &kModule;
    return PHX_OK;
}
