// Broken OSAL backends for the bootloader's rejection tests (BootTests.cpp). PHX_FAKE_OSAL:
// 1 refuses the requested major, 2 hands back a table too short for the major, 3 exports no
// phxOsalQuery at all.
#include "phx/abi/Osal.h"

#if PHX_FAKE_OSAL != 3
namespace {
[[maybe_unused]] PhxOsalApi gShort{};
}
PHX_EXTERN_C PHX_EXPORT PhxResult PHX_CALL phxOsalQuery(uint32_t, const PhxOsalApi** out) {
#if PHX_FAKE_OSAL == 1
    (void)out;
    return PHX_E_VERSION_MISMATCH;
#else
    gShort.header = {PHX_OSAL_ABI_VERSION, 16}; // header + one pointer
    *out = &gShort;
    return PHX_OK;
#endif
}
#else
PHX_EXTERN_C PHX_EXPORT int phxSomethingElse() { return 0; }
#endif
