#include "terrain/Buildings.hpp"

#include "phx/core/Log.hpp"
#include "phx/core/PNG.hpp"
#include "util/JSON.hpp"
#include "util/Paths.hpp"
#include "util/Platform.hpp"

#include <algorithm>
#include <array>
#include <cmath>

namespace ots::terrain {

namespace {

// ------------------------------------------------------------------ textures
// One repeat: a bay (3 m) × a floor (3 m), 64 × 64 texels; the window rectangle in it.
struct Facade {
    const char* name;
    glm::vec3 wall, glass;
    f32 x0, x1, y0, y1; // window (0..1 of the repeat)
    bool band;          // a ribbon of glass (offices), else punched windows
};
constexpr std::array<Facade, std::size_t(BuildingKind::Count)> kFacades{{
    {"other", {0.72f, 0.70f, 0.66f}, {0.20f, 0.25f, 0.30f}, 0.25f, 0.75f, 0.30f, 0.75f, false},
    {"house", {0.80f, 0.76f, 0.68f}, {0.22f, 0.26f, 0.30f}, 0.30f, 0.70f, 0.35f, 0.72f, false},
    {"apartments", {0.86f, 0.85f, 0.82f}, {0.24f, 0.30f, 0.36f}, 0.08f, 0.92f, 0.28f, 0.80f, false},
    {"commercial", {0.55f, 0.58f, 0.62f}, {0.18f, 0.27f, 0.36f}, 0.00f, 1.00f, 0.22f, 0.90f, true},
    {"industrial", {0.62f, 0.64f, 0.64f}, {0.30f, 0.33f, 0.36f}, 0.35f, 0.65f, 0.62f, 0.82f, false},
    {"public", {0.76f, 0.66f, 0.56f}, {0.20f, 0.25f, 0.30f}, 0.18f, 0.82f, 0.30f, 0.78f, false},
    {"farm", {0.90f, 0.92f, 0.90f}, {0.75f, 0.80f, 0.80f}, 0.0f, 0.0f, 0.0f, 0.0f, false}, // greenhouses: plain film
}};

bool writeFacade(const std::filesystem::path& file, const Facade& f) {
    constexpr u32 n = 64;
    std::vector<u8> rgb(std::size_t(n) * n * 3);
    for (u32 y = 0; y < n; ++y)
        for (u32 x = 0; x < n; ++x) {
            const f32 u = (f32(x) + 0.5f) / n, v = 1.0f - (f32(y) + 0.5f) / n; // v up
            const bool glass = u >= f.x0 && u <= f.x1 && v >= f.y0 && v <= f.y1;
            glm::vec3 c = glass ? f.glass : f.wall;
            if (glass && !f.band && (std::abs(u - 0.5f * (f.x0 + f.x1)) < 0.015f)) c = f.wall * 0.9f; // a mullion
            if (!glass && v < 0.06f) c *= 0.82f;                                                    // the floor slab's edge
            const f32 grain = 0.97f + 0.06f * f32((x * 73856093u ^ y * 19349663u) % 97u) / 97.0f;
            c *= grain;
            for (int k = 0; k < 3; ++k) rgb[(std::size_t(y) * n + x) * 3 + std::size_t(k)] = u8(std::clamp(c[k] * 255.0f, 0.0f, 255.0f));
        }
    std::error_code ec;
    std::filesystem::create_directories(file.parent_path(), ec);
    return phx::writePngRgb(pathString(file), n, n, rgb.data());
}

u32 rgb(glm::vec3 c) {
    auto b = [](f32 v) { return u32(std::clamp(v * 255.0f, 0.0f, 255.0f)); };
    return b(c.r) | (b(c.g) << 8) | (b(c.b) << 16) | 0xFF000000u;
}

double cross2(glm::dvec2 a, glm::dvec2 b) { return a.x * b.y - a.y * b.x; }

} // namespace

BuildingTextures BuildingTextures::ensure() {
    const std::filesystem::path dir = userCacheDir() / "buildings" / "v1";
    BuildingTextures t;
    for (std::size_t k = 0; k < kFacades.size(); ++k) {
        const std::filesystem::path file = dir / (std::string(kFacades[k].name) + ".png");
        if (!fileExists(file) && !writeFacade(file, kFacades[k])) phx::log::warn("Buildings: cannot write {}", pathString(file));
        t.facade[k] = pathString(file);
    }
    return t;
}

Expected<std::vector<Building>> loadBuildings(const std::filesystem::path& file) {
    const auto parsed = JSON::parseFile(file);
    if (!parsed) return Unexpected(parsed.error());
    const JSON& j = *parsed;
    const double lat0 = j["origin"][0].number(), lon0 = j["origin"][1].number();
    std::vector<Building> out;
    out.reserve(j["buildings"].size());
    for (const JSON& b : j["buildings"].items()) {
        const auto& v = b.items();
        if (v.size() < 2 + 6 || (v.size() - 2) % 2 != 0) continue; // at least a triangle
        Building bd;
        bd.height = f32(v[0].number() / 10.0);
        bd.kind = BuildingKind(std::clamp(int(v[1].number()), 0, int(BuildingKind::Count) - 1));
        long long la = 0, lo = 0;
        bd.ring.reserve((v.size() - 2) / 2); // (its size is known: one allocation, not a growing one)
        for (std::size_t i = 2; i + 1 < v.size(); i += 2) {
            la += static_cast<long long>(v[i].number()), lo += static_cast<long long>(v[i + 1].number());
            bd.ring.push_back({lat0 + double(la) * 1e-7, lon0 + double(lo) * 1e-7});
        }
        out.push_back(std::move(bd));
    }
    return out;
}

// Ear clipping for a clockwise ring in (x, z) (the outlines are small: O(n²) is fine). Points
// in a straight line are clipped as degenerate ears; a ring that will not clip (self-crossing
// OSM data) is fanned from its first point.
std::vector<u32> triangulate(const std::vector<glm::dvec2>& ring) {
    std::vector<u32> out, idx(ring.size());
    for (u32 i = 0; i < idx.size(); ++i) idx[i] = i;
    auto inside = [&](glm::dvec2 p, glm::dvec2 a, glm::dvec2 b, glm::dvec2 c) { // clockwise triangle
        return cross2(b - a, p - a) <= 0.0 && cross2(c - b, p - b) <= 0.0 && cross2(a - c, p - c) <= 0.0;
    };
    std::size_t guard = 0;
    while (idx.size() > 3 && guard++ < ring.size() * ring.size()) {
        bool clipped = false;
        for (std::size_t i = 0; i < idx.size(); ++i) {
            const u32 ia = idx[(i + idx.size() - 1) % idx.size()], ib = idx[i], ic = idx[(i + 1) % idx.size()];
            const glm::dvec2 a = ring[ia], b = ring[ib], c = ring[ic];
            if (cross2(b - a, c - b) > 0.0) continue; // reflex (clockwise: convex turns are negative)
            bool ear = true;
            for (const u32 k : idx)
                if (k != ia && k != ib && k != ic && inside(ring[k], a, b, c)) {
                    ear = false;
                    break;
                }
            if (!ear) continue;
            out.insert(out.end(), {ia, ib, ic});
            idx.erase(idx.begin() + std::ptrdiff_t(i));
            clipped = true;
            break;
        }
        if (!clipped) break;
    }
    if (idx.size() == 3) out.insert(out.end(), {idx[0], idx[1], idx[2]});
    else if (idx.size() > 3)
        for (std::size_t i = 1; i + 1 < idx.size(); ++i) out.insert(out.end(), {idx[0], idx[i], idx[i + 1]});
    return out;
}

StaticMesh buildBuildings(const std::vector<PlacedBuilding>& buildings, const glm::dvec3& origin, const BuildingTextures& tex) {
    constexpr int kTints = 3;
    // parts: [kind][tint] walls, then the roofs (by kind)
    std::array<std::array<SubMesh, kTints>, std::size_t(BuildingKind::Count)> walls;
    std::array<SubMesh, std::size_t(BuildingKind::Count)> roofs;
    static constexpr std::array<glm::vec3, kTints> kTint{{{1.0f, 1.0f, 1.0f}, {0.93f, 0.90f, 0.86f}, {0.86f, 0.89f, 0.92f}}};
    for (std::size_t k = 0; k < walls.size(); ++k) {
        for (int t = 0; t < kTints; ++t) {
            Material& m = walls[k][std::size_t(t)].material;
            m.texture = tex.facade[k];
            m.color = rgb(kTint[std::size_t(t)]);
            m.wrap = WrapMode::Repeat;
        }
        const BuildingKind kind = BuildingKind(k);
        roofs[k].material.color = rgb(kind == BuildingKind::Farm ? glm::vec3(0.88f, 0.90f, 0.88f) : kind == BuildingKind::Industrial ? glm::vec3(0.42f, 0.47f, 0.50f)
                                                                                     : glm::vec3(0.46f, 0.45f, 0.43f));
    }
    for (const PlacedBuilding& b : buildings) {
        const std::size_t k = std::size_t(b.kind);
        SubMesh& w = walls[k][b.seed % kTints];
        const f32 y0 = f32(b.base - origin.y), y1 = f32(b.base + b.height - origin.y);
        const f32 floors = std::max(1.0f, std::round(f32(b.height) / 3.0f)); // whole floors on the facade
        auto local = [&](glm::dvec2 p, f32 y) { return glm::vec3(f32(p.x - origin.x), y, f32(p.y - origin.z)); };
        // walls: outward faces (the ring is clockwise from above), u along the perimeter in bays
        f32 u = 0.0f;
        for (std::size_t i = 0; i < b.ring.size(); ++i) {
            const glm::dvec2 a = b.ring[i], c = b.ring[(i + 1) % b.ring.size()];
            const f32 len = f32(glm::length(c - a));
            if (len < 0.05f) continue;
            const f32 u1 = u + std::max(1.0f, std::round(len / 3.0f)); // whole bays per wall
            const glm::vec3 p0 = local(a, y0), p1 = local(c, y0), p2 = local(c, y1), p3 = local(a, y1);
            const glm::vec3 n = glm::normalize(glm::cross(p1 - p0, p3 - p0));
            const u32 base = u32(w.vertices.size());
            w.vertices.push_back({p0, n, {u, floors}});
            w.vertices.push_back({p1, n, {u1, floors}});
            w.vertices.push_back({p2, n, {u1, 0.0f}});
            w.vertices.push_back({p3, n, {u, 0.0f}});
            w.indices.insert(w.indices.end(), {base, base + 1, base + 2, base, base + 2, base + 3});
            u = u1;
        }
        // the roof
        SubMesh& r = roofs[k];
        const u32 base = u32(r.vertices.size());
        for (const glm::dvec2& p : b.ring) r.vertices.push_back({local(p, y1), {0.0f, 1.0f, 0.0f}, {0.0f, 0.0f}});
        for (const u32 i : triangulate(b.ring)) r.indices.push_back(base + i);
    }
    StaticMesh mesh;
    for (auto& kinds : walls)
        for (SubMesh& p : kinds)
            if (!p.indices.empty()) mesh.parts.push_back(std::move(p));
    for (SubMesh& p : roofs)
        if (!p.indices.empty()) mesh.parts.push_back(std::move(p));
    mesh.computeBounds();
    return mesh;
}

} // namespace ots::terrain
