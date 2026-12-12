#include "render/Exposure.hpp"

#include "render/GPUTypes.hpp"

#include "phx/gpu/VulkanContext.hpp"

#include <cstring>

namespace ots {

namespace {
struct ExposurePush {
    u64 frame, exposure;
    f32 seconds, maxBoost, maxCut;
    u32 reset;
};
} // namespace

Exposure::Exposure(phx::VulkanContext& ctx, phx::Bindless& bindless) : ctx_(ctx), bindless_(bindless) {
    // tiny, written by the GPU and read back for the HUD
    buffer_ = phx::createBuffer(ctx, sizeof(GPUExposure), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, phx::MemoryUsage::HostReadback);
    const GPUExposure e{1.0f, 0.0f, 1.0f, 0.0f};
    std::memcpy(buffer_.mapped, &e, sizeof(e));
    vmaFlushAllocation(ctx.allocator, buffer_.allocation, 0, sizeof(e));
    reloadPipelines();
}

Exposure::~Exposure() {
    if (pipeline_) vkDestroyPipeline(ctx_.device, pipeline_, nullptr);
    phx::destroyBuffer(ctx_, buffer_);
}

void Exposure::reloadPipelines() {
    if (pipeline_) vkDestroyPipeline(ctx_.device, pipeline_, nullptr);
    pipeline_ = phx::createComputePipeline(ctx_, bindless_, "Exposure.comp");
}

glm::vec2 Exposure::read() const {
    GPUExposure e;
    vmaInvalidateAllocation(ctx_.allocator, buffer_.allocation, 0, sizeof(e));
    std::memcpy(&e, buffer_.mapped, sizeof(e));
    return {e.scale, e.luminance};
}

void Exposure::record(VkCommandBuffer cmd, VkDeviceAddress frame, f32 seconds, bool reset) {
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, bindless_.pipelineLayout, 0, 1, &bindless_.set, 0, nullptr);
    const ExposurePush pc{frame, buffer_.address, seconds, kMaxBoost, kMaxCut, (reset || fresh_) ? 1u : 0u};
    fresh_ = false;
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline_);
    vkCmdPushConstants(cmd, bindless_.pipelineLayout, VK_SHADER_STAGE_ALL, 0, sizeof(pc), &pc);
    vkCmdDispatch(cmd, 1, 1, 1);
    VkMemoryBarrier2 b{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    b.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, b.srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
    b.dstStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_HOST_BIT;
    b.dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_HOST_READ_BIT;
    VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dep.memoryBarrierCount = 1;
    dep.pMemoryBarriers = &b;
    vkCmdPipelineBarrier2(cmd, &dep);
}

} // namespace ots
