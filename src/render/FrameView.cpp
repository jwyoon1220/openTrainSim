#include "render/FrameView.hpp"

#include "render/Renderer.hpp"
#include "phx/render/AntiAliasing.hpp"

#include <cmath>

namespace ots {

FrameView FrameView::make(const CameraState& cam, VkExtent2D render, VkExtent2D display, bool temporal, ViewHistory& history, f32 viewDistance,
                          f32 curvature, u64 frame) {
    FrameView v;
    v.camera = cam.position;
    v.X = cam.X, v.Y = cam.Y, v.Z = cam.Z;
    v.fovY = cam.fovY;
    v.trackPosition = cam.trackPosition;
    v.interior = cam.interior;
    v.render = render, v.display = display;
    v.viewDistance = viewDistance, v.curvature = curvature;
    v.frame = frame;
    v.origin = history.valid ? history.origin : cam.position;

    // projection: reverse-Z with an infinite far plane, then the temporal jitter (samples land
    // at pixel centre + jitter)
    v.aspect = f32(display.width) / f32(std::max(1u, display.height));
    const f32 fy = 1.0f / std::tan(0.5f * cam.fovY);
    v.proj = glm::mat4(0.0f);
    v.proj[0][0] = fy / v.aspect;
    v.proj[1][1] = -fy;
    v.proj[2][3] = 1.0f;
    v.proj[3][2] = kNearPlane;
    v.jitter = temporal ? phx::jitterHalton(frame, render, display) : glm::vec2(0.0f);
    v.projJ = v.proj;
    v.projJ[2][0] = 2.0f * v.jitter.x / f32(render.width);
    v.projJ[2][1] = 2.0f * v.jitter.y / f32(render.height);
    v.view = glm::transpose(glm::mat3(glm::vec3(cam.X), glm::vec3(cam.Y), glm::vec3(cam.Z)));
    v.viewProj = v.proj * glm::mat4(v.view);
    v.viewProjJ = v.projJ * glm::mat4(v.view);

    // frustum planes (Gribb–Hartmann), normalised
    std::array<glm::vec4, 4> row;
    for (int i = 0; i < 4; ++i) row[i] = glm::vec4(v.viewProj[0][i], v.viewProj[1][i], v.viewProj[2][i], v.viewProj[3][i]);
    v.planes = {row[3] + row[0], row[3] - row[0], row[3] + row[1], row[3] - row[1], row[3] - row[2]};
    for (glm::vec4& p : v.planes) p /= glm::length(glm::vec3(p));

    // history is useless after a jump (camera switch, teleport): no motion vectors across it
    const bool jump = history.valid && glm::length(cam.position - history.camera) > 50.0;
    v.reset = history.reset || !history.valid || jump;
    if (jump) history.valid = false;
    v.prev = history;
    return v;
}

bool FrameView::visible(const glm::dvec3& centre, f32 radius) const {
    glm::vec3 c(centre - camera);
    c.y -= curvature * (c.x * c.x + c.z * c.z);
    const f32 r = std::max(radius, 0.5f);
    if (glm::length(c) - r > viewDistance) return false;
    for (const glm::vec4& p : planes)
        if (glm::dot(glm::vec3(p), c) + p.w < -r) return false;
    return true;
}

JobPriority FrameView::priority(const glm::dvec3& pos) const {
    const double d = glm::length(pos - camera);
    const JobPriority p = d < 300.0 ? JobPriority::Near : d < viewDistance ? JobPriority::View : JobPriority::Ahead;
    return visible(pos, 30.0f) ? p : lessUrgent(p);
}

} // namespace ots
