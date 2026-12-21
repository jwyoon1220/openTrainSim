#pragma once
// The renderer's graphics pipelines (docs/architecture.md "렌더러 구조"), made for a render path
// (its sample count and attachments) and made again when the path or a shader changes.
#include "render/RenderTargets.hpp"

#include <array>

namespace ots {

struct ScenePipelines {
    std::array<VkPipeline, 2> opaque{}, blend{}; // [two-sided]
    // the depth pre-pass of the opaque meshes (MeshDepth.frag: only the alpha test; no colour):
    // the opaque pass then shades each pixel once, depth-tested against it without writing
    std::array<VkPipeline, 2> depth{};
    [[nodiscard]] bool prepass() const { return depth[0] != VK_NULL_HANDLE; }
    VkPipeline additive = VK_NULL_HANDLE;   // premultiplied like blend (the shader adds)
    VkPipeline precipitation = VK_NULL_HANDLE; // rain and snow (Precip.vert)
    VkPipeline background = VK_NULL_HANDLE; // openBVE background image
    VkPipeline sky = VK_NULL_HANDLE;        // the physical sky
    VkPipeline tonemap = VK_NULL_HANDLE;    // HDR → display
    VkPipeline shadow = VK_NULL_HANDLE;     // sun shadow atlas

    // `rayQuery`: the opaque meshes shadow lamps by ray queries (MeshRT.frag).
    void create(VulkanContext& ctx, Bindless& bindless, const RenderPath& path, bool rayQuery = false);
    void destroy(VulkanContext& ctx);
};

} // namespace ots
