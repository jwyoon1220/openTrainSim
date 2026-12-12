#ifndef OTS_GI_GLSL
#define OTS_GI_GLSL
// Dynamic global illumination (src/render/GlobalIllumination.hpp): cascaded irradiance probe
// volumes around the camera, updated every frame by hardware ray queries (GITrace.comp,
// GIUpdate.comp). Each probe keeps its irradiance (octahedral, 6² texels + border) and the mean
// and mean square distance to what its rays hit (14² + border: visibility, so light does not leak
// through walls). A surface blends the 8 probes around it (trilinear × facing × Chebyshev
// visibility), the finest cascade that holds it fading into the next near its edge.
// Mirrors GPUGICascade / GPUGIVolume (src/render/GPUTypes.hpp).
#include "phx/Bindless.glsl"

struct GICascade {
    ivec4 baseRel;      // xyz: the volume's first cell − the camera's cell
    ivec4 baseWrap;     // xyz: first cell mod dims (the storage of that cell)
    ivec4 prevBaseWrap; // … last frame
    ivec4 baseDelta;    // xyz: first cell − last frame's (probes that changed cell start over)
    ivec4 camWrap;      // xyz: the camera's cell mod dims
    vec4 camFrac;       // xyz: camera − its cell's corner (m), w: probe spacing (m)
    uvec4 slots;        // sampled irradiance, sampled visibility, storage irradiance, storage visibility
    uint64_t state;     // uint per probe: bits 0..3 status (0 new, 1 active, 2 inside), 4..: updates
                        // (shading reads the irradiance alpha instead: 1 = active)
    uint64_t rays;      // uvec2 per ray: half rgb radiance, half distance (negative: a back face)
};
struct GIVolume {
    GICascade c[3];
    uvec4 dims;     // probes per cascade (x, y, z), w: rays per probe
    vec4 params;    // x: max hysteresis, y: cascades, z: frame, w: energy kept per bounce
    mat4 rotation;  // this frame's ray directions
    uvec4 update;   // per cascade: a probe is traced every n-th frame (new ones at once)
    uint64_t tlas, geometries, vertices, indices;
    uint64_t due;   // GIDueRef: this frame's due probes (GIScroll.comp writes, trace and update read)
};
layout(buffer_reference, scalar) readonly buffer GIVolumeRef { GIVolume v; };
// The probes due this frame, compacted: an indirect dispatch (x: count) and one entry per probe,
// probe | cascade << 16. Trace and update run one workgroup per entry, not one per probe.
layout(buffer_reference, scalar) buffer GIDueRef { uvec4 dispatch; uint e[]; };
layout(buffer_reference, scalar) buffer GIStateRef { uint s[]; };
layout(buffer_reference, scalar) buffer GIRayRef { uvec2 r[]; };

const uint GI_NEW = 0u, GI_ACTIVE = 1u, GI_INSIDE = 2u;
const int GI_ZWRAP = 8;        // atlas: probe tiles x + dims.x·(z mod 8), y + dims.y·(z / 8)
const int GI_IRR = 6, GI_VIS = 14;
// Radiance and irradiance are stored as shown: × the frame's exposure (half floats hold daylight
// and moonlight alike; a change of exposure is followed within the probes' running average).

vec2 giOctEncode(vec3 n) {
    n /= abs(n.x) + abs(n.y) + abs(n.z);
    vec2 e = n.xz;
    if (n.y < 0.0) e = (1.0 - abs(e.yx)) * vec2(e.x >= 0.0 ? 1.0 : -1.0, e.y >= 0.0 ? 1.0 : -1.0);
    return e;
}
vec3 giOctDecode(vec2 e) {
    vec3 n = vec3(e.x, 1.0 - abs(e.x) - abs(e.y), e.y);
    if (n.y < 0.0) n.xz = (1.0 - abs(n.zx)) * vec2(n.x >= 0.0 ? 1.0 : -1.0, n.z >= 0.0 ? 1.0 : -1.0);
    return normalize(n);
}
int giWrap(int x, int d) { return (x + 8 * d) % d; }
ivec3 giWrap3(ivec3 x, ivec3 d) { return ivec3(giWrap(x.x, d.x), giWrap(x.y, d.y), giWrap(x.z, d.z)); }
uint giProbeIndex(ivec3 s, ivec3 d) { return uint(s.x + d.x * (s.y + d.y * s.z)); }
ivec3 giProbeStorage(uint i, ivec3 d) { return ivec3(int(i) % d.x, (int(i) / d.x) % d.y, int(i) / (d.x * d.y)); }
ivec2 giTile(ivec3 s, ivec3 d) { return ivec2(s.x + d.x * (s.z % GI_ZWRAP), s.y + d.y * (s.z / GI_ZWRAP)); }
vec2 giAtlasSize(ivec3 d, int tile) { return vec2(d.x * GI_ZWRAP, d.y * (d.z / GI_ZWRAP)) * float(tile); }
// where the probe in storage s is (camera-relative) and the cell it holds (relative to the camera's)
ivec3 giProbeCell(GICascade c, ivec3 s, ivec3 d) { return c.baseRel.xyz + giWrap3(s - c.baseWrap.xyz, d); }
vec3 giProbePosition(GICascade c, ivec3 cell) { return vec3(cell) * c.camFrac.w - c.camFrac.xyz; }

