#include "render/SkyEnvironment.hpp"

#include "phx/gpu/VulkanContext.hpp"

#include <cmath>
#include <cstring>

namespace ots {

namespace {
struct SkyPush {
    glm::vec4 sun, moon;
    u64 light;
    u32 storage, size;
};
struct FilterPush {
    u32 storage, size, sourceSlot, level, levels, baseSize;
};
struct SHPush {
    u64 light;
    u32 sourceSlot, size;
    glm::vec4 sun, moon;
};
void imageBarrier(VkCommandBuffer cmd, VkImage image, VkPipelineStageFlags2 ss, VkAccessFlags2 sa, VkPipelineStageFlags2 ds, VkAccessFlags2 da,
                  VkImageLayout from, VkImageLayout to) {
    VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    b.srcStageMask = ss, b.srcAccessMask = sa, b.dstStageMask = ds, b.dstAccessMask = da;
    b.oldLayout = from, b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dep.imageMemoryBarrierCount = 1;
    dep.pImageMemoryBarriers = &b;
    vkCmdPipelineBarrier2(cmd, &dep);
}
} // namespace

SkyEnvironment::SkyEnvironment(phx::VulkanContext& ctx, phx::Bindless& bindless, u32 storageBase) : ctx_(ctx), bindless_(bindless), storageBase_(storageBase) {
    // consecutive sampled slots (the shaders address level k as first + k)
    for (u32 k = 0; k < kLevels; ++k) {
        const u32 size = kSize >> k;
        levels_[k] = phx::createImage2D(ctx, {size, size}, VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
        slots_[k] = bindless.allocateSampled();
        bindless.setSampled(slots_[k], levels_[k].view, VK_IMAGE_LAYOUT_GENERAL);
        bindless.setStorage(storageBase + k, levels_[k].view);
    }
    for (u32 k = 1; k < kLevels; ++k)
        if (slots_[k] != slots_[0] + k) { // not consecutive (slots were freed earlier): take a fresh run
            for (u32 j = 0; j < kLevels; ++j) bindless.freeSampled(slots_[j]);
            for (u32 j = 0; j < kLevels; ++j) slots_[j] = bindless.allocateSampled();
            for (u32 j = 0; j < kLevels; ++j) bindless.setSampled(slots_[j], levels_[j].view, VK_IMAGE_LAYOUT_GENERAL);
            break;
        }
    // tiny and read back for the log: host-visible (the GPU writes it a few times a minute)
    light_ = phx::createBuffer(ctx, 11 * 16, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, phx::MemoryUsage::HostReadback);
    sky_ = phx::createComputePipeline(ctx, bindless, "EnvSky.comp");
    filter_ = phx::createComputePipeline(ctx, bindless, "EnvFilter.comp");
    sh_ = phx::createComputePipeline(ctx, bindless, "EnvSH.comp");
}

SkyEnvironment::~SkyEnvironment() {
    for (VkPipeline p : {sky_, filter_, sh_})
        if (p) vkDestroyPipeline(ctx_.device, p, nullptr);
    for (phx::Image& img : levels_) phx::destroyImage(ctx_, img);
    phx::destroyBuffer(ctx_, light_);
}

std::array<glm::vec4, 11> SkyEnvironment::readLight() const {
    std::array<glm::vec4, 11> v{};
    vmaInvalidateAllocation(ctx_.allocator, light_.allocation, 0, VK_WHOLE_SIZE);
    std::memcpy(v.data(), light_.mapped, sizeof(v));
    return v;
}

void SkyEnvironment::update(VkCommandBuffer cmd, const glm::vec3& sun, const glm::vec3& moon, f32 moonLit, f32 cloudCover, bool force) {
    // the sun moves 0.25° a minute: again after about half a degree (or a jump in time, or the weather)
    if (made_ && !force && glm::dot(sun, lastSun_) > 0.99996f && glm::dot(moon, lastMoon_) > 0.9999f && std::abs(cloudCover - lastCloud_) < 0.01f) return;
    lastSun_ = sun, lastMoon_ = moon, lastCloud_ = cloudCover;
    constexpr auto kComp = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
    constexpr auto kRW = VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
    for (phx::Image& img : levels_)
        imageBarrier(cmd, img.image, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT, kComp, kRW,
                     fresh_ ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
    fresh_ = false;
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, bindless_.pipelineLayout, 0, 1, &bindless_.set, 0, nullptr);
    SkyPush sp{glm::vec4(sun, moonLit), glm::vec4(moon, cloudCover), light_.address, storageBase_, kSize};
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, sky_);
    vkCmdPushConstants(cmd, bindless_.pipelineLayout, VK_SHADER_STAGE_ALL, 0, sizeof(sp), &sp);
    vkCmdDispatch(cmd, kSize / 8, kSize / 8, 1);
    for (u32 k = 1; k < kLevels; ++k) {
        imageBarrier(cmd, levels_[k - 1].image, kComp, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, kComp, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, VK_IMAGE_LAYOUT_GENERAL,
                     VK_IMAGE_LAYOUT_GENERAL);
        const u32 size = kSize >> k;
        FilterPush fp{storageBase_ + k, size, slots_[0], k, kLevels, kSize};
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, filter_);
        vkCmdPushConstants(cmd, bindless_.pipelineLayout, VK_SHADER_STAGE_ALL, 0, sizeof(fp), &fp);
        vkCmdDispatch(cmd, (size + 7) / 8, (size + 7) / 8, 1);
    }
    SHPush hp{light_.address, slots_[0], kSize, glm::vec4(sun, 0.0f), glm::vec4(moon, 0.0f)};
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, sh_);
    vkCmdPushConstants(cmd, bindless_.pipelineLayout, VK_SHADER_STAGE_ALL, 0, sizeof(hp), &hp);
    vkCmdDispatch(cmd, 1, 1, 1);
    // everything readable by the scene's shaders
    VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    mb.srcStageMask = kComp, mb.srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
    mb.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, mb.dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT;
    VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dep.memoryBarrierCount = 1;
    dep.pMemoryBarriers = &mb;
    vkCmdPipelineBarrier2(cmd, &dep);
    made_ = true;
}

void SkyEnvironment::reloadPipelines() {
    if (sky_) vkDestroyPipeline(ctx_.device, sky_, nullptr);
    sky_ = phx::createComputePipeline(ctx_, bindless_, "EnvSky.comp");
    if (filter_) vkDestroyPipeline(ctx_.device, filter_, nullptr);
    filter_ = phx::createComputePipeline(ctx_, bindless_, "EnvFilter.comp");
    if (sh_) vkDestroyPipeline(ctx_.device, sh_, nullptr);
    sh_ = phx::createComputePipeline(ctx_, bindless_, "EnvSH.comp");
}

} // namespace ots
