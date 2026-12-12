#pragma once
// The OSAL's cryptographically secure random bytes (Linux getrandom, Windows BCryptGenRandom), as a
// plain function like VirtualMemory: the OSAL backends' ABI table (PhxOsalApi randomBytes) points
// at it, and the general-purpose heap takes its secret from it before any OSAL module is loaded.
// No allocation. Never falls back to a weak source: false if the system's generator fails.
#include <cstddef>

namespace phx::osal {

[[nodiscard]] bool secureRandom(void* out, std::size_t size);

} // namespace phx::osal
