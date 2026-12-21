#version 460
#include "Common.glsl"
layout(location = 0) in vec2 vUv;
layout(location = 1) flat in float vRepeat;
layout(location = 2) flat in uint vMaterial;

void main() {
    Material m = MaterialRef(pc.materials).m[vMaterial & 0x7FFFFFFFu];
    if ((m.flags & (MAT_ALPHATEST | MAT_BLEND)) != 0u) { // see-through texels and glass cast no shadow
        float a = unpackUnorm4x8(m.color).a;
        if ((m.flags & MAT_TEXTURED) != 0u) a *= textureGrad(gTextures[nonuniformEXT(m.texture)], vRepeat > 0.5 ? fract(vUv) : vUv,
                                                               dFdx(vUv), dFdy(vUv)).a;
        if (a < 0.5) discard;
    }
}
