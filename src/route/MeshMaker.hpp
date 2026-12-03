#pragma once
// Small helpers for building procedural meshes (native route track, signals, platforms).
#include "bve/Object.hpp"

#include <glm/glm.hpp>

#include <array>
#include <cmath>

namespace ots {

inline u32 rgb(u8 r, u8 g, u8 b, u8 a = 255) { return u32(r) | (u32(g) << 8) | (u32(b) << 16) | (u32(a) << 24); }

// Flat-shaded triangle; the front side is the one cross(b − a, c − a) points to.
inline void tri(SubMesh& p, glm::vec3 a, glm::vec3 b, glm::vec3 c) {
    const glm::vec3 cr = glm::cross(b - a, c - a);
    const f32 len = glm::length(cr);
    if (!(len > 1e-12f)) return;
    const glm::vec3 n = cr / len;
    const u32 base = u32(p.vertices.size());
    for (const glm::vec3& v : {a, b, c}) p.vertices.push_back({v, n, glm::vec2(0.0f)});
    p.indices.insert(p.indices.end(), {base, base + 1, base + 2});
}

struct MeshMaker {
    StaticMesh mesh;
    // part() hands out references into mesh.parts: reserve so adding a part never reallocates.
    static constexpr std::size_t kMaxParts = 64;
    MeshMaker() { mesh.parts.reserve(kMaxParts); }
    SubMesh& part(u32 color, u32 emissive = 0) {
        for (SubMesh& p : mesh.parts)
            if (p.material.color == color && p.material.emissive == emissive) return p;
        if (mesh.parts.size() == kMaxParts) return mesh.parts.back(); // keep references valid
        SubMesh& p = mesh.parts.emplace_back();
        p.material.color = color;
        p.material.emissive = emissive;
        return p;
    }
    // Planar quad; the front (visible) side is the one cross(b − a, d − a) points to.
    void quad(SubMesh& p, glm::vec3 a, glm::vec3 b, glm::vec3 c, glm::vec3 d) {
        const glm::vec3 cr = glm::cross(b - a, d - a);
        const f32 len = glm::length(cr);
        if (!(len > 1e-12f)) return; // degenerate: a NaN normal would poison bloom/AA across the screen
        const glm::vec3 n = cr / len;
        const u32 base = u32(p.vertices.size());
        for (const glm::vec3& v : {a, b, c, d}) p.vertices.push_back({v, n, glm::vec2(0.0f)});
        // the renderer's front face is clockwise on screen: this order makes the n side the front
        p.indices.insert(p.indices.end(), {base, base + 1, base + 2, base, base + 2, base + 3});
    }
    // Box from 8 corners, indexed as an axis-aligned box (bit 0 x, bit 1 y, bit 2 z of
    // {0,1,3,2,4,5,7,6} order below) after any rotation / shear that keeps handedness.
    void box8(SubMesh& p, const std::array<glm::vec3, 8>& c) {
        quad(p, c[0], c[3], c[2], c[1]); // back (-z)
        quad(p, c[4], c[5], c[6], c[7]); // front (+z)
        quad(p, c[0], c[4], c[7], c[3]); // left
        quad(p, c[1], c[2], c[6], c[5]); // right
        quad(p, c[3], c[7], c[6], c[2]); // top
        quad(p, c[0], c[1], c[5], c[4]); // bottom
    }
    // Axis-aligned box (x right, y up, z forward).
    void box(glm::vec3 lo, glm::vec3 hi, u32 color, u32 emissive = 0) {
        box8(part(color, emissive), {{{lo.x, lo.y, lo.z}, {hi.x, lo.y, lo.z}, {hi.x, hi.y, lo.z}, {lo.x, hi.y, lo.z},
                                      {lo.x, lo.y, hi.z}, {hi.x, lo.y, hi.z}, {hi.x, hi.y, hi.z}, {lo.x, hi.y, hi.z}}});
    }
    // Tube (smooth shading) from `base` along `axis` for `length`; angles a0..a1 around it
    // (a partial tube is open, e.g. a signal hood). Caps only for a full tube.
    void tube(SubMesh& p, glm::vec3 base, glm::vec3 axis, f32 length, f32 radius, int segments = 12, bool caps = true, f32 a0 = 0.0f,
              f32 a1 = 6.2831853f) {
        const glm::vec3 ax = glm::normalize(axis);
        const glm::vec3 u = glm::normalize(glm::cross(ax, std::abs(ax.y) < 0.9f ? glm::vec3(0, 1, 0) : glm::vec3(1, 0, 0)));
        const glm::vec3 v = glm::cross(ax, u);
        const glm::vec3 top = base + ax * length;
        const bool full = a1 - a0 > 6.28f;
        for (int i = 0; i < segments; ++i) {
            const f32 t0 = a0 + (a1 - a0) * f32(i) / f32(segments), t1 = a0 + (a1 - a0) * f32(i + 1) / f32(segments);
            const glm::vec3 r0 = u * std::cos(t0) + v * std::sin(t0), r1 = u * std::cos(t1) + v * std::sin(t1);
            const u32 b = u32(p.vertices.size());
            p.vertices.push_back({base + r0 * radius, r0, glm::vec2(0.0f)});
            p.vertices.push_back({base + r1 * radius, r1, glm::vec2(0.0f)});
            p.vertices.push_back({top + r1 * radius, r1, glm::vec2(0.0f)});
            p.vertices.push_back({top + r0 * radius, r0, glm::vec2(0.0f)});
            p.indices.insert(p.indices.end(), {b, b + 1, b + 2, b, b + 2, b + 3});
            if (caps && full) {
                tri(p, top, top + r0 * radius, top + r1 * radius);
                tri(p, base, base + r1 * radius, base + r0 * radius);
            }
        }
    }
    // Tube between two points.
    void rod(SubMesh& p, glm::vec3 a, glm::vec3 b, f32 radius, int segments = 8) {
        const f32 len = glm::length(b - a);
        if (len > 1e-5f) tube(p, a, b - a, len, radius, segments, true);
    }
    StaticMesh take() {
        mesh.computeBounds();
        return std::move(mesh);
    }
};

// Small deterministic RNG (splitmix64) so every build of a mesh is identical.
struct Rng {
    u64 s;
    u64 next() {
        u64 z = (s += 0x9E3779B97F4A7C15ull);
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        return z ^ (z >> 31);
    }
    f32 uni() { return f32(next() >> 40) / f32(1u << 24); } // [0, 1)
    f32 range(f32 a, f32 b) { return a + (b - a) * uni(); }
};

} // namespace ots
