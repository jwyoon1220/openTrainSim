#include "phx/osal/VirtualMemory.hpp"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace phx::osal::vm {

#ifdef _WIN32

namespace {
SYSTEM_INFO info() {
    static const SYSTEM_INFO s = [] {
        SYSTEM_INFO i{};
        GetSystemInfo(&i);
        return i;
    }();
    return s;
}
} // namespace

std::size_t pageSize() { return info().dwPageSize; }
std::size_t granularity() { return info().dwAllocationGranularity; }
void* reserve(std::size_t size) { return VirtualAlloc(nullptr, size, MEM_RESERVE, PAGE_NOACCESS); }
void* reserveAligned(std::size_t size, std::size_t alignment) {
    // Windows releases only whole reservations: reserve more, see where an aligned start falls,
    // release, and take exactly that (another thread may take it first: try again)
    for (int attempt = 0; attempt < 16; ++attempt) {
        void* p = VirtualAlloc(nullptr, size + alignment, MEM_RESERVE, PAGE_NOACCESS);
        if (!p) return nullptr;
        const std::uintptr_t at = (reinterpret_cast<std::uintptr_t>(p) + alignment - 1) & ~(alignment - 1);
        VirtualFree(p, 0, MEM_RELEASE);
        if (void* q = VirtualAlloc(reinterpret_cast<void*>(at), size, MEM_RESERVE, PAGE_NOACCESS)) return q;
    }
    return nullptr;
}
bool commit(void* a, std::size_t size) { return VirtualAlloc(a, size, MEM_COMMIT, PAGE_READWRITE) != nullptr; }
bool decommit(void* a, std::size_t size) { return VirtualFree(a, size, MEM_DECOMMIT) != 0; }
bool purge(void* a, std::size_t size) { return VirtualAlloc(a, size, MEM_RESET, PAGE_READWRITE) != nullptr; }
bool release(void* a, std::size_t) { return VirtualFree(a, 0, MEM_RELEASE) != 0; }
bool protect(void* a, std::size_t size, std::uint32_t prot) {
    const bool r = prot & 1, w = prot & 2, x = prot & 4;
    const DWORD p = x ? (w ? PAGE_EXECUTE_READWRITE : r ? PAGE_EXECUTE_READ : PAGE_EXECUTE) : w ? PAGE_READWRITE : r ? PAGE_READONLY : PAGE_NOACCESS;
    DWORD old;
    return VirtualProtect(a, size, p, &old) != 0;
}
bool purgeZeroes() { return false; }

#else

std::size_t pageSize() {
    static const std::size_t p = std::size_t(sysconf(_SC_PAGESIZE));
    return p;
}
std::size_t granularity() { return pageSize(); }
void* reserve(std::size_t size) {
    void* p = mmap(nullptr, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    return p == MAP_FAILED ? nullptr : p;
}
void* reserveAligned(std::size_t size, std::size_t alignment) {
    // more than asked, then the unaligned head and the tail given back
    const std::size_t total = size + alignment;
    void* p = mmap(nullptr, total, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) return nullptr;
    const std::uintptr_t base = reinterpret_cast<std::uintptr_t>(p), at = (base + alignment - 1) & ~(alignment - 1);
    if (at > base) munmap(p, at - base);
    if (const std::size_t tail = base + total - (at + size)) munmap(reinterpret_cast<void*>(at + size), tail);
    return reinterpret_cast<void*>(at);
}
bool commit(void* a, std::size_t size) { return mprotect(a, size, PROT_READ | PROT_WRITE) == 0; }
bool decommit(void* a, std::size_t size) {
    // pages given back (zero on the next commit) and inaccessible again
    return mmap(a, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0) != MAP_FAILED;
}
bool purge(void* a, std::size_t size) { return madvise(a, size, MADV_DONTNEED) == 0; }
bool release(void* a, std::size_t size) { return munmap(a, size) == 0; }
bool protect(void* a, std::size_t size, std::uint32_t prot) {
    int p = PROT_NONE;
    if (prot & 1) p |= PROT_READ;
    if (prot & 2) p |= PROT_WRITE;
    if (prot & 4) p |= PROT_EXEC;
    return mprotect(a, size, p) == 0;
}
bool purgeZeroes() {
#ifdef __APPLE__
    return false; // (MADV_DONTNEED there may keep the content)
#else
    return true;
#endif
}

#endif

} // namespace phx::osal::vm
