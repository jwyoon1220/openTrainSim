#pragma once
// The GPU and the frame loop (docs/architecture.md "렌더러 구조"): the Vulkan device and its
// shared services (bindless descriptors, uploads, GPU timing), the swapchain, and the frames in
// flight — each with a command buffer, a fence and the semaphores of its swapchain images.
//
//   if (auto frame = device.begin(generated, vsync)) {   // waits for the slot, acquires images
//       ... record into frame->cmd ...
//       device.submit(*frame);                           // submits, presents
//   }
//
// With vsync, pace() sleeps at the start of a frame the time the last ones spent blocked on the
// swapchain, so frames are built from fresher input (see steerPace).
#include "phx/gpu/GPUProfiler.hpp"
#include "phx/gpu/Swapchain.hpp"
#include "phx/gpu/Upload.hpp"
#include "phx/gpu/VulkanContext.hpp"
#include "phx/platform/Window.hpp"

#include <array>
#include <memory>
#include <optional>

namespace ots {

using namespace phx;

class RenderDevice {
public:
    static constexpr u32 kFrames = 2; // frames in flight

    RenderDevice(Window& window, bool validation, bool vsync, VkDeviceSize uploadBytesPerFrame);
    ~RenderDevice();
    RenderDevice(const RenderDevice&) = delete;
    RenderDevice& operator=(const RenderDevice&) = delete;

    [[nodiscard]] VulkanContext& ctx() { return *ctx_; }
    [[nodiscard]] const VulkanContext& ctx() const { return *ctx_; }
    [[nodiscard]] Bindless& bindless() { return *bindless_; }
    [[nodiscard]] UploadQueue& upload() { return *upload_; }
    [[nodiscard]] GPUProfiler& gpuProfiler() { return *gpuProfiler_; }
    [[nodiscard]] Swapchain& swapchain() { return *swapchain_; }
    [[nodiscard]] const Swapchain& swapchain() const { return *swapchain_; }
    [[nodiscard]] Window& window() { return window_; }

    // A swapchain that lets `extraImages` more images be held at once (frame generation), made
    // again when that or the present policy changes (or `force`). The GPU must be idle.
    void ensureSwapchain(u32 extraImages, bool vsync, bool force);
    // After a resize or an out-of-date present: same policy, the window's size.
    void recreateSwapchain();
    [[nodiscard]] bool swapchainMatchesWindow() const;

    struct Frame {
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        u32 slot = 0;                // which frame in flight
        u64 number = 0;              // frames begun so far
        std::array<u32, 4> images{}; // swapchain images: generated frames first, the rendered one last
        u32 acquired = 0;
        double waitedMs = 0.0;       // blocked on the slot's fence and the swapchain
        [[nodiscard]] u32 generated() const { return acquired - 1; }
        [[nodiscard]] u32 renderedImage() const { return images[acquired - 1]; }
    };
    // Waits until the next slot's previous frame is done, then acquires 1 + `generated` images
    // and begins its command buffer. Nothing (and the swapchain made again) when out of date.
    std::optional<Frame> begin(u32 generated, bool vsync);
    // Ends the command buffer, submits it (waiting on the acquired images) and presents them.
    // False: the swapchain was out of date and has been made again (the targets must follow).
    bool submit(const Frame& f);
    // The fence of `f`'s slot (signalled when its commands are done).
    [[nodiscard]] VkFence fence(const Frame& f) const { return slots_[f.slot].fence; }

    // Vsync pacing: sleeps the steered delay (call before reading input). No-op without vsync.
    void pace() const;
    [[nodiscard]] u64 frameNumber() const { return number_; }
    void waitIdle() const { vkDeviceWaitIdle(ctx_->device); }

private:
    struct Slot {
        VkCommandPool pool = VK_NULL_HANDLE;
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        VkFence fence = VK_NULL_HANDLE;
        std::array<VkSemaphore, 4> acquired{};
    };
    void steerPace(double waitedMs, bool vsync, u32 generated);

    Window& window_;
    std::unique_ptr<VulkanContext> ctx_;
    std::unique_ptr<Swapchain> swapchain_;
    std::unique_ptr<Bindless> bindless_;
    std::unique_ptr<UploadQueue> upload_;
    std::unique_ptr<GPUProfiler> gpuProfiler_;
    std::array<Slot, kFrames> slots_;
    u32 slot_ = 0;
    u64 number_ = 0;
    u32 extraImages_ = 0;
    bool vsync_ = true;
    bool swapchainStale_ = false; // a present found it out of date (submit() may run off the window's thread)
    // pacing (steerPace)
    static constexpr double kPaceMarginMs = 1.5;
    double paceDelayMs_ = 0.0;
    int refreshHz_ = 0;
};

} // namespace ots
