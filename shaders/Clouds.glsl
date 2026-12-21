#ifndef OTS_CLOUDS_GLSL
#define OTS_CLOUDS_GLSL
// Clouds (docs/architecture.md "구름"): one layer on the curved Earth, `base`..`base + thickness`
// above the ground, fixed in the world (Frame.cloudOffset: the camera's place in the field, which
// repeats every kPeriod m; the wind moves the field). Its density:
//
//   coverage map (32 km)  where the weather's coverage is, give or take (fronts, gaps)
//   cells (8 km, 2D)      where the cumulus heaps stand and how tall
//   body (6 km, 3D)       Perlin-Worley: the heaps' billowed volume, flat bases, domed tops
//   edges (1.1 km, 3D)    Worley fbm erosion: wisps at the base, cauliflower higher up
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

// The 3D noise (src/render/FrameLighting cloudVolumeFile): 64³ voxels, tileable, as an atlas of
// 8 × 8 slices of 66² texels (a wrapped border each). `p` in periods (1 = the whole volume).
vec4 cloudVol(Frame fr, vec3 p) {
    vec3 q = fract(p) * 64.0;
    float z = q.z - 0.5, z0 = floor(z), f = z - z0;
    int s0 = int(mod(z0, 64.0)), s1 = int(mod(z0 + 1.0, 64.0));
    uint slot = uint(fr.cloudVolume.x);
    vec2 uv0 = (vec2(float(s0 % 8), float(s0 / 8)) * 66.0 + 1.0 + q.xy) / 528.0;
    vec2 uv1 = (vec2(float(s1 % 8), float(s1 / 8)) * 66.0 + 1.0 + q.xy) / 528.0;
    return mix(textureLod(gTextures[nonuniformEXT(slot)], uv0, 0.0), textureLod(gTextures[nonuniformEXT(slot)], uv1, 0.0), f);
}
float cloudRemap(float v, float a, float b, float c, float d) { return c + (v - a) / max(b - a, 1e-4) * (d - c); }

// Density at a point: `xz` in the field (m), `h` 0..1 through the layer; the base also sets the
// shading (0 edge … 1 core). `lod` > 0 far away: the erosion fades.
//  * where: the coverage (the weather, moved around by its 32 km map) against a 2D cell pattern
//    (8 km): cumulus cells, the taller where the pattern is stronger
//  * body: Perlin-Worley in 3D (6 km period), cut by the cell's height profile — a flat base,
//    rounded towers narrowing to their tops (a cumulus' dome)
//  * edges: Worley fbm (1.1 km, three octaves) eats into the body: wispy at the base, billowed
//    (cauliflower) higher up
//  * overcast: the cells merge into an even sheet (stratus)
float cloudBase(Frame fr, vec2 xz, float h, float coverage) {
    if (h <= 0.0 || h >= 1.0 || coverage <= 0.01 || fr.cloudVolume.x <= 0.0) return 0.0;
    float stratus = fr.cloudOffset.w;
    // (a dither of a few 8-bit levels on the noise: its steps, stretched by the thresholds below,
    // drew contour bands across wide, even cloud)
    float dither = fract(sin(dot(floor(vec3(xz.x, h * 512.0, xz.y) * 0.25), vec3(12.9898, 78.233, 37.719))) * 43758.5453) - 0.5;
    vec4 cells = cloudTex(fr, xz / 8192.0, 1.0);
    float cell = cells.r * 0.65 + cells.b * 0.35 + dither * 0.012;
    float top = mix(clamp(0.25 + cell * 0.95, 0.2, 1.0), 0.8, stratus);
    float profile = smoothstep(0.0, 0.06, h) * (1.0 - smoothstep(top * 0.55, top, h));
    profile *= mix(1.0, 1.0 - 0.35 * h, 1.0 - stratus);
    if (profile <= 0.0) return 0.0;
    vec3 p = vec3(xz.x, h * fr.clouds.y, xz.y);
    float body = cloudVol(fr, p / 6144.0 + vec3(0.0, 0.0, 0.11)).r;
    float where = clamp(cell * 0.55 + body * 0.45 + dither * 0.008, 0.0, 1.0);
    // the sky's share covered: the noise's values crowd round the middle, so the threshold comes
    // down faster than the coverage goes up (fair 0.25: scattered heaps, cloudy 0.5: most of it)
    float threshold = 0.76 - 0.46 * pow(coverage, 0.8);
    float base = clamp(cloudRemap(where, threshold, threshold + 0.3, 0.0, 1.0), 0.0, 1.0) * profile;
    base = mix(base, clamp(coverage * profile * (0.6 + 0.4 * body), 0.0, 1.0), stratus * 0.85);
    return base;
}

