// The ABI headers as C++ (the same checks as AbiTests.c, compiled by the C++ compiler; layouts
// must agree between the two languages).
#include "phx/abi/Module.h"

#include <cstdio>
#include <type_traits>

static_assert(sizeof(PhxAbiHeader) == 8);
static_assert(offsetof(PhxOsalApi, getInfo) == 8);
static_assert(sizeof(HTexture) == 8 && std::is_standard_layout_v<HTexture> && std::is_trivially_copyable_v<HTexture>);
static_assert(!std::is_same_v<HTexture, HMesh>, "kinds must not mix");
static_assert(offsetof(PhxBootInfo, osal) == 8);
static_assert(std::is_standard_layout_v<PhxOsalApi> && std::is_standard_layout_v<PhxKernelApi> && std::is_standard_layout_v<PhxModuleApi>);

int main() {
    const PhxHandle h = phxHandleMake(0xFFFFFFFFu, PHX_HANDLE_GENERATION_MAX, PHX_KIND_LAST_APP);
    if (phxHandleIndex(h) != 0xFFFFFFFFu || phxHandleGeneration(h) != PHX_HANDLE_GENERATION_MAX || phxHandleKind(h) != PHX_KIND_LAST_APP) return std::puts("handle fields"), 1;
    const PhxAbiHeader a{PHX_VERSION(1, 0), sizeof(PhxOsalApi)};
    if (!phxAbiAccepts(&a, PHX_OSAL_ABI_MAJOR, sizeof(PhxOsalApi))) return std::puts("accept"), 1;
    std::puts("abi (C++): ok");
    return 0;
}
