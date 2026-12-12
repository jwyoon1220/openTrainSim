#pragma once
// The OSAL's virtual memory (mmap / VirtualAlloc), as plain functions: the OSAL backends' ABI
// table (PhxOsalApi memory*) points at them, and the general-purpose heap (phx/memory/Heap) uses
// them directly — it serves the process's first malloc, before any OSAL module is loaded.
// No allocation, no logging, no errno left behind for the caller to rely on.
#include <cstddef>
#include <cstdint>

namespace phx::osal::vm {

[[nodiscard]] std::size_t pageSize();    // 4096 on the usual systems
[[nodiscard]] std::size_t granularity(); // what reservations are multiples of (Windows: 64 KiB; else the page size)

// Address space without memory (inaccessible). null on failure.
void* reserve(std::size_t size);
// … starting at a multiple of `alignment` (a power of two, at least the granularity).
void* reserveAligned(std::size_t size, std::size_t alignment);
// Readable and writable, zero on first touch. Pages of a reservation, page aligned.
bool commit(void* address, std::size_t size);
// Back to reserved (inaccessible, no memory).
bool decommit(void* address, std::size_t size);
// The physical memory goes back to the system but the pages stay usable: the next touch gets
// zero pages (Linux, MADV_DONTNEED) or any content (Windows, MEM_RESET). Cheaper than
// decommit + commit; what an allocator does with free pages it keeps.
bool purge(void* address, std::size_t size);
// The whole reservation made by reserve / reserveAligned (address and size as returned / asked).
bool release(void* address, std::size_t size);
// protection: bit 0 read, bit 1 write, bit 2 execute (PhxProtect)
bool protect(void* address, std::size_t size, std::uint32_t protection);
// Whether purge() leaves zero pages (Linux) — an allocator may then skip clearing them.
[[nodiscard]] bool purgeZeroes();

} // namespace phx::osal::vm
