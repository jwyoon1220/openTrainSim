#include "render/RenderDevice.hpp"

#include "util/Platform.hpp"

#include <algorithm>
#include <chrono>
#include <thread>

namespace ots {

namespace {
PresentPolicy policyOf(bool vsync) { return vsync ? PresentPolicy::Vsync : PresentPolicy::LowLatency; }
} // namespace

RenderDevice::RenderDevice(Window& window, bool validation, bool vsync, VkDeviceSize uploadBytesPerFrame) : window_(window), vsync_(vsync) {
    ctx_ = std::make_unique<VulkanContext>(window, validation);
    ctx_->usePipelineCacheFile(userCacheDir() / "pipelines.bin");
    swapchain_ = std::make_unique<Swapchain>(*ctx_, window.framebufferSize(), policyOf(vsync));
    bindless_ = std::make_unique<Bindless>(*ctx_);
    upload_ = std::make_unique<UploadQueue>(*ctx_, kFrames, uploadBytesPerFrame);
    gpuProfiler_ = std::make_unique<GPUProfiler>(*ctx_, kFrames);
    for (Slot& s : slots_) {
        VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pci.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT; // (reset as a whole each frame: see begin())
        pci.queueFamilyIndex = ctx_->graphics.family;
        VK_CHECK(vkCreateCommandPool(ctx_->device, &pci, nullptr, &s.pool));
        VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ai.commandPool = s.pool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1;
        VK_CHECK(vkAllocateCommandBuffers(ctx_->device, &ai, &s.cmd));
        VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        VK_CHECK(vkCreateFence(ctx_->device, &fci, nullptr, &s.fence));
        VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        for (VkSemaphore& sem : s.acquired) VK_CHECK(vkCreateSemaphore(ctx_->device, &sci, nullptr, &sem));
    }
}

RenderDevice::~RenderDevice() {
    vkDeviceWaitIdle(ctx_->device);
    for (Slot& s : slots_) {
        for (VkSemaphore sem : s.acquired) vkDestroySemaphore(ctx_->device, sem, nullptr);
        vkDestroyFence(ctx_->device, s.fence, nullptr);
        vkDestroyCommandPool(ctx_->device, s.pool, nullptr);
    }
    gpuProfiler_.reset();
    upload_.reset();
    bindless_.reset();
    swapchain_.reset();
}

void RenderDevice::ensureSwapchain(u32 extraImages, bool vsync, bool force) {
    if (extraImages == extraImages_ && vsync == vsync_ && !force) return;
    swapchain_.reset();
    swapchain_ = std::make_unique<Swapchain>(*ctx_, window_.framebufferSize(), policyOf(vsync), extraImages);
    extraImages_ = extraImages, vsync_ = vsync;
}

void RenderDevice::recreateSwapchain() {
    vkDeviceWaitIdle(ctx_->device);
    swapchain_->recreate(window_.framebufferSize());
    swapchainStale_ = false;
}

bool RenderDevice::swapchainMatchesWindow() const {
    return !swapchainStale_ && window_.framebufferSize() == Extent2D{swapchain_->extent.width, swapchain_->extent.height};
}

std::optional<RenderDevice::Frame> RenderDevice::begin(u32 generated, bool vsync) {
    Slot& s = slots_[slot_];
    const auto waitStart = std::chrono::steady_clock::now();
    VK_CHECK(vkWaitForFences(ctx_->device, 1, &s.fence, VK_TRUE, UINT64_MAX));
    gpuProfiler_->beginFrame(slot_); // this slot's previous frame is done: read its timestamps
    bindless_->retireFrame();
    upload_->beginFrame(slot_);
    ++number_;

    Frame f;
    f.cmd = s.cmd, f.slot = slot_, f.number = number_;
    for (u32 k = 0; k <= generated; ++k) {
        if (vkAcquireNextImageKHR(ctx_->device, swapchain_->handle, UINT64_MAX, s.acquired[k], VK_NULL_HANDLE, &f.images[k]) == VK_ERROR_OUT_OF_DATE_KHR) break;
        ++f.acquired;
    }
    if (f.acquired == 0) {
        recreateSwapchain();
        return std::nullopt;
    }
    VK_CHECK(vkResetFences(ctx_->device, 1, &s.fence));
    f.waitedMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - waitStart).count();
    steerPace(f.waitedMs, vsync, generated);

