// The diagnostics ABI table (phx/abi/Diagnostics.h) over the kernel's Diagnostics.
#include "phx/executive/ModuleManager.hpp"
#include "phx/kernel/Diagnostics.hpp"
#include "phx/kernel/Kernel.hpp"

#include <cstring>

namespace phx::kernel {

namespace {
std::string str(PhxStringView s) { return s.data ? std::string(s.data, std::size_t(s.length)) : std::string(); }
std::string owner(HModule m) {
    for (const auto& i : Kernel::get().modules().list())
        if (i.handle.value == m.value) return i.name;
    return "kernel";
}
Diagnostics& d() { return Kernel::get().diagnostics(); }

PhxCounterId PHX_CALL registerCounter(PhxStringView name, uint32_t kind, HModule m) {
    try {
        return d().counter(str(name), kind == PHX_GAUGE ? PHX_GAUGE : PHX_COUNTER, owner(m));
    } catch (...) {
        return 0;
    }
}
void PHX_CALL add(PhxCounterId id, int64_t delta) { d().add(id, delta); }
void PHX_CALL set(PhxCounterId id, int64_t v) { d().set(id, v); }
int64_t PHX_CALL value(PhxCounterId id) { return d().value(id); }
PhxResult PHX_CALL registerProvider(PhxStringView section, PhxDiagnosticsProvider fn, void* user, HModule m) {
    try {
        return d().addProvider(str(section), fn, user, owner(m));
    } catch (...) {
        return PHX_E_INTERNAL;
    }
}
PhxResult PHX_CALL unregisterProvider(PhxStringView section) { return d().removeProvider(str(section)); }
void PHX_CALL event(uint32_t level, PhxStringView source, PhxStringView text) {
    try {
        const PhxLogLevel l = PhxLogLevel(level > 3 ? 3 : level);
        d().event(l, str(source), str(text));
        Kernel::get().log(l, str(source), str(text));
    } catch (...) {
    }
}
PhxResult PHX_CALL snapshotJson(char* buffer, uint64_t capacity, uint64_t* length) {
    try {
        const std::string j = d().snapshotJson();
        if (length) *length = j.size();
        if (!buffer || capacity < j.size() + 1) return PHX_E_BUFFER_TOO_SMALL;
        std::memcpy(buffer, j.data(), j.size());
        buffer[j.size()] = 0;
        return PHX_OK;
    } catch (...) {
        return PHX_E_INTERNAL;
    }
}
uint32_t PHX_CALL port() { return d().port(); }

const PhxDiagnosticsApi kApi = {{PHX_DIAGNOSTICS_ABI_VERSION, sizeof(PhxDiagnosticsApi)}, registerCounter, add, set, value, registerProvider, unregisterProvider, event,
                                snapshotJson, port};
} // namespace

const PhxDiagnosticsApi* diagnosticsApi() { return &kApi; }

} // namespace phx::kernel
