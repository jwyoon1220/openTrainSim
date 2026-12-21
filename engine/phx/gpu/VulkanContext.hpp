#pragma once
#include "phx/core/Types.hpp"
#include "phx/gpu/VK.hpp"

#include <filesystem>
#include <string>

namespace phx {
class Window;

struct GPUQueue {
    VkQueue queue = VK_NULL_HANDLE;
    u32 family = ~0u;
    bool dedicated = false; // false = aliases the graphics queue
};

struct GPUCaps {
    std::string deviceName;
    u32 apiVersion = 0;
    u32 driverVersion = 0;
    bool discrete = false;
    bool sparseBuffers = false; // sparse residency on the graphics queue
    bool meshShader = false;     // VK_EXT_mesh_shader available (enabled in M5)
    bool validation = false;     // validation layer active
    VkDeviceSize deviceLocalBytes = 0;
    bool memoryBudget = false;   // VK_EXT_memory_budget (process VRAM usage / budget)
    bool calibratedTimestamps = false; // VK_KHR/EXT_calibrated_timestamps (profiler: GPU times on the CPU clock)
    bool lowLatency = false;     // VK_NV_low_latency2 + VK_KHR_present_id (NVIDIA Reflex)
    // Hardware ray queries (VK_KHR_acceleration_structure + VK_KHR_ray_query): acceleration
    // structures built and traced from any shader. Off when missing or PHX_NO_RAY_QUERY is set.
    bool rayQuery = false;
    u32 scratchAlignment = 256; // minAccelerationStructureScratchOffsetAlignment
};

// Instance, device, queues (graphics / async compute / transfer) and VMA allocator.
// Baseline is Vulkan 1.3: dynamic rendering, synchronization2, timeline semaphores,
// descriptor indexing (bindless) and buffer device address.
class VulkanContext {
public:
    VulkanContext(const Window& window, bool enableValidation);
    ~VulkanContext();
    VulkanContext(const VulkanContext&) = delete;
    VulkanContext& operator=(const VulkanContext&) = delete;

    VkInstance instance = VK_NULL_HANDLE;
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    VkPhysicalDevice physicalDevice = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VmaAllocator allocator = VK_NULL_HANDLE;
    // Shared by every pipeline creation. Persisted with usePipelineCacheFile(): later runs and
    // pipeline rebuilds (resize, AA change) skip shader compilation.
    VkPipelineCache pipelineCache = VK_NULL_HANDLE;
    // Loads `file` into the cache (if it matches this GPU / driver) and saves back to it on
    // destruction.
    void usePipelineCacheFile(const std::filesystem::path& file);
    void savePipelineCache() const;

    GPUQueue graphics; // also presents
    GPUQueue compute;
    GPUQueue transfer;
    GPUCaps caps;

private:
    void createInstance(bool enableValidation);
    void pickPhysicalDevice();
    void createDevice();
    void createAllocator();

    VkDebugUtilsMessengerEXT messenger_ = VK_NULL_HANDLE;
    std::filesystem::path pipelineCacheFile_;
};

} // namespace phx
