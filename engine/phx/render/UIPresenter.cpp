#include "phx/render/UIPresenter.hpp"

#include "phx/gpu/Resources.hpp"
#include "phx/gpu/VulkanContext.hpp"
#include "phx/platform/Window.hpp"

namespace phx {

UIPresenter::UIPresenter(VulkanContext& ctx, Bindless& bindless, Window& window, PresentPolicy policy) : ctx_(ctx), window_(window) {
    swapchain_ = std::make_unique<Swapchain>(ctx, window.framebufferSize(), policy);
    ui_ = std::make_unique<UIRenderer>(ctx, bindless, swapchain_->format, 1);
    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pci.queueFamilyIndex = ctx.graphics.family;
    VK_CHECK(vkCreateCommandPool(ctx.device, &pci, nullptr, &pool_));
    VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    ai.commandPool = pool_;
    ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ai.commandBufferCount = 1;
    VK_CHECK(vkAllocateCommandBuffers(ctx.device, &ai, &cmd_));
    VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    VK_CHECK(vkCreateFence(ctx.device, &fci, nullptr, &fence_));
    VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    VK_CHECK(vkCreateSemaphore(ctx.device, &sci, nullptr, &acquired_));
}

UIPresenter::~UIPresenter() {
    vkDeviceWaitIdle(ctx_.device);
    ui_.reset();
    vkDestroySemaphore(ctx_.device, acquired_, nullptr);
    vkDestroyFence(ctx_.device, fence_, nullptr);
    vkDestroyCommandPool(ctx_.device, pool_, nullptr);
}

void UIPresenter::recreate() {
    vkDeviceWaitIdle(ctx_.device);
    swapchain_->recreate(window_.framebufferSize());
    upload_ = true;
}

bool UIPresenter::present(std::span<const ui::Vertex> vertices, bool changed, const float clear[4]) {
    if (window_.framebufferSize().empty()) return false;
    VK_CHECK(vkWaitForFences(ctx_.device, 1, &fence_, VK_TRUE, UINT64_MAX));
    u32 image = 0;
    VkResult r = vkAcquireNextImageKHR(ctx_.device, swapchain_->handle, UINT64_MAX, acquired_, VK_NULL_HANDLE, &image);
    if (r == VK_ERROR_OUT_OF_DATE_KHR) {
        recreate();
        return false;
    }
    VK_CHECK(vkResetFences(ctx_.device, 1, &fence_));
    if (changed || upload_) ui_->upload(0, vertices), upload_ = false;

    VK_CHECK(vkResetCommandBuffer(cmd_, 0));
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VK_CHECK(vkBeginCommandBuffer(cmd_, &bi));
    ui_->prepare(cmd_, 0); // font atlas rows rasterised since the last frame
    imageBarrier(cmd_, swapchain_->images[image], VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_NONE,
                 VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                 VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    VkRenderingAttachmentInfo att{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    att.imageView = swapchain_->views[image];
    att.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    att.clearValue.color = {{clear[0], clear[1], clear[2], clear[3]}};
    VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
    ri.renderArea = {{0, 0}, swapchain_->extent};
    ri.layerCount = 1;
    ri.colorAttachmentCount = 1;
    ri.pColorAttachments = &att;
    vkCmdBeginRendering(cmd_, &ri);
    const VkViewport vp{0, 0, f32(swapchain_->extent.width), f32(swapchain_->extent.height), 0, 1};
    vkCmdSetViewport(cmd_, 0, 1, &vp);
    vkCmdSetScissor(cmd_, 0, 1, &ri.renderArea);
    ui_->record(cmd_, 0, swapchain_->extent);
    vkCmdEndRendering(cmd_);
    imageBarrier(cmd_, swapchain_->images[image], VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                 VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    VK_CHECK(vkEndCommandBuffer(cmd_));

    VkSemaphoreSubmitInfo wait{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
    wait.semaphore = acquired_;
    wait.stageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
    VkSemaphoreSubmitInfo signal{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
    signal.semaphore = swapchain_->renderFinished[image];
    signal.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    VkCommandBufferSubmitInfo cbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
    cbi.commandBuffer = cmd_;
    VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    si.waitSemaphoreInfoCount = 1;
    si.pWaitSemaphoreInfos = &wait;
    si.commandBufferInfoCount = 1;
    si.pCommandBufferInfos = &cbi;
    si.signalSemaphoreInfoCount = 1;
    si.pSignalSemaphoreInfos = &signal;
    VK_CHECK(vkQueueSubmit2(ctx_.graphics.queue, 1, &si, fence_));
    VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &swapchain_->renderFinished[image];
    pi.swapchainCount = 1;
    pi.pSwapchains = &swapchain_->handle;
    pi.pImageIndices = &image;
    r = vkQueuePresentKHR(ctx_.graphics.queue, &pi);
    if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR ||
        window_.framebufferSize() != Extent2D{swapchain_->extent.width, swapchain_->extent.height})
        recreate();
    return true;
}

} // namespace phx
