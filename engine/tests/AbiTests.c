/* The ABI headers compile as C, and their layouts are what the contract says
 * (docs/engine-kernel.md 6.1). Built and run as C; AbiTests.cpp checks the same as C++. */
#include "phx/abi/Module.h"

#include <stdio.h>

#define CHECK(cond)                                                     \
    do {                                                                \
        if (!(cond)) {                                                  \
            fprintf(stderr, "AbiTests.c:%d: %s\n", __LINE__, #cond);   \
            return 1;                                                   \
        }                                                               \
    } while (0)

_Static_assert(sizeof(PhxAbiHeader) == 8, "header");
_Static_assert(offsetof(PhxOsalApi, getInfo) == 8, "OSAL table starts after its header");
_Static_assert(sizeof(PhxHandle) == 8, "handle");
_Static_assert(sizeof(HTexture) == 8, "typed handle");
_Static_assert(sizeof(PhxSocketAddress) == 8, "socket address");
_Static_assert(offsetof(PhxBootInfo, osal) == 8, "boot info");

int main(void) {
    PhxHandle h = phxHandleMake(42, 7, PHX_KIND_TEXTURE);
    CHECK(phxHandleIndex(h) == 42 && phxHandleGeneration(h) == 7 && phxHandleKind(h) == PHX_KIND_TEXTURE);
    CHECK(phxHandleIsWellFormed(h));
    CHECK(!phxHandleIsWellFormed(PHX_HANDLE_INVALID));
    CHECK(!phxHandleIsWellFormed(phxHandleMake(0, 1, PHX_KIND_TEXTURE))); /* index 0 reserved */
    CHECK(!phxHandleIsWellFormed(phxHandleMake(1, 1, PHX_KIND_NONE)));    /* kind 0 reserved */
    CHECK(!phxHandleIsWellFormed(phxHandleMake(1, 0, PHX_KIND_TEXTURE))); /* generation 0 */
    CHECK(phxHandleGeneration(phxHandleMake(1, PHX_HANDLE_GENERATION_MAX + 1u, PHX_KIND_MESH)) == 0); /* masked */
    /* version and size checks: other major rejected, short table rejected, longer accepted */
    PhxAbiHeader a = {PHX_VERSION(1, 3), 100};
    CHECK(phxAbiAccepts(&a, 1, 100));
    CHECK(phxAbiAccepts(&a, 1, 64));
    CHECK(!phxAbiAccepts(&a, 1, 101));
    CHECK(!phxAbiAccepts(&a, 2, 8));
    CHECK(!phxAbiAccepts(NULL, 1, 8));
    PhxStringView s = phxStr("phx");
    CHECK(s.length == 3);
    puts("abi (C): ok");
    return 0;
}
