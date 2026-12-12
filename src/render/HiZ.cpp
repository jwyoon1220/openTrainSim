#include "phx/gpu/MemoryLedger.hpp"
#include "render/HiZ.hpp"

#include "phx/gpu/VulkanContext.hpp"

#include <algorithm>
#include <bit>

namespace ots {

namespace {
struct Push {
    u32 source, target;
    u32 srcW, srcH, dstW, dstH;
    u32 fromDepth;
};
void barrier(VkCommandBuffer cmd, VkImage img, u32 level, u32 count, VkPipelineStageFlags2 ss, VkAccessFlags2 sa, VkPipelineStageFlags2 ds, VkAccessFlags2 da,
             VkImageLayout from, VkImageLayout to) {
    VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    b.srcStageMask = ss, b.srcAccessMask = sa, b.dstStageMask = ds, b.dstAccessMask = da;
    b.oldLayout = from, b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, level, count, 0, 1};
    VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dep.imageMemoryBarrierCount = 1;
    dep.pImageMemoryBarriers = &b;
    vkCmdPipelineBarrier2(cmd, &dep);
}
} // namespace

HiZ::HiZ(phx::VulkanContext& ctx, phx::Bindless& bindless, u32 storageBase) : ctx_(ctx), bindless_(bindless), storageBase_(storageBase) {
    slot_ = bindless.allocateSampled();
    pipe_ = phx::createComputePipeline(ctx, bindless, "DepthPyramid.comp");
}

HiZ::~HiZ() {
    destroy();
    if (pipe_) vkDestroyPipeline(ctx_.device, pipe_, nullptr);
}

void HiZ::destroy() {
    for (VkImageView& v : mips_)
        if (v) vkDestroyImageView(ctx_.device, v, nullptr), v = VK_NULL_HANDLE;
    if (all_) vkDestroyImageView(ctx_.device, all_, nullptr), all_ = VK_NULL_HANDLE;
    if (image_) phx::gpu::untrack(ctx_.allocator, allocation_), vmaDestroyImage(ctx_.allocator, image_, allocation_), image_ = VK_NULL_HANDLE;
    built_ = false;
}

void HiZ::resize(VkExtent2D render) {
    // the largest power of two not above the render size (each level halves exactly)
    const VkExtent2D s{std::bit_floor(std::max(render.width, 2u)), std::bit_floor(std::max(render.height, 2u))};
    if (image_ && s.width == size_.width && s.height == size_.height) return;
    destroy();
    size_ = s;
    levels_ = std::min<u32>(kMaxLevels, u32(std::bit_width(std::max(s.width, s.height))));
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = VK_FORMAT_R32_SFLOAT;
    ci.extent = {s.width, s.height, 1};
    ci.mipLevels = levels_;
    ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    VmaAllocationCreateInfo ai{};
    ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    VK_CHECK(vmaCreateImage(ctx_.allocator, &ci, &ai, &image_, &allocation_, nullptr));
    phx::gpu::track(ctx_.allocator, allocation_, phx::gpu::GpuUse::Targets);
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = image_;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = VK_FORMAT_R32_SFLOAT;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, levels_, 0, 1};
    VK_CHECK(vkCreateImageView(ctx_.device, &vi, nullptr, &all_));
    bindless_.setSampled(slot_, all_, VK_IMAGE_LAYOUT_GENERAL);
    for (u32 k = 0; k < levels_; ++k) {
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, k, 1, 0, 1};
        VK_CHECK(vkCreateImageView(ctx_.device, &vi, nullptr, &mips_[k]));
        bindless_.setStorageR32(storageBase_ + k, mips_[k]);
    }
    fresh_ = true;
}

void HiZ::build(VkCommandBuffer cmd, u32 depthSlot, VkExtent2D depthSize) {
    if (!image_) return;
    constexpr auto kComp = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
    barrier(cmd, image_, 0, levels_, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT, kComp,
            VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT, fresh_ ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_GENERAL,
            VK_IMAGE_LAYOUT_GENERAL);
    fresh_ = false;
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, bindless_.pipelineLayout, 0, 1, &bindless_.set, 0, nullptr);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_);
    u32 sw = depthSize.width, sh = depthSize.height;
    for (u32 k = 0; k < levels_; ++k) {
        const u32 dw = std::max(1u, size_.width >> k), dh = std::max(1u, size_.height >> k);
        Push p{k == 0 ? depthSlot : storageBase_ + k - 1, storageBase_ + k, sw, sh, dw, dh, k == 0 ? 1u : 0u};
        vkCmdPushConstants(cmd, bindless_.pipelineLayout, VK_SHADER_STAGE_ALL, 0, sizeof(p), &p);
        vkCmdDispatch(cmd, (dw + 7) / 8, (dh + 7) / 8, 1);
        barrier(cmd, image_, k, 1, kComp, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, kComp, VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
                VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
        sw = dw, sh = dh;
    }
    built_ = true;
}

void HiZ::reloadPipelines() {
    if (pipe_) vkDestroyPipeline(ctx_.device, pipe_, nullptr);
    pipe_ = phx::createComputePipeline(ctx_, bindless_, "DepthPyramid.comp");
}

} // namespace ots
