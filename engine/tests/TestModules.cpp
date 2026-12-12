// Two small modules for the Module and Service Manager tests (BootTestApp "modules"):
//  * phx.test.a (PHX_TEST_MODULE 1) publishes service "phx.test.adder" 1.2: add(a, b).
//  * phx.test.b (PHX_TEST_MODULE 2) depends on phx.test.a, finds the adder in start and publishes
//    "phx.test.doubler" 1.0: twice(x) = adder.add(x, x).
#include "phx/abi/Module.h"

namespace {

struct Adder {
    PhxAbiHeader header;
    int32_t(PHX_CALL* add)(int32_t a, int32_t b);
};
struct Doubler {
    PhxAbiHeader header;
    int32_t(PHX_CALL* twice)(int32_t x);
};

const PhxKernelApi* K = nullptr;
HModule self{};
HService published{};

#if PHX_TEST_MODULE == 1
const Adder kAdder = {{PHX_VERSION(1, 2), sizeof(Adder)}, [](int32_t a, int32_t b) -> int32_t { return a + b; }};
PhxResult PHX_CALL start() { return K->services->registerService(self, phxStr("phx.test.adder"), PHX_VERSION(1, 2), &kAdder, &published); }
const char* const kDeps[] = {nullptr};
constexpr uint32_t kDepCount = 0;
const char* kName = "phx.test.a";
#else
const Adder* adder = nullptr;
const Doubler kDoubler = {{PHX_VERSION(1, 0), sizeof(Doubler)}, [](int32_t x) -> int32_t { return adder->add(x, x); }};
PhxResult PHX_CALL start() {
    const void* t = nullptr;
    HService s{};
    if (K->services->findService(phxStr("phx.test.adder"), PHX_VERSION(1, 1), &t, &s) != PHX_OK) return PHX_E_NOT_FOUND;
    adder = static_cast<const Adder*>(t);
    return K->services->registerService(self, phxStr("phx.test.doubler"), PHX_VERSION(1, 0), &kDoubler, &published);
}
const char* const kDeps[] = {"phx.test.a"};
constexpr uint32_t kDepCount = 1;
const char* kName = "phx.test.b";
#endif

PhxResult PHX_CALL initialize(const PhxKernelApi* kernel, HModule m) {
    K = kernel, self = m;
    return PHX_OK;
}
PhxResult PHX_CALL stop() { return K->services->unregisterService(published); }
PhxResult PHX_CALL drain(uint64_t) { return PHX_OK; }
PhxResult PHX_CALL shutdown() { return PHX_OK; }

const PhxModuleApi kModule = {{PHX_MODULE_ABI_VERSION, sizeof(PhxModuleApi)}, kName, PHX_VERSION(1, 0), kDepCount, kDeps, initialize, start, stop, drain, shutdown, nullptr};

} // namespace

PHX_EXTERN_C PHX_EXPORT PhxResult PHX_CALL phxModuleQuery(uint32_t kernelAbiMajor, const PhxModuleApi** out) {
    if (kernelAbiMajor != PHX_KERNEL_ABI_MAJOR) return PHX_E_VERSION_MISMATCH;
    *out = &kModule;
    return PHX_OK;
}
