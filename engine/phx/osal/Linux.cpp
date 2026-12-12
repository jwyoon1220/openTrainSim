// OSAL backend for Linux (libphxosal.so): the POSIX backend plus Linux's thread names, CPU
// affinity and /proc/self/exe.
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "phx/osal/Posix.inl"

#include <sched.h>
#include <sys/syscall.h>

namespace phx::osal {

void setOwnThreadName(const std::string& name) { pthread_setname_np(pthread_self(), name.substr(0, 15).c_str()); }
PhxResult PHX_CALL getInfo(PhxOsalInfo* out) { return fillInfo(out, PHX_OS_LINUX, "phxosal-linux"); }
PhxResult PHX_CALL threadSetAffinity(uint64_t cpuMask) {
    cpu_set_t set;
    CPU_ZERO(&set);
    const long cpus = sysconf(_SC_NPROCESSORS_ONLN);
    for (long i = 0; i < std::min<long>(cpus, 64); ++i)
        if (cpuMask == 0 || (cpuMask >> i) & 1) CPU_SET(int(i), &set);
    const int e = pthread_setaffinity_np(pthread_self(), sizeof set, &set);
    return e ? fromErrno(e, "pthread_setaffinity_np") : PHX_OK;
}
uint64_t PHX_CALL threadCurrentId() { return uint64_t(syscall(SYS_gettid)); }
PhxResult PHX_CALL executablePath(char* buffer, uint64_t capacity, uint64_t* length) {
    char p[4096];
    const ssize_t n = readlink("/proc/self/exe", p, sizeof p - 1);
    if (n < 0) return fromErrno(errno, "readlink /proc/self/exe");
    return copyOut(std::string(p, std::size_t(n)), buffer, capacity, length);
}
const char* PHX_CALL librarySuffix() { return ".so"; }

} // namespace phx::osal
