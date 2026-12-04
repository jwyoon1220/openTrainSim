#include "route/AssetLibrary.hpp"

#include "bve/ObjectLibrary.hpp"
#include "route/MeshMaker.hpp"

#include <format>
#include <numbers>
#include <vector>

namespace ots::assets {

namespace {
const u32 kConcrete = rgb(158, 156, 150), kConcreteDark = rgb(118, 116, 112), kGlass = rgb(46, 62, 78), kRoof = rgb(70, 74, 80);
const u32 kWall = rgb(214, 208, 196), kPanel = rgb(132, 150, 138), kClear = rgb(150, 178, 190), kSteel = rgb(96, 100, 104);
const u32 kAsphalt = rgb(52, 52, 54), kWhite = rgb(235, 235, 230), kRed = rgb(200, 30, 26), kBlack = rgb(24, 24, 24), kYellow = rgb(230, 190, 30);
const u32 kLamp = rgb(120, 16, 12);

// A box from a centre (x, z) and half sizes, between two heights.
void block(MeshMaker& m, u32 color, f32 x0, f32 x1, f32 y0, f32 y1, f32 z0, f32 z1) {
    m.box({std::min(x0, x1), y0, std::min(z0, z1)}, {std::max(x0, x1), y1, std::max(z0, z1)}, color);
}
} // namespace

StaticMesh stationBuilding(int side, double offset, double length, double depth, int floors) {
    MeshMaker m;
    const f32 s = side < 0 ? -1.0f : 1.0f, x0 = f32(offset) * s, x1 = f32(offset + depth) * s, L = f32(length) * 0.5f;
    const f32 floorH = 4.0f, H = floorH * f32(std::max(1, floors)) + 0.6f;
    block(m, kConcreteDark, x0 - 0.2f * s, x1 + 0.2f * s, -0.3f, 0.4f, -L - 0.2f, L + 0.2f); // plinth
    block(m, kWall, x0, x1, 0.4f, H, -L, L);
    block(m, kRoof, x0 - 1.2f * s, x1 + 0.4f * s, H, H + 0.35f, -L - 0.6f, L + 0.6f); // roof slab, eaves over the front
    // window bands on the track side (and the far side), a door in the middle, the name board
    for (int f = 0; f < std::max(1, floors); ++f) {
        const f32 y = 0.4f + floorH * f32(f);
        for (f32 z = -L + 2.0f; z + 2.4f <= L - 1.0f; z += 3.2f) {
            if (f == 0 && std::abs(z + 1.2f) < 3.0f) continue; // the entrance
            block(m, kGlass, x0 - 0.06f * s, x0 + 0.02f * s, y + 1.0f, y + 3.0f, z, z + 2.4f);
            block(m, kGlass, x1 - 0.02f * s, x1 + 0.06f * s, y + 1.0f, y + 3.0f, z, z + 2.4f);
        }
    }
    block(m, kGlass, x0 - 0.08f * s, x0 + 0.02f * s, 0.4f, 3.2f, -2.2f, 2.2f);                     // entrance doors
    block(m, kRoof, x0 - 2.5f * s, x0, 3.4f, 3.6f, -3.0f, 3.0f);                                   // entrance canopy
    block(m, rgb(24, 64, 140), x0 - 0.12f * s, x0 - 0.02f * s, H - 1.4f, H - 0.4f, -L * 0.45f, L * 0.45f); // name board
    return m.take();
}

StaticMesh noiseBarrierPiece(int side, double offset, double height) {
    MeshMaker m;
    const f32 s = side < 0 ? -1.0f : 1.0f, x = f32(offset) * s, H = f32(std::max(1.0, height)), P = f32(kPiece);
    block(m, kConcreteDark, x - 0.15f, x + 0.15f, -0.6f, 0.8f, 0.0f, P);                    // foot
    block(m, kPanel, x - 0.06f, x + 0.06f, 0.8f, H - 0.8f, 0.0f, P);                         // absorbing panels
    for (f32 y = 1.6f; y < H - 0.9f; y += 0.8f) block(m, kSteel, x - 0.08f, x + 0.08f, y, y + 0.05f, 0.0f, P); // panel joints
    block(m, kClear, x - 0.02f, x + 0.02f, H - 0.8f, H, 0.0f, P);                            // clear top band
    block(m, kSteel, x - 0.12f, x + 0.12f, -0.6f, H + 0.05f, -0.1f, 0.1f);                   // H post
    return m.take();
}

StaticMesh bridgePiece(double width, double pierHeight) {
    MeshMaker m;
    const f32 W = f32(std::max(6.0, width)) * 0.5f, P = f32(kPiece);
    block(m, kConcrete, -W, W, -1.25f, -0.55f, 0.0f, P);                 // deck slab (ballast on top)
    block(m, kConcreteDark, -W * 0.55f, W * 0.55f, -3.0f, -1.25f, 0.0f, P); // box girder
    for (const f32 sx : {-1.0f, 1.0f}) {
        block(m, kConcrete, sx * (W - 0.25f), sx * W, -0.55f, 0.75f, 0.0f, P);       // parapet
        block(m, kSteel, sx * (W - 0.2f), sx * (W - 0.05f), 0.75f, 1.25f, 0.0f, P);  // railing
        block(m, kConcreteDark, sx * W, sx * (W + 0.05f), -1.25f, -0.55f, 0.0f, P);  // drip edge
    }
    if (pierHeight > 3.2) {
        const f32 bottom = -f32(pierHeight);
        block(m, kConcrete, -W * 0.7f, W * 0.7f, -3.8f, -3.0f, P * 0.5f - 1.2f, P * 0.5f + 1.2f); // pier cap
        block(m, kConcrete, -1.6f, 1.6f, bottom + 1.0f, -3.8f, P * 0.5f - 1.0f, P * 0.5f + 1.0f);
        block(m, kConcreteDark, -2.6f, 2.6f, bottom, bottom + 1.0f, P * 0.5f - 2.0f, P * 0.5f + 2.0f); // footing
    }
    return m.take();
}

namespace {
// The arch opening, right foot → crown → left foot (y from 0.6 below the rail).
std::vector<glm::vec2> archProfile(f32 r, f32 hs) {
    std::vector<glm::vec2> inner{{r, -0.6f}, {r, hs}};
    constexpr int kArch = 16;
    for (int i = 1; i < kArch; ++i) {
        const f32 a = std::numbers::pi_v<f32> * f32(i) / f32(kArch);
        inner.push_back(glm::vec2(0.0f, hs) + r * glm::vec2(std::cos(a), std::sin(a)));
    }
    inner.push_back({-r, hs}), inner.push_back({-r, -0.6f});
    return inner;
}
} // namespace

StaticMesh tunnelLiningPiece(double width, double wall, double length) {
    MeshMaker m;
    const f32 r = f32(std::max(4.0, width)) * 0.5f, hs = f32(std::max(1.0, wall)), L = f32(length);
    const std::vector<glm::vec2> a = archProfile(r, hs);
    SubMesh& lining = m.part(kConcreteDark);
    for (std::size_t i = 0; i + 1 < a.size(); ++i) m.quad(lining, {a[i], 0.0f}, {a[i], L}, {a[i + 1], L}, {a[i + 1], 0.0f});
    for (const f32 sx : {-1.0f, 1.0f}) block(m, kConcrete, sx * (r - 1.0f), sx * r, -0.6f, 0.3f, 0.0f, L); // walkways
    block(m, rgb(78, 76, 72), -r, r, -0.9f, -0.55f, 0.0f, L);                                         // invert (floor)
    return m.take();
}

StaticMesh tunnelPortal(double width, double wall) {
    MeshMaker m;
    const f32 r = f32(std::max(4.0, width)) * 0.5f, hs = f32(std::max(1.0, wall)), Wo = r + 3.0f, Ho = hs + r + 2.5f;
    // the arch opening and the outer face, point for point (a ring of quads): the opening runs
    // from the right foot over the crown to the left foot, the face boundary likewise
    std::vector<glm::vec2> inner, outer;
    inner.push_back({r, -0.6f}), outer.push_back({Wo, -0.6f});
    inner.push_back({r, hs}), outer.push_back({Wo, hs});
    constexpr int kArch = 16;
    for (int i = 1; i < kArch; ++i) {
        const f32 a = std::numbers::pi_v<f32> * f32(i) / f32(kArch);
        const glm::vec2 d(std::cos(a), std::sin(a));
        inner.push_back(glm::vec2(0.0f, hs) + r * d);
        // the face boundary point in that direction from the arch centre
        const f32 t = std::min(std::abs(d.x) > 1e-4f ? Wo / std::abs(d.x) : 1e9f, (Ho - hs) / d.y);
        outer.push_back(glm::vec2(0.0f, hs) + t * d);
    }
    inner.push_back({-r, hs}), outer.push_back({-Wo, hs});
    inner.push_back({-r, -0.6f}), outer.push_back({-Wo, -0.6f});
    SubMesh& face = m.part(kConcrete);
    for (std::size_t i = 0; i + 1 < inner.size(); ++i) // facing −z (the approaching train)
        m.quad(face, {outer[i], 0.0f}, {inner[i], 0.0f}, {inner[i + 1], 0.0f}, {outer[i + 1], 0.0f});
    // the headwall's top and sides, a little thickness
    block(m, kConcreteDark, -Wo - 0.4f, Wo + 0.4f, Ho, Ho + 0.6f, -0.3f, 1.2f);
    block(m, kConcreteDark, Wo, Wo + 0.4f, -0.6f, Ho, -0.3f, 1.2f);
    block(m, kConcreteDark, -Wo - 0.4f, -Wo, -0.6f, Ho, -0.3f, 1.2f);
    // the lining's first metres, seen from inside
    constexpr f32 kDepth = 12.0f;
    SubMesh& lining = m.part(kConcreteDark);
    for (std::size_t i = 0; i + 1 < inner.size(); ++i)
        m.quad(lining, {inner[i], 0.0f}, {inner[i], kDepth}, {inner[i + 1], kDepth}, {inner[i + 1], 0.0f});
    return m.take();
}

StaticMesh levelCrossing(double roadWidth) {
    MeshMaker m;
    const f32 w = f32(std::max(3.0, roadWidth)) * 0.5f, reach = 7.0f;
    block(m, kAsphalt, -reach, -1.0f, -0.25f, 0.12f, -w, w);  // road up to the crossing panels
    block(m, kAsphalt, 1.0f, reach, -0.25f, 0.12f, -w, w);
    block(m, rgb(92, 90, 86), -0.66f, 0.66f, -0.25f, 0.15f, -w, w); // rubber panels between the rails
    for (const f32 sx : {-1.0f, 1.0f}) {
        block(m, rgb(92, 90, 86), sx * 0.82f, sx * 1.0f, -0.25f, 0.15f, -w, w);
        block(m, kWhite, sx * 2.4f, sx * 2.7f, 0.121f, 0.125f, -w, w); // stop lines
    }
    // the signals and barriers: road side −z on the left, +z on the right (each faces its traffic)
    for (const f32 sz : {-1.0f, 1.0f}) {
        const f32 x = -sz * 3.2f, z = sz * (w + 0.6f);
        block(m, kBlack, x - 0.08f, x + 0.08f, 0.0f, 3.6f, z - 0.08f, z + 0.08f);                 // post
        for (int k = 0; k < 7; ++k) block(m, k % 2 ? kBlack : kYellow, x - 0.1f, x + 0.1f, 0.2f + 0.2f * f32(k), 0.4f + 0.2f * f32(k), z - 0.1f, z + 0.1f);
        // the crossbuck (X): two boards crossing
        for (const f32 a : {0.6f, -0.6f}) {
            const glm::vec3 c(x, 3.2f, z - sz * 0.12f), u(std::cos(a), std::sin(a), 0.0f), v(-std::sin(a), std::cos(a), 0.0f), n(0.0f, 0.0f, 0.03f);
            const glm::vec3 hu = u * 0.65f, hv = v * 0.12f;
            m.box8(m.part(kWhite), {{c - hu - hv - n, c + hu - hv - n, c + hu + hv - n, c - hu + hv - n, c - hu - hv + n, c + hu - hv + n, c + hu + hv + n, c - hu + hv + n}});
        }
        // the two lamps and their hoods
        for (const f32 dx : {-0.3f, 0.3f}) {
            block(m, kBlack, x + dx - 0.16f, x + dx + 0.16f, 2.2f, 2.52f, z - sz * 0.1f, z - sz * 0.02f);
            block(m, kLamp, x + dx - 0.11f, x + dx + 0.11f, 2.25f, 2.47f, z - sz * 0.14f, z - sz * 0.1f);
        }
        block(m, kBlack, x - 0.55f, x + 0.55f, 2.34f, 2.38f, z - sz * 0.06f, z - sz * 0.02f); // lamp bar
        // the barrier: a machine box and the arm raised (red / white)
        const f32 bx = x - sz * 0.9f;
        block(m, kYellow, bx - 0.25f, bx + 0.25f, 0.0f, 1.1f, z - 0.25f, z + 0.25f);
        for (int k = 0; k < 8; ++k) block(m, k % 2 ? kWhite : kRed, bx - 0.05f, bx + 0.05f, 1.1f + 0.6f * f32(k), 1.7f + 0.6f * f32(k), z - 0.05f, z + 0.05f);
    }
    return m.take();
}

ObjectId stationBuildingObject(ObjectLibrary& lib, int side, double offset, double length, double depth, int floors) {
    return lib.addProcedural(std::format("asset/station-building/{}/{:.2f}/{:.1f}/{:.1f}/{}", side, offset, length, depth, floors),
                             [=] { return stationBuilding(side, offset, length, depth, floors); });
}
ObjectId noiseBarrierObject(ObjectLibrary& lib, int side, double offset, double height) {
    return lib.addProcedural(std::format("asset/noise-barrier/{}/{:.2f}/{:.2f}", side, offset, height), [=] { return noiseBarrierPiece(side, offset, height); });
}
ObjectId bridgeObject(ObjectLibrary& lib, double width, double pierHeight) {
    return lib.addProcedural(std::format("asset/bridge/{:.2f}/{:.1f}", width, pierHeight), [=] { return bridgePiece(width, pierHeight); });
}
ObjectId tunnelPortalObject(ObjectLibrary& lib, double width, double wall) {
    return lib.addProcedural(std::format("asset/tunnel-portal/{:.2f}/{:.2f}", width, wall), [=] { return tunnelPortal(width, wall); });
}
ObjectId tunnelLiningObject(ObjectLibrary& lib, double width, double wall, double length) {
    return lib.addProcedural(std::format("asset/tunnel-lining/{:.2f}/{:.2f}/{:.2f}", width, wall, length), [=] { return tunnelLiningPiece(width, wall, length); });
}
ObjectId levelCrossingObject(ObjectLibrary& lib, double roadWidth) {
    return lib.addProcedural(std::format("asset/level-crossing/{:.2f}", roadWidth), [=] { return levelCrossing(roadWidth); });
}

} // namespace ots::assets
