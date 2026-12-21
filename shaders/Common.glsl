#ifndef OTS_COMMON_GLSL
#define OTS_COMMON_GLSL
// Mirrors src/render/GPUTypes.hpp (scalar layout).
#include "phx/Bindless.glsl"
#include "Env.glsl"

struct Vertex { vec3 pos; uint normal; vec2 uv; };
struct Instance { vec4 row0; vec4 row1; vec4 row2; vec4 params; vec4 prev; };
struct Material { uint texture; uint color; uint emissive; uint flags; uint normal; uint orm; uint pbr; uint pad; };
struct Frame {
    mat4 viewProj;         // jittered
    mat4 viewProjNoJitter;
    mat4 prevViewProj;     // previous frame (unjittered), previous-camera-relative
    vec4 lightDir;
    vec4 ambient;
    vec4 diffuse;
    vec4 fog;        // start, end, enabled, alpha-to-coverage
    vec4 fogColor;
    vec4 background; // radius, y0, y1, repetitions
    vec4 misc;       // background slot, background alpha, time, mip bias
    mat4 shadow[4];      // camera-relative → shadow clip, per cascade
    vec4 shadowCascade[4]; // x: texel world size, y: far split
    vec4 shadowParams;   // x: cascades (0 = off), y: atlas texel count, z: atlas slot, w: strength
    vec4 lighting;       // x: hemisphere ambient, y: sun specular, z: unused, w: unused
    vec4 post;           // x: bloom, y: saturation, z: contrast, w: vignette
    mat4 invViewProj;          // clip → camera-relative world
    mat4 equatorialFromWorld;  // world direction → J2000 equatorial (3×3)
    vec4 sunDir;               // xyz: towards the sun, w: moon lit fraction
    vec4 moonDir;
    vec4 sky;                  // x: physical sky on, y: exposure, z: stars, w: Milky Way (Gaia)
    vec4 skyMaps;              // x: star map slot, y: Gaia slot, z: star map HDR scale
    vec4 fogSun;               // physical sky: horizon (fog) colour towards the sun; fogColor = away
    vec4 cameraMotion;         // xyz: previous camera − current
    vec4 env;                  // x: environment map slot, y: levels, z: exposure, w: physical sky light
    vec4 routeSun;
    vec4 routeAmbient;
    vec4 weather;              // x: cloud cover, y: wetness, z: snow, w: fog density (1/m)
    vec4 precipitation;        // xyz: camera minus particle drift modulo the particle box, w: rain
    uint64_t envLight;
    uint64_t lights;
    vec4 clouds;               // x: base (m), y: thickness, z: coverage, w: darkness
    vec4 cloudOffset;          // xy: camera in the cloud field (m, wrapped), z: camera height, w: stratus
    uint64_t gi;               // GIVolume* (GI.glsl), 0: none
    uint64_t tlas;             // this frame's TLAS (RayScene.glsl), 0: no ray queries
    uint64_t exposure;         // Exposure* (the eye's adaptation), 0: none
    uint64_t rayGeometries;    // the TLAS's hit records
    vec2 precipWind;           // horizontal velocity near the ground (m/s)
    vec2 cloudVolume;          // x: the clouds' 3D noise atlas slot (Clouds.glsl), 0: none yet
};
// the GPU-driven scene (src/render/GPUTypes.hpp)
struct SceneInstance { vec4 row0; vec4 row1; vec4 row2; uint object; uint lod; float lodDistance; float maxDistance; uint flags; float brightness; uint pad0; uint pad1; };
struct SceneBatch { uint first; uint count; uint prefix; uint pad; vec4 offset; };
struct DrawInstance { uint instance; uint material; uint batch; };
const uint DYNAMIC_INSTANCE = 0x80000000u;
layout(buffer_reference, scalar) readonly buffer FrameRef { Frame f; };
layout(buffer_reference, scalar) readonly buffer VertexRef { Vertex v[]; };
layout(buffer_reference, scalar) readonly buffer InstanceRef { Instance i[]; };
layout(buffer_reference, scalar) readonly buffer MaterialRef { Material m[]; };
layout(buffer_reference, scalar) readonly buffer SceneInstanceRef { SceneInstance i[]; };
layout(buffer_reference, scalar) readonly buffer SceneBatchRef { SceneBatch b[]; };
layout(buffer_reference, scalar) readonly buffer DrawInstanceRef { DrawInstance d[]; };

#ifndef OTS_OWN_PUSH
layout(push_constant, scalar) uniform Push {
    uint64_t frame;
    uint64_t vertices;
    uint64_t instances;     // dynamic instances (this frame)
    uint64_t materials;
    uint64_t drawInstances; // gl_InstanceIndex → DrawInstance
    uint64_t scene;         // static instances (the GPU scene)
    uint64_t batches;       // their batches this frame
    uint cascade;           // shadow pass (rain: the most particles)
    uint pad;               // rain: no particles nearer than this (m)
} pc;

