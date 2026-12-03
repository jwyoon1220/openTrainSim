#version 460
// Sun shadow map: depth of opaque / alpha-tested geometry, one cascade per pass (pc.cascade).
#include "Common.glsl"
layout(location = 0) out vec2 vUv;
layout(location = 1) flat out float vRepeat;

void main() {
    Vertex v = VertexRef(pc.vertices).v[gl_VertexIndex];
    Instance inst = InstanceRef(pc.instances).i[gl_InstanceIndex];
    vec4 p = vec4(v.pos, 1.0);
    Frame fr = FrameRef(pc.frame).f;
    vec3 world = curved(vec3(dot(inst.row0, p), dot(inst.row1, p), dot(inst.row2, p)), fr.lighting.z);
    vUv = v.uv + inst.params.xy;
    vRepeat = inst.params.w;
    gl_Position = fr.shadow[pc.cascade] * vec4(world, 1.0);
}
