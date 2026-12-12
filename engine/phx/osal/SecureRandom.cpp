#include "phx/osal/SecureRandom.hpp"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <bcrypt.h>
#else
#include <cerrno>
#include <sys/random.h>
#endif

namespace phx::osal {

bool secureRandom(void* out, std::size_t size) {
#ifdef _WIN32
    auto* p = static_cast<unsigned char*>(out);
    while (size) { // (ULONG at a time)
        const ULONG n = size > 0x40000000u ? 0x40000000u : ULONG(size);
        if (!BCRYPT_SUCCESS(BCryptGenRandom(nullptr, p, n, BCRYPT_USE_SYSTEM_PREFERRED_RNG))) return false;
        p += n, size -= n;
    }
    return true;
#else
    auto* p = static_cast<unsigned char*>(out);
    while (size) {
        const ssize_t n = getrandom(p, size, 0); // (blocks only until the pool is first seeded at boot)
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        p += n, size -= std::size_t(n);
    }
    return true;
#endif
}

} // namespace phx::osal
