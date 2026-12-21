#include <cstdlib>
#include <cstdio>
#include "route/NativeRoute.hpp"

#include "route/DesignRules.hpp"
#include "route/ExternalAssets.hpp"
#include "route/AssetLibrary.hpp"
#include "route/MeshMaker.hpp"
#include "route/TrackBuilder.hpp"
#include "route/WorldRoute.hpp"

#include "bve/FunctionScript.hpp"
#include "content/PackageSet.hpp"
#include "i18n/Catalog.hpp"
#include "sim/Traffic.hpp"
#include "util/JSON.hpp"
#include "util/Paths.hpp"
#include "util/Text.hpp"

#include "phx/core/Log.hpp"

#include <glm/gtc/quaternion.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <format>
#include <functional>
#include <limits>
#include <map>
#include <unordered_map>
#include <tuple>

namespace ots {
namespace {

constexpr double kInf = std::numeric_limits<double>::infinity();

glm::dvec2 rotate2(glm::dvec2 v, double c, double s) { return {v.x * c - v.y * s, v.x * s + v.y * c}; }

// A signal lamp's lens: lit lamps glow, but not at the full strength a plain emissive colour gets,
// which the eye's adaptation at night (auto exposure) turns into a white blob: kLampGlow keeps the
// lit colour (red, blue, …) readable in the dark and in daylight alike.
constexpr f32 kLampGlow = 0.35f;
SubMesh& lampLens(MeshMaker& m, u32 color, bool lit) {
    if (!lit) return m.part(color, 0u);
    // the lit lens itself dark, its colour from the glow (a plainly bright lens saturates at night)
    const u32 r = color & 0xFFu, g = (color >> 8) & 0xFFu, b = (color >> 16) & 0xFFu; // (rgb() packs red lowest)
    SubMesh& p = m.part(rgb(u8(r * 0.3f), u8(g * 0.3f), u8(b * 0.3f)), color & 0xFFFFFFu);
    p.material.emissiveStrength = kLampGlow;
    return p;
}

// Korean colour-light block signal (색등식, 4 lamps top→bottom Y, G, R, Y): one mesh per aspect
// (0 R, 1 YY, 2 Y, 3 YG, 4 G). Concrete foundation, round steel mast with a ladder behind,
// black backplate and housing, every lamp a 200 mm lens under a hood (plates and route
// indicators under it are the route's objects).
// The mast stands at the origin (rail level), the lamps face −z (the train).
StaticMesh signalMesh(int aspect, bool capsule = false) {
    MeshMaker m;
    const u32 steel = rgb(150, 152, 156), black = rgb(18, 18, 20), housing = rgb(34, 34, 37);
    m.box({-0.35f, -0.95f, -0.35f}, {0.35f, -0.55f, 0.35f}, rgb(165, 162, 155)); // foundation
    m.tube(m.part(steel), {0.0f, -0.6f, 0.0f}, {0, 1, 0}, 6.5f, 0.09f, 16);    // mast
    m.tube(m.part(steel), {0.0f, 5.9f, 0.0f}, {0, 1, 0}, 0.04f, 0.12f, 16);     // cap
    // ladder behind the mast
    SubMesh& lad = m.part(rgb(120, 122, 126));
    for (const f32 x : {-0.2f, 0.2f}) m.rod(lad, {x, 0.3f, 0.28f}, {x, 5.4f, 0.28f}, 0.018f, 6);
    for (f32 y = 0.6f; y < 5.4f; y += 0.3f) m.rod(lad, {-0.2f, y, 0.28f}, {0.2f, y, 0.28f}, 0.012f, 6);
    for (const f32 y : {1.0f, 3.0f, 5.0f}) m.rod(lad, {0.0f, y, 0.0f}, {0.0f, y, 0.28f}, 0.02f, 6);
    // head: backplate, housing, bracket to the mast
    if (capsule) { // 장내신호기: a rounded backplate (a box between two half discs)
        m.box({-0.32f, 4.62f, -0.245f}, {0.32f, 5.50f, -0.215f}, black);
        for (const f32 y : {4.62f, 5.50f}) m.tube(m.part(black), {0.0f, y, -0.215f}, {0, 0, -1}, 0.03f, 0.32f, 28);
    } else {
        m.box({-0.32f, 4.30f, -0.245f}, {0.32f, 5.82f, -0.215f}, black);
    }
    m.box({-0.17f, 4.36f, -0.215f}, {0.17f, 5.76f, -0.05f}, housing);
    m.box({-0.06f, 4.6f, -0.05f}, {0.06f, 5.5f, 0.0f}, housing);
    const std::array<u32, 4> on{rgb(255, 196, 40), rgb(60, 255, 150), rgb(255, 40, 50), rgb(255, 196, 40)};
    const std::array<u32, 4> off{rgb(58, 46, 22), rgb(18, 50, 32), rgb(58, 18, 18), rgb(58, 46, 22)};
    constexpr std::array<std::array<bool, 4>, 6> lamps{{{false, false, true, false},   // R
                                                         {true, false, false, true},    // YY
                                                         {false, false, false, true},   // Y
                                                         {true, true, false, false},    // YG
                                                         {false, true, false, false},   // G
                                                         {false, false, false, false}}}; // 5: extinguished (every lamp dark)
    const auto& state = lamps[std::size_t(std::clamp(aspect, 0, 5))];
    SubMesh& hood = m.part(rgb(24, 24, 27));
    hood.doubleSided = true;
    for (std::size_t i = 0; i < 4; ++i) {
        const f32 y = 5.58f - f32(i) * 0.34f;
        const u32 c = state[i] ? on[i] : off[i];
        m.tube(lampLens(m, c, state[i]), {0.0f, y, -0.245f}, {0, 0, -1}, 0.012f, 0.10f, 20);         // lens
        m.tube(m.part(rgb(10, 10, 11)), {0.0f, y, -0.243f}, {0, 0, -1}, 0.004f, 0.125f, 20);                             // lens ring
        m.tube(hood, {0.0f, y, -0.245f}, {0, 0, -1}, 0.24f, 0.13f, 14, false, 3.14159f - 0.6f, 6.28318f + 0.6f);         // hood
    }
    return m.take();
}

// One 10 m piece of a side platform (z 0 → 10 forward), its edge at x = 0, extending to `side`
// (−1 left, 1 right) `width` m; top `height` m above the rail. Tactile strip behind the edge;
// with `canopy` a roof on posts.
constexpr double kPlatformPiece = 10.0;
StaticMesh platformPiece(int side, double height, double width, bool canopy) {
    MeshMaker m;
    const f32 sd = f32(side), H = f32(height), W = f32(width), L = f32(kPlatformPiece);
    auto box = [&](f32 xa, f32 xb, f32 y0, f32 y1, f32 z0, f32 z1, u32 c) { m.box({std::min(sd * xa, sd * xb), y0, z0}, {std::max(sd * xa, sd * xb), y1, z1}, c); };
    box(0.0f, W, -0.9f, H, 0.0f, L, rgb(175, 172, 165));
    // photographed surfaces over it when tools/FetchAssets.sh fetched them: paving on top, concrete
    // on the wall facing the track (laid by metres, so pieces join seamlessly)
    auto textured = [&](const assets::TextureSet* t, u32 tag, glm::vec3 a, glm::vec3 b, glm::vec3 c, glm::vec3 d, glm::vec2 ua, glm::vec2 ub, glm::vec2 uc, glm::vec2 ud) {
        if (!t) return;
        SubMesh& p = m.part(tag);
        p.material.texture = t->albedo, p.material.normalTexture = t->normal, p.material.ormTexture = t->orm, p.material.wrap = WrapMode::Repeat;
        const glm::vec3 n = glm::normalize(glm::cross(b - a, d - a));
        const u32 base = u32(p.vertices.size());
        const f32 k = 1.0f / f32(t->tile);
        p.vertices.push_back({a, n, ua * k}), p.vertices.push_back({b, n, ub * k}), p.vertices.push_back({c, n, uc * k}), p.vertices.push_back({d, n, ud * k});
        p.indices.insert(p.indices.end(), {base, base + 1, base + 2, base, base + 2, base + 3});
    };
    {
        const f32 x1 = sd * W, y = H + 0.002f;
        const glm::vec3 a{0.0f, y, 0.0f}, b{0.0f, y, L}, c{x1, y, L}, d{x1, y, 0.0f};
        // (the front side is the one cross(b − a, d − a) points to: up on either side)
        if (sd > 0) textured(assets::texture("Tiles038", 1.8, 0.6), rgb(253, 255, 255), a, b, c, d, {0, 0}, {0, L}, {W, L}, {W, 0});
        else textured(assets::texture("Tiles038", 1.8, 0.6), rgb(253, 255, 255), a, d, c, b, {0, 0}, {W, 0}, {W, L}, {0, L});
        const f32 xf = -sd * 0.002f;
        const glm::vec3 fa{xf, -0.9f, 0.0f}, fb{xf, H, 0.0f}, fc{xf, H, L}, fd{xf, -0.9f, L};
        if (sd < 0) textured(assets::texture("Concrete034", 2.0, 0.75), rgb(252, 255, 255), fa, fb, fc, fd, {0, 0}, {0, H + 0.9f}, {L, H + 0.9f}, {L, 0});
        else textured(assets::texture("Concrete034", 2.0, 0.75), rgb(252, 255, 255), fa, fd, fc, fb, {0, 0}, {L, 0}, {L, H + 0.9f}, {0, H + 0.9f});
    }
    box(0.0f, 0.06f, H, H + 0.005f, 0.0f, L, rgb(235, 235, 230));  // edge line
    box(0.6f, 0.9f, H, H + 0.006f, 0.0f, L, rgb(230, 200, 40));    // tactile strip
    if (canopy) {
        box(W - 1.2f, W - 1.0f, H, H + 3.2f, 4.9f, 5.1f, rgb(120, 120, 125));
        box(1.0f, W + 0.2f, H + 3.2f, H + 3.35f, 0.0f, L, rgb(200, 205, 210));
    }
    return m.take();
}

// Fouling point marker (차량접촉한계표): a low white post with a red top, between two tracks.
StaticMesh foulingMarkMesh() {
    MeshMaker m;
    m.box({-0.07f, -0.75f, -0.07f}, {0.07f, -0.05f, 0.07f}, rgb(235, 235, 230));
    m.box({-0.075f, -0.05f, -0.075f}, {0.075f, 0.05f, 0.075f}, rgb(200, 30, 30));
    return m.take();
}

// Seven-segment digits on a plate facing −z (`face` −1: seen from −z, +x to the right) or +z
// (`face` +1: mirrored, so it reads right), centred at (cx, cy), `dh` high, on the plane z = zFace.
void sevenSegment(MeshMaker& m, const std::string& digits, f32 cx, f32 cy, f32 dh, u32 color, f32 zFace, int face) {
    static constexpr std::array<u8, 10> seg{0x3F, 0x06, 0x5B, 0x4F, 0x66, 0x6D, 0x7D, 0x07, 0x7F, 0x6F};
    const f32 dw = dh * 0.55f, gap = dh * 0.22f, st = dh * 0.14f, half = 0.5f * dh;
    const f32 textW = f32(digits.size()) * dw + f32(std::max<std::size_t>(digits.size(), 1) - 1) * gap;
    const f32 z0 = zFace, z1 = zFace + f32(face) * 0.004f;
    auto bar = [&](f32 xa, f32 ya, f32 xb, f32 yb) {
        const f32 xs = f32(-face);
        m.box({cx + std::min(xs * xa, xs * xb), cy + std::min(ya, yb), std::min(z0, z1)}, {cx + std::max(xs * xa, xs * xb), cy + std::max(ya, yb), std::max(z0, z1)}, color);
    };
    for (std::size_t i = 0; i < digits.size(); ++i) {
        if (digits[i] < '0' || digits[i] > '9') continue;
        const u8 sg = seg[std::size_t(digits[i] - '0')];
        const f32 x0 = -0.5f * textW + f32(i) * (dw + gap), x1 = x0 + dw;
        if (sg & 0x01) bar(x0, half - st, x1, half);
        if (sg & 0x02) bar(x1 - st, 0.0f, x1, half);
        if (sg & 0x04) bar(x1 - st, -half, x1, 0.0f);
        if (sg & 0x08) bar(x0, -half, x1, -half + st);
        if (sg & 0x10) bar(x0, -half, x0 + st, 0.0f);
        if (sg & 0x20) bar(x0, 0.0f, x0 + st, half);
        if (sg & 0x40) bar(x0, -0.5f * st, x1, 0.5f * st);
    }
}

// A few Hangul syllables as strokes (a sign's text needs no font): each glyph is drawn in a unit
// square (x to the right, y up) from bars, scaled to `h` high, centred at (cx, cy), on z = zFace,
// facing −z. Only the syllables the signs use: 정 지.
void hangul(MeshMaker& m, SubMesh& ink, std::string_view glyph, f32 cx, f32 cy, f32 h, f32 zFace) {
    struct Bar {
        f32 x0, y0, x1, y1;
    };
    static const std::map<std::string, std::vector<Bar>, std::less<>> glyphs{
        {"정", {{0.03f, 0.90f, 0.52f, 0.90f}, {0.28f, 0.90f, 0.07f, 0.56f}, {0.28f, 0.76f, 0.52f, 0.56f}, // ㅈ
                {0.82f, 0.50f, 0.82f, 1.00f}, {0.64f, 0.76f, 0.82f, 0.76f},                               // ㅓ
                {0.30f, 0.34f, 0.70f, 0.34f}, {0.30f, 0.06f, 0.70f, 0.06f}, {0.30f, 0.06f, 0.30f, 0.34f}, {0.70f, 0.06f, 0.70f, 0.34f}}}, // ㅇ
        {"지", {{0.03f, 0.84f, 0.60f, 0.84f}, {0.31f, 0.84f, 0.07f, 0.14f}, {0.31f, 0.52f, 0.60f, 0.14f}, // ㅈ
                {0.86f, 0.04f, 0.86f, 0.96f}}}};                                                           // ㅣ
    const auto it = glyphs.find(glyph);
    if (it == glyphs.end()) return;
    const f32 w = 0.10f * h;
    for (const Bar& b : it->second) {
        const glm::vec2 a((b.x0 - 0.5f) * h + cx, (b.y0 - 0.5f) * h + cy), c((b.x1 - 0.5f) * h + cx, (b.y1 - 0.5f) * h + cy);
        glm::vec2 d = c - a;
        const f32 len = glm::length(d);
        if (len < 1e-6f) continue;
        d /= len;
        const glm::vec2 n(-d.y, d.x), e = n * (0.5f * w), ext = d * (0.5f * w), a2 = a - ext, c2 = c + ext;
        m.quad(ink, {a2.x - e.x, a2.y - e.y, zFace}, {c2.x - e.x, c2.y - e.y, zFace}, {c2.x + e.x, c2.y + e.y, zFace}, {a2.x + e.x, a2.y + e.y, zFace});
    }
}

// A rounded square plate (corner radius r) facing −z, centred at (cx, cy), w × h, on z = zFace
// (thickness t towards +z).
void roundedPlate(MeshMaker& m, f32 cx, f32 cy, f32 w, f32 h, f32 r, f32 zFace, f32 t, u32 color) {
    m.box({cx - 0.5f * w + r, cy - 0.5f * h, zFace}, {cx + 0.5f * w - r, cy + 0.5f * h, zFace + t}, color);
    m.box({cx - 0.5f * w, cy - 0.5f * h + r, zFace}, {cx + 0.5f * w, cy + 0.5f * h - r, zFace + t}, color);
    SubMesh& p = m.part(color);
    for (const f32 sx : {-1.0f, 1.0f})
        for (const f32 sy : {-1.0f, 1.0f}) m.tube(p, {cx + sx * (0.5f * w - r), cy + sy * (0.5f * h - r), zFace + t}, {0, 0, -1}, t, r, 10);
}

// 거리표 (선로 표지, the design seen along the lines): on a post beside the track a yellow rounded
// plate with the km in black and, under it, a blue square with the hundreds digit in white, on both
// faces. `major` (a whole km): the plates are larger. The post stands at the origin (rail level);
// the plates face ±z (read by trains from either way).
StaticMesh kmPostMesh(int whole, int hundreds, bool major) {
    MeshMaker m;
    const u32 steel = rgb(150, 152, 156), black = rgb(16, 16, 18), yellow = rgb(247, 200, 28), blue = rgb(24, 80, 190), white = rgb(246, 246, 240), base = rgb(150, 148, 142);
    const f32 s = major ? 1.0f : 0.8f;
    const f32 pw = 0.40f * s, ph = 0.34f * s, bw = 0.34f * s;          // yellow plate, blue square
    const f32 yBlue0 = 1.05f, yBlue1 = yBlue0 + bw, yYel0 = yBlue1 + 0.04f * s, yYel1 = yYel0 + ph;
    const f32 pt = 0.03f;
    m.box({-0.12f, -0.75f, -0.12f}, {0.12f, -0.45f, 0.12f}, base);                                                  // footing in the ballast
    m.tube(m.part(steel), {0.0f, -0.5f, 0.0f}, {0, 1, 0}, yYel1 + 0.5f + 0.1f, 0.04f, 10);                         // post
    const std::string km = std::to_string(std::abs(whole)), h = std::to_string(std::abs(hundreds) % 10);
    for (const int face : {-1, 1}) {
        const f32 zf = f32(face) * 0.045f; // the plates just in front of the post on this side
        const f32 zPlate = face < 0 ? zf - pt : zf;
        roundedPlate(m, 0.0f, 0.5f * (yYel0 + yYel1), pw, ph, 0.05f * s, zPlate, pt, yellow);
        m.box({-0.5f * bw, yBlue0, zPlate}, {0.5f * bw, yBlue1, zPlate + pt}, blue);
        const f32 zFace = face < 0 ? zPlate : zPlate + pt;
        sevenSegment(m, km, 0.0f, 0.5f * (yYel0 + yYel1), 0.20f * s * (km.size() > 2 ? 0.8f : 1.0f), black, zFace, face);
        sevenSegment(m, h, 0.0f, 0.5f * (yBlue0 + yBlue1), 0.22f * s, white, zFace, face);
    }
    return m.take();
}

// ---------------------------------------------------------------- reading

std::optional<double> clockOf(const JSON& v) { return v.isString() ? parseClock(v.string()) : std::nullopt; }

} // namespace

StaticMesh nativeSignalMesh(int aspect, bool home) { return signalMesh(aspect, home); }

// 유도신호기 (calling-on signal) and 중계신호기 (repeating signal): small round plates with white
// lamps on a low post, like the shunting signal (their lamps face −z). The calling-on signal has no
// indication until it is cleared: then two white lamps in a diagonal rising to the right. The
// repeating signal repeats its main signal with three white lamps: horizontal (stop), diagonal
// (restricted) or vertical (proceed).
namespace {
StaticMesh whiteLampPlate(const std::vector<glm::vec2>& lamps) {
    MeshMaker m;
    const u32 black = rgb(18, 18, 20), housing = rgb(40, 40, 43), white = rgb(255, 250, 235);
    m.box({-0.25f, -0.55f, -0.25f}, {0.25f, -0.25f, 0.25f}, rgb(165, 162, 155)); // foundation
    m.tube(m.part(rgb(150, 152, 156)), {0.0f, -0.3f, 0.0f}, {0, 1, 0}, 0.75f, 0.06f, 12); // post
    m.tube(m.part(black), {0.0f, 0.78f, -0.07f}, {0, 0, -1}, 0.02f, 0.34f, 28);        // round backplate
    m.box({-0.24f, 0.56f, -0.07f}, {0.24f, 1.0f, 0.02f}, housing);
    SubMesh& hood = m.part(rgb(24, 24, 27));
    hood.doubleSided = true;
    for (const glm::vec2& l : lamps) {
        m.tube(lampLens(m, white, true), {l.x, l.y, -0.09f}, {0, 0, -1}, 0.01f, 0.065f, 16);
        m.tube(hood, {l.x, l.y, -0.09f}, {0, 0, -1}, 0.1f, 0.08f, 12, false, 3.14159f - 0.6f, 6.28318f + 0.6f);
    }
    return m.take();
}
} // namespace
StaticMesh nativeCallingOnSignalMesh(bool lit) {
    // dark: the plate alone (no indication)
    return whiteLampPlate(lit ? std::vector<glm::vec2>{{-0.15f, 0.63f}, {0.15f, 0.93f}} : std::vector<glm::vec2>{});
}
StaticMesh nativeRepeatingSignalMesh(int state) {
    switch (state) {
    case 0: return whiteLampPlate({{-0.2f, 0.78f}, {0.0f, 0.78f}, {0.2f, 0.78f}});          // stop: horizontal
    case 1: return whiteLampPlate({{-0.18f, 0.60f}, {0.0f, 0.78f}, {0.18f, 0.96f}});        // restricted: diagonal
    case 2: return whiteLampPlate({{0.0f, 0.58f}, {0.0f, 0.78f}, {0.0f, 0.98f}});           // proceed: vertical
    default: return whiteLampPlate({});                                                      // extinguished
    }
}

// 출발신호기 (starting signal): the same mast as the colour-light signal, a rounded (capsule) black
// backplate with three lamps top→bottom — yellow, red, blue — of which red lights for stop and
// blue for 출발진행 (proceed). The lamps face −z; the plates and indicators under it are the
// route's objects.
StaticMesh nativeStartingSignalMesh(int state) {
    const bool proceed = state == 1, dark = state >= 2;
    MeshMaker m;
    const u32 steel = rgb(150, 152, 156), black = rgb(18, 18, 20), housing = rgb(34, 34, 37);
    m.box({-0.35f, -0.95f, -0.35f}, {0.35f, -0.55f, 0.35f}, rgb(165, 162, 155)); // foundation
    m.tube(m.part(steel), {0.0f, -0.6f, 0.0f}, {0, 1, 0}, 6.5f, 0.09f, 16);    // mast
    m.tube(m.part(steel), {0.0f, 5.9f, 0.0f}, {0, 1, 0}, 0.04f, 0.12f, 16);     // cap
    SubMesh& lad = m.part(rgb(120, 122, 126));
    for (const f32 x : {-0.2f, 0.2f}) m.rod(lad, {x, 0.3f, 0.28f}, {x, 5.4f, 0.28f}, 0.018f, 6);
    for (f32 y = 0.6f; y < 5.4f; y += 0.3f) m.rod(lad, {-0.2f, y, 0.28f}, {0.2f, y, 0.28f}, 0.012f, 6);
    for (const f32 y : {1.0f, 3.0f, 5.0f}) m.rod(lad, {0.0f, y, 0.0f}, {0.0f, y, 0.28f}, 0.02f, 6);
    // the head: a capsule backplate (a box between two half discs), the housing behind it
    constexpr f32 r = 0.31f, yLow = 4.61f, yHigh = 5.49f;
    m.box({-r, yLow, -0.245f}, {r, yHigh, -0.215f}, black);
    for (const f32 y : {yLow, yHigh}) m.tube(m.part(black), {0.0f, y, -0.215f}, {0, 0, -1}, 0.03f, r, 28);
    m.box({-0.15f, 4.40f, -0.215f}, {0.15f, 5.70f, -0.05f}, housing);
    m.box({-0.06f, 4.6f, -0.05f}, {0.06f, 5.5f, 0.0f}, housing);
    struct Lamp {
        f32 y;
        u32 on, off;
        bool lit;
    };
    const std::array<Lamp, 3> lamps{{{5.46f, rgb(255, 196, 40), rgb(64, 60, 44), false},
                                     {5.05f, rgb(255, 40, 50), rgb(66, 24, 26), !proceed && !dark},
                                     {4.64f, rgb(40, 110, 255), rgb(22, 30, 58), proceed && !dark}}};
    SubMesh& hood = m.part(rgb(24, 24, 27));
    hood.doubleSided = true;
    for (const Lamp& l : lamps) {
        const u32 c = l.lit ? l.on : l.off;
        m.tube(lampLens(m, c, l.lit), {0.0f, l.y, -0.247f}, {0, 0, -1}, 0.012f, 0.10f, 20); // lens
        m.tube(m.part(rgb(10, 10, 11)), {0.0f, l.y, -0.245f}, {0, 0, -1}, 0.004f, 0.125f, 20);                  // lens ring
        m.tube(hood, {0.0f, l.y, -0.247f}, {0, 0, -1}, 0.22f, 0.12f, 14, false, 3.14159f - 0.6f, 6.28318f + 0.6f); // hood
    }
    return m.take();
}

StaticMesh nativeShuntSignalMesh(bool proceed) {
    MeshMaker m;
    const u32 black = rgb(18, 18, 20), housing = rgb(40, 40, 43), white = rgb(255, 250, 235), dark = rgb(46, 46, 44);
    m.box({-0.25f, -0.55f, -0.25f}, {0.25f, -0.25f, 0.25f}, rgb(165, 162, 155)); // foundation
    m.tube(m.part(rgb(150, 152, 156)), {0.0f, -0.3f, 0.0f}, {0, 1, 0}, 0.75f, 0.06f, 12); // post
    // round backplate with the three lamps: bottom left, bottom right, top right
    m.tube(m.part(black), {0.0f, 0.78f, -0.07f}, {0, 0, -1}, 0.02f, 0.34f, 28);
    m.box({-0.24f, 0.56f, -0.07f}, {0.24f, 1.0f, 0.02f}, housing);
    const std::array<glm::vec2, 3> at{{{-0.16f, 0.66f}, {0.16f, 0.66f}, {0.16f, 0.98f}}};
    const std::array<bool, 3> lit = proceed ? std::array{true, false, true} : std::array{true, true, false};
    for (std::size_t i = 0; i < 3; ++i) {
        const u32 c = lit[i] ? white : dark;
        m.tube(lampLens(m, c, lit[i]), {at[i].x, at[i].y, -0.09f}, {0, 0, -1}, 0.01f, 0.065f, 16);
        SubMesh& hood = m.part(rgb(24, 24, 27));
        hood.doubleSided = true;
        m.tube(hood, {at[i].x, at[i].y, -0.09f}, {0, 0, -1}, 0.1f, 0.08f, 12, false, 3.14159f - 0.6f, 6.28318f + 0.6f);
    }
    return m.take();
}
// Trackside signs (표지, rail::SignDef): a post at the origin, the plate facing −z (the train).
//  neutral_*       절연구간 예고·타행·절연구간·역행 (below)
//  stop            열차정지위치표지  white disc in a red ring, "정지" in red, the number of cars (text) on a plate under it
//  speed           속도제한표지      white disc in a yellow ring, the limit (km/h, text) in black
//  buffer          차막이          a steel buffer stop across the track (origin: the track centre) with its 차막이표지
StaticMesh nativeSignMesh(const std::string& kind, const std::string& text) {
    MeshMaker m;
    const u32 steel = rgb(150, 152, 156), black = rgb(16, 16, 18), white = rgb(240, 240, 232), red = rgb(200, 30, 30), yellow = rgb(245, 200, 30);
    if (kind == "buffer") {
        const u32 dark = rgb(60, 58, 55);
        for (const f32 x : {-0.75f, 0.75f}) {
            m.box({x - 0.08f, 0.0f, -0.1f}, {x + 0.08f, 1.0f, 0.1f}, dark);          // uprights on the rails
            m.box({x - 0.08f, 0.0f, 0.1f}, {x + 0.08f, 0.15f, 2.4f}, dark);          // rails back to the anchor
            m.rod(m.part(dark), {x, 0.95f, 0.0f}, {x, 0.1f, 2.2f}, 0.06f, 8);          // struts
        }
        m.box({-1.1f, 0.55f, -0.2f}, {1.1f, 0.95f, -0.08f}, rgb(120, 92, 60));       // the buffer beam
        for (int i = 0; i < 6; ++i) m.box({-1.1f + f32(i) * 0.3667f, 0.56f, -0.21f}, {-1.1f + f32(i) * 0.3667f + 0.1833f, 0.94f, -0.2f}, i % 2 ? white : red);
        // 차막이표지: a square board, white with two black triangles meeting at its middle
        const f32 bz = -0.12f, bx = 0.28f, by0 = 1.0f, by1 = 1.56f, byc = 0.5f * (by0 + by1);
        m.box({-bx, by0, bz}, {bx, by1, bz + 0.03f}, black);
        m.box({-bx + 0.03f, by0 + 0.03f, bz - 0.004f}, {bx - 0.03f, by1 - 0.03f, bz}, white);
        SubMesh& ink = m.part(black);
        ink.doubleSided = true;
        const f32 zi = bz - 0.008f, ix = bx - 0.03f, iy0 = by0 + 0.03f, iy1 = by1 - 0.03f;
        m.quad(ink, {-ix, iy1, zi}, {-ix, iy0, zi}, {0.0f, byc, zi}, {0.0f, byc, zi}); // left
        m.quad(ink, {ix, iy0, zi}, {ix, iy1, zi}, {0.0f, byc, zi}, {0.0f, byc, zi});   // right
        return m.take();
    }
    if (kind == "stop" || kind == "speed") {
        // 열차정지위치표지 (지상용): a white disc with a red ring and "정지" in red, 2.5 m above the
        // ground, and under it a small plate with the number of cars it stops (`text`, "10" if none).
        // 속도제한표지: a white disc in a yellow ring with the limit (km/h, `text`) in black.
        const f32 R = 0.3f, th = 0.02f, z0 = -0.06f, cyD = kind == "stop" ? 2.5f : 2.3f;
        m.box({-0.3f, -0.6f, -0.3f}, {0.3f, -0.35f, 0.3f}, rgb(165, 162, 155)); // footing
        m.tube(m.part(steel), {0.0f, -0.4f, 0.0f}, {0, 1, 0}, cyD + 0.4f, 0.045f, 10); // post
        m.tube(m.part(kind == "stop" ? red : yellow), {0.0f, cyD, z0}, {0, 0, -1}, th, R, 40);
        m.tube(m.part(white), {0.0f, cyD, z0 - th}, {0, 0, -1}, 0.004f, R * 0.80f, 40);
        const f32 zFace = z0 - th - 0.004f;
        if (kind == "stop") {
            SubMesh& ink = m.part(red);
            ink.doubleSided = true;
            hangul(m, ink, "정", -0.095f, cyD, 0.17f, zFace - 0.002f);
            hangul(m, ink, "지", 0.095f, cyD, 0.17f, zFace - 0.002f);
            const f32 py0 = cyD - R - 0.30f, py1 = cyD - R - 0.04f;
            m.box({-0.15f, py0, z0 - 0.03f}, {0.15f, py1, z0}, black);
            m.box({-0.135f, py0 + 0.015f, z0 - 0.034f}, {0.135f, py1 - 0.015f, z0 - 0.03f}, white);
            sevenSegment(m, text.empty() ? std::string("10") : text, 0.0f, 0.5f * (py0 + py1), 0.16f, black, z0 - 0.034f, -1);
        } else {
            sevenSegment(m, text, 0.0f, cyD, text.size() > 2 ? 0.22f : 0.28f, black, zFace, -1);
        }
        return m.take();
    }
    const f32 w = 0.9f, h = 0.9f, y0 = 2.0f, y1 = y0 + h, z = -0.06f;
    m.box({-0.3f, -0.6f, -0.3f}, {0.3f, -0.35f, 0.3f}, rgb(165, 162, 155));         // footing
    m.tube(m.part(steel), {0.0f, -0.4f, 0.0f}, {0, 1, 0}, y1 + 0.35f, 0.045f, 10);   // post
    if (!kind.starts_with("neutral_")) m.box({-0.5f * w - 0.02f, y0 - 0.02f, z}, {0.5f * w + 0.02f, y1 + 0.02f, z + 0.03f}, rgb(40, 40, 42)); // back (the neutral section signs are their own disc or board)
    auto face = [&](f32 xa, f32 ya, f32 xb, f32 yb, f32 lift, u32 c) { m.box({xa, ya, z - lift - 0.003f}, {xb, yb, z - lift}, c); };
    const f32 cx0 = -0.5f * w, cx1 = 0.5f * w, cy = 0.5f * (y0 + y1);
    // 절연구간 표지 (Korean neutral section signs, on the catenary mast's side of the track):
    //  neutral_warning 절연구간 예고: orange disc, two black stripes falling to the right (\\)
    //  neutral_off     타행: white disc, one black stripe (/): power off, coast
    //  neutral_start   절연구간(교-교): white upright board, a red stripe (/)
    //  neutral_on      역행(기관차용): white disc, black ring, red 기: power on again
    if (kind.starts_with("neutral_")) {
        const u32 orange = rgb(240, 120, 20);
        const f32 r = 0.4f, th = 0.02f, cyN = 2.4f, zf = z - th; // disc radius, thickness, centre height, face
        SubMesh& ink = m.part(black);
        ink.doubleSided = true;
        SubMesh& redInk = m.part(red);
        redInk.doubleSided = true;
        auto stripe = [&](SubMesh& p, glm::vec2 dir, f32 offset, f32 width, f32 half, f32 lift) { // a band through the centre (offset across it)
            const glm::vec2 n(-dir.y, dir.x), c = n * offset;
            auto at = [&](glm::vec2 q) { return glm::vec3(q.x, cyN + q.y, zf - lift); };
            m.quad(p, at(c - dir * half - n * (0.5f * width)), at(c + dir * half - n * (0.5f * width)), at(c + dir * half + n * (0.5f * width)), at(c - dir * half + n * (0.5f * width)));
        };
        auto chord = [&](f32 off) { return std::sqrt(std::max(0.0f, r * r - off * off)) - 0.01f; }; // half length of a band inside the disc
        m.box({-0.04f, cyN - 0.06f, z}, {0.04f, cyN + 0.06f, 0.0f}, steel); // bracket to the post
        if (kind == "neutral_start") {
            m.box({-0.25f, cyN - 0.4f, zf}, {0.25f, cyN + 0.4f, z}, white);
            const glm::vec2 d = glm::normalize(glm::vec2(0.5f, 0.8f));
            stripe(redInk, d, 0.0f, 0.12f, 0.45f, 0.002f); // (the board's corners clip it: a little short)
            return m.take();
        }
        m.tube(m.part(kind == "neutral_warning" ? orange : white), {0.0f, cyN, z}, {0, 0, -1}, th, r, 40);
        if (kind == "neutral_warning") {
            const glm::vec2 d = glm::normalize(glm::vec2(1.0f, -1.0f));
            for (const f32 off : {-0.13f, 0.13f}) stripe(ink, d, off, 0.11f, chord(std::abs(off) + 0.055f), 0.002f);
        } else if (kind == "neutral_off") {
            stripe(ink, glm::normalize(glm::vec2(1.0f, 1.0f)), 0.0f, 0.13f, chord(0.065f), 0.002f);
        } else { // neutral_on: ring and 기
            SubMesh& ring = m.part(black);
            m.tube(ring, {0.0f, cyN, zf}, {0, 0, -1}, 0.002f, 0.3f, 40);
            m.tube(m.part(white), {0.0f, cyN, zf - 0.002f}, {0, 0, -1}, 0.002f, 0.24f, 40);
            const f32 lz = zf - 0.006f, s = 0.03f;
            auto rbox = [&](f32 xa, f32 ya, f32 xb, f32 yb) { m.box({xa, cyN + ya, lz}, {xb, cyN + yb, lz + 0.002f}, red); };
            rbox(-0.13f, 0.08f, 0.0f, 0.08f + s);        // ㄱ: top bar
            rbox(0.0f - s, -0.1f, 0.0f, 0.08f + s);      //    and its stroke down
            rbox(0.07f, -0.13f, 0.07f + s, 0.13f);       // ㅣ
        }
        return m.take();
    }
    // (any other kind: a white plate with a black border and the text's digits)
    face(cx0, y0, cx1, y1, 0.0f, black);
    face(cx0 + 0.05f, y0 + 0.05f, cx1 - 0.05f, y1 - 0.05f, 0.003f, white);
    sevenSegment(m, text, 0.0f, cy, 0.42f, black, z - 0.009f, -1);
    return m.take();
}
StaticMesh nativePlatformPiece(int side, double height, double width, bool canopy) { return platformPiece(side, height, width, canopy); }

StaticMesh nativePlatformLamp(int side) {
    MeshMaker m;
    const f32 s = f32(side), h = f32(kPlatformLampHeight), arm = f32(kPlatformLampArm);
    const u32 grey = rgb(92, 96, 100);
    m.box({-0.06f, 0.0f, -0.06f}, {0.06f, h + 0.1f, 0.06f}, grey);                                        // pole
    m.box({std::min(0.0f, -s * arm), h, -0.04f}, {std::max(0.0f, -s * arm), h + 0.08f, 0.04f}, grey);      // arm towards the track
    const f32 hx = -s * arm;
    m.box({hx - 0.22f, h - 0.08f, -0.35f}, {hx + 0.22f, h + 0.04f, 0.35f}, rgb(70, 72, 76));               // housing
    m.box({hx - 0.18f, h - 0.11f, -0.30f}, {hx + 0.18f, h - 0.08f, 0.30f}, rgb(255, 244, 220), rgb(255, 236, 200)); // diffuser (lit)
    return m.take();
}
StaticMesh nativeKmPostMesh(int whole, int hundreds, bool major) { return kmPostMesh(whole, hundreds, major); }

std::vector<KmPost> kmPostsBetween(double fromKm, double toKm) {
    std::vector<KmPost> out;
    const double lo = std::min(fromKm, toKm), hi = std::max(fromKm, toKm);
    for (long long k = (long long)std::ceil(lo * 5.0 - 1e-9); double(k) / 5.0 <= hi + 1e-9; ++k) { // every 200 m
        const double km = double(k) / 5.0;
        if (km < lo - 1e-9) continue;
        const long long m = ((k % 5) + 5) % 5;
        out.push_back({km, m == 0, m == 0 ? int(std::llabs(k / 5)) : int(m * 2)});
    }
    return out;
}

ObjectId kmPostObject(ObjectLibrary& lib, const KmPost& p) {
    // the plates show the km (yellow) and the hundreds digit (blue) of the post
    const int whole = int(std::floor(p.km + 1e-6)), hundreds = int(std::llround((p.km - double(whole)) * 10.0)) % 10;
    return lib.addProcedural(std::format("km-post/{}/{}", whole, hundreds), [=, major = p.major] { return kmPostMesh(whole, hundreds, major); });
}


ObjectId registerBuiltinTrack(ObjectLibrary& lib, const std::string& key, double length, double gauge, bool withGround, const std::vector<f32>& offsets) {
    (void)key; // the registry keys by geometry
    track::BlockSpec spec;
    spec.length = length, spec.gauge = gauge, spec.ground = withGround;
    for (const f32 o : offsets) spec.strands.push_back({-kInf, kInf, double(o), nullptr});
    track::Registry registry(lib);
    return registry.get(spec);
}

bool isNativeRoute(const std::filesystem::path& file) {
    const std::string name = file.filename().string();
    return name.size() > 11 && iequals(std::string_view(name).substr(name.size() - 11), ".route.json");
}

Expected<LoadedRoute> loadAnyRoute(const std::filesystem::path& file, ObjectLibrary& lib, const RouteLoadOptions& opt) {
    if (isWorldFile(file)) return loadWorldRoute(file, lib, opt);
    return isNativeRoute(file) ? loadNativeRoute(file, lib, opt) : loadRoute(file, lib, opt);
}

Expected<LoadedRoute> loadNativeRoute(const std::filesystem::path& file, ObjectLibrary& lib, const RouteLoadOptions& opt) {
    auto parsed = JSON::parseFile(file);
    if (!parsed) return Unexpected(std::format("{}: {}", file.string(), parsed.error()));
    return buildNativeRoute(*parsed, file, lib, opt);
}

namespace {
// The nearest block origin of rail 0 to a point (in plan), by a grid of the origins: a branch
// line's thousands of blocks each looked for among rail 0's thousands.
class BlockGrid {
public:
    explicit BlockGrid(const std::vector<RouteBlock>& blocks) {
        for (std::size_t b = 0; b < blocks.size(); ++b) cells_[key(cellOf(blocks[b].origin))].push_back(u32(b));
    }
    [[nodiscard]] std::size_t find(const std::vector<RouteBlock>& blocks, const glm::dvec3& p) const {
        if (blocks.empty()) return 0;
        const auto [cx, cz] = cellOf(p);
        std::size_t best = 0;
        double bd = std::numeric_limits<double>::infinity();
        // rings of cells outwards, until no nearer origin can lie in the next ring
        for (i64 r = 0; r < 1'000'000; ++r) {
            if (std::isfinite(bd) && double(r - 1) * kCell > bd) break;
            bool any = false;
            for (i64 x = cx - r; x <= cx + r; ++x)
                for (i64 z = cz - r; z <= cz + r; ++z) {
                    if (std::max(std::abs(x - cx), std::abs(z - cz)) != r) continue;
                    const auto it = cells_.find(key({x, z}));
                    if (it == cells_.end()) continue;
                    any = true;
                    for (const u32 b : it->second)
                        if (const double d = glm::distance(blocks[b].origin, p); d < bd || (d == bd && b < best)) bd = d, best = b;
                }
            if (!any && !std::isfinite(bd) && r > 64) { // far from everything: the plain search
                for (std::size_t b = 0; b < blocks.size(); ++b)
                    if (const double d = glm::distance(blocks[b].origin, p); d < bd) bd = d, best = b;
                break;
            }
        }
        return best;
    }

private:
    static constexpr double kCell = 200.0;
    static std::pair<i64, i64> cellOf(const glm::dvec3& p) { return {i64(std::floor(p.x / kCell)), i64(std::floor(p.z / kCell))}; }
    static u64 key(std::pair<i64, i64> c) { return (u64(u32(i32(c.first))) << 32) | u64(u32(i32(c.second))); }
    std::unordered_map<u64, std::vector<u32>> cells_;
};
} // namespace

Expected<LoadedRoute> buildNativeRoute(const JSON& j, const std::filesystem::path& file, ObjectLibrary& lib, const RouteLoadOptions& opt) {
    const auto t0 = std::chrono::steady_clock::now();
    LoadedRoute out;
    Route& route = out.route;
    route.file = file;
    route.comment = j.str("name");
    route.gauge = j.num("gauge", 1.435);
    route.blockLength = 25.0;
    route.trainFolder = j.str("train");
    route.trainFolderHint = file.parent_path();
    route.startTime = clockOf(j["startTime"]);
    auto chainageOf = [](const JSON& c) {
        Chainage ch;
        ch.origin = c.str("origin");
        ch.km0 = c.num("km", 0.0);
        ch.dir = c.num("dir", 1.0) < 0.0 ? -1 : 1;
        return ch;
    };
    route.chainage = chainageOf(j["chainage"]);
    const double length = j.num("length", 0.0);
    if (length <= route.blockLength) return Unexpected("route length missing or too short");

    // environment: sun (elevation / azimuth, degrees), sky colour as fog
    {
        const JSON& env = j["environment"];
        const double el = glm::radians(env.num("sunElevation", 40.0)), az = glm::radians(env.num("sunAzimuth", 150.0));
        route.lightDirection = glm::vec3(glm::normalize(glm::dvec3(std::sin(az) * std::cos(el), std::sin(el), std::cos(az) * std::cos(el))));
        route.ambient = glm::vec3(f32(env.num("ambient", 170.0) / 255.0));
        route.diffuse = glm::vec3(f32(env.num("diffuse", 200.0) / 255.0));
        // haze, not fog: the far LOD draws out to 100 km
        route.initialFog = {f32(env.num("fogStart", 5000.0)), f32(env.num("fogEnd", 150000.0)), 0xD8C4A8u}; // 0xBBGGRR (red in the low byte): pale sky blue
    }

    // ---- speed limits (first: the design rules below use the line speed)
    for (const JSON& l : j["speedLimits"].items()) route.limits.push_back({l.num("at", 0.0), l.has("kmh") ? l.num("kmh", 0.0) / 3.6 : kInf});
    std::ranges::stable_sort(route.limits, {}, &SpeedLimit::trackPos);
    const double designSpeed = j.num("designSpeed", 0.0); // km/h, 0 = the speed limit there
    auto speedAt = [&](double s) {
        if (designSpeed > 0.0) return designSpeed;
        const double v = route.speedLimitAt(s);
        return std::isfinite(v) && v > 0.0 ? v * 3.6 : 100.0;
    };

    // ---- design basis (KR C-14020): track bed, EMU-only line
    const rules::Bed bed = rules::parseBed(j.str("trackBed", "ballast"));
    const bool emuLine = j.flag("emu", false);
    std::vector<std::string> warnings; // design rule violations (logged at the end)
    // overhead contact line: high-speed lines 5.08 m / 1.4 m / 63 m spans, others 5.2 / 1.2 / 50
    track::Catenary catenary;
    {
        const JSON& c = j["catenary"];
        const bool highSpeed = speedAt(0.0) >= 250.0;
        catenary.on = j.flag("electrified", true);
        catenary.height = c.num("height", highSpeed ? 5.08 : 5.2);
        catenary.system = c.num("system", highSpeed ? 1.4 : 1.2);
        catenary.span = std::max(20.0, c.num("span", highSpeed ? 63.0 : 50.0));
        catenary.stagger = c.num("stagger", 0.2);
    }
    auto warn = [&](std::string w) { warnings.push_back(std::move(w)); };

    // ---- horizontal alignment: circular curves; towards a straight (or another curve) a
    // transition curve (3rd-degree parabola, curvature ramping linearly) where the design rules
    // ask for one, over which cant and slack ramp too. Without one, the cant and slack run out
    // on the straight next to the curve (or inside the flatter curve). A change starts at `at`.
    struct CurveChange {
        double at = 0.0, k = 0.0, cant = 0.0, slack = 0.0; // 1/m signed, m signed (+ left rail high), m
        double transition = 0.0;                            // curvature ramp [at, at + transition]
        double rampStart = 0.0, ramp = 0.0;                 // cant / slack ramp [rampStart, rampStart + ramp]
        double speed = 0.0, deficiency = 0.0;               // km/h, mm
    };
    struct CurveState {
        double k = 0.0, cant = 0.0, slack = 0.0;
    };
    struct GradeChange {
        double at = 0.0, g = 0.0, length = 0.0;
    };
    // one line's alignment (rail 0's, or a branch line's)
    struct Align {
        std::vector<CurveChange> curveChanges;
        std::vector<GradeChange> gradeChanges;
        // Lookups in O(log n): the changes a position sees are a prefix of the list (the scan
        // stopped at the first change starting beyond it); prefix maxima of the starts find its end.
        std::vector<double> curveReach, gradeReach; // prefix max of each change's start
        double maxTransition = 0.0;
        void index() {
            curveReach.resize(curveChanges.size()), gradeReach.resize(gradeChanges.size());
            double m = -std::numeric_limits<double>::infinity();
            for (std::size_t i = 0; i < curveChanges.size(); ++i)
                curveReach[i] = m = std::max(m, std::min(curveChanges[i].at, curveChanges[i].rampStart)), maxTransition = std::max(maxTransition, curveChanges[i].transition);
            m = -std::numeric_limits<double>::infinity();
            for (std::size_t i = 0; i < gradeChanges.size(); ++i) gradeReach[i] = m = std::max(m, gradeChanges[i].at - 0.5 * gradeChanges[i].length);
        }
        [[nodiscard]] CurveState curveAt(double s) const {
            // the changes [0, n) are seen: n is the first whose start lies beyond s
            const std::size_t n = std::size_t(std::ranges::upper_bound(curveReach, s) - curveReach.begin());
            CurveState out;
            if (n == 0) return out;
            auto before = [&](std::size_t i) { return i == 0 ? CurveState{} : CurveState{curveChanges[i - 1].k, curveChanges[i - 1].cant, curveChanges[i - 1].slack}; };
            // cant and slack: the last seen change ramping from the one before it
            {
                const CurveChange& c = curveChanges[n - 1];
                const CurveState prev = before(n - 1);
                const double fc = c.ramp > 0.0 ? std::clamp((s - c.rampStart) / c.ramp, 0.0, 1.0) : (s >= c.at ? 1.0 : 0.0);
                out.cant = prev.cant + (c.cant - prev.cant) * fc, out.slack = prev.slack + (c.slack - prev.slack) * fc;
            }
            // curvature: the last seen change already begun (at <= s; the list is sorted by at)
            const std::size_t j = std::size_t(std::upper_bound(curveChanges.begin(), curveChanges.begin() + std::ptrdiff_t(n), s,
                                                                [](double v, const CurveChange& c) { return v < c.at; }) - curveChanges.begin());
            if (j > 0) {
                const CurveChange& c = curveChanges[j - 1];
                const double fk = c.transition > 0.0 ? std::clamp((s - c.at) / c.transition, 0.0, 1.0) : 1.0;
                const double pk = before(j - 1).k;
                out.k = pk + (c.k - pk) * fk;
            }
            return out;
        }
        [[nodiscard]] double gradeAt(double s) const {
            const std::size_t n = std::size_t(std::ranges::upper_bound(gradeReach, s) - gradeReach.begin());
            if (n == 0) return 0.0;
            const GradeChange& g = gradeChanges[n - 1];
            const double prev = n >= 2 ? gradeChanges[n - 2].g : 0.0, a = g.at - 0.5 * g.length;
            return g.length > 0.0 ? prev + (g.g - prev) * std::clamp((s - a) / g.length, 0.0, 1.0) : g.g;
        }
        // Mean curvature over [a, b]: exact (curvature is piecewise linear between the changes'
        // starts and transition ends; a change without a transition is a step). A block turns by
        // exactly the alignment's heading change, however its curves fall within it.
        [[nodiscard]] double meanCurvature(double a, double b) const {
            std::vector<double> xs{a, b};
            // only the changes near [a, b] can put a point inside it (sorted by at)
            auto it = std::lower_bound(curveChanges.begin(), curveChanges.end(), a - maxTransition, [](const CurveChange& c, double v) { return c.at < v; });
            for (; it != curveChanges.end() && it->at < b; ++it)
                for (const double x : {it->at, it->at + it->transition})
                    if (x > a && x < b) xs.push_back(x);
            std::ranges::sort(xs);
            double sum = 0.0;
            for (std::size_t i = 0; i + 1 < xs.size(); ++i) {
                const double x0 = xs[i], x1 = xs[i + 1], e = 1e-9 * std::max(1.0, x1 - x0);
                if (x1 - x0 > 2.0 * e) sum += 0.5 * (curveAt(x0 + e).k + curveAt(x1 - e).k) * (x1 - x0);
            }
            return b > a ? sum / (b - a) : curveAt(a).k;
        }
        [[nodiscard]] bool inTransition(double s) const {
            return std::ranges::any_of(curveChanges, [&](const CurveChange& c) { return c.transition > 0.0 && s > c.at && s < c.at + c.transition; });
        }
        [[nodiscard]] bool inVerticalCurve(double s) const {
            return std::ranges::any_of(gradeChanges, [&](const GradeChange& g) { return g.length > 0.0 && std::abs(s - g.at) < 0.5 * g.length; });
        }
    };
    auto parseAlign = [&](const JSON& src, const std::function<double(double)>& speedAt, const std::string& where) {
        Align al;
        auto& curveChanges = al.curveChanges;
        auto& gradeChanges = al.gradeChanges;
        auto warn = [&](std::string w) { warnings.push_back(where + w); };
        {
        std::vector<const JSON*> list;
        for (const JSON& e : src["curves"].items()) list.push_back(&e);
        std::ranges::stable_sort(list, {}, [](const JSON* e) { return e->num("at", 0.0); });
        CurveChange prev;
        for (const JSON* e : list) {
            CurveChange c;
            c.at = e->num("at", 0.0);
            const double R = e->num("radius", 0.0), V = speedAt(c.at), sg = R < 0.0 ? -1.0 : 1.0;
            c.speed = V;
            c.k = R != 0.0 ? 1.0 / R : 0.0;
            const double cantMm = R == 0.0 ? 0.0 : e->has("cant") ? e->num("cant", 0.0) : rules::designCant(R, V, bed);
            c.cant = sg * cantMm / 1000.0;
            c.deficiency = R == 0.0 ? 0.0 : rules::equilibriumCant(R, V) - cantMm;
            c.slack = (e->has("slack") ? e->num("slack", 0.0) : rules::slack(R)) / 1000.0;
            const double dC = (c.cant - prev.cant) * 1000.0;
            const double dCd = sg * c.deficiency - (prev.k < 0.0 ? -1.0 : 1.0) * prev.deficiency;
            const bool sharp = (R != 0.0 && std::abs(R) < rules::transitionRadius(V)) || (prev.k != 0.0 && std::abs(1.0 / prev.k) < rules::transitionRadius(V));
            c.transition = e->has("transition") ? e->num("transition", 0.0) : sharp ? rules::transitionLength(dC, dCd, V) : 0.0;
            if (c.transition > 0.0) {
                c.rampStart = c.at, c.ramp = c.transition;
            } else { // cant runs out on the straight (or in the flatter of two curves)
                c.ramp = rules::cantRampLength(dC);
                const bool afterAt = std::abs(c.k) < std::abs(prev.k); // leaving into the flatter side
                c.rampStart = afterAt ? c.at : c.at - c.ramp;
                if (!sharp && std::abs(dCd) > rules::deficiencyChangeLimit(V))
                    warn(std::format("{:.0f} m: cant deficiency changes by {:.0f} mm without a transition curve (limit {:.0f})", c.at, std::abs(dCd),
                                     rules::deficiencyChangeLimit(V)));
            }
            if (R != 0.0) {
                if (std::abs(R) < rules::minRadius(V, bed))
                    warn(std::format("{:.0f} m: radius {:.0f} m below the minimum {:.0f} m for {:.0f} km/h", c.at, std::abs(R), rules::minRadius(V, bed), V));
                if (cantMm > rules::maxCant(bed)) warn(std::format("{:.0f} m: cant {:.0f} mm above the maximum {:.0f}", c.at, cantMm, rules::maxCant(bed)));
                if (c.deficiency > rules::maxCantDeficiency(bed) + 1e-6)
                    warn(std::format("{:.0f} m: cant deficiency {:.0f} mm above the maximum {:.0f} (R {:.0f}, {:.0f} km/h)", c.at, c.deficiency,
                                     rules::maxCantDeficiency(bed), std::abs(R), V));
            }
            prev = c;
            curveChanges.push_back(c);
        }
        // straights and circular curves at least 0.5·V long (3.6)
        for (std::size_t i = 0; i + 1 < curveChanges.size(); ++i) {
            const CurveChange &c = curveChanges[i], &n = curveChanges[i + 1];
            const double len = n.at - (c.at + c.transition), need = rules::minElementLength(c.speed);
            if (i > 0 && len < need - 1e-6)
                warn(std::format("{:.0f} m: {} only {:.0f} m long (at least {:.0f} m)", c.at + c.transition, c.k != 0.0 ? "circular curve" : "straight", len, need));
            if (n.at < c.at + c.transition) warn(std::format("{:.0f} m: the next curve starts inside the transition curve", n.at));
        }
    }


    // ---- vertical alignment: grades joined by vertical curves (parabolas) centred on `at`
    // where the grade change reaches the design threshold (3.8)
        {
        std::vector<const JSON*> list;
        for (const JSON& e : src["grades"].items()) list.push_back(&e);
        std::ranges::stable_sort(list, {}, [](const JSON* e) { return e->num("at", 0.0); });
        double prev = 0.0;
        for (const JSON* e : list) {
            GradeChange g;
            g.at = e->num("at", 0.0);
            g.g = e->num("permille", 0.0) / 1000.0;
            const double V = speedAt(g.at), change = std::abs(g.g - prev) * 1000.0;
            const double Rv = e->num("verticalRadius", rules::verticalRadius(V));
            if (e->has("verticalRadius") && Rv < rules::verticalRadius(V))
                warn(std::format("{:.0f} m: vertical curve radius {:.0f} m below the minimum {:.0f} m", g.at, Rv, rules::verticalRadius(V)));
            g.length = !gradeChanges.empty() && change >= rules::verticalCurveThreshold(V) ? Rv * change / 1000.0 : 0.0;
            prev = g.g;
            gradeChanges.push_back(g);
        }
    }
        for (const GradeChange& g : gradeChanges)
            if (g.length > 0.0 && (al.inTransition(g.at - 0.5 * g.length) || al.inTransition(g.at + 0.5 * g.length) || al.inTransition(g.at)))
                warn(std::format("{:.0f} m: vertical curve overlaps a transition curve", g.at));
        al.index();
        return al;
    };
    const Align mainAlign = parseAlign(j, speedAt, "");
    const auto& curveChanges = mainAlign.curveChanges;
    auto curveAt = [&](double s) { return mainAlign.curveAt(s); };
    auto gradeAt = [&](double s) { return mainAlign.gradeAt(s); };
    auto inTransition = [&](double s) { return mainAlign.inTransition(s); };
    auto inVerticalCurve = [&](double s) { return mainAlign.inVerticalCurve(s); };
    std::vector<double> stationAt;
    for (const JSON& st : j["stations"].items()) stationAt.push_back(st.num("at", 0.0));
    auto nearStation = [&](double s) { return std::ranges::any_of(stationAt, [&](double a) { return std::abs(a - s) < 600.0; }); };

    const int nBlocks = int(std::ceil(length / route.blockLength)) + 1;
    const double L = route.blockLength;
    route.blocks.resize(std::size_t(nBlocks));
    std::vector<std::vector<Placement>> placed(static_cast<std::size_t>(nBlocks));

    // ---- track layout: parallel tracks (centre lines, m, + right; 0 = the player's track)
    std::vector<track::Strand> strands;
    std::vector<std::shared_ptr<TrackPath>> profileTracks;
    {
        struct Layout {
            double at = 0.0;
            std::vector<double> offsets;
        };
        std::vector<Layout> layouts{{0.0, {0.0}}};
        for (const JSON& t : j["tracks"].items()) {
            if (t.has("profile")) { // a surveyed track alongside: [[track position, offset], ...]
                auto p = std::make_shared<TrackPath>();
                p->connecting = false;
                for (const JSON& pt : t["profile"].items())
                    if (pt.size() >= 2) p->profile.emplace_back(pt[0].number(), pt[1].number());
                if (p->profile.size() < 2) return Unexpected("a track profile needs at least two points");
                std::ranges::stable_sort(p->profile, {}, [](const glm::dvec2& q) { return q.x; });
                p->s0 = p->profile.front().x, p->length = p->profile.back().x - p->s0;
                p->from = p->profile.front().y, p->to = p->profile.back().y;
                profileTracks.push_back(std::move(p));
                continue;
            }
            Layout l{t.num("at", 0.0), {}};
            if (t.has("offsets")) {
                for (const JSON& o : t["offsets"].items()) l.offsets.push_back(o.number());
            } else { // count + spacing; Korean lines keep left, so the other track is on the right
                const int n = std::clamp(int(t.num("count", 1.0)), 1, 8);
                // default: the minimum for the design speed, 4.3 m in stations (3.11)
                const double at = t.num("at", 0.0);
                const double minimum = nearStation(at) ? std::max(rules::kStationTrackSpacing, rules::minTrackSpacing(speedAt(at))) : rules::minTrackSpacing(speedAt(at));
                const double spacing = t.num("spacing", minimum) * (t.str("side", "right") == "left" ? -1.0 : 1.0);
                for (int k = 0; k < n; ++k) l.offsets.push_back(k * spacing);
            }
            if (std::ranges::find(l.offsets, 0.0) == l.offsets.end()) l.offsets.push_back(0.0); // the player's track always exists
            layouts.push_back(std::move(l));
        }
        std::ranges::stable_sort(layouts, {}, &Layout::at);
        for (std::size_t i = 0; i < layouts.size(); ++i) {
            const double a = layouts[i].at, e = i + 1 < layouts.size() ? layouts[i + 1].at : kInf;
            if (e <= a) continue;
            for (const double o : layouts[i].offsets) {
                auto open = std::ranges::find_if(strands, [&](const track::Strand& st) { return std::abs(st.offset - o) < 1e-3 && st.s1 == a; });
                if (open != strands.end()) open->s1 = e;
                else strands.push_back({a, e, o, nullptr});
            }
        }
    }
    for (const auto& p : profileTracks) strands.push_back({p->s0, p->s1(), 0.0, p});

    // ---- turnouts
    std::vector<track::Fitting> fittings;
    struct TurnoutInfo {
        const TrackPath* path;
        std::string name;
        bool reverse;
    };
    std::vector<TurnoutInfo> turnoutInfo;
    {
        const double G = route.gauge;
        auto trim = [&](double offset, double a, double e) { // remove a parallel track over [a, e]
            std::vector<track::Strand> outS;
            for (const track::Strand& st : strands) {
                if (st.path || std::abs(st.offset - offset) > 1e-3 || st.s1 <= a || st.s0 >= e) {
                    outS.push_back(st);
                    continue;
                }
                if (st.s0 < a) outS.push_back({st.s0, a, st.offset, nullptr});
                if (st.s1 > e) outS.push_back({e, st.s1, st.offset, nullptr});
            }
            strands = std::move(outS);
        };
        auto sign = [](double v) { return v < 0.0 ? -1.0 : 1.0; };
        // switch + frog at the start (dir +1) or the end (dir −1) of a path, main = the through track
        bool movableNose = false; // of the turnout being read
        auto hardware = [&](const std::shared_ptr<track::Path>& p, bool atStart) {
            const double main = atStart ? p->from : p->to, other = atStart ? p->to : p->from, sd = sign(other - main);
            const double toe = atStart ? p->s0 : p->s1(), dir = atStart ? 1.0 : -1.0;
            (atStart ? p->bladeStart : p->bladeEnd) = track::bladeLength(p->radius);
            fittings.push_back({track::Fitting::Kind::Switch, toe, main, main, sd, dir, p, false});
            if (std::abs(p->to - p->from) > 2.0 * G) { // the frog lies on the lead
                const double toFrog = p->reach(G) - p->s0;
                fittings.push_back({track::Fitting::Kind::Frog, toe + dir * toFrog, main, main + sd * 0.5 * G, sd, dir, p, movableNose});
            }
        };
        for (const JSON& t : j["turnouts"].items()) {
            const std::string type = t.str("type", "single");
            const double at = t.num("at", 0.0), from = t.num("from", 0.0), number = std::max(t.num("number", 12.0), 4.0);
            // number N = 1 / (2·tan(θ/2)) (crossing angle θ), lead radius 2·G·N²
            const double angle = rules::crossingAngle(number), R = t.num("radius", rules::turnoutRadius(number, G));
            // turnouts on a straight and flat, away from transition and vertical curves (4.2, 해설 3)
            const double span0 = at - rules::turnoutFront(number, G), span1 = at + rules::turnoutBack(number) + rules::turnoutFront(number, G);
            for (double x = span0; x <= span1; x += 5.0) {
                if (inTransition(x) || inVerticalCurve(x)) {
                    warn(std::format("turnout at {:.0f} m: inside a transition or vertical curve", at));
                    break;
                }
                if (curveAt(x).k != 0.0) {
                    warn(std::format("turnout at {:.0f} m: on a curve (curved turnouts only where unavoidable)", at));
                    break;
                }
                if (std::abs(gradeAt(x)) * 1000.0 > rules::kTurnoutMaxGradient + 1e-6) {
                    warn(std::format("turnout at {:.0f} m: on a grade steeper than {:.0f}‰", at, rules::kTurnoutMaxGradient));
                    break;
                }
            }
            const std::string name = t.str("name", std::format("{}#{:g}@{:.0f}", type, number, at));
            movableNose = t.flag("movableNose", number >= 18.5); // high-speed turnouts have movable-nose crossings
            const bool reverse = t.str("position", "normal") == "reverse";
            auto info = [&](const std::shared_ptr<TrackPath>& p) {
                if (t.has("lateralG")) p->speed = std::sqrt(t.num("lateralG", 0.04) * 9.8 * p->radius); // v = √(f·g·R)
                if (t.has("speed")) p->speed = t.num("speed", 0.0) / 3.6;
                turnoutInfo.push_back({p.get(), name, reverse});
            };
            if (type == "symmetric") { // 양개: the track splits in two, each leg at half the frog angle
                std::vector<double> to;
                for (const JSON& v : t["to"].items()) to.push_back(v.number());
                if (to.size() != 2 || std::abs(from) < 1e-3) return Unexpected(std::format("turnout at {}: symmetric needs from ≠ 0 and to: [a, b]", at));
                const double R2 = t.num("radius", 2.0 * rules::turnoutRadius(number, G));
                auto pa = track::makePath(at, from, to[0], R2, 0.5 * angle), pb = track::makePath(at, from, to[1], R2, 0.5 * angle);
                trim(from, at, kInf);
                trim(to[0], -kInf, pa->s1()), trim(to[1], -kInf, pb->s1());
                strands.push_back({pa->s0, pa->s1(), 0.0, pa}), strands.push_back({pb->s0, pb->s1(), 0.0, pb});
                info(pa), info(pb);
                fittings.push_back({track::Fitting::Kind::Switch, at, from, from, sign(to[1] - from), 1.0, pa});
                for (double d = 0.0; d < std::min(pa->length, pb->length); d += 0.1)
                    if (std::abs(pa->offsetAt(at + d) - pb->offsetAt(at + d)) >= G) {
                        fittings.push_back({track::Fitting::Kind::Frog, at + d, std::numeric_limits<double>::quiet_NaN(),
                                            0.5 * (pa->offsetAt(at + d) + pb->offsetAt(at + d)), 1.0, 1.0, nullptr});
                        break;
                    }
                continue;
            }
            const double to = t.num("to", 4.3);
            if (std::abs(to - from) < 0.5) return Unexpected(std::format("turnout at {}: from and to are the same track", at));
            if (type == "single") { // 편개: track `to` starts (facing) or ends (trailing) here
                const bool trailing = t.str("direction", "facing") == "trailing";
                auto p = track::makePath(at, trailing ? to : from, trailing ? from : to, R, angle);
                if (trailing) p->s0 = at - p->length;
                trim(to, p->s0, p->s1());
                info(p);
                // the branch continues as track `to`: close a gap to where the layout has it (a
                // surveyed track that starts or ends right there continues it as it is)
                const double joint = trailing ? p->s0 : p->s1();
                const bool surveyed = std::ranges::any_of(strands, [&](const track::Strand& st) {
                    return st.path && !st.path->connecting && joint >= st.s0 - 0.5 && joint <= st.s1 + 0.5 &&
                           std::abs(st.offsetAt(std::clamp(joint, st.s0, st.s1)) - to) < 0.15;
                });
                if (surveyed) {
                } else if (trailing) {
                    track::Strand* best = nullptr;
                    for (track::Strand& st : strands)
                        if (!st.path && std::abs(st.offset - to) < 1e-3 && st.s1 <= p->s0 && (!best || st.s1 > best->s1)) best = &st;
                    if (best) best->s1 = p->s0;
                    else strands.push_back({-kInf, p->s0, to, nullptr});
                } else {
                    track::Strand* best = nullptr;
                    for (track::Strand& st : strands)
                        if (!st.path && std::abs(st.offset - to) < 1e-3 && st.s0 >= p->s1() && (!best || st.s0 < best->s0)) best = &st;
                    if (best) best->s0 = p->s1();
                    else strands.push_back({p->s1(), kInf, to, nullptr});
                }
                strands.push_back({p->s0, p->s1(), 0.0, p});
                hardware(p, !trailing);
            } else if (type == "crossover" || type == "scissors") { // 건넘선 / 시저스 크로스오버
                auto p = track::makePath(at, from, to, R, angle);
                strands.push_back({p->s0, p->s1(), 0.0, p});
                info(p);
                hardware(p, true), hardware(p, false);
                if (type == "scissors") {
                    auto q = track::makePath(at, to, from, R, angle);
                    strands.push_back({q->s0, q->s1(), 0.0, q});
                    info(q);
                    hardware(q, true), hardware(q, false);
                }
            } else {
                return Unexpected(std::format("turnout at {}: unknown type '{}' (single, symmetric, crossover, scissors)", at, type));
            }
        }
    }

    // ---- blocks: one arc and one grade each (openBVE geometry, used by the simulation), the
    // track mesh swept along it with the design values ramping inside the block
    track::Registry trackObjects(lib);
    glm::dvec3 position(0.0);
    glm::dvec2 dir(0.0, 1.0);
    for (int i = 0; i < nBlocks; ++i) {
        RouteBlock& b = route.blocks[std::size_t(i)];
        const double start = i * L;
        double km = 0.0, cm = 0.0, gm = 0.0;
        for (int q = 0; q < 5; ++q) {
            const double s = start + L * (q + 0.5) / 5.0;
            cm += curveAt(s).cant / 5.0, gm += gradeAt(s) / 5.0;
        }
        km = mainAlign.meanCurvature(start, start + L);
        b.origin = position;
        b.startDir = dir;
        b.pitch = gm;
        b.curveRadius = std::abs(km) > 1e-7 ? 1.0 / km : 0.0;
        b.cant = cm;
        const double k = b.curveRadius != 0.0 ? 1.0 / b.curveRadius : 0.0;

        track::BlockSpec spec;
        spec.start = start, spec.length = L, spec.k = k, spec.pitch = b.pitch, spec.gauge = route.gauge;
        const CurveState c0 = curveAt(start), c1 = curveAt(start + L);
        spec.k0 = c0.k, spec.k1 = c1.k, spec.cant0 = c0.cant, spec.cant1 = c1.cant, spec.slack0 = c0.slack, spec.slack1 = c1.slack;
        spec.catenary = catenary;
        for (const track::Strand& st : strands)
            if (st.s1 > start && st.s0 < start + L) spec.strands.push_back(st);
        for (const track::Strand& st : spec.strands) {
            const double lo = std::min(st.offsetAt(std::max(start, st.s0)), st.offsetAt(std::min(start + L, st.s1)));
            const double hi = std::max(st.offsetAt(std::max(start, st.s0)), st.offsetAt(std::min(start + L, st.s1)));
            b.extentLeft = std::max(b.extentLeft, f32(-lo)), b.extentRight = std::max(b.extentRight, f32(hi));
        }
        for (const track::Fitting& f : fittings) {
            if (f.s >= start && f.s < start + L) spec.fittings.push_back(f);
            if (f.kind == track::Fitting::Kind::Switch) { // the through rail along the straight blade is a moving part
                const double bl = f.dir > 0 ? f.path->bladeStart : f.path->bladeEnd;
                const double g0 = std::min(f.s, f.s + f.dir * bl), g1 = std::max(f.s, f.s + f.dir * bl);
                if (g1 > start && g0 < start + L) spec.gaps.push_back({f.main, int(f.side), g0, g1});
            }
        }
        const glm::dvec3 Z(dir.x, 0.0, dir.y), X(dir.y, 0.0, -dir.x);
        placed[std::size_t(i)].push_back({trackObjects.get(spec), glm::vec3(0.0f), glm::quat_cast(glm::mat3(glm::dmat3(X, glm::dvec3(0, 1, 0), Z))), 0.0f, std::nullopt});

        // advance (openBVE block geometry: a true arc, the chord at half the turn)
        const double p = b.pitch, s = L / std::sqrt(1.0 + p * p), h = s * p;
        if (b.curveRadius != 0.0) {
            const double r = b.curveRadius, bb = s / std::abs(r);
            const double c = std::sqrt(std::max(2.0 * r * r * (1.0 - std::cos(bb)), 0.0));
            const double a = 0.5 * (r > 0 ? 1.0 : -1.0) * bb;
            const glm::dvec2 chord = rotate2(dir, std::cos(-a), std::sin(-a));
            position += glm::dvec3(chord.x * c, h, chord.y * c);
            dir = rotate2(dir, std::cos(-2.0 * a), std::sin(-2.0 * a));
        } else {
            position += glm::dvec3(dir.x * s, h, dir.y * s);
        }
    }

    // ---- design checks along the line: gradient (with the curve compensation 700/R), track
    // centre distance of parallel tracks
    {
        double steepFrom = -1.0;
        for (int i = 0; i < nBlocks; ++i) {
            const RouteBlock& b = route.blocks[std::size_t(i)];
            const double s0 = i * L, V = speedAt(s0);
            const double limit = rules::maxGradient(V) - rules::curveGradientCompensation(b.curveRadius);
            const bool steep = std::abs(b.pitch) * 1000.0 > limit + 0.05;
            if (steep && steepFrom < 0.0) steepFrom = s0;
            if (!steep && steepFrom >= 0.0) {
                warn(std::format("{:.0f}–{:.0f} m: gradient above the maximum for {:.0f} km/h ({:.1f}‰ with the curve compensation)", steepFrom, s0, V, limit));
                steepFrom = -1.0;
            }
        }
        std::string lastSpacing;
        for (double x = 0.0; x < length; x += 100.0) {
            std::vector<double> o;
            for (const track::Strand& st : strands)
                if (!st.connecting() && st.covers(x)) o.push_back(st.offsetAt(x));
            std::ranges::sort(o);
            const double need = nearStation(x) ? std::max(rules::kStationTrackSpacing, rules::minTrackSpacing(speedAt(x))) : rules::minTrackSpacing(speedAt(x));
            for (std::size_t k = 0; k + 1 < o.size(); ++k)
                if (o[k + 1] - o[k] < need - 1e-6) {
                    const std::string w = std::format("tracks {:.1f} / {:.1f} m: centres {:.2f} m apart (at least {:.1f} m)", o[k], o[k + 1], o[k + 1] - o[k], need);
                    if (w != lastSpacing) warn(std::format("{:.0f} m: {}", x, w));
                    lastSpacing = w;
                }
        }
    }

    auto place = [&](ObjectId obj, double trackPos, glm::dvec3 offset, std::optional<u32> section = std::nullopt, bool turn = false) {
        const int bi = std::clamp(route.blockAt(trackPos), 0, nBlocks - 1);
        const TrackPose pose = route.poseAt(trackPos);
        glm::dmat3 rot(pose.side, pose.up, pose.direction);
        if (turn) rot = glm::dmat3(-pose.side, pose.up, -pose.direction);
        Placement pl;
        pl.object = obj;
        pl.pos = glm::vec3(pose.position + rot * offset - route.blocks[std::size_t(bi)].origin);
        pl.rot = glm::quat_cast(glm::mat3(rot));
        pl.trackOffset = f32(trackPos - bi * route.blockLength);
        pl.section = section;
        placed[std::size_t(bi)].push_back(pl);
    };
    // ---- other lines (지선, 연결선, 삼각선): own chainage, alignment and tracks, starting on a
    // track of a line given before (and perhaps ending on one); built as blocks like rail 0
    std::vector<std::vector<track::Strand>> branchStrands;
    std::vector<TrackJoin> joins;
    {
        std::map<std::string, u32> lineIds{{"", 0}, {"본선", 0}, {route.comment, 0}};
        u32 nextId = 1;
        for (const JSON& l : j["lines"].items()) lineIds[l.str("name")] = nextId++;
        // a point on a track of a line: position and the direction towards larger s there
        auto trackPoint = [&](u32 line, double at, double offset) {
            const TrackPose p = route.poseOn(line, at), a = route.poseOn(line, at - 0.5), b = route.poseOn(line, at + 0.5);
            const glm::dvec3 d = (b.position + b.side * offset) - (a.position + a.side * offset);
            return std::pair{p.position + p.side * offset, glm::normalize(d)};
        };
        struct Attach {
            u32 line = 0;
            double at = 0.0, track = 0.0;
            int heading = 1; // +1: this line's s grows the way the other line's s does there
        };
        auto attachOf = [&](const JSON& a, const std::string& what) -> Expected<Attach> {
            Attach x;
            const auto it = lineIds.find(a.str("line"));
            if (it == lineIds.end()) return Unexpected(std::format("{}: unknown line '{}'", what, a.str("line")));
            x.line = it->second, x.at = a.num("at", 0.0), x.track = a.num("track", 0.0), x.heading = a.num("heading", 1.0) < 0.0 ? -1 : 1;
            if (x.line > route.branches.size()) return Unexpected(std::format("{}: line '{}' must come before it", what, a.str("line")));
            return x;
        };
        const BlockGrid nearestBlock(route.blocks);
        for (const JSON& l : j["lines"].items()) {
            RouteBranch br;
            br.name = l.str("name");
            br.chainage = chainageOf(l["chainage"]);
            br.length = l.num("length", 0.0);
            br.blockLength = 5.0;
            if (l.has("kmh")) br.speedLimit = l.num("kmh", 0.0) / 3.6;
            const u32 id = u32(route.branches.size() + 1);
            const std::string where = std::format("line {}: ", br.name);
            if (br.length < 2.0 * br.blockLength) return Unexpected(where + "length missing or too short");
            const auto start = attachOf(l["start"], where + "start");
            if (!start) return Unexpected(start.error());
            std::optional<Attach> end;
            if (l.has("end")) {
                const auto e = attachOf(l["end"], where + "end");
                if (!e) return Unexpected(e.error());
                end = *e;
            }
            const double lineV = l.num("designSpeed", std::isfinite(br.speedLimit) ? br.speedLimit * 3.6 : 60.0);
            const Align al = parseAlign(l, [lineV](double) { return lineV; }, where);
            const auto [S, sdir] = trackPoint(start->line, start->at, start->track);
            // integrate the blocks from the start; an end on another track: turn the whole line
            // about its start (and stretch it, and tilt its grade) until it ends there
            double turn = 0.0, tilt = 0.0;
            auto integrate = [&]() {
                const double BL = br.blockLength;
                const int n = int(std::ceil(br.length / BL)) + 1;
                br.blocks.assign(std::size_t(n), {});
                glm::dvec2 dir = glm::normalize(glm::dvec2(sdir.x, sdir.z)) * double(start->heading);
                dir = rotate2(dir, std::cos(turn), std::sin(turn));
                glm::dvec3 position = S;
                for (int i = 0; i < n; ++i) {
                    RouteBlock& b = br.blocks[std::size_t(i)];
                    double km = 0.0, cm = 0.0, gm = 0.0;
                    for (int q = 0; q < 5; ++q) {
                        const double x = i * BL + BL * (q + 0.5) / 5.0;
                        cm += al.curveAt(x).cant / 5.0, gm += al.gradeAt(x) / 5.0;
                    }
                    km = al.meanCurvature(i * BL, (i + 1) * BL);
                    b.origin = position, b.startDir = dir, b.pitch = gm + tilt, b.cant = cm;
                    b.curveRadius = std::abs(km) > 1e-7 ? 1.0 / km : 0.0;
                    const double p = b.pitch, sl = BL / std::sqrt(1.0 + p * p), h = sl * p;
                    if (b.curveRadius != 0.0) {
                        const double r = b.curveRadius, bb = sl / std::abs(r);
                        const double c = std::sqrt(std::max(2.0 * r * r * (1.0 - std::cos(bb)), 0.0));
                        const double a = 0.5 * (r > 0 ? 1.0 : -1.0) * bb;
                        const glm::dvec2 chord = rotate2(dir, std::cos(-a), std::sin(-a));
                        position += glm::dvec3(chord.x * c, h, chord.y * c);
                        dir = rotate2(dir, std::cos(-2.0 * a), std::sin(-2.0 * a));
                    } else {
                        position += glm::dvec3(dir.x * sl, h, dir.y * sl);
                    }
                }
            };
            integrate();
            if (end) {
                const glm::dvec3 T = trackPoint(end->line, end->at, end->track).first;
                for (int it = 0; it < 6; ++it) {
                    const glm::dvec3 E = br.poseAt(br.length).position;
                    const glm::dvec2 e(E.x - S.x, E.z - S.z), t(T.x - S.x, T.z - S.z);
                    turn += std::atan2(e.x * t.y - e.y * t.x, glm::dot(e, t)); // e onto t (counter-clockwise in x, z)
                    br.length += glm::length(t) - glm::length(e);
                    tilt += (T.y - E.y) / br.length;
                    integrate();
                }
                const double miss = glm::distance(br.poseAt(br.length).position, T);
                if (miss > 0.5) warn(std::format("{}its end misses {} at {:.0f} m by {:.2f} m", where, route.lineName(end->line), end->at, miss));
                if (std::abs(turn) > glm::radians(1.0) || std::abs(tilt) > 0.003)
                    warn(std::format("{}turned {:.2f}°, grade changed by {:.1f}‰ to end on {}", where, glm::degrees(turn), tilt * 1000.0, route.lineName(end->line)));
            }
            // tracks: constant offsets or surveyed profiles (this line's s); none: one track
            std::vector<track::Strand> st;
            for (const JSON& t : l["tracks"].items()) {
                if (t.has("profile")) {
                    auto p = std::make_shared<TrackPath>();
                    p->connecting = false;
                    for (const JSON& pt : t["profile"].items())
                        if (pt.size() >= 2) p->profile.emplace_back(pt[0].number(), pt[1].number());
                    if (p->profile.size() < 2) return Unexpected(where + "a track profile needs at least two points");
                    std::ranges::stable_sort(p->profile, {}, [](const glm::dvec2& q) { return q.x; });
                    p->s0 = p->profile.front().x, p->length = p->profile.back().x - p->s0;
                    p->from = p->profile.front().y, p->to = p->profile.back().y;
                    st.push_back({p->s0, p->s1(), 0.0, p});
                } else {
                    st.push_back({t.num("from", 0.0), t.num("to", br.length), t.num("offset", 0.0), nullptr});
                }
            }
            if (st.empty()) st.push_back({0.0, br.length, 0.0, nullptr});
            for (const track::Strand& x : st) {
                if (x.s0 <= 1e-3) {
                    const double o = x.offsetAt(0.0);
                    joins.push_back({start->line, start->at, start->track + start->heading * o, id, 0.0, o, start->heading > 0});
                }
                if (end && x.s1 >= br.length - 1e-3) {
                    const double o = x.offsetAt(br.length);
                    joins.push_back({end->line, end->at, end->track + end->heading * o, id, br.length, o, end->heading > 0});
                }
            }
            // track meshes, each block placed in the nearest block of rail 0 (streaming, culling)
            auto hostBlock = [&](glm::dvec3 p) { return nearestBlock.find(route.blocks, p); };
            for (std::size_t i = 0; i < br.blocks.size(); ++i) {
                const RouteBlock& b = br.blocks[i];
                const double a = double(i) * br.blockLength;
                if (a >= br.length) break;
                track::BlockSpec spec;
                spec.start = a, spec.length = std::min(br.blockLength, br.length - a), spec.gauge = route.gauge;
                spec.k = b.curveRadius != 0.0 ? 1.0 / b.curveRadius : 0.0, spec.pitch = b.pitch;
                const CurveState c0 = al.curveAt(a), c1 = al.curveAt(a + spec.length);
                spec.k0 = c0.k, spec.k1 = c1.k, spec.cant0 = c0.cant, spec.cant1 = c1.cant, spec.slack0 = c0.slack, spec.slack1 = c1.slack;
                spec.catenary = catenary;
                for (const track::Strand& x : st)
                    if (x.s1 > a && x.s0 < a + spec.length) spec.strands.push_back(x);
                if (spec.strands.empty()) continue;
                const std::size_t host = hostBlock(b.origin);
                const glm::dvec3 Z(b.startDir.x, 0.0, b.startDir.y), X(b.startDir.y, 0.0, -b.startDir.x);
                placed[host].push_back({trackObjects.get(spec), glm::vec3(b.origin - route.blocks[host].origin),
                                        glm::quat_cast(glm::mat3(glm::dmat3(X, glm::dvec3(0, 1, 0), Z))), 0.0f, std::nullopt});
            }
            if (catenary.on)
                for (double x = 0.5 * catenary.span; x < br.length; x += catenary.span) {
                    std::vector<double> o;
                    for (const track::Strand& t : st)
                        if (t.covers(x)) o.push_back(t.offsetAt(x));
                    std::ranges::sort(o);
                    if (o.empty()) continue;
                    std::string key = std::format("native-mast-{:.2f}-{:.2f}-{:+.2f}", catenary.height, catenary.system, catenary.zig(x));
                    for (const double v : o) key += std::format("_{:.2f}", v);
                    const track::Catenary cc = catenary;
                    const ObjectId mast = lib.addProcedural(key, [o, cc, x] { return track::buildMast(o, cc, x); });
                    const TrackPose pose = br.poseAt(x);
                    const std::size_t host = hostBlock(pose.position);
                    placed[host].push_back({mast, glm::vec3(pose.position - route.blocks[host].origin),
                                            glm::quat_cast(glm::mat3(glm::dmat3(pose.side, pose.up, pose.direction))), 0.0f, std::nullopt});
                }
            phx::log::info("{}: line {} ({:.0f} m, {} tracks), from {} at {:.0f} m{}", file.filename().string(), br.name, br.length, st.size(),
                           route.lineName(start->line), start->at, end ? std::format(" to {} at {:.0f} m", route.lineName(end->line), end->at) : std::string());
            route.branches.push_back(std::move(br));
            branchStrands.push_back(std::move(st));
        }
    }

    // ---- track graph (trains follow it through the turnouts and onto the other lines)
    if (strands.size() > 1 || !route.branches.empty()) {
        std::vector<TrackNetwork::Piece> pieces;
        for (const track::Strand& st : strands) pieces.push_back({st.s0, st.s1, st.offset, st.path});
        std::vector<double> lineEnds{nBlocks * L};
        for (std::size_t b = 0; b < route.branches.size(); ++b) {
            lineEnds.push_back(route.branches[b].length);
            for (const track::Strand& st : branchStrands[b]) pieces.push_back({st.s0, st.s1, st.offset, st.path, u32(b + 1)});
        }
        route.network.build(pieces, lineEnds, j.num("foulingSpacing", rules::kFoulingSpacing), joins);
        route.network.lockJunctions(route);
        for (const TrackJoin& x : route.network.looseJoins)
            warn(std::format("junction {} {:.1f} m ({:+.2f}) – {} {:.1f} m ({:+.2f}): no track on both", route.lineName(x.lineA), x.sA, x.offA,
                             route.lineName(x.lineB), x.sB, x.offB));
        for (const glm::dvec2& e : route.network.looseEnds) warn(std::format("turnout end at {:.1f} m, offset {:.2f} m meets no track", e.x, e.y));
        for (TrackSwitch& sw : route.network.switches) {
            const TrackEdge& rev = route.network.edges[sw.options.back()];
            for (const TurnoutInfo& ti : turnoutInfo)
                if (rev.path.get() == ti.path) sw.name = ti.name, sw.initial = ti.reverse ? 1 : 0;
            if (sw.name.empty()) sw.name = std::format("switch@{:.0f}", route.network.nodes[sw.node].s);
        }
        const ObjectId mark = lib.addProcedural("native-fouling-mark", [] { return foulingMarkMesh(); });
        for (const TrackFouling& f : route.network.foulings)
            for (const double s : f.marks) {
                if (route.network.edges[f.a].line != 0) continue; // other lines: no markers yet
                const double x = 0.5 * (route.network.edges[f.a].offsetAt(s) + route.network.edges[f.b].offsetAt(s));
                place(mark, s, {x, 0.0, 0.0});
            }
        // moving parts: switch blades pivoting at their heels, movable noses (function `switchposition`)
        auto switchIndex = [&](const track::Fitting& f) -> std::optional<u32> {
            const double toe = f.kind == track::Fitting::Kind::Switch ? f.s : (f.dir > 0 ? f.path->s0 : f.path->s1());
            for (u32 i = 0; i < route.network.switches.size(); ++i) {
                const TrackSwitch& sw = route.network.switches[i];
                const TrackNode& n = route.network.nodes[sw.node];
                if (n.line == 0 && std::abs(n.s - toe) < 0.01 && std::abs(n.offset - f.main) < 0.01 && sw.dir == int(f.dir)) return i;
            }
            return std::nullopt;
        };
        // a tapered rail from (0,0,0) (pivot) to `tip`, top at rail level
        auto bladeMesh = [](glm::vec3 tip, f32 wPivot, f32 wTip) {
            MeshMaker m;
            const auto c = [&](f32 t, f32 side, f32 y) {
                const f32 w = 0.5f * (wPivot + (wTip - wPivot) * t);
                return glm::vec3(tip.x * t + side * w, y, tip.z * t);
            };
            // box corners: x lo/hi, y lo/hi, z lo/hi along the blade (pivot end is z lo when tip.z > 0)
            const bool fwd = tip.z > 0.0f;
            const f32 t0 = fwd ? 0.0f : 1.0f, t1 = fwd ? 1.0f : 0.0f;
            m.box8(m.part(rgb(185, 186, 190)), {{c(t0, -1, -0.15f), c(t0, 1, -0.15f), c(t0, 1, 0.0f), c(t0, -1, 0.0f), c(t1, -1, -0.15f), c(t1, 1, -0.15f),
                                                  c(t1, 1, 0.0f), c(t1, -1, 0.0f)}});
            return m.take();
        };
        int moving = 0;
        for (const track::Fitting& f : fittings) {
            const auto idx = switchIndex(f);
            if (!idx) continue;
            auto def = std::make_shared<AnimatedDef>();
            auto part = [&](glm::vec3 pivot, glm::vec3 tip, f32 wPivot, f32 wTip, const std::string& angle) {
                AnimatedPart ap;
                ap.states.push_back(lib.addMesh(std::format("native-blade-{}", moving++), std::make_shared<StaticMesh>(bladeMesh(tip - pivot, wPivot, wTip))));
                ap.position = pivot;
                ap.rotateFn[1] = Function::compile(angle);
                def->parts.push_back(std::move(ap));
            };
            const f32 sd = f32(f.side), dir = f32(f.dir);
            if (f.kind == track::Fitting::Kind::Switch) {
                // each blade swings about its heel with the throw (continuous: no stepping)
                const double L = f.dir > 0 ? f.path->bladeStart : f.path->bladeEnd;
                for (const bool curvedBlade : {true, false}) {
                    track::SwitchBlade blade = track::buildSwitchBlade(f, route.gauge, curvedBlade);
                    AnimatedPart ap;
                    ap.states.push_back(lib.addMesh(std::format("native-blade-{}-{:.0f}-{}", *idx, f.s, curvedBlade ? "c" : "s"),
                                                    std::make_shared<StaticMesh>(std::move(blade.mesh))));
                    ap.position = blade.pivot;
                    std::string fnError;
                    ap.rotateFn[1] = Function::compile(
                        std::format("{:.7f}*{}", blade.openAngle, curvedBlade ? "(1-switchposition)" : "switchposition"), &fnError);
                    if (!ap.rotateFn[1]) phx::log::error("switch blades: cannot compile the throw function: {}", fnError);
                    def->parts.push_back(std::move(ap));
                }
                place(lib.addAnimated(std::format("native-switch-{}-{:.0f}", *idx, f.s), std::move(def), f32(L + 2.0)), f.s, {f.main, 0.0, 0.0}, *idx);
            } else if (f.movable) {
                // the nose swings 60 mm to close the flangeway of the route that is set
                const f32 Ln = 6.0f, x = f32(f.x - f.main), k = 0.06f / Ln;
                part({x + sd * 0.15f, 0.0f, dir * Ln}, {x, 0.0f, 0.0f}, 0.22f, 0.04f, std::format("{:.6f}*(2*switchposition-1)", -sd * k / dir));
                place(lib.addAnimated(std::format("native-nose-{}-{:.0f}", *idx, f.s), std::move(def), 8.0f), f.s, {f.main, 0.0, 0.0}, *idx);
            }
        }
        for (const track::Fitting& f : fittings) route.blocks[std::size_t(std::clamp(route.blockAt(f.s), 0, nBlocks - 1))].pointSound = true;
    }
    // overhead line masts: one mast (or a portal over three tracks or more) every span
    if (catenary.on)
        for (double x = 0.0; x < length; x += catenary.span) {
            std::vector<double> o;
            for (const track::Strand& st : strands)
                if (!st.connecting() && st.covers(x)) o.push_back(st.offsetAt(x));
            std::ranges::sort(o);
            if (o.empty()) continue;
            std::string key = std::format("native-mast-{:.2f}-{:.2f}-{:+.2f}", catenary.height, catenary.system, catenary.zig(x));
            for (const double v : o) key += std::format("_{:.2f}", v);
            const track::Catenary c = catenary;
            const ObjectId mast = lib.addProcedural(key, [o, c, x] { return track::buildMast(o, c, x); });
            place(mast, x, {0.0, 0.0, 0.0});
        }
    { // 거리표: the km post at every whole kilometre of the line's chainage, the metre post every 200 m
        const Chainage& ch = route.chainage;
        for (const KmPost& p : kmPostsBetween(ch.km(0.0), ch.km(length))) {
            const double s = (p.km - ch.km0) * 1000.0 * double(ch.dir);
            if (s > 1.0 && s < length - 1.0) place(kmPostObject(lib, p), s, {-2.5, 0.0, 0.0}); // inside the masts
        }
    }
    // ---- objects (docs/route-format.md "오브젝트"): the route's own models (openBVE CSV, B3D, X,
    // animated), relative to this file, placed along rail 0: screen doors, panels, clocks, signs …
    for (const JSON& o : j["objects"].items()) {
        const std::string name = o.str("file");
        const std::filesystem::path f = file.parent_path() / std::filesystem::path(name);
        const double at = o.num("at", 0.0), to = o.num("to", at), every = o.num("every", 0.0);
        if (name.empty() || !fileExists(f)) return Unexpected(std::format("object '{}': no such file", name));
        if (at < 0.0 || to > length || to < at || every < 0.0) return Unexpected(std::format("object {}: {:.0f}–{:.0f} m is off the line (0–{:.0f} m)", name, at, to, length));
        const ObjectId id = lib.intern(f);
        const glm::dvec3 off{o.num("x", 0.0), o.num("y", 0.0), o.num("z", 0.0)};
        const bool turn = o.str("facing", "forward") == "backward";
        for (double x = at; x <= to + 1e-6; x += every) {
            place(id, x, off, std::nullopt, turn);
            if (every <= 0.0) break;
        }
    }
    // ---- structures (구조물): the procedural asset library (route/AssetLibrary), placed along rail 0
    for (const JSON& s : j["structures"].items()) {
        const std::string type = s.str("type");
        const int side = s.str("side", "right") == "left" ? -1 : 1;
        const double at = s.num("at", 0.0), from = s.num("from", at), to = s.num("to", from);
        if (from < 0.0 || to > length || to < from) return Unexpected(std::format("structure {}: {:.0f}–{:.0f} m is off the line (0–{:.0f} m)", type, from, to, length));
        auto pieces = [&](auto object) { // kPiece-long pieces from `from` to `to`
            int k = 0;
            for (double x = from; x < to - 1e-6; x += assets::kPiece, ++k) place(object(k), x, {0.0, 0.0, 0.0});
        };
        if (type == "bridge") {
            const double width = s.num("width", 11.0), height = s.num("height", 12.0), span = std::max(1.0, std::round(s.num("span", 30.0) / assets::kPiece));
            pieces([&](int k) { return assets::bridgeObject(lib, width, (k % int(span)) == int(span) / 2 ? height : 0.0); });
        } else if (type == "noiseBarrier") {
            const double offset = s.num("offset", 4.5), height = s.num("height", 3.0);
            pieces([&](int) { return assets::noiseBarrierObject(lib, side, offset, height); });
        } else if (type == "portal") {
            // facing the train that comes to it: "exit" turns it round (the far end of a tunnel)
            const bool exit = s.flag("exit", false);
            place(assets::tunnelPortalObject(lib, s.num("width", 10.0), s.num("wall", 3.0)), at, {0.0, 0.0, 0.0}, std::nullopt, exit);
        } else if (type == "stationBuilding") {
            place(assets::stationBuildingObject(lib, side, s.num("offset", 14.0), s.num("length", 40.0), s.num("depth", 14.0), int(s.num("floors", 2))), at,
                  {0.0, 0.0, 0.0});
        } else if (type == "levelCrossing") {
            place(assets::levelCrossingObject(lib, s.num("roadWidth", 6.0)), at, {0.0, 0.0, 0.0});
        } else {
            return Unexpected(std::format("structure: unknown type '{}' (bridge, noiseBarrier, portal, stationBuilding, levelCrossing)", type));
        }
    }


    // ---- stations
    for (const JSON& s : j["stations"].items()) {
        Station st;
        st.name = s.str("name");
        st.address = s.str("address");
        st.trackPos = s.num("at", 0.0);
        if (s.has("line") && !s.str("line").empty() && s.str("line") != "본선" && s.str("line") != route.comment) {
            // a station on another line: its stop, on that line's track positions (no platform drawn yet)
            const auto& lines = j["lines"].items();
            const auto it = std::ranges::find_if(lines, [&](const JSON& l) { return l.str("name") == s.str("line"); });
            if (it == lines.end()) return Unexpected(std::format("station {}: unknown line '{}'", st.name, s.str("line")));
            st.line = u32(it - lines.begin()) + 1;
            const double len = route.branches[st.line - 1].length;
            if (st.trackPos < 0.0 || st.trackPos > len) return Unexpected(std::format("station {}: at {:.0f} m is off line '{}' (0–{:.0f} m)", st.name, st.trackPos, s.str("line"), len));
            st.arrival = clockOf(s["arrival"]), st.departure = clockOf(s["departure"]);
            st.stopDuration = s.num("stopSeconds", 30.0);
            st.mode = s.flag("pass", false) ? StopMode::AllPass : StopMode::AllStop;
            st.terminal = s.flag("terminal", false);
            const std::string side = s.str("platform", "right");
            st.doors = side == "left" ? -1 : side == "both" ? 0 : 1;
            st.stops.push_back({st.trackPos, s.num("tolerance", 5.0), s.num("tolerance", 5.0), 0});
            route.branchStations.push_back(std::move(st));
            continue;
        }
        st.arrival = clockOf(s["arrival"]);
        st.departure = clockOf(s["departure"]);
        st.stopDuration = s.num("stopSeconds", 30.0);
        st.mode = s.flag("pass", false) ? StopMode::AllPass : StopMode::AllStop;
        st.terminal = s.flag("terminal", false);
        const std::string side = s.str("platform", "right"); // left, right, both, none (a yard: no platform, no doors)
        st.doors = side == "left" ? -1 : side == "right" ? 1 : 0;
        st.stops.push_back({st.trackPos, s.num("tolerance", 5.0), s.num("tolerance", 5.0), 0});
        // side platforms (해설 3, 5): height above the rail, edge distance from the track centre
        // widened on a curve like the structure gauge, swept along the track in 10 m pieces
        const double platform = s.num("platformLength", 200.0), width = s.num("platformWidth", 5.0);
        const bool high = s.str("platformType", "high") != "low";
        const double height = s.num("platformHeight", rules::platformHeight(high, bed));
        const double end = st.trackPos + 10.0, start = end - platform;
        st.screenDoors = side != "none" && s.flag("screenDoors", false);
        st.platformFrom = start, st.platformTo = end;
        std::vector<int> sides;
        if (side != "none" && st.doors <= 0) sides.push_back(-1);
        if (side != "none" && st.doors >= 0) sides.push_back(1);
        bool warnedCurve = false, warnedGrade = false, warnedTrack = false;
        for (const int sd : sides)
            for (int k = 0; start + k * kPlatformPiece < end - 1e-6; ++k) {
                const double at = start + k * kPlatformPiece;
                const bool canopy = at - start >= platform / 3.0 && at - start < 2.0 * platform / 3.0;
                const ObjectId piece = lib.addProcedural(std::format("native-platform-{}-{:.3f}-{:.2f}-{}", sd, height, width, canopy),
                                                         [sd, height, width, canopy] { return platformPiece(sd, height, width, canopy); });
                const CurveState c = curveAt(at + 0.5 * kPlatformPiece);
                double edge = rules::platformEdge(bed, emuLine);
                if (std::abs(c.k) > 1e-9) edge += curveSpacingWidening(1.0 / c.k, c.cant, c.slack, (sd > 0) == (c.k > 0.0));
                place(piece, at, {sd * edge, 0.0, 0.0});
                if (!warnedCurve && std::abs(c.k) > 1.0 / rules::kPlatformMinRadius + 1e-9)
                    warn(std::format("station {}: platform on a curve sharper than R {:.0f} m", st.name, rules::kPlatformMinRadius)), warnedCurve = true;
                if (!warnedGrade && std::abs(gradeAt(at)) * 1000.0 > rules::kStationGradient + 1e-6)
                    warn(std::format("station {}: grade {:.1f}‰ at the platform (at most {:.0f}‰)", st.name, std::abs(gradeAt(at)) * 1000.0, rules::kStationGradient)),
                        warnedGrade = true;
                for (const track::Strand& o : strands)
                    if (!warnedTrack && !o.connecting() && o.covers(at) && o.offsetAt(at) * sd > 0.0 && std::abs(o.offsetAt(at)) < edge + width + rules::platformEdge(bed, emuLine))
                        warn(std::format("station {}: the {} platform is in the way of track {:.1f} m", st.name, sd > 0 ? "right" : "left", o.offsetAt(at))), warnedTrack = true;
            }
        route.stations.push_back(std::move(st));
    }
    std::ranges::stable_sort(route.stations, {}, &Station::trackPos);
    std::ranges::stable_sort(route.branchStations, {}, [](const Station& x) { return std::pair{x.line, x.trackPos}; });
    // ---- station names from content packages (docs/route-format.md "packages"): a station's
    // "address" names a facility; its display name comes from the packages' language files
    if (j.has("packages")) {
        std::vector<std::unique_ptr<content::Source>> sources;
        for (const JSON& p : j["packages"].items()) {
            auto src = content::openSource(file.parent_path() / std::filesystem::path(p.string()));
            if (!src) warn(std::format("packages: {}", src.error()));
            else sources.push_back(std::move(*src));
        }
        const content::PackageSet set = content::loadPackageSet(std::move(sources));
        std::vector<std::string> problems = set.problems;
        i18n::Catalog catalog;
        i18n::loadCatalog(set, catalog, problems);
        for (const std::string& p : problems) warn(std::format("packages: {}", p));
        catalog.select(!opt.locale.empty() ? opt.locale : j.str("locale", "ko_kr"));
        for (Station& st : route.stations) {
            if (st.address.empty()) continue;
            const auto a = content::parseAddress(st.address);
            if (!a || a->detailed()) warn(std::format("station {}: address '{}' is not a resource address", st.name, st.address));
            else if (!catalog.find(a->str())) warn(std::format("station {}: the packages have no name for {}", st.name, st.address));
            else st.catalogName = catalog.name(*a);
        }
    }
    // ---- platforms beside the other tracks (surveyed routes: local stations, island platforms):
    // drawn along the named track, which may run at a varying offset; no stop, no doors
    for (const JSON& p : j["platforms"].items()) {
        const double from = p.num("from", 0.0), to = p.num("to", 0.0), nominal = p.num("track", 0.0), width = p.num("width", 5.0);
        const int sd = p.str("side", "right") == "left" ? -1 : 1;
        const bool high = p.str("platformType", "high") != "low";
        const double height = p.num("platformHeight", rules::platformHeight(high, bed)), mid = 0.5 * (from + to);
        const track::Strand* on = nullptr;
        for (const track::Strand& o : strands)
            if (!o.connecting() && o.covers(mid) && (!on || std::abs(o.offsetAt(mid) - nominal) < std::abs(on->offsetAt(mid) - nominal))) on = &o;
        if (!on || std::abs(on->offsetAt(mid) - nominal) > 2.0) {
            warn(std::format("platform {:.0f}..{:.0f} m: no track at {:.1f} m", from, to, nominal));
            continue;
        }
        const ObjectId piece = lib.addProcedural(std::format("native-platform-{}-{:.3f}-{:.2f}-{}", sd, height, width, false),
                                                 [sd, height, width] { return platformPiece(sd, height, width, false); });
        for (double x = from; x < to - 1e-6; x += kPlatformPiece) {
            if (!on->covers(x)) continue;
            const CurveState c = curveAt(x + 0.5 * kPlatformPiece);
            double edge = rules::platformEdge(bed, emuLine);
            if (std::abs(c.k) > 1e-9) edge += curveSpacingWidening(1.0 / c.k, c.cant, c.slack, (sd > 0) == (c.k > 0.0));
            place(piece, x, {on->offsetAt(x) + sd * edge, 0.0, 0.0});
        }
    }

    // ---- block signals: automatic spacing + explicit positions + station departure signals
    {
        const JSON& sig = j["signals"];
        std::vector<int> aspects;
        for (const JSON& a : sig["aspects"].items()) aspects.push_back(int(a.number()));
        if (aspects.empty()) aspects = {0, 1, 2, 3, 4};
        // signal head object: states per aspect, driven by the section's aspect
        auto def = std::make_shared<AnimatedDef>();
        AnimatedPart part;
        for (int a = 0; a <= 4; ++a) part.states.push_back(lib.addMesh(std::format("native-signal-{}", a), std::make_shared<StaticMesh>(signalMesh(a))));
        part.stateFn = Function::compile("section");
        def->parts.push_back(std::move(part));
        const ObjectId signal = lib.addAnimated("native-signal", std::move(def), 6.0f);
        const double sideX = sig.str("side", "left") == "right" ? 2.8 : -2.8;
        // Signalled tracks: rail 0, every other parallel track (constant offset) and every
        // surveyed track. Trains run towards larger s on all of them, and so do the signals.
        std::vector<SignalLine> lines;
        auto makeLine = [](std::string name, std::shared_ptr<const TrackPath> path, double offset, double a, double b) {
            SignalLine l;
            l.name = std::move(name), l.path = std::move(path), l.offset = offset, l.s0 = a, l.s1 = b;
            return l;
        };
        lines.push_back(makeLine("본선", nullptr, 0.0, 0.0, length));
        for (const track::Strand& st : strands) {
            if (st.connecting()) continue;
            if (st.path) {
                lines.push_back(makeLine("", st.path, 0.0, std::max(0.0, st.s0), std::min(length, st.s1)));
            } else if (std::abs(st.offset) > 1e-3) {
                auto same = std::ranges::find_if(lines, [&](const SignalLine& l) { return !l.path && std::abs(l.offset - st.offset) < 1e-3; });
                if (same == lines.end()) lines.push_back(makeLine("", nullptr, st.offset, std::max(0.0, st.s0), std::min(length, st.s1)));
                else same->s0 = std::min(same->s0, std::max(0.0, st.s0)), same->s1 = std::max(same->s1, std::min(length, st.s1));
            }
        }
        {
            std::vector<std::string> names; // the surveyed tracks, in file order (as their strands)
            for (const JSON& t : j["tracks"].items())
                if (t.has("profile")) names.push_back(t.str("name"));
            std::size_t k = 0;
            for (SignalLine& l : lines)
                if (l.path && k < names.size()) l.name = names[k++];
            for (std::size_t n = 1; n < lines.size(); ++n)
                if (lines[n].name.empty()) lines[n].name = std::format("{:+.1f} m 선", lines[n].offset);
        }
        // switches on a line: (track position, facing for a train running towards larger s)
        auto switchesOn = [&](const SignalLine& l) {
            std::vector<std::pair<double, bool>> out;
            for (const TrackSwitch& sw : route.network.switches) {
                const TrackNode& n = route.network.nodes[sw.node];
                if (n.line != 0 || n.s < l.s0 - 1.0 || n.s > l.s1 + 1.0 || std::abs(n.offset - l.offsetAt(n.s)) > 0.2) continue;
                out.emplace_back(n.s, sw.dir > 0);
            }
            std::ranges::sort(out);
            return out;
        };
        // stop areas on a line: the front of the stopping train (stations on rail 0, the platforms
        // beside the other tracks)
        struct StopArea {
            double front;
            std::optional<std::size_t> station; // route.stations index (rail 0: departure hold)
            std::string name;
        };
        auto stopsOn = [&](std::size_t li, const SignalLine& l) {
            std::vector<StopArea> out;
            if (li == 0) {
                for (std::size_t i = 0; i < route.stations.size(); ++i) out.push_back({route.stations[i].trackPos, i, route.stations[i].name});
                return out;
            }
            for (const JSON& p : j["platforms"].items()) {
                const double mid = 0.5 * (p.num("from", 0.0) + p.num("to", 0.0));
                if (mid < l.s0 || mid > l.s1 || std::abs(l.offsetAt(mid) - p.num("track", 0.0)) > 2.0) continue;
                const double front = p.num("to", 0.0) - 10.0;
                if (!out.empty() && std::abs(out.back().front - front) < 50.0) continue;
                out.push_back({front, std::nullopt, p.str("station")});
            }
            std::ranges::sort(out, {}, &StopArea::front);
            return out;
        };
        const double spacing = sig.num("spacing", 0.0), depOffset = sig.num("departureOffset", 30.0);
        const bool stationSignals = sig.flag("stations", true); // home and starting signals worked out from the stations
        // normal direction of every line: rail 0 runs towards larger s (상행); a track named 하행
        // the other way, 상행 this way; `"direction": "up" / "down"` decides; an unnamed parallel
        // track on the right is the other way (Korean lines keep left)
        {
            std::vector<std::string> dirs;
            for (const JSON& t : j["tracks"].items())
                if (t.has("profile")) dirs.push_back(t.str("direction"));
            std::size_t k = 0;
            for (std::size_t li = 1; li < lines.size(); ++li) {
                SignalLine& l = lines[li];
                const std::string given = l.path && k < dirs.size() ? dirs[k++] : std::string();
                if (given == "up") l.dir = 1;
                else if (given == "down") l.dir = -1;
                else if (l.name.find("하행") != std::string::npos) l.dir = -1;
                else if (l.name.find("상행") != std::string::npos) l.dir = 1;
                else l.dir = l.path ? 1 : (l.offset > 0.0 ? -1 : 1);
            }
            lines[0].dir = j.str("direction", "up") == "down" ? -1 : 1;
        }
        // platform extents of the stations on rail 0 (front of the stop = Sta position + 10 m)
        std::map<std::string, double> stationLength;
        for (const JSON& st : j["stations"].items()) stationLength[st.str("name")] = st.num("platformLength", 200.0);
        struct Planned {
            double pos;
            Section::Kind kind;
            std::optional<std::size_t> station;
            std::string name;
        };
        // The signals of one line for one direction of travel, in travel order. Everything is
        // worked out in the travel coordinate u = dir · s (growing ahead of the train).
        auto plan = [&](std::size_t li, const SignalLine& l, int dir, bool reverse) {
            const double u0 = dir > 0 ? l.s0 : -l.s1, u1 = dir > 0 ? l.s1 : -l.s0;
            std::vector<std::pair<double, bool>> sws; // (u, facing for this direction)
            for (const TrackSwitch& sw : route.network.switches) {
                const TrackNode& n = route.network.nodes[sw.node];
                if (n.line != 0 || n.s < l.s0 - 1.0 || n.s > l.s1 + 1.0 || std::abs(n.offset - l.offsetAt(n.s)) > 0.2) continue;
                sws.emplace_back(dir * n.s, sw.dir == dir);
            }
            std::ranges::sort(sws);
            // stop areas: [lo, hi] in s, the stopping train's front at the far end in travel order
            struct Area {
                double lo, hi;
                std::optional<std::size_t> station;
                std::string name;
                bool terminal = false;
            };
            std::vector<Area> areas;
            if (li == 0) {
                for (std::size_t i = 0; i < route.stations.size(); ++i) {
                    const Station& st = route.stations[i];
                    const double len = stationLength.count(st.name) ? stationLength[st.name] : 200.0;
                    areas.push_back({st.trackPos + 10.0 - std::max(len, 20.0), st.trackPos + 10.0, i, st.name, st.terminal});
                }
            } else {
                for (const JSON& p : j["platforms"].items()) {
                    const double lo = p.num("from", 0.0), hi = p.num("to", 0.0), mid = 0.5 * (lo + hi);
                    if (mid < l.s0 || mid > l.s1 || std::abs(l.offsetAt(mid) - p.num("track", 0.0)) > 2.0) continue;
                    if (!areas.empty() && std::abs(areas.back().hi - hi) < 50.0) continue;
                    areas.push_back({lo, hi, std::nullopt, p.str("station")});
                }
            }
            std::vector<Planned> at; // u positions
            at.push_back({u0, Section::Kind::Block, std::nullopt, ""});
            const std::string prefix = reverse ? "역방향 " : "";
            for (const Area& a : stationSignals ? areas : std::vector<Area>{}) {
                const double front = dir > 0 ? a.hi - 10.0 : -(a.lo + 10.0); // u of the stopping train's front
                // KR S-02020 4.1 home signal: 100 m outside the outermost switch of the station
                double outer = kInf;
                for (const auto& [x, facing] : sws)
                    if (x < front && x > front - 1500.0) outer = std::min(outer, x);
                if (outer < kInf && outer - 100.0 > u0 + 50.0) at.push_back({outer - 100.0, Section::Kind::Home, std::nullopt, a.name + " " + prefix + "장내"});
                // 4.2 starting signal: in front of the innermost facing switch beyond the stop (a
                // trailing one: in front of its fouling mark), else in front of the stopping area
                double start = front + depOffset;
                for (const auto& [x, facing] : sws)
                    if (x > front + 5.0 && x < front + 1500.0) {
                        start = std::max(front + 10.0, x - (facing ? 5.0 : 40.0));
                        break;
                    }
                const bool normalUp = li == 0 && dir > 0 && !reverse;
                const bool departure = normalUp && a.station && route.stations[*a.station].stopsHere() && !a.terminal;
                if (!(normalUp && a.terminal)) at.push_back({start, Section::Kind::Starting, departure ? a.station : std::nullopt, a.name + " " + prefix + "출발"});
            }
            if (li == 0 && !reverse && dir > 0)
                for (const JSON& x : sig["at"].items()) {
                    // a position, or {at, kind (block / home / starting), name}
                    if (!x.isObject()) {
                        at.push_back({x.number(), Section::Kind::Block, std::nullopt, ""});
                        continue;
                    }
                    const std::string kind = x.str("kind", "block");
                    Planned p{x.num("at", 0.0), kind == "home" ? Section::Kind::Home : kind == "starting" ? Section::Kind::Starting : Section::Kind::Block, std::nullopt,
                              x.str("name")};
                    // a starting signal holds a train stopped at the station just behind it
                    if (p.kind == Section::Kind::Starting)
                        for (std::size_t i = 0; i < route.stations.size(); ++i) {
                            const Station& st = route.stations[i];
                            if (st.trackPos <= p.pos && p.pos - st.trackPos < 300.0 && st.stopsHere() && !st.terminal) p.station = i;
                        }
                    at.push_back(std::move(p));
                }
            // rail 0's signals for the other way (역방향): {at, kind, name}, in travel coordinates
            if (li == 0 && reverse && dir < 0)
                for (const JSON& x : sig["reverse"].items()) {
                    const std::string kind = x.str("kind", "block");
                    at.push_back({-x.num("at", 0.0), kind == "home" ? Section::Kind::Home : kind == "starting" ? Section::Kind::Starting : Section::Kind::Block, std::nullopt,
                                  x.str("name")});
                }
            std::ranges::sort(at, {}, &Planned::pos);
            // 4.3 block signals (normal direction only: 역방향 runs one block between stations)
            std::vector<Planned> all;
            for (std::size_t k = 0; k < at.size(); ++k) {
                all.push_back(at[k]);
                const double next = k + 1 < at.size() ? at[k + 1].pos : u1 - 50.0;
                if (!reverse && spacing > 0.0 && next - at[k].pos > spacing) {
                    const int n = int(std::ceil((next - at[k].pos) / spacing));
                    for (int b = 1; b < n; ++b) all.push_back({at[k].pos + (next - at[k].pos) * b / n, Section::Kind::Block, std::nullopt, ""});
                }
            }
            std::ranges::stable_sort(all, {}, &Planned::pos);
            std::vector<Planned> merged; // signals closer than 100 m: one (a station signal wins)
            for (const Planned& p : all) {
                if (p.pos < u0 - 1e-6 || p.pos > u1) continue;
                if (!merged.empty() && p.pos - merged.back().pos < 100.0) {
                    if (p.kind != Section::Kind::Block && (merged.back().kind == Section::Kind::Block || p.station)) merged.back() = p;
                    continue;
                }
                merged.push_back(p);
            }
            // 4.3 (2) block signal numbers: 1 is the one outside the next station's home signal
            int number = 0;
            for (std::size_t k = merged.size(); k-- > 0;) {
                if (merged[k].kind != Section::Kind::Block) number = 0;
                else merged[k].name = std::to_string(++number);
            }
            for (Planned& p : merged) p.pos *= dir; // back to track positions
            return merged;
        };
        // a signal head facing the other way (towards smaller s)
        auto defRev = std::make_shared<AnimatedDef>();
        {
            AnimatedPart part;
            for (int a = 0; a <= 4; ++a) {
                auto m = std::make_shared<StaticMesh>(signalMesh(a));
                m->transform(glm::mat3(-1, 0, 0, 0, 1, 0, 0, 0, -1), glm::vec3(0.0f));
                part.states.push_back(lib.addMesh(std::format("native-signal-rev-{}", a), std::move(m)));
            }
            part.stateFn = Function::compile("section");
            defRev->parts.push_back(std::move(part));
        }
        const ObjectId signalRev = lib.addAnimated("native-signal-rev", std::move(defRev), 6.0f);
        auto emit = [&](std::size_t li, SignalLine& l, int dir, bool reverse) {
            const std::size_t first = route.sections.size();
            for (const Planned& p : plan(li, l, dir, reverse)) {
                Section s;
                s.trackPos = p.pos;
                s.aspects = aspects;
                s.departureStation = p.station;
                s.currentAspect = s.pluginAspect = aspects.back();
                s.line = u32(li);
                s.dir = i8(dir);
                s.reverse = reverse;
                s.kind = p.kind;
                s.name = p.name;
                route.sections.push_back(std::move(s));
                if ((dir > 0 && p.pos <= 0.0) || (dir < 0 && p.pos >= length)) continue; // the route's ends: no head
                // 3 (1): left of its track in the direction it is for (a 역방향 signal: right, ③);
                // between two tracks closer than 6 m it stands in the middle of the gap
                const double side = (reverse ? -sideX : sideX) * dir;
                const double o = l.offsetAt(p.pos);
                double x = o + side;
                for (const track::Strand& st : strands)
                    if (!st.connecting() && st.covers(p.pos)) {
                        const double d = st.offsetAt(p.pos) - o;
                        if (d * side > 0.5 && std::abs(d) < 6.0) x = o + 0.5 * d;
                    }
                place(dir > 0 ? signal : signalRev, p.pos, {x, 0.0, 0.0}, u32(route.sections.size() - 1));
            }
            return std::pair{first, route.sections.size() - first};
        };
        for (std::size_t li = 0; li < lines.size(); ++li) std::tie(lines[li].first, lines[li].count) = emit(li, lines[li], lines[li].dir, false);
        for (std::size_t li = 0; li < lines.size(); ++li) std::tie(lines[li].rfirst, lines[li].rcount) = emit(li, lines[li], -lines[li].dir, true);
        route.signalLines = std::move(lines);
        // which line every edge of the track graph belongs to
        route.edgeLine.assign(route.network.edges.size(), -1);
        for (std::size_t e = 0; e < route.network.edges.size(); ++e) {
            const TrackEdge& ed = route.network.edges[e];
            if (ed.connecting() || ed.line != 0) continue;
            for (std::size_t li = 0; li < route.signalLines.size(); ++li) {
                const SignalLine& l = route.signalLines[li];
                if ((l.path && ed.path.get() == l.path.get()) || (!l.path && !ed.path && std::abs(ed.offset - l.offset) < 1e-3)) route.edgeLine[e] = int(li);
            }
        }
        // aspect speeds (Route.Signal): R none (stop handled separately), YY 25, Y 45, YG 65, G none
        route.signalSpeeds = {kInf, 25 / 3.6, 45 / 3.6, 65 / 3.6, kInf};
        if (const JSON& sp = sig["speeds"]; sp.isArray()) {
            route.signalSpeeds.clear();
            for (const JSON& v : sp.items()) route.signalSpeeds.push_back(v.isNumber() && v.number() > 0 ? v.number() / 3.6 : kInf);
        }
    }

    // ---- train protection zones
    for (const JSON& z : j["safety"].items()) route.safetyZones.push_back({z.num("at", 0.0), z.str("system")});
    std::ranges::stable_sort(route.safetyZones, {}, &SafetyZone::trackPos);

    // flatten placements per block (as the openBVE parser does)
    for (int i = 0; i < nBlocks; ++i) {
        RouteBlock& rb = route.blocks[std::size_t(i)];
        rb.firstPlacement = u32(route.placements.size());
        rb.placementCount = u32(placed[std::size_t(i)].size());
        glm::vec3 mn(0.0f), mx(0.0f);
        for (const Placement& p : placed[std::size_t(i)]) mn = glm::min(mn, p.pos), mx = glm::max(mx, p.pos);
        rb.bmin = mn, rb.bmax = mx;
        rb.fogStart = route.initialFog.start, rb.fogEnd = route.initialFog.end, rb.fogColor = route.initialFog.color;
        route.placements.insert(route.placements.end(), placed[std::size_t(i)].begin(), placed[std::size_t(i)].end());
    }
    out.stats.placements = route.placements.size();
    { // design rules: a few per line, then a count (a surveyed alignment can break them every few metres)
        constexpr int kPerLine = 5;
        std::map<std::string, int> perLine;
        for (const std::string& w : warnings) {
            const std::string line = w.starts_with("line ") ? w.substr(0, w.find(": ")) : std::string("rail 0");
            if (++perLine[line] <= kPerLine) phx::log::warn("{}: design rule: {}", file.filename().string(), w);
        }
        for (const auto& [line, n] : perLine)
            if (n > kPerLine) phx::log::warn("{}: design rule: {}: {} more not shown", file.filename().string(), line, n - kPerLine);
    }
    if (!warnings.empty()) phx::log::warn("{}: {} design rule warnings (KR C-14020, docs/route-format.md)", file.filename().string(), warnings.size());
    out.stats.parseSeconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    return out;
}

} // namespace ots
