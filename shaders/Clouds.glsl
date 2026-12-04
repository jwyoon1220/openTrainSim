#ifndef OTS_CLOUDS_GLSL
#define OTS_CLOUDS_GLSL
// Clouds (docs/architecture.md "구름"): one layer on the curved Earth, `base`..`base + thickness`
// above the ground, fixed in the world (Frame.cloudOffset: the camera's place in the field, which
// repeats every kPeriod m; the wind moves the field). Its density:
//
//   coverage map (8 km)   where the weather's coverage is, give or take (fronts, gaps)
//   shape (2 km, 3D)      cumulus heaps: value-noise fbm, flat bottoms, rounded tops
//   detail (300 m, 3D)    eroded edges
//   stratus               with a high coverage the heaps flatten into an even sheet
//
// The sky pass marches it (cloudsMarch); surfaces take its shadow (cloudShadow).
#include "Env.glsl"

const float kCloudPeriod = 65536.0;  // m (src/render/GPUTypes.hpp)
const float kCloudEarthR = 6371000.0;

// The noise is a tileable texture (src/render/FrameLighting: written once into the user cache):
// R heaps, G detail, B a second heap pattern (layered against R through the height), A the
// coverage map. Its repeats are divisors of kCloudPeriod, so the field has no seam.
vec4 cloudTex(Frame fr, vec2 uv, float lod) { return textureLod(gTextures[nonuniformEXT(uint(fr.skyMaps.w))], uv, lod); }

// The weather's coverage here (the 32 km map moves it around the asked-for value).
float cloudCoverage(Frame fr, vec2 xz) {
    float c = fr.clouds.z;
    if (c <= 0.0) return 0.0;
    float map = cloudTex(fr, xz / 32768.0, 0.0).a;
    return clamp(c + (map - 0.5) * 0.8 * (1.0 - c * c), 0.0, 1.0);
}

// Density at a point: `xz` in the field (m), `h` 0..1 through the layer; `shapeOut` the heap
// noise there (0..1, it also shades the cloud). `lod` the texture's mip for the distance.
float cloudDensityShape(Frame fr, vec2 xz, float h, float coverage, bool detail, float lod, out float shapeOut) {
    shapeOut = 0.5;
    if (h <= 0.0 || h >= 1.0 || coverage <= 0.01) return 0.0;
    float stratus = fr.cloudOffset.w;
    // heaps: where the noise exceeds the coverage's threshold there is cloud, and the more it
    // does the taller the heap (its top follows the smooth noise: rounded domes on flat
    // bottoms); an even sheet when it is overcast
    vec4 a = cloudTex(fr, xz / 8192.0 + vec2(0.0040, 0.0022) * h, lod);
    vec4 b = cloudTex(fr, xz / 4096.0 - vec2(0.0060, 0.0110) * h, lod + 0.5);
    float shape = a.r * 0.65 + b.b * 0.35;
    shapeOut = shape;
    float excess = shape - (1.0 - coverage) * (1.0 - 0.6 * stratus) * 0.8;
    if (excess <= 0.0) return 0.0;
    // the heap's top from a coarser mip of the same noise: smooth, without the creases of its
    // billowed octaves (they made spires)
    vec4 as = cloudTex(fr, xz / 8192.0 + vec2(0.0040, 0.0022) * h, lod + 2.5), bs = cloudTex(fr, xz / 4096.0 - vec2(0.0060, 0.0110) * h, lod + 3.0);
    float excessSmooth = as.r * 0.65 + bs.b * 0.35 - (1.0 - coverage) * (1.0 - 0.6 * stratus) * 0.8;
    float topH = mix(clamp(excessSmooth * 3.6 + 0.08, 0.0, 1.0), 0.85, stratus); // this heap's top (0..1 of the layer)
    float body = smoothstep(0.0, 0.12, topH - h) * smoothstep(0.0, mix(0.05, 0.2, stratus), h);
    float gain = mix(2.6, 0.9, stratus); // an even sheet keeps the heaps' variation: it must not saturate
    float d = clamp(excess / max(coverage, 0.15) * gain, 0.0, 1.0) * body;
    if (detail && d > 0.0) d = clamp(d - (1.0 - d) * 0.5 * cloudTex(fr, xz / 2048.0 + vec2(0.0, 0.03) * h, lod + 1.0).g, 0.0, 1.0);
    return d * (0.02 + 0.03 * fr.clouds.w); // extinction (1/m)
}
float cloudDensity(Frame fr, vec2 xz, float h, float coverage, bool detail) {
    float shape;
    return cloudDensityShape(fr, xz, h, coverage, detail, 0.0, shape);
}

// Distance along a ray from the camera (height `cam` above sea level ≈ ground) to the sphere
// `r` above the ground; negative when it does not cross it.
float cloudShell(float cam, vec3 dir, float r) {
    float R = kCloudEarthR, o = R + cam;
    float b = o * dir.y, c = o * o - (R + r) * (R + r);
    float disc = b * b - c;
    if (disc < 0.0) return -1.0;
    float s = sqrt(disc);
    if (c < 0.0) return -b + s; // inside the shell (under the clouds): the far crossing
    return -b - s >= 0.0 ? -b - s : -1.0;
}

