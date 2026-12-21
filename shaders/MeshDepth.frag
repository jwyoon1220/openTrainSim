#version 460
// The opaque meshes' depth pre-pass: only the alpha test of MeshBody.glsl, no shading.
#define BLEND_PASS 0
#define DEPTH_ONLY 1
#include "MeshBody.glsl"
