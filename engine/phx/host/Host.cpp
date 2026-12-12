#include "phx/host/Host.hpp"

#include "phx/profile/Profiler.hpp"

#include <atomic>
#include <cstddef>
#include <cstdio>
#include <cstdlib>

PHX_EXTERN_C PhxResult PHX_CALL phxOsalStaticQuery(uint32_t requestedMajor, const PhxOsalApi** out);

namespace phx::host {

namespace {
std::atomic<const PhxKernelApi*> gKernel{nullptr};
const PhxOsalApi* staticOsal() {
    static const PhxOsalApi* api = [] {
        const PhxOsalApi* a = nullptr;
        if (phxOsalStaticQuery(PHX_OSAL_ABI_MAJOR, &a) != PHX_OK || !a) {
            std::fputs("phx: the statically linked OSAL backend is missing\n", stderr);
            std::abort();
        }
        return a;
    }();
    return api;
}
} // namespace

const PhxOsalApi& osal() {
    if (const PhxKernelApi* k = gKernel.load(std::memory_order_acquire); k && k->osal) return *k->osal;
    return *staticOsal();
}

const PhxKernelApi* kernel() { return gKernel.load(std::memory_order_acquire); }

void attach(const PhxKernelApi* kernel) {
    gKernel.store(kernel, std::memory_order_release);
    // one profiler per process: this module's copy records into the kernel's (kernel ABI 1.1)
    if (kernel && kernel->header.size >= offsetof(PhxKernelApi, profiler) + sizeof(void*)) profile::attach(kernel->profiler);
    else profile::attach(nullptr);
}

bool osalWindows() {
    // ask the backend with a probe it can refuse cheaply: a zero-sized window is an argument error
    // when windows are offered, PHX_E_UNSUPPORTED when they are not
    PhxOsalWindow* w = nullptr;
    const PhxWindowDesc probe{0, 0, {nullptr, 0}};
    return osal().windowCreate(&probe, &w) != PHX_E_UNSUPPORTED;
}

} // namespace phx::host
