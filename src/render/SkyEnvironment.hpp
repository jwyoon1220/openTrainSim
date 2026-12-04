#pragma once
// The sky's light on the scene, made on the GPU from the physical sky model (shaders/Sky.glsl):
//  * an octahedral environment map (128², rgba16f), level 0 the sky's radiance, levels 1..5
//    prefiltered for GGX roughness 0.2 .. 1 (specular reflection, shaders/EnvFilter.comp);
//  * its irradiance as 9 spherical-harmonic radiance coefficients (diffuse sky light, EnvSH.comp);
//  * the sun's and moon's irradiance through the atmosphere (the directional lights).
// Made again when the sun or moon has moved (a few times a minute of simulated time), in a few
// hundred microseconds of GPU time; nothing of it runs on the CPU.
#include "phx/gpu/Resources.hpp"

#include <glm/glm.hpp>

#include <array>

namespace ots {
using namespace phx;

class SkyEnvironment {
public:
    static constexpr u32 kSize = 128, kLevels = 6;
    // `storageBase`: the first of kLevels storage-image slots this uses.
    SkyEnvironment(phx::VulkanContext& ctx, phx::Bindless& bindless, u32 storageBase);
    ~SkyEnvironment();
    SkyEnvironment(const SkyEnvironment&) = delete;
    SkyEnvironment& operator=(const SkyEnvironment&) = delete;

    // Records the update when the sky changed enough (or `force`): sun / moon directions
    // (towards them, y up) and the moon's lit fraction. Outside a render pass.
    void update(VkCommandBuffer cmd, const glm::vec3& sun, const glm::vec3& moon, f32 moonLit, f32 cloudCover = 0.0f, bool force = false);
    [[nodiscard]] u32 firstSlot() const { return slots_[0]; } // sampled; the levels follow
    [[nodiscard]] VkDeviceAddress light() const { return light_.address; }
    [[nodiscard]] bool ready() const { return made_; }
    // The last values the GPU wrote (sky SH, sun and moon irradiance, exposure): for the log.
    [[nodiscard]] std::array<glm::vec4, 11> readLight() const;

    // Its compute pipelines made again from the shader files (hot reload; the GPU idle).
    void reloadPipelines();

private:
    phx::VulkanContext& ctx_;
    phx::Bindless& bindless_;
    std::array<phx::Image, kLevels> levels_;
    std::array<u32, kLevels> slots_{};
    u32 storageBase_;
    phx::Buffer light_;
    VkPipeline sky_ = VK_NULL_HANDLE, filter_ = VK_NULL_HANDLE, sh_ = VK_NULL_HANDLE;
    glm::vec3 lastSun_{0.0f}, lastMoon_{0.0f};
    f32 lastCloud_ = -1.0f;
    bool made_ = false, fresh_ = true;
};

} // namespace ots