    // the slot's pool reset as a whole, its memory kept (no RELEASE_RESOURCES): the driver records
    // the next frame into what the last one used instead of allocating again
    VK_CHECK(vkResetCommandPool(ctx_->device, s.pool, 0));
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VK_CHECK(vkBeginCommandBuffer(f.cmd, &bi));
    return f;
}

bool RenderDevice::submit(const Frame& f) {
    VK_CHECK(vkEndCommandBuffer(f.cmd));
    const Slot& s = slots_[f.slot];
    std::array<VkSemaphoreSubmitInfo, 4> waits{}, signals{};
    for (u32 k = 0; k < f.acquired; ++k) {
        waits[k] = {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
        waits[k].semaphore = s.acquired[k];
        waits[k].stageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT; // the blits into the images
        signals[k] = {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
        signals[k].semaphore = swapchain_->renderFinished[f.images[k]];
        signals[k].stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    }
    VkCommandBufferSubmitInfo cbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
    cbi.commandBuffer = f.cmd;
    VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    si.waitSemaphoreInfoCount = f.acquired;
    si.pWaitSemaphoreInfos = waits.data();
    si.commandBufferInfoCount = 1;
    si.pCommandBufferInfos = &cbi;
    si.signalSemaphoreInfoCount = f.acquired;
    si.pSignalSemaphoreInfos = signals.data();
    VK_CHECK(vkQueueSubmit2(ctx_->graphics.queue, 1, &si, s.fence));
    bool outOfDate = false;
    for (u32 k = 0; k < f.acquired; ++k) {
        VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
        pi.waitSemaphoreCount = 1;
        pi.pWaitSemaphores = &swapchain_->renderFinished[f.images[k]];
        pi.swapchainCount = 1;
        pi.pSwapchains = &swapchain_->handle;
        pi.pImageIndices = &f.images[k];
        const VkResult r = vkQueuePresentKHR(ctx_->graphics.queue, &pi);
        outOfDate |= r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR;
    }
    if (outOfDate) swapchainStale_ = true; // (made again by the window's thread: swapchainMatchesWindow() says no)
    slot_ = (slot_ + 1) % kFrames;
    return !outOfDate;
}

// With vsync (FIFO) the frame rate is the display's; left alone, the frame is built from input
// and simulation first and then blocks in vkAcquireNextImageKHR until a refresh frees an image
// (~9 ms at 165 Hz with frame generation 2x). Instead, that time is slept at the start of the
// frame: the same frames are built from input sampled that much later (lower latency) and the
// swapchain queue stays short. The delay is steered so the acquire still waits about
// kPaceMarginMs (so a slower frame does not miss its refresh).
void RenderDevice::pace() const {
    if (!vsync_ || paceDelayMs_ <= 0.0) return;
    using Clock = std::chrono::steady_clock;
    const auto target = Clock::now() + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double, std::milli>(paceDelayMs_));
    // sleep most of it, spin the last bit (sleep overshoots by up to ~0.1-0.5 ms)
    if (paceDelayMs_ > 0.7) std::this_thread::sleep_until(target - std::chrono::microseconds(500));
    while (Clock::now() < target) std::this_thread::yield();
}

void RenderDevice::steerPace(double waitedMs, bool vsync, u32 generated) {
    if (!vsync) {
        paceDelayMs_ = 0.0;
        return;
    }
    if (number_ % 120 == 1 || refreshHz_ <= 0) refreshHz_ = window_.refreshRate(); // the window may move to another monitor
    const double periodMs = 1000.0 * double(generated + 1) / (refreshHz_ > 0 ? refreshHz_ : 60.0);
    paceDelayMs_ = std::clamp(paceDelayMs_ + 0.5 * (waitedMs - kPaceMarginMs), 0.0, std::max(0.0, periodMs - 2.0));
}

} // namespace ots
