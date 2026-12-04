#include "route/BallastTexture.hpp"

#include "phx/core/Log.hpp"
#include "phx/core/PNG.hpp"
#include "phx/core/Types.hpp"
#include "util/Paths.hpp"
#include "util/Platform.hpp"

#include <glm/glm.hpp>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <vector>

namespace ots {

namespace {

using phx::f32;
using phx::u32;
using phx::u8;

constexpr int kSize = 512;  // pixels a tile
constexpr int kCells = 22;  // stone cells across a tile (≈ 4.5 cm; jittered and split: 3–7 cm stones)

u32 hash(u32 x) {
    x ^= x >> 16, x *= 0x7feb352dU, x ^= x >> 15, x *= 0x846ca68bU, x ^= x >> 16;
    return x;
}
f32 unit(u32 h) { return f32(h & 0xFFFFFF) / f32(0x1000000); }

struct Stone {
    glm::vec2 centre;  // in cells
    glm::vec2 tilt;    // the stone's slope (height per cell)
    f32 shade, warm, ridge;
};

struct Field {
    std::vector<Stone> stones; // kCells × kCells
    const Stone& at(int i, int j) const { return stones[std::size_t(((j % kCells + kCells) % kCells) * kCells + (i % kCells + kCells) % kCells)]; }

    Field() {
        stones.resize(std::size_t(kCells * kCells));
        for (int j = 0; j < kCells; ++j)
            for (int i = 0; i < kCells; ++i) {
                const u32 h = hash(u32(j * kCells + i) * 2654435761U + 17U);
                Stone& s = stones[std::size_t(j * kCells + i)];
                s.centre = {f32(i) + 0.5f + (unit(h) - 0.5f) * 0.95f, f32(j) + 0.5f + (unit(hash(h + 1)) - 0.5f) * 0.95f};
                s.tilt = {(unit(hash(h + 2)) - 0.5f) * 0.9f, (unit(hash(h + 3)) - 0.5f) * 0.9f};
                s.shade = unit(hash(h + 4)), s.warm = unit(hash(h + 5)), s.ridge = 0.8f + 0.5f * unit(hash(h + 6));
            }
    }

