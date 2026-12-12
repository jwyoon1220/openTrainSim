#include "render/LightList.hpp"

#include "phx/gpu/VulkanContext.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace ots {

namespace {
struct GPULamp {
    glm::vec4 position, color, direction, params;
};
struct GPULightHeader {
    u32 count, tilesX, tilesY, slices;
    f32 tileSize, zNear, zLogScale, pad;
    u64 clusters, indices;
};
static_assert(sizeof(GPULightHeader) == 48);
constexpr VkDeviceSize kHeaderBytes = sizeof(GPULightHeader); // the lamps follow at once (scalar layout: Lights.glsl)
struct CullPush {
    u64 header;
    glm::vec4 axisX, axisY, axisZ;
    glm::vec2 projScale, extent;
    u32 perCluster;
};
} // namespace

LightList::LightList(phx::VulkanContext& ctx, phx::Bindless& bindless, u32 framesInFlight) : ctx_(ctx), bindless_(bindless) {
    frames_.resize(framesInFlight);
    for (Frame& f : frames_)
        f.host = phx::createBuffer(ctx, kHeaderBytes + kMaxLamps * sizeof(GPULamp), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, phx::MemoryUsage::HostUpload);
    cull_ = phx::createComputePipeline(ctx, bindless, "LightCull.comp");
}

LightList::~LightList() {
    if (cull_) vkDestroyPipeline(ctx_.device, cull_, nullptr);
    for (Frame& f : frames_)
        for (phx::Buffer* b : {&f.host, &f.clusters, &f.indices}) phx::destroyBuffer(ctx_, *b);
}

void LightList::ensureClusters(Frame& f, VkExtent2D render) {
    const u32 tx = (render.width + kTile - 1) / kTile, ty = (render.height + kTile - 1) / kTile;
    const u32 n = tx * ty * kSlices;
    if (f.clusters.buffer && n <= f.clusterCount) return;
    phx::destroyBuffer(ctx_, f.clusters);
    phx::destroyBuffer(ctx_, f.indices);
    f.clusters = phx::createBuffer(ctx_, VkDeviceSize(n) * 8, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, phx::MemoryUsage::DeviceLocal);
    f.indices = phx::createBuffer(ctx_, VkDeviceSize(n) * kPerCluster * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, phx::MemoryUsage::DeviceLocal);
    f.clusterCount = n;
}

VkDeviceAddress LightList::prepare(u32 slot, VkExtent2D render) {
    Frame& f = frames_[slot];
    f.active = !lamps.empty();
    if (!f.active) return 0;
    ensureClusters(f, render);
    f.extent = render;
    const u32 n = std::min<u32>(u32(lamps.size()), kMaxLamps);
    GPULightHeader h{};
    h.count = n;
    h.tilesX = (render.width + kTile - 1) / kTile, h.tilesY = (render.height + kTile - 1) / kTile, h.slices = kSlices;
    h.tileSize = f32(kTile), h.zNear = kNear, h.zLogScale = f32(kSlices) / std::log(kFar / kNear);
    h.clusters = f.clusters.address, h.indices = f.indices.address;
    auto* base = static_cast<u8*>(f.host.mapped);
    std::memcpy(base, &h, sizeof(h));
    auto* out = reinterpret_cast<GPULamp*>(base + kHeaderBytes);
    for (u32 i = 0; i < n; ++i) {
        const Lamp& l = lamps[i];
        out[i] = {glm::vec4(l.position, l.range), glm::vec4(l.color, l.pairHalf), glm::vec4(l.direction, l.cosOuter),
                  glm::vec4(l.cosInner, l.shadows ? 1.0f : 0.0f, l.top, 0.0f)};
    }
    vmaFlushAllocation(ctx_.allocator, f.host.allocation, 0, kHeaderBytes + n * sizeof(GPULamp));
    return f.host.address;
}

void LightList::record(VkCommandBuffer cmd, u32 slot, const glm::vec3& X, const glm::vec3& Y, const glm::vec3& Z, glm::vec2 projScale) {
    Frame& f = frames_[slot];
    if (!f.active) return;
    const u32 tx = (f.extent.width + kTile - 1) / kTile, ty = (f.extent.height + kTile - 1) / kTile, n = tx * ty * kSlices;
    CullPush pc{f.host.address, glm::vec4(X, 0), glm::vec4(Y, 0), glm::vec4(Z, 0), projScale, glm::vec2(f.extent.width, f.extent.height), kPerCluster};
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, bindless_.pipelineLayout, 0, 1, &bindless_.set, 0, nullptr);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, cull_);
    vkCmdPushConstants(cmd, bindless_.pipelineLayout, VK_SHADER_STAGE_ALL, 0, sizeof(pc), &pc);
    vkCmdDispatch(cmd, (n + 63) / 64, 1, 1);
    VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    mb.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, mb.srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
    mb.dstStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, mb.dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_READ_BIT;
    VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dep.memoryBarrierCount = 1;
    dep.pMemoryBarriers = &mb;
    vkCmdPipelineBarrier2(cmd, &dep);
}

void LightList::reloadPipelines() {
    if (cull_) vkDestroyPipeline(ctx_.device, cull_, nullptr);
    cull_ = phx::createComputePipeline(ctx_, bindless_, "LightCull.comp");
}

} // namespace ots
