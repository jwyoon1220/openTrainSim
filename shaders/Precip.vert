#version 460
// Rain and snow (docs/architecture.md "날씨"): particles in a 40 m box around the camera, made in
// the shader from gl_VertexIndex (no buffers), held to the world (the box wraps with the camera's
// position), falling at their speed with a little wind; rain as streaks along their fall, snow as
// small flakes facing the camera. As many show as the amount asks for (pc.cascade: the most).
#include "Common.glsl"
layout(location = 0) out vec2 vUv;
layout(location = 1) flat out float vSnow;
layout(location = 2) out float vFade;

const float kBox = 40.0;

void main() {
    Frame fr = FrameRef(pc.frame).f;
    uint id = uint(gl_VertexIndex) / 6u, corner = uint(gl_VertexIndex) % 6u;
    float rain = fr.precipitation.w, snowAmt = fr.weather.z;
    bool snow = snowAmt > rain;
    float amount = max(rain, snowAmt);
    if (float(id) >= amount * float(pc.cascade)) { gl_Position = vec4(0.0, 0.0, -1.0, 1.0); return; } // not this many
    vec3 h = fract(sin(vec3(float(id) * 12.9898, float(id) * 78.233, float(id) * 37.719)) * 43758.5453);
    float t = fr.misc.z;
    float fall = snow ? 1.1 : 8.5;
    vec3 wind = snow ? vec3(sin(t * 0.7 + h.x * 6.28) * 0.4, 0.0, cos(t * 0.5 + h.z * 6.28) * 0.3) : vec3(0.8, 0.0, 0.3);
    vec3 q = h * kBox + (wind - vec3(0.0, fall, 0.0)) * t;
    vec3 rel = mod(q - fr.precipitation.xyz, kBox) - 0.5 * kBox; // camera-relative, world-locked
    float dist = length(rel);
    vec3 v = normalize(wind - vec3(0.0, fall, 0.0));
    vec3 toCam = -rel / max(dist, 1e-3);
    vec2 c = vec2(corner == 1u || corner == 2u || corner == 4u ? 1.0 : -1.0, corner == 2u || corner == 4u || corner == 5u ? 1.0 : -1.0);
    vec3 p;
    if (snow) {
        vec3 right = normalize(cross(vec3(0.0, 1.0, 0.0), toCam) + 1e-5), up = cross(toCam, right);
        float s = 0.012 + 0.012 * h.y;
        p = rel + (right * c.x + up * c.y) * s;
    } else {
        vec3 side = normalize(cross(v, toCam) + 1e-5) * (0.0015 + 0.0006 * dist);
        float len = 0.35 + 0.25 * h.y;
        p = rel + side * c.x + v * (c.y * 0.5 * len);
    }
    vUv = c * 0.5 + 0.5;
    vSnow = snow ? 1.0 : 0.0;
    float near = float(pc.pad); // nearer than this: inside what the eye is in (the cab)
    vFade = smoothstep(0.5 * kBox, 0.3 * kBox, dist) * smoothstep(near + 0.3, near + 1.2, dist); // soft at the box's edge and near the eye
    gl_Position = fr.viewProj * vec4(p, 1.0);
}