// Reuse the coarse sample when the march needs erosion at the same position.
float cloudExtinction(Frame fr, vec2 xz, float h, float base, bool detail, float lod) {
    if (base <= 0.0) return 0.0;
    float d = base;
    if (detail) {
        float stratus = fr.cloudOffset.w;
        vec3 p = vec3(xz.x, h * fr.clouds.y, xz.y);
        vec4 e = cloudVol(fr, p / 1152.0 + vec3(0.0, 0.0, 0.37) + vec3(0.03, 0.0, 0.02) * h);
        float hf = e.g * 0.625 + e.b * 0.25 + e.a * 0.125;
        hf = mix(hf, 1.0 - hf, clamp(h * 3.0, 0.0, 1.0));
        float k = 0.42 * exp2(-lod * 0.7) * (1.0 - 0.6 * stratus);
        d = clamp(cloudRemap(base, hf * k, 1.0, 0.0, 1.0), 0.0, 1.0);
    }
    return d * (0.035 + 0.03 * fr.clouds.w); // extinction (1/m)
}
float cloudDensity(Frame fr, vec2 xz, float h, float coverage, bool detail) {
    return cloudExtinction(fr, xz, h, cloudBase(fr, xz, h, coverage), detail, 0.0);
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

// Henyey-Greenstein
float cloudHG(float c, float g) { return (1.0 - g * g) / (4.0 * 3.14159265 * pow(1.0 + g * g - 2.0 * g * c, 1.5)); }

// Marches the layer along `dir` (camera at the field's origin): radiance scattered towards the
// eye (`sunE` the sun's irradiance, `ambient` the sky's above the cloud) and the transmittance.
// `jitter` 0..1 staggers the steps per pixel. `sky` is the horizon haze far clouds fade into.
//  * steps: up to 56, a longer stride through empty air (a cheap test without the edge noise)
//  * the sun: four samples towards it (growing apart) give the optical depth above; the light is
//    three multiple-scattering octaves (Wrenninge: each half as strong, half as deep, half as
//    forward) with a forward / back phase: the silver lining, the lit side's glow
//  * the sky: from above, weaker deep inside and at the base, plus the lit ground's bounce below
void cloudsMarch(Frame fr, vec3 dir, vec3 sun, vec3 sunE, vec3 ambient, vec3 sky, float jitter, out vec3 scattered, out float transmittance) {
    scattered = vec3(0.0);
    transmittance = 1.0;
    float base = fr.clouds.x, top = fr.clouds.x + fr.clouds.y, cam = fr.cloudOffset.z;
    if (fr.clouds.z <= 0.0 || dir.y < -0.05 || fr.cloudVolume.x <= 0.0) return;
    float t0 = cloudShell(cam, dir, base), t1 = cloudShell(cam, dir, top);
    if (t0 < 0.0 || t1 < 0.0) return;
    t1 = min(t1, t0 + 14000.0);
    if (t0 > 70000.0) return;
    float covIn = cloudCoverage(fr, fr.cloudOffset.xy + dir.xz * t0), covOut = cloudCoverage(fr, fr.cloudOffset.xy + dir.xz * t1);
    if (max(covIn, covOut) <= 0.01) return;
    const int kSteps = 56;
    float span = t1 - t0, dtBase = span / 40.0;
    float cosSun = dot(dir, sun);
    vec3 phaseOct = vec3(mix(cloudHG(cosSun, -0.2), cloudHG(cosSun, 0.75), 0.7), mix(cloudHG(cosSun, -0.1), cloudHG(cosSun, 0.375), 0.7), cloudHG(cosSun, 0.19));
    vec3 ground = vec3(0.32, 0.30, 0.27) * max(sun.y, 0.0) * sunE * 0.08;
    float t = t0 + dtBase * jitter;
    int empty = 0;
    for (int i = 0; i < kSteps && t < t1 && transmittance > 0.01; ++i) {
        vec3 p = dir * t;
        float alt = cam + p.y + t * t / (2.0 * kCloudEarthR);
        float h = (alt - base) / fr.clouds.y;
        vec2 xz = fr.cloudOffset.xy + p.xz;
        float cov = mix(covIn, covOut, (t - t0) / span);
        float lod = max(0.0, log2(t / 3000.0));
        float coarse = cloudBase(fr, xz, h, cov);
        if (coarse <= 0.0) {
            t += dtBase * (empty > 2 ? 2.0 : 1.0);
            ++empty;
            continue;
        }
        if (empty > 2) { // back into the edge strode over
            t -= dtBase;
            empty = 0;
            continue;
        }
        empty = 0;
        float dt = dtBase * 0.5;
        float shape = clamp(coarse * 2.5, 0.0, 1.0);
        float sigma = cloudExtinction(fr, xz, h, coarse, true, lod);
        if (sigma > 0.0) {
            float od = 0.0, ls = 40.0, along = 0.0;
            for (int k = 0; k < 4; ++k) {
                along += ls;
                vec3 q = p + sun * along;
                vec2 qxz = fr.cloudOffset.xy + q.xz;
                float qh = (cam + q.y - base) / fr.clouds.y;
                od += cloudExtinction(fr, qxz, qh, cloudBase(fr, qxz, qh, cov), k < 2, lod + float(k) * 0.5) * ls;
                ls *= 2.4;
            }
            vec3 sunLit = sunE * (exp(-od) * phaseOct.x + 0.5 * exp(-od * 0.5) * phaseOct.y + 0.25 * exp(-od * 0.25) * phaseOct.z);
            sunLit *= mix(1.0, 1.0 - exp(-sigma * 80.0), 0.2) * 7.0;
            vec3 amb = ambient * mix(0.55, 1.1, smoothstep(0.0, 0.8, h)) * mix(1.0, 0.75, shape) * (1.0 - 0.7 * fr.clouds.w) + ground * (1.0 - h);
            float stepT = exp(-sigma * dt);
            scattered += transmittance * (sunLit + amb) * (1.0 - stepT);
            transmittance *= stepT;
        }
        t += dt;
    }
    float haze = 1.0 - exp(-t0 / 26000.0);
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
