#version 460
#include "Common.glsl"
layout(location = 0) in vec2 vUv;
layout(location = 1) flat in float vSnow;
layout(location = 2) in float vFade;
layout(location = 0) out vec4 outColor;
layout(location = 1) out vec2 outMotion;

void main() {
    Frame fr = FrameRef(pc.frame).f;
    float exposure = fr.env.w > 0.5 ? EnvLightRef(fr.envLight).e.c[9].w * fr.env.z : fr.env.z;
    // lit by the sky (and as bright as the sky behind them, roughly): drops faint, flakes white
    vec3 sky = fr.env.w > 0.5 ? shIrradiance(EnvLightRef(fr.envLight).e, vec3(0.0, 1.0, 0.0)) / 3.14159 : fr.routeAmbient.rgb / 3.14159;
    vec2 d = vUv * 2.0 - 1.0;
    float a;
    vec3 c;
    if (vSnow > 0.5) {
        a = (1.0 - smoothstep(0.4, 1.0, length(d))) * 0.85;
        c = sky * 1.1;
    } else {
        a = (1.0 - abs(d.x)) * (1.0 - d.y * d.y) * 0.22;
        c = sky * 1.6;
    }
    a *= vFade;
    if (a < 0.003) discard;
    outColor = vec4(c * exposure * a, a); // premultiplied
    outMotion = vec2(0.0);
}
