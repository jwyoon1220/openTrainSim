// Fragment body shared by Mesh.frag (BLEND_PASS 0: opaque / alpha-tested) and
// MeshBlend.frag (BLEND_PASS 1: blended, sorted). The engine's own shading (docs/architecture.md
// "셰이딩"): scene-referred light, physically based (GGX / Smith / Schlick, Lambert), from
//  * the main light (sun, or the moon by night) with its cascaded shadows,
//  * the sky (its spherical-harmonic irradiance, its prefiltered environment for reflections),
//    or where the GI volumes cover the point their irradiance (sky and bounced light as it
//    really reaches it, GI.glsl) with the sky's reflection scaled by how much of it is seen,
//  * this frame's lamps (headlights, signal lamps; Lights.glsl; shadowed by ray queries in the
//    opaque pass when the device has them: RAY_QUERY),
//  * emission,
// then aerial fog towards the sky's horizon light, all × exposure (Frame.env.z). Content without
// physical material data (openBVE) gets roughness from the material table and no metal.
#include "Common.glsl"
#ifdef RAY_QUERY
#include "RayScene.glsl" // (lamp shadows: Lights.glsl)
#endif
#include "Lights.glsl"
#include "Clouds.glsl"
#include "GI.glsl"
layout(location = 0) in vec2 vUv;
layout(location = 1) in vec3 vNormal;
layout(location = 2) in vec3 vView;
layout(location = 3) in float vBrightness;
layout(location = 4) in vec4 vCur;
layout(location = 5) in vec4 vPrev;
layout(location = 6) flat in float vRepeat;
layout(location = 7) flat in uint vMaterial;
layout(location = 8) flat in float vSheltered;
layout(location = 0) out vec4 outColor;
layout(location = 1) out vec2 outMotion; // masked off in the blend pass / absent with MSAA

const float kPi = 3.14159265;

vec3 srgbToLinear(vec3 c) { return mix(c / 12.92, pow((c + 0.055) / 1.055, vec3(2.4)), step(0.04045, c)); }

vec4 sampleTex(uint slot, vec2 uv, float bias) {
    if (vRepeat > 0.5) // texture shift: repeat whatever the sampler (gradients of the continuous UV: no seam)
        return textureGrad(gTextures[nonuniformEXT(slot)], fract(uv), dFdx(uv) * exp2(bias), dFdy(uv) * exp2(bias));
    return texture(gTextures[nonuniformEXT(slot)], uv, bias);
}

// GGX normal distribution, Smith height-correlated visibility, Schlick Fresnel
float dGGX(float nh, float a) { float a2 = a * a, d = nh * nh * (a2 - 1.0) + 1.0; return a2 / (kPi * d * d); }
float vSmith(float nv, float nl, float a) {
    float a2 = a * a;
    float gv = nl * sqrt(nv * nv * (1.0 - a2) + a2), gl = nv * sqrt(nl * nl * (1.0 - a2) + a2);
    return 0.5 / max(gv + gl, 1e-5);
}
vec3 fSchlick(vec3 f0, float vh) { return f0 + (1.0 - f0) * pow(1.0 - vh, 5.0); }
// split-sum environment BRDF, analytic (Karis 2014, mobile)
vec3 envBrdf(vec3 f0, float rough, float nv) {
    const vec4 c0 = vec4(-1.0, -0.0275, -0.572, 0.022), c1 = vec4(1.0, 0.0425, 1.04, -0.04);
    vec4 r = rough * c0 + c1;
    float a004 = min(r.x * r.x, exp2(-9.28 * nv)) * r.x + r.y;
    vec2 ab = vec2(-1.04, 1.04) * a004 + r.zw;
    return f0 * ab.x + ab.y;
}

// the prefiltered sky in a direction for a roughness (between its two nearest levels)
vec3 envSpecular(Frame fr, vec3 dir, float rough) {
    uint first = uint(fr.env.x), levels = uint(fr.env.y);
    float l = rough * float(levels - 1u);
    uint l0 = uint(floor(l)), l1 = min(l0 + 1u, levels - 1u);
    vec2 uv = envOctUv(dir);
    vec3 a = textureLod(gTextures[nonuniformEXT(first + l0)], uv, 0.0).rgb, b = textureLod(gTextures[nonuniformEXT(first + l1)], uv, 0.0).rgb;
    return mix(a, b, fract(l));
}

// normal mapping without vertex tangents: the cotangent frame from screen-space derivatives
vec3 perturb(vec3 n, vec3 p, vec2 uv, vec3 t) {
    vec3 dp1 = dFdx(p), dp2 = dFdy(p);
    vec2 du1 = dFdx(uv), du2 = dFdy(uv);
    vec3 dp2perp = cross(dp2, n), dp1perp = cross(n, dp1);
    vec3 T = dp2perp * du1.x + dp1perp * du2.x, B = dp2perp * du1.y + dp1perp * du2.y;
    float inv = inversesqrt(max(dot(T, T), dot(B, B)) + 1e-12);
    return normalize(mat3(T * inv, B * inv, n) * t);
}

