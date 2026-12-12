#pragma once
// GPU timestamp profiler: named scopes per frame, resolved when the frame slot is
// reused (after its timeline wait), averaged over the stats window.
#include "phx/core/Types.hpp"
#include "phx/gpu/VK.hpp"

#include <array>
#include <string>
#include <vector>

namespace phx {
class VulkanContext;

class GPUProfiler {
public:
    static constexpr u32 kMaxScopes = 16;

    GPUProfiler(VulkanContext& ctx, u32 framesInFlight);
    ~GPUProfiler();

    // Render thread, after the slot's previous submission completed: read back and reset.
    void beginFrame(u32 slot);
    // Recording (any thread that records the frame's command buffer).
    void begin(VkCommandBuffer cmd, u32 slot, const char* name);
    void end(VkCommandBuffer cmd, u32 slot);
    // A scope for the profiler's timeline only ("GPU uploads" lane), outside the pass list the
    // overlay reads by position.
    void beginSide(VkCommandBuffer cmd, u32 slot, const char* name);

    // Averages (ms) since the last call, in scope order; resets the accumulators.
    std::string report();
    // Exponentially smoothed per-scope times (ms) of recent frames, for the overlay.
    [[nodiscard]] const std::vector<std::pair<const char*, f64>>& smoothed() const { return smoothed_; }

private:
    struct Frame {
        u32 count = 0;
        std::array<const char*, kMaxScopes> names{};
        std::array<bool, kMaxScopes> side{}; // only for the timeline (uploads): not in report() / smoothed()
    };
    VulkanContext& ctx_;
    VkQueryPool pool_ = VK_NULL_HANDLE;
    PFN_vkGetCalibratedTimestampsKHR calibrate_ = nullptr;
    u32 validBits_ = 64;
    u64 frameCounter_ = 0;

public:
    // Whether the last frame's GPU times were placed on the CPU clock by calibrated timestamps
    // (else estimated from the readback time: an upper bound, off by the queue's latency).
    [[nodiscard]] bool calibrated() const { return calibrated_; }

private:
    bool calibrated_ = false;
    std::vector<Frame> frames_;
    f64 periodNs_ = 1.0;
    bool supported_ = false;
    std::vector<std::pair<std::string, f64>> totals_;
    u32 samples_ = 0;
    std::vector<std::pair<const char*, f64>> smoothed_;
};

} // namespace phx
