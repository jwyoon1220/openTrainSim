#pragma once
// GPU memory by use (docs/engine-kernel.md "GPU 할당자"): every VMA allocation the engine makes is
// tagged with its use (VMA user data) — geometry, textures, render targets, staging, readback,
// per-frame data, other buffers — and counted; a use can have a budget (over it: a warning, once).
// The kernel's allocator registry shows them as gpu.<use> (RuntimeServices), phxctl memory gpu
// prints VMA's own statistics next to them.
#include "phx/core/Types.hpp"

#include <array>
#include <cstdint>
#include <string>

#include "phx/gpu/VK.hpp" // (Vulkan through volk, and VMA)

namespace phx::gpu {

enum class GpuUse : u8 { Geometry, Textures, Targets, Staging, Readback, Frame, Buffers, Count };
const char* gpuUseName(GpuUse u);

// From a buffer's usage and where its memory is (host upload / readback / device).
GpuUse classifyBuffer(VkBufferUsageFlags usage, bool hostUpload, bool hostReadback);
GpuUse classifyImage(VkImageUsageFlags usage);

// After vmaCreate*: tags the allocation and counts it. Before vmaDestroy*: uncounts it.
void track(VmaAllocator allocator, VmaAllocation allocation, GpuUse use);
void untrack(VmaAllocator allocator, VmaAllocation allocation);

struct UseStats {
    u64 bytes = 0, count = 0, peak = 0, budget = 0;
};
std::array<UseStats, std::size_t(GpuUse::Count)> ledger();
void setBudget(GpuUse use, u64 bytes); // 0: none
// VMA's detailed statistics (JSON) of an allocator.
std::string vmaStatistics(VmaAllocator allocator);

// The process's allocator (VulkanContext sets it after creating it, clears it before destroying
// it) and the user pools made on it:
//   staging   host-visible, sequentially written buffers (uploads): blocks of their own, so the
//             transient upload buffers never fragment the device-local memory's blocks.
void attach(VmaAllocator allocator);
void detach();
VmaPool poolFor(GpuUse use); // VK_NULL_HANDLE: the default pools
// The heaps' usage against the driver's budgets, the ledger and the user pools (JSON object).
std::string diagnosticsJson();

} // namespace phx::gpu
