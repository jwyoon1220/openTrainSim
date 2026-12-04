#version 460
// Sun shadow map: depth of opaque / alpha-tested geometry, one cascade per pass (pc.cascade).
#include "Common.glsl"
layout(location = 0) out vec2 vUv;
layout(location = 1) flat out float vRepeat;
layout(location = 2) flat out uint vMaterial;

void main() {
    Frame fr = FrameRef(pc.frame).f;
    Vertex v = VertexRef(pc.vertices).v[gl_VertexIndex];
    DrawnInstance inst = drawnInstance(gl_InstanceIndex, fr);
    vec4 p = vec4(v.pos, 1.0);
    vec3 world = curved(vec3(dot(inst.row0, p), dot(inst.row1, p), dot(inst.row2, p)), fr.lighting.z);
    vUv = v.uv + inst.params.xy;
    vRepeat = mod(inst.params.w, 2.0);
    vMaterial = inst.material;
    gl_Position = fr.shadow[pc.cascade] * vec4(world, 1.0);
}
