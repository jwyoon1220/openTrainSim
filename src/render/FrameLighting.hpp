#pragma once
// Everything that lights and colours the scene (docs/architecture.md "렌더러 구조"): the sun and
// moon from the date, time and place (the physical sky) or the route's own light, the sun's
// shadow cascades, fog, the openBVE background image, the weather (wet surfaces follow the rain
// over minutes), and the lamps (headlights, the world's signal lamps). Its output is the
// frame's constants, GPUFrame, which every shader reads.
#include "render/FrameView.hpp"
#include "render/RenderSettings.hpp"

#include "phx/render/ShadowCascades.hpp"

#include <array>
#include <functional>
#include <span>

namespace ots {

class Simulation;
class SkyEnvironment;
class LightList;
class RenderTargets;
struct RenderPath;
namespace world {
class WorldScene;
}

class FrameLighting {
public:
    static constexpr u32 kCascades = 4;

    FrameLighting(TextureCache& textures, SkyEnvironment& sky, LightList& lamps) : textures_(textures), sky_(sky), lamps_(lamps) {}
    void setWorld(world::WorldScene* world, std::function<int(u32)> aspect) { world_ = world, worldAspect_ = std::move(aspect); }

    // The sun and moon (every 2 simulated seconds) and this view's shadow cascades (the atlas
    // made when shadows are on and the sun is up).
    void update(const Simulation& sim, const FrameView& view, const RenderSettings& settings, RenderTargets& targets);
    [[nodiscard]] std::span<const ShadowCascade> cascades() const { return std::span(cascades_).first(cascadeCount_); }
    [[nodiscard]] bool physicalSky() const { return physical_; }
    // the scene target's clear colour: the route's fog colour
    [[nodiscard]] glm::vec3 clearColor() const { return clear_; }

    // The frame's constants; writes the lamps of frame slot `slot`.
    GPUFrame constants(const Simulation& sim, const FrameView& view, const RenderSettings& settings, const RenderTargets& targets, u32 slot,
                       double frameSeconds);
    // The sky's light on the GPU, when the sun or moon moved (or the weather changed).
    void recordSky(VkCommandBuffer cmd, const RenderSettings& settings);

private:
    void gatherLamps(const Simulation& sim, const FrameView& view);
    void updateBackground(const Simulation& sim, const FrameView& view);

    TextureCache& textures_;
    SkyEnvironment& sky_;
    LightList& lamps_;
    world::WorldScene* world_ = nullptr;
    std::function<int(u32)> worldAspect_;
    // sky
    bool physical_ = false;
    SkyPositions skyPos_;
    SkyLighting skyLight_;
    double skyTime_ = -1e9; // sim.time of the last update
    TextureId starMap_ = kNone, milkyWayMap_ = kNone, cloudNoise_ = kNone, cloudVolume_ = kNone;
    bool skyMapsRequested_ = false;
    // shadows
    std::array<ShadowCascade, kCascades> cascades_;
    u32 cascadeCount_ = 0;
    // fog, background, weather
    glm::vec3 clear_{0.0f};
    int backgroundIndex_ = -2;
    TextureId background_ = kNone;
    f32 wetness_ = 0.0f;
    // clouds: the field's drift with the wind (m), the coverage easing towards the weather's
    glm::dvec2 precipDrift_{0.0};
    glm::dvec2 cloudDrift_{0.0};
    f32 cloudCover_ = -1.0f;
    double cloudTime_ = -1.0;
    void cloudConstants(GPUFrame& fr, const Simulation& sim, const FrameView& view, const Weather& w, double frameSeconds);
};

} // namespace ots
