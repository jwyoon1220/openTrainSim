#version 460
// (invariant: the depth pre-pass and the opaque pass must give the same depth for one vertex)
invariant gl_Position;
#include "Common.glsl"
layout(location = 0) out vec2 vUv;
layout(location = 1) out vec3 vNormal;
layout(location = 2) out vec3 vView;   // camera-relative position
layout(location = 3) out float vBrightness;
layout(location = 4) out vec4 vCur;
layout(location = 5) out vec4 vPrev;
layout(location = 6) flat out float vRepeat;
layout(location = 7) flat out uint vMaterial;
layout(location = 8) flat out float vSheltered;

void main() {
    Frame fr = FrameRef(pc.frame).f;
    Vertex v = VertexRef(pc.vertices).v[gl_VertexIndex];
    DrawnInstance inst = drawnInstance(gl_InstanceIndex, fr);
    vec4 p = vec4(v.pos, 1.0);
    vec3 world = curved(vec3(dot(inst.row0, p), dot(inst.row1, p), dot(inst.row2, p)), fr.lighting.z);
    mat3 rot = transpose(mat3(inst.row0.xyz, inst.row1.xyz, inst.row2.xyz));
    vNormal = rot * octDecode(v.normal);
    vUv = v.uv + inst.params.xy;
    vRepeat = mod(inst.params.w, 2.0);
    vSheltered = floor(inst.params.w * 0.5);
    vView = world;
    vBrightness = inst.params.z;
    vMaterial = inst.material;
    gl_Position = fr.viewProj * vec4(world, 1.0);
    vCur = fr.viewProjNoJitter * vec4(world, 1.0);
    vPrev = fr.prevViewProj * vec4(world + inst.prev, 1.0);
}
