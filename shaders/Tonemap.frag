#version 460
#include "Common.glsl"
struct ExposureState { float scale; float luminance; float target; float pad; };
layout(buffer_reference, scalar) readonly buffer ExposureRef { ExposureState e; };
// Output transform: the scene is scene-referred linear light, already exposed (Frame.env.z).
// Bloom (the HDR highlights above 1), AgX (a filmic curve that keeps hues from skewing as they
// brighten), then the grade (contrast, saturation, vignette from Frame.post), then sRGB for the
// display. TEX_HDR is the scene, or the DLSS / TAA / FSR / SSAA output.
layout(location = 0) in vec2 vUV;
layout(location = 0) out vec4 outColor;

// AgX (Troy Sobotka; polynomial fit of the default contrast curve, Benjamin Wrensch 2023)
vec3 agxContrast(vec3 x) {
    vec3 x2 = x * x, x4 = x2 * x2;
    return 15.5 * x4 * x2 - 40.14 * x4 * x + 31.96 * x4 - 6.868 * x2 * x + 0.4298 * x2 + 0.1191 * x - 0.00232;
}
vec3 agx(vec3 c) {
    const mat3 inset = mat3(0.842479062253094, 0.0423282422610123, 0.0423756549057051,
                            0.0784335999999992, 0.878468636469772, 0.0784336,
                            0.0792237451477643, 0.0791661274605434, 0.879142973793104);
    const mat3 outset = mat3(1.19687900512017, -0.0528968517574562, -0.0529716355144438,
                             -0.0980208811401368, 1.15190312990417, -0.0980434501171241,
                             -0.0990297440797205, -0.0989611768448433, 1.15107367264116);
    const float minEv = -12.47393, maxEv = 4.026069;
    c = inset * max(c, vec3(1e-10));
    c = clamp((log2(c) - minEv) / (maxEv - minEv), 0.0, 1.0);
    c = agxContrast(c);
    c = outset * c;
    return pow(max(c, 0.0), vec3(2.2)); // back to linear for the grade
}
vec3 linearToSrgb(vec3 c) { return mix(c * 12.92, 1.055 * pow(c, vec3(1.0 / 2.4)) - 0.055, step(0.0031308, c)); }

void main() {
    Frame fr = FrameRef(pc.frame).f;
    vec3 c = texture(gTextures[TEX_HDR], vUV).rgb;
    // the eye's adaptation to the scene (Exposure.comp): a tunnel opens it up
    float adapt = fr.exposure != 0ul ? ExposureRef(fr.exposure).e.scale : 1.0;
    c *= adapt;
    if (fr.post.x > 0.0) {
        // the bloom chain sums its 6 levels: average, then what is brighter than white glows
        vec3 b = texture(gTextures[TEX_BLOOM0], vUV).rgb / 6.0 * adapt;
        // A continuous knee and one gain for RGB preserve coloured signal halos.
        float peak = max(b.r, max(b.g, b.b));
        float knee = clamp(peak - 0.75, 0.0, 0.5);
        float over = max(peak - 1.0, knee * knee);
        if (over > 0.0) c += fr.post.x * 0.6 * (b / max(peak, 1e-5)) * (over / (1.0 + over * 0.125)); // softly limited: night lamps glow, they do not flood
    }
    // night vision (scotopic): the more the eye has adapted to the dark, the less colour it
    // sees, and what it sees shifts blue (the Purkinje effect)
    if (fr.env.w > 0.5) {
        float adapted = log2(max(EnvLightRef(fr.envLight).e.c[9].w, 1e-6));
        float scotopic = smoothstep(4.0, 15.0, adapted);
        float lum = dot(c, vec3(0.1, 0.65, 0.25));
        c = mix(c, lum * vec3(0.6, 0.76, 1.0), scotopic * 0.85);
    }
    c = agx(c);
    if (fr.post.z > 0.0) c = mix(c, c * c * (3.0 - 2.0 * c), fr.post.z * 0.5);
    if (fr.post.y != 1.0) c = max(mix(vec3(dot(c, vec3(0.2126, 0.7152, 0.0722))), c, fr.post.y), 0.0);
    if (fr.post.w > 0.0) {
        vec2 d = vUV - 0.5;
        c *= 1.0 - fr.post.w * smoothstep(0.2, 0.75, dot(d, d) * 2.0);
    }
    c = linearToSrgb(clamp(c, 0.0, 1.0));
    // dither: the dark gradients of twilight do not band in 8 bits
    float n = fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715))));
    outColor = vec4(c + (n - 0.5) / 255.0, 1.0);
}
