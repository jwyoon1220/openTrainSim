#pragma once
// A hierarchical depth buffer (depth pyramid) of the last frame, for occlusion culling in the GPU
// scene (shaders/Cull.comp): level 0 a power-of-two size under the render resolution, every level
// the farthest depth of the 2×2 texels below (reverse-Z: the smallest value). Built right after
// the scene pass (shaders/DepthPyramid.comp); the next frame's cull projects each instance's
// bounding sphere with that frame's matrices and skips it when the pyramid is nearer everywhere
// under it.
#include "phx/gpu/Resources.hpp"

#include <array>

namespace ots {
using namespace phx;

class HiZ {
public:
    static constexpr u32 kMaxLevels = 12;
    // `storageBase`: the first of kMaxLevels r32f storage slots this uses.
    HiZ(phx::VulkanContext& ctx, phx::Bindless& bindless, u32 storageBase);
    ~HiZ();
    HiZ(const HiZ&) = delete;
    HiZ& operator=(const HiZ&) = delete;

    void resize(VkExtent2D render);
    // Records the build from a depth image's sampled slot (in a shader-readable layout).
    void build(VkCommandBuffer cmd, u32 depthSlot, VkExtent2D depthSize);
    [[nodiscard]] u32 slot() const { return slot_; } // sampled, all levels
    [[nodiscard]] VkExtent2D size() const { return size_; }
    [[nodiscard]] u32 levels() const { return levels_; }
    [[nodiscard]] bool valid() const { return built_; }
    void invalidate() { built_ = false; }

    // Its compute pipelines made again from the shader files (hot reload; the GPU idle).
    void reloadPipelines();

private:
    void destroy();
    phx::VulkanContext& ctx_;
    phx::Bindless& bindless_;
    u32 storageBase_;
    VkImage image_ = VK_NULL_HANDLE;
    VmaAllocation allocation_ = VK_NULL_HANDLE;
    VkImageView all_ = VK_NULL_HANDLE;
    std::array<VkImageView, kMaxLevels> mips_{};
    u32 slot_ = 0, levels_ = 0;
    VkExtent2D size_{};
    VkPipeline pipe_ = VK_NULL_HANDLE;
    bool built_ = false, fresh_ = true;
};

} // namespace ots
