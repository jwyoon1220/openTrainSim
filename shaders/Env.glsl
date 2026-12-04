#ifndef OTS_ENV_GLSL
#define OTS_ENV_GLSL
// The sky's light on the scene (src/render/SkyEnvironment.hpp): an octahedral environment map
// (level 0 sharp, levels 1..N prefiltered for GGX roughness level / N), its irradiance as 9
// spherical-harmonic radiance coefficients, and the sun's and moon's irradiance. All in the sky
// model's units (Sky.glsl); Frame.env.z turns them into the displayed scene.

// direction (y up) ↔ octahedral map UV
vec2 envOctUv(vec3 d) {
    d /= abs(d.x) + abs(d.y) + abs(d.z);
    vec2 e = d.xz;
    if (d.y < 0.0) e = (1.0 - abs(d.zx)) * vec2(d.x >= 0.0 ? 1.0 : -1.0, d.z >= 0.0 ? 1.0 : -1.0);
    return e * 0.5 + 0.5;
}
vec3 envOctDir(vec2 uv) {
    vec2 f = uv * 2.0 - 1.0;
    vec3 n = vec3(f.x, 1.0 - abs(f.x) - abs(f.y), f.y);
    float t = max(-n.y, 0.0);
    n.x += n.x >= 0.0 ? -t : t;
    n.z += n.z >= 0.0 ? -t : t;
    return normalize(n);
}

// real spherical harmonics, bands 0..2
void shBasis(vec3 n, out float y[9]) {
    y[0] = 0.282095;
    y[1] = 0.488603 * n.y;
    y[2] = 0.488603 * n.z;
    y[3] = 0.488603 * n.x;
    y[4] = 1.092548 * n.x * n.y;
    y[5] = 1.092548 * n.y * n.z;
    y[6] = 0.315392 * (3.0 * n.z * n.z - 1.0);
    y[7] = 1.092548 * n.x * n.z;
    y[8] = 0.546274 * (n.x * n.x - n.y * n.y);
}

// EnvLight buffer: sh[0..8] radiance coefficients, [9] sun irradiance, [10] moon irradiance
struct EnvLight { vec4 c[11]; };
layout(buffer_reference, scalar) buffer EnvLightRef { EnvLight e; };

// irradiance (cosine-convolved radiance) from the radiance coefficients
vec3 shIrradiance(EnvLight e, vec3 n) {
    float y[9];
    shBasis(n, y);
    const float a0 = 3.141593, a1 = 2.094395, a2 = 0.785398;
    vec3 r = a0 * y[0] * e.c[0].rgb;
    r += a1 * (y[1] * e.c[1].rgb + y[2] * e.c[2].rgb + y[3] * e.c[3].rgb);
    r += a2 * (y[4] * e.c[4].rgb + y[5] * e.c[5].rgb + y[6] * e.c[6].rgb + y[7] * e.c[7].rgb + y[8] * e.c[8].rgb);
    return max(r, vec3(0.0));
}
#endif
