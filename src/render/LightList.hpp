#pragma once
// This frame's lamps, clustered (shaders/Lights.glsl, LightCull.comp): headlights, signal lamps,
// any point or spot light the game adds. The CPU writes the list (camera-relative); a compute pass
// cuts the view into 64-pixel tiles × 24 exponential depth slices and lists per cluster the lamps
// that reach it, so a pixel only walks those.
#include "phx/gpu/Resources.hpp"

#include <glm/glm.hpp>

#include <vector>

namespace ots {
using namespace phx;

struct Lamp {
    glm::vec3 position{0.0f}; // camera-relative
    f32 range = 10.0f;        // m: the light ends there (smoothly)
    glm::vec3 color{1.0f};    // radiant intensity, the sky model's units
    glm::vec3 direction{0.0f, 0.0f, 1.0f};
    f32 cosOuter = -2.0f, cosInner = -2.0f; // a spot light's cones (−2: a point light)
    bool shadows = false;                   // its light stops at what is between (ray queries)
    // A cluster of emitters sharing one shadow ray (headlights): two low ones `pairHalf` m to each
    // side of `position` and, if `top` > 0, one `top` m above it; `color` is their sum.
    f32 pairHalf = 0.0f, top = 0.0f;
};

class LightList {
public:
    static constexpr u32 kMaxLamps = 1024, kTile = 64, kSlices = 24, kPerCluster = 48;
    static constexpr f32 kNear = 0.5f, kFar = 3000.0f;
    LightList(phx::VulkanContext& ctx, phx::Bindless& bindless, u32 framesInFlight);
    ~LightList();
    LightList(const LightList&) = delete;
    LightList& operator=(const LightList&) = delete;

    std::vector<Lamp> lamps; // filled by the renderer each frame
    // Writes the lamps (slot: the frame in flight) for a render resolution; returns the header's
    // address for Frame.lights (0: none this frame).
    VkDeviceAddress prepare(u32 slot, VkExtent2D render);
    // Records the clustering (outside a render pass): camera axes, projection x / y scale.
    void record(VkCommandBuffer cmd, u32 slot, const glm::vec3& X, const glm::vec3& Y, const glm::vec3& Z, glm::vec2 projScale);

    // Its compute pipelines made again from the shader files (hot reload; the GPU idle).
    void reloadPipelines();

private:
    struct Frame {
        phx::Buffer host, clusters, indices;
        u32 clusterCount = 0;
        VkExtent2D extent{};
        bool active = false;
    };
    void ensureClusters(Frame& f, VkExtent2D render);
    phx::VulkanContext& ctx_;
    phx::Bindless& bindless_;
    std::vector<Frame> frames_;
    VkPipeline cull_ = VK_NULL_HANDLE;
};

} // namespace ots