float cloudPhase(float cosTheta) { // forward-scattering lobe for the silver lining, a weak back lobe
    float g1 = 0.65, g2 = -0.25;
    float a = (1.0 - g1 * g1) / pow(1.0 + g1 * g1 - 2.0 * g1 * cosTheta, 1.5);
    float b = (1.0 - g2 * g2) / pow(1.0 + g2 * g2 - 2.0 * g2 * cosTheta, 1.5);
    return mix(b, a, 0.75) / (4.0 * 3.14159265);
}

// Marches the layer along `dir` (camera at the field's origin): radiance scattered towards the
// eye (`sunE` the sun's irradiance, `ambient` the sky's above the cloud) and the transmittance.
// `jitter` 0..1 staggers the steps per pixel. `sky` is the horizon haze far clouds fade into.
void cloudsMarch(Frame fr, vec3 dir, vec3 sun, vec3 sunE, vec3 ambient, vec3 sky, float jitter, out vec3 scattered, out float transmittance) {
    scattered = vec3(0.0);
    transmittance = 1.0;
    float base = fr.clouds.x, top = fr.clouds.x + fr.clouds.y, cam = fr.cloudOffset.z;
    if (fr.clouds.z <= 0.0 || dir.y < -0.05) return;
    // the slab between the two shells (from below; the camera is under the clouds)
    float t0 = cloudShell(cam, dir, base), t1 = cloudShell(cam, dir, top);
    if (t0 < 0.0 || t1 < 0.0) return;
    t1 = min(t1, t0 + 12000.0);
    if (t0 > 60000.0) return;
    // steps by the length through the layer (~100 m each, 16..32)
    int steps = int(clamp((t1 - t0) / 100.0, 16.0, 32.0));
    float dt = (t1 - t0) / float(steps);
    float cosSun = dot(dir, sun);
    float phase = cloudPhase(cosSun);
    // the coverage changes over kilometres: taken where the ray enters and leaves the layer
    float covIn = cloudCoverage(fr, fr.cloudOffset.xy + dir.xz * t0), covOut = cloudCoverage(fr, fr.cloudOffset.xy + dir.xz * t1);
    if (max(covIn, covOut) <= 0.01) return;
    float t = t0 + dt * jitter;
    for (int i = 0; i < steps && transmittance > 0.03; ++i, t += dt) {
        vec3 p = dir * t;
        float alt = cam + p.y + t * t / (2.0 * kCloudEarthR); // height above the ground, the Earth curving away
        float h = (alt - base) / fr.clouds.y;
        vec2 xz = fr.cloudOffset.xy + p.xz;
        float cov = mix(covIn, covOut, (float(i) + jitter) / float(steps));
        float shape;
        float lod = max(0.0, log2(t * 0.0012 / 32.0)); // the pixel's footprint against a texel of the heap pattern (32 m)
        float sigma = cloudDensityShape(fr, xz, h, cov, true, lod, shape);
        if (sigma <= 0.0) continue;
        // the light reaching this point: the sun through the cloud above it (2 steps), the sky
        // from above, darker lower in the cloud and where it is thicker
        float qs;
        vec3 q1 = p + sun * 120.0, q2 = p + sun * 450.0;
        float od = cloudDensityShape(fr, fr.cloudOffset.xy + q1.xz, (cam + q1.y - base) / fr.clouds.y, cov, false, lod + 1.0, qs) * 160.0 +
                   cloudDensityShape(fr, fr.cloudOffset.xy + q2.xz, (cam + q2.y - base) / fr.clouds.y, cov, false, lod + 1.5, qs) * 520.0;
        float beer = exp(-od), powder = 1.0 - exp(-2.0 * od - 0.1);
        vec3 lit = sunE * phase * beer * mix(1.0, powder, 0.5) * 6.0 + ambient * (0.35 + 0.65 * h) * (0.35 + 1.3 * shape) * (1.0 - 0.7 * fr.clouds.w);
        float stepT = exp(-sigma * dt);
        scattered += transmittance * lit * (1.0 - stepT); // energy-conserving integration (∫ σ T L ≈ L (1 − T))
        transmittance *= stepT;
    }
    // far clouds fade into the horizon haze
    float haze = 1.0 - exp(-t0 / 22000.0);
    scattered = mix(scattered, sky * (1.0 - transmittance), haze);
}

// The sun's transmittance through the clouds above a surface point (camera-relative `pos`),
// for its shadow: the coverage and shape where the sun's ray meets the middle of the layer.
float cloudShadow(Frame fr, vec3 pos, vec3 sun) {
    if (fr.clouds.z <= 0.0 || sun.y <= 0.02) return 1.0;
    float od = 0.0;
    for (int k = 0; k < 3; ++k) {
        float h = (0.2 + 0.3 * float(k));
        float up = fr.clouds.x + h * fr.clouds.y - (fr.cloudOffset.z + pos.y);
        vec2 xz = fr.cloudOffset.xy + pos.xz + sun.xz / sun.y * up;
        od += cloudDensity(fr, xz, h, cloudCoverage(fr, xz), false) * fr.clouds.y * 0.34;
    }
    return mix(1.0, exp(-od), 0.92);
}
#endif
