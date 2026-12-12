#include "route/ScreenDoors.hpp"

#include "bve/FunctionScript.hpp"
#include "phx/core/Log.hpp"
#include "route/MeshMaker.hpp"

#include <format>
#include <memory>
#include <vector>

namespace ots::psd {

namespace {

const u32 kFrame = rgb(206, 209, 213);   // powder-coated posts, header
const u32 kSteel = rgb(168, 171, 175);   // stainless sill, leaf frames
const u32 kKick = rgb(150, 154, 160);    // kick plates
const u32 kBlue = rgb(24, 72, 160);      // the band along the header and across the leaves
const u32 kGlass = rgb(150, 176, 182, 64);
const u32 kLamp = rgb(60, 14, 12);       // door state lamp (unlit)
const u32 kWhite = rgb(236, 238, 240);

constexpr f32 kSill = 0.03f, kDoorTop = 2.15f, kHeaderTop = 2.6f;
constexpr f32 kLeafX0 = 0.0f, kLeafX1 = 0.04f;     // the leaves' plane (from the door face)
constexpr f32 kPanelX0 = 0.07f, kPanelX1 = 0.11f;  // the fixed panels' plane, behind it

// Boxes in piece space with x mirrored to the platform's side.
struct Maker {
    MeshMaker m;
    f32 sd, H;
    void box(f32 xa, f32 xb, f32 ya, f32 yb, f32 za, f32 zb, u32 c) {
        const f32 x0 = sd * (f32(kSetBack) + xa), x1 = sd * (f32(kSetBack) + xb);
        m.box({std::min(x0, x1), H + ya, std::min(za, zb)}, {std::max(x0, x1), H + yb, std::max(za, zb)}, c);
    }
    void glass(f32 xa, f32 xb, f32 ya, f32 yb, f32 za, f32 zb) {
        box(xa, xb, ya, yb, za, zb, kGlass);
        SubMesh& g = m.part(kGlass);
        g.material.roughness = 0.05f;
    }
};

} // namespace

StaticMesh framePiece(int side, double height) {
    Maker k{{}, side < 0 ? -1.0f : 1.0f, f32(height)};
    const f32 L = f32(kPiece), w = f32(kLeafWidth);
    k.box(-0.03f, 0.22f, 0.0f, kSill, 0.0f, L, kSteel); // sill, the leaves' track
    // fixed panels between the doorways: framed glass over a kick plate
    std::vector<std::pair<f32, f32>> fixed;
    f32 z = 0.0f;
    for (const double c : kDoorways) {
        fixed.emplace_back(z, f32(c) - w);
        z = f32(c) + w;
    }
    fixed.emplace_back(z, L);
    for (const auto& [z0, z1] : fixed) {
        k.box(kPanelX0, kPanelX1, kSill, 0.3f, z0, z1, kKick);
        k.glass(kPanelX0 + 0.01f, kPanelX1 - 0.01f, 0.3f, kDoorTop - 0.06f, z0 + 0.06f, z1 - 0.06f);
        k.box(kPanelX0, kPanelX1, kDoorTop - 0.06f, kDoorTop, z0, z1, kFrame);
        k.box(kPanelX0 - 0.005f, kPanelX1 + 0.005f, 1.2f, 1.32f, z0 + 0.06f, z1 - 0.06f, kBlue); // band on the glass, level with the leaves
    }
    // posts: the jambs stand behind the leaves' plane (they slide past them), the joints between
    // pieces through both planes
    for (const double c : kDoorways)
        for (const f32 zj : {f32(c) - w, f32(c) + w}) k.box(kPanelX0 - 0.01f, 0.22f, kSill, kDoorTop, zj - 0.06f, zj + 0.06f, kFrame);
    k.box(-0.03f, 0.22f, kSill, kDoorTop, 0.0f, 0.05f, kFrame);
    k.box(-0.03f, 0.22f, kSill, kDoorTop, L - 0.05f, L, kFrame);
    // the header box over the whole piece: the blue band on both faces, a lamp over each doorway
    // (platform side) and a white door-number plate (track side)
    k.box(-0.04f, 0.36f, kDoorTop, kHeaderTop, 0.0f, L, kFrame);
    k.box(-0.045f, -0.04f, kHeaderTop - 0.16f, kHeaderTop - 0.1f, 0.0f, L, kBlue);
    k.box(0.36f, 0.365f, kHeaderTop - 0.16f, kHeaderTop - 0.1f, 0.0f, L, kBlue);
    for (const double c : kDoorways) {
        k.box(0.36f, 0.41f, kDoorTop + 0.05f, kDoorTop + 0.15f, f32(c) - 0.12f, f32(c) + 0.12f, kLamp);
        k.box(-0.05f, -0.045f, kDoorTop + 0.06f, kDoorTop + 0.2f, f32(c) - 0.15f, f32(c) + 0.15f, kWhite);
    }
    return k.m.take();
}

StaticMesh leaf(int side, double height, int dir) {
    Maker k{{}, side < 0 ? -1.0f : 1.0f, f32(height)};
    const f32 w = f32(kLeafWidth), d = dir < 0 ? -1.0f : 1.0f;
    const f32 za = std::min(0.0f, d * w), zb = std::max(0.0f, d * w); // the leaf's span from the doorway centre
    const f32 fr = 0.05f;
    // stainless frame, glass, the blue band at eye level and a pull strip on the meeting edge
    k.box(kLeafX0, kLeafX1, kSill + 0.01f, kSill + 0.12f, za, zb, kSteel);
    k.box(kLeafX0, kLeafX1, kDoorTop - 0.07f, kDoorTop - 0.01f, za, zb, kSteel);
    k.box(kLeafX0, kLeafX1, kSill + 0.01f, kDoorTop - 0.01f, za, za + fr, kSteel);
    k.box(kLeafX0, kLeafX1, kSill + 0.01f, kDoorTop - 0.01f, zb - fr, zb, kSteel);
    k.glass(kLeafX0 + 0.012f, kLeafX1 - 0.012f, kSill + 0.12f, kDoorTop - 0.07f, za + fr, zb - fr);
    k.box(kLeafX0 - 0.004f, kLeafX1 + 0.004f, 1.2f, 1.32f, za + fr, zb - fr, kBlue);
    k.box(kLeafX0 - 0.004f, kLeafX1 + 0.004f, 1.34f, 1.37f, za + fr, zb - fr, kWhite);
    const f32 edge = d > 0 ? za : zb; // the meeting edge (at the doorway centre)
    k.box(kLeafX0 - 0.01f, kLeafX1 + 0.01f, 0.9f, 1.15f, edge - 0.015f, edge + 0.015f, rgb(40, 40, 44));
    return k.m.take();
}

ObjectId frameObject(ObjectLibrary& lib, int side, double height) {
    return lib.addProcedural(std::format("psd-frame/{}/{:.3f}", side, height), [side, height] { return framePiece(side, height); });
}

ObjectId leafObject(ObjectLibrary& lib, int side, double height, int dir) {
    return lib.addProcedural(std::format("psd-leaf/{}/{:.3f}/{}", side, height, dir), [side, height, dir] { return leaf(side, height, dir); });
}

ObjectId pieceLeavesObject(ObjectLibrary& lib, int side, double height, const std::string& opening) {
    auto def = std::make_shared<AnimatedDef>();
    std::string err;
    for (const double c : kDoorways)
        for (const int dir : {-1, 1}) {
            AnimatedPart p;
            p.states.push_back(leafObject(lib, side, height, dir));
            p.position = {0.0f, 0.0f, f32(c)};
            p.translateFn[2] = Function::compile(std::format("{:.3f}*({})", dir * kTravel, opening), &err);
            if (!p.translateFn[2]) phx::log::error("screen doors: cannot compile '{}': {}", opening, err);
            def->parts.push_back(std::move(p));
        }
    return lib.addAnimated(std::format("psd-leaves/{}/{:.3f}/{}", side, height, opening), std::move(def), f32(kPiece));
}

} // namespace ots::psd
