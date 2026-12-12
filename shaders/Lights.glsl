#ifndef OTS_LIGHTS_GLSL
#define OTS_LIGHTS_GLSL
// This frame's lamps (src/render/LightList.hpp): point and spot lights, camera-relative, in the
// sky model's units. Clustered: the view is cut into tiles × depth slices (LightCull.comp), each
// listing the lamps that reach it; a pixel walks only its cluster's list.
struct Lamp {
    vec4 position;  // xyz camera-relative, w: range (m; the light ends there smoothly)
    vec4 color;     // rgb: intensity (radiant intensity, sky units), w: emitter pair half-spacing (m; 0: one emitter)
    vec4 direction; // xyz: spot axis, w: cos outer cone (−2: a point light)
    vec4 params;    // x: cos inner cone, y: 1 = casts shadows (ray queries), z: height of a third emitter above (m; 0: none)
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
        // its emitters: one, or a low pair (and one high) around the position, sharing the intensity
        float pairHalf = L.color.w, top = L.params.z;
        vec3 side = pairHalf > 0.0 ? normalize(cross(vec3(0.0, 1.0, 0.0), L.direction.xyz)) * pairHalf : vec3(0.0);
        int count = pairHalf > 0.0 ? (top > 0.0 ? 3 : 2) : 1;
        vec3 color = L.color.rgb / float(count);
        vec3 lit = vec3(0.0);
        for (int e = 0; e < count; ++e) {
            vec3 pe = L.position.xyz + (count == 1 ? vec3(0.0) : e == 0 ? -side : e == 1 ? side : vec3(0.0, top, 0.0));
            vec3 de = pe - p;
            float de2 = dot(de, de);
            vec3 l = de * inversesqrt(max(de2, 1e-8));
            float nl = dot(n, l);
            if (nl <= 0.0) continue;
            float fall = 1.0 / max(de2, 0.01);
            float w = clamp(1.0 - pow(de2 / (r * r), 2.0), 0.0, 1.0);
            fall *= w * w;
            if (L.direction.w > -1.5) fall *= smoothstep(L.direction.w, L.params.x, dot(-l, L.direction.xyz));
            if (fall <= 0.0) continue;
            vec3 hv = normalize(l + v);
            float nh = max(dot(n, hv), 0.0), vh = max(dot(v, hv), 0.0);
            vec3 F = f0 + (1.0 - f0) * pow(1.0 - vh, 5.0);
            lit += ((1.0 - F) * albedo / kPiL + dGGXL(nh, a) * vSmithL(nv, nl, a) * F) * color * (fall * nl);
        }
        if (all(equal(lit, vec3(0.0)))) continue;
#ifdef RAY_QUERY
        // shadowed lamps: anything between (RayScene.glsl) — one ray to the lamp's centre for all its emitters
        if (L.params.y > 0.5 && fr.tlas != 0ul && rayOccluded(fr.tlas, p + n * 0.03, d * inversesqrt(d2), 0.0, sqrt(d2) - 0.3)) continue;
#endif
        sum += lit;
    }
    return sum;
}
#endif
