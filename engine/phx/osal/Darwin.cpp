// OSAL backend for macOS (libphxosal.dylib): the POSIX backend plus Darwin's thread names and
// executable path. Not built or tested on this project's CI yet (docs/engine-kernel.md 6.2);
// macOS has no thread affinity API (affinity is a hint: PHX_E_UNSUPPORTED).
#include "phx/osal/Posix.inl"

#include <mach-o/dyld.h>
#include <pthread.h>

namespace phx::osal {

void setOwnThreadName(const std::string& name) { pthread_setname_np(name.substr(0, 63).c_str()); }
PhxResult PHX_CALL getInfo(PhxOsalInfo* out) { return fillInfo(out, PHX_OS_DARWIN, "phxosal-darwin"); }
PhxResult PHX_CALL threadSetAffinity(uint64_t) { return PHX_E_UNSUPPORTED; }
uint64_t PHX_CALL threadCurrentId() {
    uint64_t id = 0;
    pthread_threadid_np(nullptr, &id);
    return id;
}
PhxResult PHX_CALL executablePath(char* buffer, uint64_t capacity, uint64_t* length) {
    char p[4096];
    uint32_t n = sizeof p;
    if (_NSGetExecutablePath(p, &n)) return fail(PHX_E_BUFFER_TOO_SMALL, "_NSGetExecutablePath");
    char real[4096];
    return copyOut(realpath(p, real) ? real : p, buffer, capacity, length);
}
const char* PHX_CALL librarySuffix() { return ".dylib"; }

} // namespace phx::osal
