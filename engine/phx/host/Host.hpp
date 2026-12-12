#pragma once
// How engine and application code reach the host system (docs/engine-kernel.md 7): always through
// the OSAL ABI. Running as a module under phxboot, that is the kernel's dynamically loaded backend
// (attach() in the module's initialize); in a plain executable or tool, the same backend linked
// statically (phx_osal_static). Either way callers see one PhxOsalApi table, never native types.
#include "phx/abi/Kernel.h"

namespace phx::host {

// The OSAL table (never null).
const PhxOsalApi& osal();
// The kernel, when this code runs as a module under the runtime; null in a plain executable.
const PhxKernelApi* kernel();
// Called by an application/module's initialize: from then on osal() is the kernel's backend.
void attach(const PhxKernelApi* kernel);
// Whether windows come from the OSAL (else the program creates them itself).
bool osalWindows();

} // namespace phx::host
