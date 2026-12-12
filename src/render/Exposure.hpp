#pragma once
// The eye's adaptation to what it sees (docs/architecture.md "노출"): the sky's exposure sets the
// scene for the light of the open air (day, dusk, night); this measures the scene as it is shown
// (a log average of its luminance, the centre weighted, Exposure.comp) and eases a correction
// towards it: into a tunnel the eye opens up over a couple of seconds, out into daylight it
// closes faster. Bounded (it brightens at most kMaxBoost×, by night hardly at all: the sky's
// exposure has already adapted the eye to the dark), so the night stays dark.
#include "phx/gpu/Resources.hpp"

#include <glm/glm.hpp>

namespace ots {
using namespace phx;

class Exposure {
public:
    static constexpr f32 kMaxBoost = 4.0f, kMaxCut = 0.6f;
    Exposure(phx::VulkanContext& ctx, phx::Bindless& bindless);
    ~Exposure();
    Exposure(const Exposure&) = delete;
    Exposure& operator=(const Exposure&) = delete;

    // GPUExposure (GPUFrame::exposure)
    [[nodiscard]] VkDeviceAddress address() const { return buffer_.address; }
    // Records the measurement and the adaptation (reads TEX_HDR and the frame's sky light;
    // outside a render pass). `reset`: adapt at once (a jump, the first frame).
    void record(VkCommandBuffer cmd, VkDeviceAddress frame, f32 seconds, bool reset);
    // The last values the GPU wrote (scale, mean luminance): for the HUD and the log.
    [[nodiscard]] glm::vec2 read() const;
    void reloadPipelines();

private:
    phx::VulkanContext& ctx_;
    phx::Bindless& bindless_;
    phx::Buffer buffer_;
    VkPipeline pipeline_ = VK_NULL_HANDLE;
    bool fresh_ = true;
};

} // namespace ots
