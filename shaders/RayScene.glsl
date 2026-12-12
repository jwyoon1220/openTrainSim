#ifndef OTS_RAYSCENE_GLSL
#define OTS_RAYSCENE_GLSL
// Hardware ray queries against the frame's TLAS (src/render/RayScene.hpp): what a hit is (its
// draw's record, triangle, material) and the alpha test of non-opaque geometry. Include after
// Common.glsl.
#extension GL_EXT_ray_query : require

struct RayGeometry { uint firstIndex; int vertexOffset; uint material; uint flags; };
layout(buffer_reference, scalar) readonly buffer RayGeometryRef { RayGeometry g[]; };
layout(buffer_reference, scalar) readonly buffer IndexWordRef { uint w[]; };
const uint RAY_DOUBLE_SIDED = 1u, RAY_ALPHA_TESTED = 2u;

struct RayHit {
    vec3 normal;   // the face's (camera-relative frame), facing the ray's origin
    vec2 uv;
    uint material;
    bool backFace; // a one-sided surface seen from behind
};

uint rayIndex(uint64_t indices, uint i) {
    uint w = IndexWordRef(indices).w[i >> 1];
    return (i & 1u) != 0u ? w >> 16 : w & 0xFFFFu;
}

// The record and triangle of the candidate or the committed intersection (the query functions
// want a constant for which).
RayGeometry rayGeometryOf(uint customIndex, uint geometryIndex, uint64_t geometries) { return RayGeometryRef(geometries).g[customIndex + geometryIndex]; }
void rayTriangle(RayGeometry g, uint primitive, uint64_t indices, uint64_t vertices, out Vertex a, out Vertex b, out Vertex c) {
    uint first = g.firstIndex + primitive * 3u;
    a = VertexRef(vertices).v[g.vertexOffset + int(rayIndex(indices, first))];
    b = VertexRef(vertices).v[g.vertexOffset + int(rayIndex(indices, first + 1u))];
    c = VertexRef(vertices).v[g.vertexOffset + int(rayIndex(indices, first + 2u))];
}

// Alpha of a candidate (alpha-tested / translucent geometry): its texture at a coarse level.
float rayCandidateAlpha(rayQueryEXT rq, uint64_t geometries, uint64_t indices, uint64_t vertices, uint64_t materials) {
    RayGeometry g = rayGeometryOf(uint(rayQueryGetIntersectionInstanceCustomIndexEXT(rq, false)), uint(rayQueryGetIntersectionGeometryIndexEXT(rq, false)), geometries);
    Material m = MaterialRef(materials).m[g.material];
    float alpha = unpackUnorm4x8(m.color).a;
    if ((m.flags & MAT_TEXTURED) == 0u) return alpha;
    Vertex a, b, c;
    rayTriangle(g, uint(rayQueryGetIntersectionPrimitiveIndexEXT(rq, false)), indices, vertices, a, b, c);
    vec2 bc = rayQueryGetIntersectionBarycentricsEXT(rq, false);
    vec2 uv = a.uv * (1.0 - bc.x - bc.y) + b.uv * bc.x + c.uv * bc.y;
    return alpha * textureLod(gTextures[nonuniformEXT(m.texture)], uv, 2.0).a;
}

// Traces to the nearest surface, alpha-tested ones counted where their alpha is ≥ 0.5 (a
// statement: ray query objects cannot be passed out of functions).
#define RAY_TRACE(rq, tlas, origin, dir, tMin, tMax, geometries, indices, vertices, materials)                                                       \
    rayQueryInitializeEXT(rq, accelerationStructureEXT(tlas), gl_RayFlagsNoneEXT, 0xFFu, origin, tMin, dir, tMax);                              \
    while (rayQueryProceedEXT(rq))                                                                                                               \
        if (rayQueryGetIntersectionTypeEXT(rq, false) == gl_RayQueryCandidateIntersectionTriangleEXT &&                                          \
            rayCandidateAlpha(rq, geometries, indices, vertices, materials) >= 0.5)                                                              \
            rayQueryConfirmIntersectionEXT(rq);

// Anything between (shadow rays: every surface counts as opaque).
bool rayOccluded(uint64_t tlas, vec3 origin, vec3 dir, float tMin, float tMax) {
    rayQueryEXT rq;
    rayQueryInitializeEXT(rq, accelerationStructureEXT(tlas), gl_RayFlagsTerminateOnFirstHitEXT | gl_RayFlagsOpaqueEXT, 0xFFu, origin, tMin, dir, tMax);
    while (rayQueryProceedEXT(rq)) {
    }
    return rayQueryGetIntersectionTypeEXT(rq, true) != gl_RayQueryCommittedIntersectionNoneEXT;
}

// The committed hit.
RayHit rayHit(rayQueryEXT rq, vec3 dir, uint64_t geometries, uint64_t indices, uint64_t vertices) {
    RayGeometry g = rayGeometryOf(uint(rayQueryGetIntersectionInstanceCustomIndexEXT(rq, true)), uint(rayQueryGetIntersectionGeometryIndexEXT(rq, true)), geometries);
    Vertex a, b, c;
    rayTriangle(g, uint(rayQueryGetIntersectionPrimitiveIndexEXT(rq, true)), indices, vertices, a, b, c);
    vec2 bc = rayQueryGetIntersectionBarycentricsEXT(rq, true);
    float w0 = 1.0 - bc.x - bc.y;
    RayHit h;
    h.uv = a.uv * w0 + b.uv * bc.x + c.uv * bc.y;
    mat4x3 toWorld = rayQueryGetIntersectionObjectToWorldEXT(rq, true);
    // the face's own normal (vertex normals of some content are zero or flipped: light is low
    // frequency, flat faces do), facing the ray
    vec3 n = mat3(toWorld) * cross(b.pos - a.pos, c.pos - a.pos);
    float len = length(n);
    n = len > 1e-12 ? n / len : -dir;
    if (dot(n, dir) > 0.0) n = -n;
    h.normal = n;
    h.material = g.material;
    h.backFace = (g.flags & RAY_DOUBLE_SIDED) == 0u && !rayQueryGetIntersectionFrontFaceEXT(rq, true);
    return h;
}
#endif