// Whether a probe is traced this frame: new ones at once, the others every n-th frame, those
// inside geometry 8× less often (in case what enclosed them streams out).
bool giDue(uint state, uint probe, uint frame, uint n) {
    uint st = state & 15u;
    if (st == GI_NEW) return true;
    if (st == GI_INSIDE) n *= 8u;
    return (probe + frame) % n == 0u;
}

// Spherical Fibonacci directions (uniform), turned by this frame's rotation.
vec3 giRayDirection(mat3 rotation, uint count, uint i) {
    const float golden = 2.39996323;
    float n = float(count);
    float z = 1.0 - (2.0 * float(i) + 1.0) / n;
    float r = sqrt(max(1.0 - z * z, 0.0));
    float phi = golden * float(i);
    return normalize(rotation * vec3(r * cos(phi), z, r * sin(phi)));
}

// Irradiance at a camera-relative point with normal n seen from direction v (towards the
// viewer), in the scene's light (`exposure`: the frame's, the stored values are divided by it);
// w: how much the volume covers it (0: outside every cascade). Reads the volume's fields where
// they are (no copy of the whole block: shading runs this per fragment).
vec4 giIrradiance(uint64_t volume, vec3 p, vec3 n, vec3 v, float exposure) {
    GIVolumeRef ref = GIVolumeRef(volume);
    ivec3 d = ivec3(ref.v.dims.xyz);
    vec2 irrSize = giAtlasSize(d, GI_IRR + 2), visSize = giAtlasSize(d, GI_VIS + 2);
    vec3 sum = vec3(0.0);
    float covered = 0.0;
    int cascades = int(ref.v.params.y);
    for (int k = 0; k < cascades && covered < 0.999; ++k) {
        vec4 camFrac = ref.v.c[k].camFrac;
        float spacing = camFrac.w;
        vec3 pb = p + (n * 0.2 + v * 0.8) * (0.3 * spacing); // (off the surface, towards the viewer)
        vec3 g = (pb + camFrac.xyz) / spacing;               // in cells from the camera's cell
        vec3 lo = vec3(ref.v.c[k].baseRel.xyz), hi = lo + vec3(d - 1);
        vec3 e3 = min(g - lo, hi - g);
        float edge = min(min(e3.x, e3.y), e3.z);
        if (edge <= 0.0) continue;
        float fade = clamp(edge / (k == cascades - 1 ? 1.0 : 2.0), 0.0, 1.0); // the last cells fade into the next cascade
        ivec3 cell0 = ivec3(floor(g));
        vec3 alpha = g - vec3(cell0);
        ivec3 camWrap = ref.v.c[k].camWrap.xyz;
        uvec2 slots = ref.v.c[k].slots.xy;
        vec2 octN = giOctEncode(n) * 0.5 + 0.5;
        vec3 irr = vec3(0.0);
        float wsum = 0.0;
        for (int i = 0; i < 8; ++i) {
            ivec3 o = ivec3(i & 1, (i >> 1) & 1, (i >> 2) & 1);
            ivec3 cell = cell0 + o;
            ivec3 s = giWrap3(cell + camWrap, d);
            vec2 tile = vec2(giTile(s, d));
            // the irradiance first: its alpha says whether the probe is usable (active, traced)
            vec2 iuv = (tile * float(GI_IRR + 2) + 1.0 + octN * float(GI_IRR)) / irrSize;
            vec4 e = textureLod(gTextures[nonuniformEXT(slots.x)], iuv, 0.0);
            if (e.a < 0.5) continue;
            vec3 pp = vec3(cell) * spacing - camFrac.xyz;
            vec3 tri = mix(1.0 - alpha, alpha, vec3(o));
            vec3 toProbe = normalize(pp - p);
            float f = (dot(toProbe, n) + 1.0) * 0.5;
            float w = f * f + 0.2;
            // visibility: is the point nearer than what the probe's rays hit that way?
            vec3 fromProbe = pb - pp;
            float r = length(fromProbe);
            vec2 vuv = (tile * float(GI_VIS + 2) + 1.0 + (giOctEncode(fromProbe / max(r, 1e-4)) * 0.5 + 0.5) * float(GI_VIS)) / visSize;
            vec2 m = textureLod(gTextures[nonuniformEXT(slots.y)], vuv, 0.0).rg;
            if (r > m.x) {
                float var = abs(m.y - m.x * m.x);
                float cheb = var / (var + (r - m.x) * (r - m.x));
                w *= cheb * cheb * cheb;
            }
            w = max(w, 1e-6);
            if (w < 0.2) w *= w * w / 0.04; // tiny weights crushed (they would carry light through)
            w *= tri.x * tri.y * tri.z;
            irr += w * e.rgb;
            wsum += w;
        }
        if (wsum <= 1e-5) continue;
        float take = fade * (1.0 - covered);
        sum += irr / wsum * take;
        covered += take;
    }
    return vec4(covered > 0.0 ? sum / (covered * exposure) : vec3(0.0), covered);
}
#endif
