#pragma once
// One frame's view as every renderer module sees it (docs/architecture.md "렌더러 구조"): the
// camera, its projections (with and without the temporal jitter), the view volume and what is
// remembered from the frame before. A plain value, made once per frame by FrameView::make and
// passed down; nothing in it changes while the frame is built.
#include "render/GPUTypes.hpp" // u64, f32 (phx types)
#include "util/ThreadPool.hpp"

#include <glm/glm.hpp>
#include "phx/gpu/VK.hpp" // VkExtent2D

#include <array>

namespace ots {

struct CameraState;

inline constexpr f32 kNearPlane = 0.05f; // reverse-Z: infinite far plane

// What the next frame needs from this one (motion vectors, temporal AA, occlusion).
struct ViewHistory {
    bool valid = false;  // a previous frame exists (and the camera did not jump since)
    bool reset = true;   // temporal history must be dropped (new configuration)
    glm::dvec3 camera{0.0}, origin{0.0};
    glm::mat4 viewProj{1.0f}, proj{1.0f};
    glm::mat3 view{1.0f};
};

struct FrameView {
    // camera (world, double precision); everything drawn is relative to `camera`
    glm::dvec3 camera{0.0};
    glm::dvec3 X{1, 0, 0}, Y{0, 1, 0}, Z{0, 0, 1};
    f32 fovY = 0.87f, aspect = 1.0f;
    double trackPosition = 0.0;
    bool interior = true;
    // projections: reverse-Z, infinite; `…J` carries the temporal jitter (render pixels)
    glm::mat4 proj{1.0f}, projJ{1.0f}, viewProj{1.0f}, viewProjJ{1.0f};
    glm::mat3 view{1.0f};
    glm::vec2 jitter{0.0f};
    VkExtent2D render{}, display{};
    // the view volume: frustum planes (camera-relative), distance, the Earth's curvature
    std::array<glm::vec4, 5> planes{};
    f32 viewDistance = 1500.0f, curvature = 0.0f;
    // the previous frame
    ViewHistory prev;
    glm::dvec3 origin{0.0}; // where the current run of frames started (frame generation)
    bool reset = true; // temporal history dropped this frame (jump, new configuration)
    u64 frame = 0;

    // Builds the frame's view; a camera jump (> 50 m) invalidates `history`.
    static FrameView make(const CameraState& cam, VkExtent2D render, VkExtent2D display, bool temporal, ViewHistory& history, f32 viewDistance,
                          f32 curvature, u64 frame);

    // how far the camera moved since the previous frame (0 without one): the motion of static
    // geometry in camera-relative space, as Common.glsl expects it
    [[nodiscard]] glm::dvec3 cameraMotion() const { return prev.valid ? camera - prev.camera : glm::dvec3(0.0); }
    // A sphere (world) inside the view volume, where the vertex shader draws it (curvature).
    [[nodiscard]] bool visible(const glm::dvec3& centre, f32 radius) const;
    // Streaming priority of something at `pos` not loaded yet: by distance, one level lower
    // outside the frustum.
    [[nodiscard]] JobPriority priority(const glm::dvec3& pos) const;
};

// The history after drawing `v`.
inline void advance(ViewHistory& h, const FrameView& v) {
    h = {true, false, v.camera, v.origin, v.viewProj, v.proj, v.view};
}

} // namespace ots
