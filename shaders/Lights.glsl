#ifndef OTS_LIGHTS_GLSL
#define OTS_LIGHTS_GLSL
// This frame's lamps (src/render/LightList.hpp): point and spot lights, camera-relative, in the
// sky model's units. Clustered: the view is cut into tiles × depth slices (LightCull.comp), each
// listing the lamps that reach it; a pixel walks only its cluster's list.
struct Lamp {
    vec4 position;  // xyz camera-relative, w: range (m; the light ends there smoothly)
    vec4 color;     // rgb: intensity (radiant intensity, sky units), w: unused
    vec4 direction; // xyz: spot axis, w: cos outer cone (−2: a point light)
    vec4 params;    // x: cos inner cone
};
struct LightHeader {
    uint count, tilesX, tilesY, slices;
    float tileSize, zNear, zLogScale, pad;
    uint64_t clusters; // per cluster: (first index, count) into `indices`
    uint64_t indices;
};
layout(buffer_reference, scalar) readonly buffer LightHeaderRef { LightHeader h; Lamp lamps[]; };
layout(buffer_reference, scalar) readonly buffer ClusterRef { uvec2 c[]; };
layout(buffer_reference, scalar) readonly buffer IndexRef { uint i[]; };

const float kPiL = 3.14159265;
float dGGXL(float nh, float a) { float a2 = a * a, d = nh * nh * (a2 - 1.0) + 1.0; return a2 / (kPiL * d * d); }
float vSmithL(float nv, float nl, float a) {
    float a2 = a * a;
    return 0.5 / max(nl * sqrt(nv * nv * (1.0 - a2) + a2) + nv * sqrt(nl * nl * (1.0 - a2) + a2), 1e-5);
}

vec3 lampLight(Frame fr, vec3 p, vec3 n, vec3 v, vec3 albedo, vec3 f0, float a, float nv) {
    if (fr.lights == 0ul) return vec3(0.0);
    LightHeaderRef lr = LightHeaderRef(fr.lights);
    LightHeader h = lr.h;
    if (h.count == 0u) return vec3(0.0);
    // the cluster of this pixel
    uvec2 tile = min(uvec2(gl_FragCoord.xy / h.tileSize), uvec2(h.tilesX - 1u, h.tilesY - 1u));
    float depth = max((fr.viewProjNoJitter * vec4(p, 1.0)).w, h.zNear); // view depth (clip w)
    uint slice = min(uint(max(log(depth / h.zNear) * h.zLogScale, 0.0)), h.slices - 1u);
    uvec2 range = ClusterRef(h.clusters).c[(slice * h.tilesY + tile.y) * h.tilesX + tile.x];
    vec3 sum = vec3(0.0);
    for (uint k = 0u; k < range.y; ++k) {
        Lamp L = lr.lamps[IndexRef(h.indices).i[range.x + k]];
        vec3 d = L.position.xyz - p;
        float d2 = dot(d, d);
        float r = L.position.w;
        if (d2 >= r * r) continue;
        vec3 l = d * inversesqrt(d2);
        float nl = dot(n, l);
        if (nl <= 0.0) continue;
        float fall = 1.0 / max(d2, 0.01);
        float w = clamp(1.0 - pow(d2 / (r * r), 2.0), 0.0, 1.0);
        fall *= w * w;
        if (L.direction.w > -1.5) fall *= smoothstep(L.direction.w, L.params.x, dot(-l, L.direction.xyz));
        vec3 hv = normalize(l + v);
        float nh = max(dot(n, hv), 0.0), vh = max(dot(v, hv), 0.0);
        vec3 F = f0 + (1.0 - f0) * pow(1.0 - vh, 5.0);
        sum += ((1.0 - F) * albedo / kPiL + dGGXL(nh, a) * vSmithL(nv, nl, a) * F) * L.color.rgb * (fall * nl);
    }
    return sum;
}
#endif