// The instance a draw is for, as a camera-relative 3×4 transform with its per-instance
// parameters (texture shift, brightness, repeat) and motion (previous − current position).
struct DrawnInstance { vec4 row0; vec4 row1; vec4 row2; vec4 params; vec3 prev; uint material; };
DrawnInstance drawnInstance(uint index, Frame fr) {
    DrawInstance d = DrawInstanceRef(pc.drawInstances).d[index];
    DrawnInstance o;
    o.material = d.material;
    if ((d.instance & DYNAMIC_INSTANCE) != 0u) {
        Instance inst = InstanceRef(pc.instances).i[d.instance & ~DYNAMIC_INSTANCE];
        o.row0 = inst.row0, o.row1 = inst.row1, o.row2 = inst.row2, o.params = inst.params, o.prev = inst.prev.xyz;
    } else {
        SceneInstance s = SceneInstanceRef(pc.scene).i[d.instance];
        vec3 off = SceneBatchRef(pc.batches).b[d.batch].offset.xyz;
        o.row0 = vec4(s.row0.xyz, s.row0.w + off.x), o.row1 = vec4(s.row1.xyz, s.row1.w + off.y), o.row2 = vec4(s.row2.xyz, s.row2.w + off.z);
        o.params = vec4(0.0, 0.0, s.brightness, 0.0);
        o.prev = fr.cameraMotion.xyz; // static: only the camera moved
    }
    return o;
}

#endif

const uint MAT_TEXTURED = 1u;
const uint MAT_ALPHATEST = 2u;
const uint MAT_BLEND = 4u;
const uint MAT_ADDITIVE = 8u;
const uint MAT_NORMALMAP = 16u;
const uint MAT_ORMMAP = 32u;

// The Earth's curvature: a camera-relative position sinks by k·d² (k = Frame.lighting.z,
// 0 = flat), d its horizontal distance (Renderer::curvatureDrop).
vec3 curved(vec3 p, float k) { return vec3(p.x, p.y - k * dot(p.xz, p.xz), p.z); }

vec3 octDecode(uint packed) {
    vec2 e = unpackSnorm2x16(packed);
    vec3 n = vec3(e, 1.0 - abs(e.x) - abs(e.y));
    if (n.z < 0.0) n.xy = (1.0 - abs(n.yx)) * vec2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
    float l = length(n);
    return l > 0.0 ? n / l : vec3(0, 1, 0);
}
// Sun shadow (1 lit, 0 shadowed) at a camera-relative position with geometric normal n.
// Cascades live in a 2×2 atlas; 3×3 bilinear PCF (16 texel fetches).
float sunShadow(Frame fr, vec3 pos, vec3 n, float ndl) {
    int cascades = int(fr.shadowParams.x);
    if (cascades == 0) return 1.0;
    float size = fr.shadowParams.y;
    uint slot = uint(fr.shadowParams.z);
    float visibility = 0.0, remaining = 1.0;
    for (int k = 0; k < cascades; ++k) {
        // normal offset grows at grazing angles
        vec3 p = pos + n * fr.shadowCascade[k].x * (1.5 + 2.0 * (1.0 - ndl));
        vec4 c = fr.shadow[k] * vec4(p, 1.0);
        float margin = 4.0 / (0.5 * size);
        if (any(greaterThan(abs(c.xy), vec2(1.0 - margin))) || c.z < 0.0 || c.z > 1.0) continue;
        vec2 uv = (c.xy * 0.5 + 0.5 + vec2(k & 1, k >> 1)) * 0.5;
        vec2 t = uv * size - 0.5;
        ivec2 b = ivec2(floor(t)) - 1;
        vec2 f = fract(t);
        float z = c.z - 0.0005 * fr.shadowCascade[k].x;
        float s[16];
        for (int j = 0; j < 4; ++j)
            for (int i = 0; i < 4; ++i)
                s[j * 4 + i] = z <= texelFetch(gTextures[nonuniformEXT(slot)], b + ivec2(i, j), 0).r ? 1.0 : 0.0;
        float sum = 0.0;
        for (int j = 0; j < 3; ++j)
            for (int i = 0; i < 3; ++i)
                sum += mix(mix(s[j * 4 + i], s[j * 4 + i + 1], f.x), mix(s[(j + 1) * 4 + i], s[(j + 1) * 4 + i + 1], f.x), f.y);
        float lit = sum / 9.0;
        // fade out towards the end of the shadowed range
        if (k == cascades - 1) lit = mix(lit, 1.0, smoothstep(0.85, 1.0, length(pos) / fr.shadowCascade[k].y));
        // Cross-fade only in the outer strip of each tile, inside the PCF guard.
        float edge = max(abs(c.x), abs(c.y));
        float blend = smoothstep(0.90, 1.0 - margin, edge);
        visibility += remaining * (1.0 - blend) * lit;
        remaining *= blend;
        if (remaining == 0.0) break;
    }
    return mix(1.0, visibility + remaining, fr.shadowParams.w);
}

// Motion vector (previous − current) in UV units from unjittered clip positions.
vec2 motionUv(vec4 cur, vec4 prev) { return (prev.xy / prev.w - cur.xy / cur.w) * 0.5; }
#endif
