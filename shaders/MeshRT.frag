#version 460
// Mesh.frag with hardware ray queries (lamp shadows), for devices that have them.
#define BLEND_PASS 0
#define RAY_QUERY 1
#include "MeshBody.glsl"
