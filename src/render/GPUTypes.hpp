#pragma once
// Structures shared with the shaders (shaders/Common.glsl), scalar layout.
#include "phx/core/Types.hpp"

#include <glm/glm.hpp>

#include <array>

namespace ots {
using namespace phx;

// 24 bytes: position, octahedral normal (2×snorm16), uv.
struct GPUVertex {
    f32 px, py, pz;
    u32 normal;
    f32 u, v;
};
static_assert(sizeof(GPUVertex) == 24);

// Camera-relative 3×4 transform (rows) + per-instance parameters.
struct GPUInstance {
    glm::vec4 row0, row1, row2;
    glm::vec4 params; // xy: texture shift (in [0, 1)), z: brightness, w: 1 = sample repeating (shifted)
    glm::vec4 prev;   // xyz: previous camera-relative position − current (motion vectors)
};
static_assert(sizeof(GPUInstance) == 80);

// GPUMaterial::flags bits (shaders/Common.glsl reads the same values)
inline constexpr u32 kMatTextured = 1u << 0;
inline constexpr u32 kMatAlphaTest = 1u << 1;
inline constexpr u32 kMatBlend = 1u << 2;
inline constexpr u32 kMatAdditive = 1u << 3;
inline constexpr u32 kMatGlowShift = 16; // bits 16..31: glow half distance (m)

inline constexpr u32 kMatNormalMap = 1u << 4;
inline constexpr u32 kMatOrmMap = 1u << 5;

struct GPUMaterial {
    u32 texture;   // bindless slot (0 = white fallback), sRGB: linear light
    u32 color;     // RGBA8, display-encoded (the shader decodes it)
    u32 emissive;  // RGB8 display-encoded, A: strength × 16 (0..15.9)
    u32 flags;
    u32 normal;    // bindless slot of the normal map (kMatNormalMap)
    u32 orm;       // occlusion / roughness / metallic (kMatOrmMap)
    u32 pbr;       // unorm8: roughness, metallic, normal scale / 4, unused
    u32 pad;
};
static_assert(sizeof(GPUMaterial) == 32);

struct GPUFrame {
    glm::mat4 viewProj;     // camera at the origin (instances are camera-relative), jittered
    glm::mat4 viewProjNoJitter;
    glm::mat4 prevViewProj; // previous frame, unjittered, relative to the previous camera
    glm::vec4 lightDir;     // xyz: towards the light
    glm::vec4 ambient;      // rgb
    glm::vec4 diffuse;      // rgb
    glm::vec4 fog;          // start, end, enabled, alpha-to-coverage (1) / discard (0)
    glm::vec4 fogColor;
    glm::vec4 background;   // radius, y0, y1, repetitions
    glm::vec4 misc;         // x: background texture slot, y: background alpha, z: time, w: mip bias
    std::array<glm::mat4, 4> shadow;        // camera-relative → shadow clip, per cascade
    std::array<glm::vec4, 4> shadowCascade; // x: texel world size, y: far split
    glm::vec4 shadowParams;      // x: cascades (0 = off), y: atlas texels, z: atlas slot, w: strength
    glm::vec4 lighting;          // x: hemisphere ambient 0..1, y: sun specular
    glm::vec4 post;              // x: bloom, y: saturation, z: contrast, w: vignette
    // physical sky (Sky.glsl)
    glm::mat4 invViewProj;         // clip → camera-relative world (jittered, matches viewProj)
    glm::mat4 equatorialFromWorld; // world direction → J2000 equatorial (upper 3×3)
    glm::vec4 sunDir;              // xyz: towards the sun, w: moon lit fraction
    glm::vec4 moonDir;             // xyz: towards the moon
    glm::vec4 sky;                 // x: 1 = physical sky, y: exposure, z: star brightness, w: Milky Way (Gaia) brightness
    glm::vec4 skyMaps;             // x: star map slot, y: Gaia map slot, z: star map HDR scale
    glm::vec4 fogSun;              // physical sky: horizon (fog) colour towards the sun; fogColor = away
    glm::vec4 cameraMotion;        // xyz: previous camera − current (static geometry's motion vectors)
    // lighting (shaders/MeshBody.glsl, Env.glsl): scene-referred, then × exposure
    glm::vec4 env;                 // x: environment map's first slot, y: its levels, z: exposure, w: 1 = the physical sky's light
    glm::vec4 routeSun;            // without the physical sky: the route's light as irradiance (rgb)
    glm::vec4 routeAmbient;        // … and its ambient as irradiance (rgb)
    glm::vec4 weather;             // x: cloud cover 0..1, y: wetness 0..1, z: snow 0..1, w: fog density (1/m)
    glm::vec4 precipitation;       // xyz: camera minus particle drift modulo the particle box (m), w: rain 0..1
    u64 envLight;                  // EnvLight* (sky SH, sun and moon irradiance)
    u64 lights;                    // LightList* (this frame's lamps, shaders/Lights.glsl), 0: none
    // clouds (shaders/Clouds.glsl, render/FrameLighting)
    glm::vec4 clouds;              // x: base (m), y: thickness (m), z: coverage 0..1, w: darkness 0..1 (rain clouds)
    glm::vec4 cloudOffset;         // xy: the camera's place in the cloud field (m, wraps every kCloudPeriod), z: camera height (m), w: stratus 0..1
    // global illumination and ray queries (render/GlobalIllumination, render/RayScene)
    u64 gi;                        // GPUGIVolume*, 0: no volumes (the sky's light alone)
    u64 tlas;                      // this frame's TLAS, 0: no ray queries (lamp shadows)
    u64 exposure;                  // GPUExposure* (render/Exposure): the eye's adaptation to the scene, 0: none
    u64 rayGeometries;             // RayScene's hit records (with tlas)
    glm::vec2 precipWind;          // horizontal velocity near the ground (m/s)
    glm::vec2 cloudVolume;         // x: the clouds' 3D noise atlas slot (shaders/Clouds.glsl), 0: none yet
};

// The GI volumes of a frame (shaders/GI.glsl).
struct GPUGICascade {
    glm::ivec4 baseRel, baseWrap, prevBaseWrap, baseDelta, camWrap;
    glm::vec4 camFrac;  // xyz: camera − its cell's corner, w: spacing
    glm::uvec4 slots;   // sampled irradiance / visibility, storage irradiance / visibility
    u64 state, rays;
};
static_assert(sizeof(GPUGICascade) == 128);
struct GPUGIVolume {
    std::array<GPUGICascade, 3> c;
    glm::uvec4 dims;    // probes per cascade, w: rays per probe
    glm::vec4 params;   // x: max hysteresis, y: cascades, z: frame, w: energy per bounce
    glm::mat4 rotation;
    glm::uvec4 update;  // per cascade: every n-th frame
    u64 tlas, geometries, vertices, indices;
    u64 due;            // the due probes, compacted (indirect dispatch + list)
};

// The eye's adaptation (shaders/Exposure.comp → Tonemap.frag).
struct GPUExposure {
    f32 scale;     // × the scene (1: as the sky's exposure says)
    f32 luminance; // the scene's mean (log average, exposed)
    f32 target;    // the scale it eases towards
    f32 pad;
};
inline constexpr double kCloudPeriod = 65536.0; // the cloud field repeats (shaders/Clouds.glsl)

// ---------------------------------------------------------------- the GPU-driven scene
// (render/GPUScene, shaders/Cull.comp). Static placements stay in a device-local pool; each frame
// the cull pass turns the visible ones into indirect draws. Every draw (static or dynamic) reads
// its instance through a GPUDrawInstance at gl_InstanceIndex.

// A static placement: local → batch origin (rotation rows, translation in w).
struct GPUSceneInstance {
    glm::vec4 row0, row1, row2;
    u32 object;       // ObjectId
    u32 lod;          // ObjectId drawn beyond lodDistance (~0: none)
    f32 lodDistance;  // m
    f32 maxDistance;  // drawn only nearer than this (detail objects); 0: the view distance
    u32 flags;        // kSceneCaster
    f32 brightness;
    u32 pad0, pad1;
};
static_assert(sizeof(GPUSceneInstance) == 80);
inline constexpr u32 kSceneCaster = 1u;

// A batch of placements sharing an origin (a route block, a world partition), this frame.
struct GPUSceneBatch {
    u32 first, count; // its range of the instance pool
    u32 prefix;       // instances of the batches before it (the cull thread's lookup)
    u32 pad;
    glm::vec4 offset; // xyz: origin − camera (camera-relative), w: 0
};
static_assert(sizeof(GPUSceneBatch) == 32);

// What a drawable object is: its draws and its bounding sphere (object space).
struct GPUObjectEntry {
    u32 firstDraw, drawCount, pad0, pad1;
    glm::vec4 sphere;
};
static_assert(sizeof(GPUObjectEntry) == 32);

// One draw of an object: index range and material. flags: bit 0 double sided, bits 1–2 the
// alpha mode (kDrawOpaque, kDrawBlend, kDrawAdditive).
// lodFirst / lodCount / lodError: the automatic LOD levels (count 0: none; error in metres),
// coarser with each level (MeshCache::simplify).
inline constexpr u32 kLodLevels = 4;
struct GPUDrawRecord {
    u32 indexCount, firstIndex;
    i32 vertexOffset;
    u32 material, flags;
    u32 lodFirst[kLodLevels], lodCount[kLodLevels];
    f32 lodError[kLodLevels];
};
static_assert(sizeof(GPUDrawRecord) == 20 + 12 * kLodLevels);
inline constexpr u32 kDrawDoubleSided = 1u, kDrawOpaque = 0u << 1, kDrawBlend = 1u << 1, kDrawAdditive = 2u << 1, kDrawModeMask = 3u << 1;

// gl_InstanceIndex → this: which instance (bit 31: a dynamic one, GPUInstance in the frame
// buffer; else a GPUSceneInstance of batch `batch`) with which material.
struct GPUDrawInstance {
    u32 instance, material, batch;
};
static_assert(sizeof(GPUDrawInstance) == 12);
inline constexpr u32 kDynamicInstance = 1u << 31;

// The cull pass's view of the frame (camera-relative).
struct GPUCullFrame {
    std::array<glm::vec4, 5> planes;
    glm::vec4 params;                       // x: view distance, y: curvature k, z: cascades, w: instances in all batches
    std::array<glm::vec4, 4> cascadeCenter; // xyz, w: radius
    std::array<glm::vec4, 4> cascadeX, cascadeY, cascadeZ;
    u32 batches, bucketCapacity, blendCapacity, backfaceCulling;
    // occlusion: the last frame's depth pyramid (render/HiZ) and that frame's matrix
    glm::mat4 prevViewProj;                 // unjittered, relative to that frame's camera
    glm::vec4 cameraMotion;                 // xyz: this camera − that one
    glm::vec4 hiz;                          // x: pyramid slot, y, z: its size, w: levels (0: no occlusion test)
    glm::vec4 lod;                          // x: pixels per metre at 1 m, y: the error allowed (px), z: × for shadow casters, w: smallest drawn radius (px)
};

// Indirect draw buckets (Cull.comp writes them, the passes draw them).
enum class DrawBucket : u32 { Opaque, OpaqueDouble, Blend, BlendSorted, Shadow0, Shadow1, Shadow2, Shadow3, Count };

struct PushConstants {
    u64 frame;         // GPUFrame*
    u64 vertices;      // GPUVertex*
    u64 instances;     // GPUInstance* (dynamic, this frame)
    u64 materials;     // GPUMaterial*
    u64 drawInstances; // GPUDrawInstance*
    u64 scene;         // GPUSceneInstance*
    u64 batches;       // GPUSceneBatch*
    u32 cascade;       // shadow pass
    u32 pad;
};
static_assert(sizeof(PushConstants) == 64);

inline u32 packOctNormal(glm::vec3 n) {
    const float l1 = std::abs(n.x) + std::abs(n.y) + std::abs(n.z);
    if (l1 <= 0.0f) return 0;
    n /= l1;
    glm::vec2 e(n.x, n.y);
    if (n.z < 0.0f) {
        e = glm::vec2((1.0f - std::abs(n.y)) * (n.x >= 0.0f ? 1.0f : -1.0f), (1.0f - std::abs(n.x)) * (n.y >= 0.0f ? 1.0f : -1.0f));
    }
    auto q = [](float f) { return u32(i32(std::round(glm::clamp(f, -1.0f, 1.0f) * 32767.0f)) & 0xFFFF); };
    return q(e.x) | (q(e.y) << 16);
}

} // namespace ots
