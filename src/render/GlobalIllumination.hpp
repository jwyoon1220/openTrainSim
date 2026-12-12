#pragma once
// Dynamic global illumination (docs/architecture.md "전역 조명"), in the manner of Lumen's
// hardware ray-traced mode, as cascaded irradiance probe volumes (DDGI) around the camera:
//
//  * three cascades of 32 × 12 × 32 probes, 2 m, 6 m and 18 m apart (64 m … 576 m across),
//    following the camera in whole cells (the storage wraps, probes that change cell start over);
//  * every frame the due probes (new ones at once, the rest every 4th / 8th / 16th frame by
//    cascade, those stuck inside geometry 8× less often) cast 64 rays each through RayScene's
//    TLAS (GITrace.comp): a hit is shaded by the sun or moon with a shadow ray, its emission, and
//    what the volumes held there last frame (so light bounces on, frame after frame); a miss sees
//    the sky;
//  * GIUpdate.comp folds the rays into each probe's irradiance and visibility (octahedral texels,
//    a running average) and marks probes stuck inside geometry;
//  * the scene's shading (MeshBody.glsl) takes its diffuse sky light from the volumes where they
//    cover it, and scales the sky's reflection by how much of the sky is really seen: tunnels,
//    platforms under a roof, cuttings, a lit wall's light on the track.
//
// Needs hardware ray queries; without them (or [render] gi = 0) the scene keeps the sky's light.
#include "phx/gpu/Resources.hpp"

#include <glm/glm.hpp>

#include <array>
#include <vector>

namespace ots {
using namespace phx;

class GlobalIllumination {
public:
    static constexpr u32 kCascades = 3, kRays = 64;
    static constexpr glm::uvec3 kDims{32, 12, 32};
    static constexpr std::array<f32, kCascades> kSpacing{2.0f, 6.0f, 18.0f};
    static constexpr std::array<u32, kCascades> kUpdateEvery{4, 8, 16};
    // `storageBase`: the first of kCascades × 2 rgba16f storage slots this uses.
    GlobalIllumination(phx::VulkanContext& ctx, phx::Bindless& bindless, u32 framesInFlight, u32 storageBase);
    ~GlobalIllumination();
    GlobalIllumination(const GlobalIllumination&) = delete;
    GlobalIllumination& operator=(const GlobalIllumination&) = delete;

    // This frame's volumes around the camera (slot: the frame in flight); returns their address
    // for GPUFrame::gi. `reset`: every probe starts over (a jump).
    VkDeviceAddress prepare(u32 slot, const glm::dvec3& camera, VkDeviceAddress tlas, VkDeviceAddress geometries, VkDeviceAddress vertices, VkDeviceAddress indices,
                            bool reset);
    // Records the scroll, the probe rays and the probe update (outside a render pass, after the
    // TLAS is built); afterwards the volumes are readable by fragment and compute shaders.
    void record(VkCommandBuffer cmd, u32 slot, VkDeviceAddress frame, VkDeviceAddress materials);

    void reloadPipelines();

private:
    struct Cascade {
        phx::Image irradiance, visibility;
        u32 irradianceSlot = 0, visibilitySlot = 0;
        phx::Buffer state, rays;
        glm::ivec3 base{0}, prevBase{0};
    };
    phx::VulkanContext& ctx_;
    phx::Bindless& bindless_;
    u32 storageBase_;
    std::array<Cascade, kCascades> cascades_;
    std::vector<phx::Buffer> volumes_; // GPUGIVolume per frame in flight
    phx::Buffer due_;                  // this frame's due probes: indirect dispatch + list (GIDueRef)
    VkPipeline scroll_ = VK_NULL_HANDLE, trace_ = VK_NULL_HANDLE, update_ = VK_NULL_HANDLE;
    bool fresh_ = true, reset_ = true;
    u64 frame_ = 0;
    u32 seed_ = 0x9E3779B9u;
};

} // namespace ots