    // Height (0 in the gaps, about 1 on a stone's crest), the stone, and how far into it (0 at
    // its edge): crushed stone is faceted, so the height rises in planes from the Voronoi edges
    // to a ridge, tilted a little per stone.
    struct Sample {
        f32 height, edge;
        const Stone* stone;
    };
    Sample sample(glm::vec2 p) const { // p in cells (wraps)
        const int ci = int(std::floor(p.x)), cj = int(std::floor(p.y));
        f32 d1 = 1e9f, d2 = 1e9f;
        const Stone* best = nullptr;
        glm::vec2 bestC{};
        for (int dj = -2; dj <= 2; ++dj)
            for (int di = -2; di <= 2; ++di) {
                const Stone& s = at(ci + di, cj + dj);
                // the stone's centre near p (the tile repeats)
                const glm::vec2 base(f32(((ci + di) % kCells + kCells) % kCells), f32(((cj + dj) % kCells + kCells) % kCells));
                const glm::vec2 c = s.centre - base + glm::vec2(f32(ci + di), f32(cj + dj));
                // Chebyshev-ish metric: blockier, more angular cells than round Euclidean ones
                const glm::vec2 q = glm::abs(p - c);
                const f32 d = 0.55f * (q.x + q.y) + 0.45f * std::max(q.x, q.y);
                if (d < d1) d2 = d1, d1 = d, best = &s, bestC = c;
                else if (d < d2) d2 = d;
            }
        const f32 edge = d2 - d1; // 0 on the border between two stones
        // facets: the stone's surface is a few planes meeting in ridges (fractured faces), not a
        // dome — a pyramid from its edges, cut by planes in random directions
        f32 h = std::min(1.0f, edge * best->ridge * 2.4f);
        const u32 hs = hash(u32(std::lround(bestC.x * 97.0f)) * 31u + u32(std::lround(bestC.y * 89.0f)) * 131u);
        for (u32 k = 0; k < 3; ++k) {
            const f32 a = unit(hash(hs + k * 7u)) * 6.2831853f;
            const glm::vec2 dir(std::cos(a), std::sin(a));
            h = std::min(h, 0.55f + 0.5f * unit(hash(hs + k * 7u + 3u)) - glm::dot(dir, p - bestC) * 1.6f);
        }
        h = h + glm::dot(best->tilt, p - bestC) * 0.35f;
        return {std::clamp(h, 0.0f, 1.2f), edge, best};
    }
};

glm::vec3 toSrgb(glm::vec3 c) {
    for (int k = 0; k < 3; ++k) c[k] = c[k] <= 0.0031308f ? 12.92f * c[k] : 1.055f * std::pow(c[k], 1.0f / 2.4f) - 0.055f;
    return c;
}

bool write(const std::filesystem::path& dir) {
    const Field f;
    std::vector<f32> height(std::size_t(kSize * kSize)), gap(height.size());
    std::vector<u8> albedo(height.size() * 3), normal(height.size() * 3), orm(height.size() * 3);
    const f32 scale = f32(kCells) / f32(kSize);
    for (int y = 0; y < kSize; ++y)
        for (int x = 0; x < kSize; ++x) {
            const auto s = f.sample({(f32(x) + 0.5f) * scale, (f32(y) + 0.5f) * scale});
            const std::size_t i = std::size_t(y * kSize + x);
            // grain: granite's fine speckle, a little height too
            const u32 g = hash(u32(i) * 747796405U + 2891336453U);
            const f32 grain = unit(g) - 0.5f;
            height[i] = s.height + grain * 0.04f;
            gap[i] = std::clamp(s.edge * 14.0f, 0.0f, 1.0f); // 0 in the joint, 1 a little way in
            // colour (linear): light grey granite, some bluish, some warm brown, speckled
            const f32 lum = 0.16f + 0.30f * s.stone->shade * s.stone->shade + 0.04f * s.height;
            glm::vec3 c = glm::vec3(lum) * glm::mix(glm::vec3(0.93f, 0.97f, 1.04f), glm::vec3(1.08f, 1.0f, 0.88f), s.stone->warm);
            const f32 speck = unit(hash(g + 9));
            if (speck > 0.93f) c *= 0.45f;            // dark mica
            else if (speck > 0.86f) c *= 1.35f;       // feldspar
            else c *= 1.0f + grain * 0.18f;
            c *= 0.45f + 0.55f * gap[i];              // the shadowed joints between stones
            c *= 0.75f + 0.25f * std::min(1.0f, s.height); // crests catch more light (baked lightly)
            const glm::vec3 sc = toSrgb(glm::clamp(c, 0.0f, 1.0f));
            for (int k = 0; k < 3; ++k) albedo[i * 3 + std::size_t(k)] = u8(std::lround(sc[k] * 255.0f));
        }
    // normals from the height (central differences, wrapping): a stone ≈ 2 cm high over 25 px
    const f32 strength = 3.5f;
    for (int y = 0; y < kSize; ++y)
        for (int x = 0; x < kSize; ++x) {
            auto H = [&](int xx, int yy) { return height[std::size_t(((yy + kSize) % kSize) * kSize + (xx + kSize) % kSize)]; };
            const glm::vec3 n = glm::normalize(glm::vec3(-(H(x + 1, y) - H(x - 1, y)) * strength, (H(x, y + 1) - H(x, y - 1)) * strength, 1.0f));
            const std::size_t i = std::size_t(y * kSize + x);
            for (int k = 0; k < 3; ++k) normal[i * 3 + std::size_t(k)] = u8(std::lround((n[k] * 0.5f + 0.5f) * 255.0f));
            orm[i * 3 + 0] = u8(std::lround((0.35f + 0.65f * gap[i]) * 255.0f)); // occlusion
            orm[i * 3 + 1] = u8(std::lround((0.78f + 0.15f * (1.0f - gap[i])) * 255.0f)); // rough
            orm[i * 3 + 2] = 0;
        }
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return phx::writePngRgb(pathString(dir / "albedo.png"), kSize, kSize, albedo.data()) && phx::writePngRgb(pathString(dir / "normal.png"), kSize, kSize, normal.data()) &&
           phx::writePngRgb(pathString(dir / "orm.png"), kSize, kSize, orm.data());
}

} // namespace

const BallastTextures& BallastTextures::ensure() {
    static const BallastTextures t = [] {
        const std::filesystem::path dir = userCacheDir() / "ballast" / "v2";
        if (!fileExists(dir / "orm.png") && !write(dir)) phx::log::warn("Ballast: cannot write {}", pathString(dir));
        return BallastTextures{pathString(dir / "albedo.png"), pathString(dir / "normal.png"), pathString(dir / "orm.png")};
    }();
    return t;
}

} // namespace ots
