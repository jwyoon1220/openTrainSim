// ots_server as a headless PHX application module (docs/engine-kernel.md 7): phxboot
// (--phx-headless by default for this build) → OSAL → kernel → this module's run().
#include "phx/abi/Module.h"
#include "phx/host/Host.hpp"
#include "phx/kernel/ThreadManager.hpp"

int otsServerMain(int argc, const char* const* argv); // tools/Server.cpp

namespace {
PhxResult PHX_CALL initialize(const PhxKernelApi* kernel, HModule) {
    if (!kernel || !phxAbiAccepts(&kernel->header, PHX_KERNEL_ABI_MAJOR, sizeof(PhxKernelApi))) return PHX_E_VERSION_MISMATCH;
    phx::host::attach(kernel);
    phx::kernel::ThreadManager::get().forwardTo(kernel->threads);
    return PHX_OK;
}
int32_t PHX_CALL run(int32_t argc, const char* const* argv) { return otsServerMain(argc, argv); }
PhxResult PHX_CALL shutdown() {
    phx::kernel::ThreadManager::get().forwardTo(nullptr);
    return PHX_OK;
}
const PhxModuleApi kModule = {{PHX_MODULE_ABI_VERSION, sizeof(PhxModuleApi)}, "ots.server", PHX_VERSION(1, 0), 0, nullptr, initialize, nullptr, nullptr, nullptr, shutdown, run};
} // namespace

PHX_EXTERN_C PHX_EXPORT PhxResult PHX_CALL phxModuleQuery(uint32_t kernelAbiMajor, const PhxModuleApi** out) {
    if (kernelAbiMajor != PHX_KERNEL_ABI_MAJOR) return PHX_E_VERSION_MISMATCH;
    *out = &kModule;
    return PHX_OK;
}