void main() {
    // bit 31 of the material index: a one-sided face in a pass that cannot cull (the sorted
    // translucent draws of the GPU scene share one two-sided pipeline)
    if ((vMaterial & 0x80000000u) != 0u && !gl_FrontFacing) discard;
    Frame fr = FrameRef(pc.frame).f;
    Material m = MaterialRef(pc.materials).m[vMaterial & 0x7FFFFFFFu];
    float bias = fr.misc.w;
    vec4 base = unpackUnorm4x8(m.color);
    vec4 texel = vec4(1.0);
    if ((m.flags & MAT_TEXTURED) != 0u) texel = sampleTex(m.texture, vUv, bias);
    base.a *= texel.a;

    // alpha: opaque, tested, or translucent (its opaque texels drawn with depth in the opaque pass)
    const float kOpaque = 0.996;
    bool twoPass = (m.flags & MAT_BLEND) != 0u && (m.flags & MAT_ADDITIVE) == 0u;
    if (BLEND_PASS == 0) {
        if (twoPass) {
            if (base.a < kOpaque) discard;
            base.a = 1.0;
        } else if ((m.flags & MAT_ALPHATEST) != 0u) {
            if (fr.fog.w > 0.5) { // alpha to coverage: sharpened so edges stay crisp far away
                base.a = clamp((base.a - 0.5) / max(fwidth(base.a), 1e-4) + 0.5, 0.0, 1.0);
                if (base.a <= 0.0) discard;
            } else if (base.a < 0.5) {
                discard;
            }
        } else {
            base.a = 1.0;
        }
    } else {
        if (twoPass && base.a >= kOpaque) discard;
        if (base.a <= 0.002) discard;
    }

#ifdef DEPTH_ONLY
    return;
#endif
    base.rgb = srgbToLinear(base.rgb) * texel.rgb;
    float exposure = fr.env.w > 0.5 ? EnvLightRef(fr.envLight).e.c[9].w * fr.env.z : fr.env.z; // the sky's adaptation × the bias
    // emission is given as it shows (lamps, lit windows, displays: content made for a screen):
    // constant on screen however the eye has adapted to the light around
    const float kEmissiveShown = 1.3;
    vec3 emissive = vec3(0.0);
    if ((m.emissive >> 24) != 0u)
        emissive = srgbToLinear(unpackUnorm4x8(m.emissive).rgb) * (float(m.emissive >> 24) / 16.0) * (kEmissiveShown / exposure);
    float dist = length(vView);
    vec3 rgb;
    if ((m.flags & MAT_ADDITIVE) != 0u) {
        // light itself (lamps, glows): its colour as emission, faded by openBVE's glow distance
        rgb = base.rgb * vBrightness * (kEmissiveShown / exposure) + emissive;
        float h = float(m.flags >> 16);
        if (h > 0.0) base.a *= dist * dist / (dist * dist + h * h);
    } else {
        // surface
        vec3 n = normalize(vNormal);
        if (!gl_FrontFacing) n = -n;
        float rough = unpackUnorm4x8(m.pbr).x, metal = unpackUnorm4x8(m.pbr).y, ao = 1.0;
        if ((m.flags & MAT_ORMMAP) != 0u) {
            vec3 orm = sampleTex(m.orm, vUv, bias).rgb;
            ao = orm.r, rough *= orm.g, metal *= orm.b;
        }
        if ((m.flags & MAT_NORMALMAP) != 0u) {
            vec3 t = sampleTex(m.normal, vUv, max(bias, -0.5)).rgb * 2.0 - 1.0;
            t.xy *= unpackUnorm4x8(m.pbr).z * 4.0;
            n = perturb(n, vView, vUv, normalize(t));
        }
        // weather on surfaces facing up: wet (darker, a water film that reflects), snow-covered
        float up = smoothstep(0.25, 0.75, n.y) * (1.0 - vSheltered);
        if (fr.weather.y > 0.0) {
            float wet = fr.weather.y * up;
            base.rgb *= mix(1.0, 0.55, wet);
            rough = mix(rough, 0.07, wet);
            metal *= 1.0 - wet;
        }
        if (fr.weather.z > 0.0) {
            float snow = fr.weather.z * smoothstep(0.55, 0.9, n.y) * (1.0 - vSheltered);
            base.rgb = mix(base.rgb, vec3(0.88, 0.9, 0.93), snow);
            rough = mix(rough, 0.65, snow);
            metal *= 1.0 - snow;
        }
        rough = clamp(rough, 0.045, 1.0);
        // Filter the GGX lobe over the pixel footprint, including wet surfaces.
        vec3 dx = dFdx(n), dy = dFdy(n);
        float variance = min(0.08, 0.25 * (dot(dx, dx) + dot(dy, dy)));
        float a = min(1.0, sqrt(rough * rough * rough * rough + variance));
        rough = sqrt(a);
        vec3 v = -vView / max(dist, 1e-4);
        float nv = max(dot(n, v), 1e-4);
        vec3 albedo = base.rgb * (1.0 - metal);
        vec3 f0 = mix(vec3(0.04), base.rgb, metal);

        // the light falling on it: the main light (sun / moon) and the sky, or the route's
        vec3 l = fr.lightDir.xyz;
        vec3 mainE, skyE, skySpec;
        vec3 r = reflect(-v, n);
        if (fr.env.w > 0.5) {
            EnvLight env = EnvLightRef(fr.envLight).e;
            mainE = fr.sunDir.y > 0.0 ? env.c[9].rgb : env.c[10].rgb; // the sun, else the moon (Frame.lightDir follows)
            mainE *= cloudShadow(fr, vView, l);                       // through the clouds above
            skyE = shIrradiance(env, n);
            skySpec = envSpecular(fr, r, rough);
        } else {
            mainE = fr.routeSun.rgb;
            skyE = fr.routeAmbient.rgb;
            skySpec = fr.routeAmbient.rgb / kPi;
        }
        // global illumination: the light that really reaches here (tunnels, roofs, a lit wall)
        if (fr.gi != 0ul) {
            vec4 gi = giIrradiance(fr.gi, vView, n, v, exposure);
            if (gi.w > 0.0) {
                const vec3 lum = vec3(0.2126, 0.7152, 0.0722);
                float seen = clamp(dot(gi.rgb, lum) / max(dot(skyE, lum), 1e-6), 0.0, 1.0);
                skySpec *= mix(1.0, seen, gi.w);
                skyE = mix(skyE, gi.rgb, gi.w);
            }
        }
        float nl = max(dot(n, l), 0.0);
        float shadow = nl > 0.0 ? sunShadow(fr, vView, normalize(vNormal) * (gl_FrontFacing ? 1.0 : -1.0), nl) : 1.0;
        vec3 direct = vec3(0.0);
        if (nl > 0.0) {
            vec3 h = normalize(l + v);
            float nh = max(dot(n, h), 0.0), vh = max(dot(v, h), 0.0);
            vec3 F = fSchlick(f0, vh);
            direct = ((1.0 - F) * albedo / kPi + dGGX(nh, a) * vSmith(nv, nl, a) * F) * mainE * (nl * shadow);
        }
        // the lamps of this frame
        direct += lampLight(fr, vView, n, v, albedo, f0, a, nv);
        // the sky: diffuse irradiance, prefiltered reflection; occlusion (texture, SSAO later)
        vec3 E = envBrdf(f0, rough, nv);
        float specOcc = clamp(pow(nv + ao, exp2(-16.0 * a - 1.0)) - 1.0 + ao, 0.0, 1.0);
        vec3 ambient = albedo * skyE / kPi * ao + skySpec * E * specOcc;
        rgb = (direct + ambient) * vBrightness + emissive;
    }

    // Both fog layers share the same horizon. Additive light only loses energy:
    // the background already contributes the scattered light along this ray.
    float transmission = 1.0;
    if (fr.fog.z > 0.0)
        transmission = clamp((fr.fog.y - dist) / max(fr.fog.y - fr.fog.x, 1e-3), 0.0, 1.0);
    if (fr.weather.w > 0.0 && fr.env.w > 0.5)
        transmission *= exp(-fr.weather.w * dist);
    if (transmission < 1.0) {
        vec3 haze = vec3(0.0);
        if ((m.flags & MAT_ADDITIVE) == 0u) {
            vec3 horizon = vec3(vView.x, max(vView.y, 0.0) * 0.3 + 0.02, vView.z);
            haze = fr.env.w > 0.5 ? envSpecular(fr, normalize(horizon), 1.0)
                                  : srgbToLinear(fr.fogColor.rgb) * fr.routeAmbient.w;
        }
        rgb = mix(haze, rgb, transmission);
    }
    rgb *= exposure;
    // the blend pass is premultiplied: additive materials add their light (alpha 0), the others
    // cover what is behind by their alpha (one pipeline for both, sorted together)
    if (BLEND_PASS == 1) outColor = vec4(rgb * base.a, (m.flags & MAT_ADDITIVE) != 0u ? 0.0 : base.a);
    else outColor = vec4(rgb, base.a);
    outMotion = motionUv(vCur, vPrev);
}
