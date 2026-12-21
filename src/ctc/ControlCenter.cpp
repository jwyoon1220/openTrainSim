#include "ctc/ControlCenter.hpp"

#include "phx/core/Log.hpp"
#include "phx/core/PNG.hpp"
#include "phx/ui/Font.hpp"
#include "route/MeshMaker.hpp"
#include "util/JSON.hpp"
#include "util/Paths.hpp"
#include "util/Platform.hpp"

#include <algorithm>
#include <unordered_map>
#include <array>
#include <cmath>
#include <format>
#include <functional>
#include <numbers>

namespace ots::ctc {
namespace {

using V3 = glm::vec3;
namespace fs = std::filesystem;
constexpr f32 kPi = std::numbers::pi_v<f32>;

// ---------------------------------------------------------------- room dimensions (m)
constexpr f32 kRoomX = 13.0f;          // half width
constexpr f32 kRoomBack = -10.0f, kRoomFront = 10.0f;
constexpr f32 kRoomHeight = 6.0f;
constexpr f32 kBoardZ = 9.55f;         // display face (facing −z)
constexpr f32 kBoardHalfW = 9.8f;      // 14 cubes of 1.40 m
constexpr f32 kBoardY0 = 1.05f, kBoardY1 = 4.2f; // 3 cube rows of 1.05 m
constexpr f32 kCubeW = 1.4f, kCubeH = 1.05f;
constexpr f32 kGlassZ = -6.8f;         // partition in front of the visitor gallery
constexpr f32 kDoorHalf = 0.9f;
const glm::vec2 kArcCentre{0.0f, -16.0f}; // consoles stand on arcs around this point
constexpr f32 kRowA = 19.5f, kRowB = 15.5f, kRowC = 11.0f; // console arcs
constexpr f32 kTier1 = 17.4f, kTier2 = 13.2f;              // tier edges (radius)
constexpr f32 kTier1H = 0.25f, kTier2H = 0.5f;
constexpr f32 kEyeHeight = 1.62f, kBodyRadius = 0.28f;
constexpr f32 kRoomBrightness = 0.3f; // sunlight share of the room's light (the rest is "lamps")

// ---------------------------------------------------------------- colours
u32 scale(u32 c, f32 k) {
    auto ch = [&](int s) { return u32(std::clamp(f32((c >> s) & 0xFF) * k, 0.0f, 255.0f)); };
    return ch(0) | (ch(8) << 8) | (ch(16) << 16);
}
u32 opaque(u32 c) { return c | 0xFF000000u; }

// ---------------------------------------------------------------- transforms
struct Xf {
    glm::mat3 r{1.0f};
    V3 t{0.0f};
    [[nodiscard]] V3 operator()(V3 v) const { return r * v + t; }
    [[nodiscard]] Xf operator*(const Xf& b) const { return {r * b.r, r * b.t + t}; }
};
Xf at(V3 t) { return {glm::mat3(1.0f), t}; }
// rotation about y: z turns towards x by `a` (columns x, y, z; det +1)
Xf yaw(f32 a, V3 t = V3(0.0f)) {
    const f32 c = std::cos(a), s = std::sin(a);
    return {glm::mat3(V3(c, 0, -s), V3(0, 1, 0), V3(s, 0, c)), t};
}
// rotation about x: local z tilts up by `a` (a sloped panel rising away from the viewer)
Xf tilt(f32 a, V3 t = V3(0.0f)) {
    const f32 c = std::cos(a), s = std::sin(a);
    return {glm::mat3(V3(1, 0, 0), V3(0, c, -s), V3(0, s, c)), t};
}

// ---------------------------------------------------------------- mesh building
struct Mesh {
    StaticMesh m;
    SubMesh& part(const Material& mat, bool twoSided = false) {
        for (SubMesh& p : m.parts)
            if (p.material == mat && p.doubleSided == twoSided) return p;
        SubMesh& p = m.parts.emplace_back();
        p.material = mat;
        p.doubleSided = twoSided;
        return p;
    }
    // front side: cross(b − a, d − a); uv per corner
    static void quad(SubMesh& p, V3 a, V3 b, V3 c, V3 d, std::array<glm::vec2, 4> uv = {}) {
        const V3 cr = glm::cross(b - a, d - a);
        const f32 len = glm::length(cr);
        if (!(len > 1e-12f)) return;
        const V3 n = cr / len;
        const u32 base = u32(p.vertices.size());
        const std::array<V3, 4> v{a, b, c, d};
        for (int i = 0; i < 4; ++i) p.vertices.push_back({v[std::size_t(i)], n, uv[std::size_t(i)]});
        p.indices.insert(p.indices.end(), {base, base + 1, base + 2, base, base + 2, base + 3});
    }
    // Lit by the room's lamps: the emissive term stands in for the ceiling lights (tops
    // brighter than sides), the sun adds kRoomBrightness of its light on top.
    void lit(u32 color, V3 a, V3 b, V3 c, V3 d) {
        const V3 cr = glm::cross(b - a, d - a);
        if (!(glm::length(cr) > 1e-12f)) return;
        const V3 n = glm::normalize(cr);
        f32 k = 0.5f + 0.16f * n.y + 0.04f * n.x - 0.03f * n.z;
        k = std::round(k * 20.0f) / 20.0f; // a few levels: few parts
        Material mat;
        mat.color = opaque(color);
        mat.emissive = scale(color, k);
        quad(part(mat), a, b, c, d);
    }
    void glow(u32 emissive, V3 a, V3 b, V3 c, V3 d) {
        Material mat;
        mat.color = opaque(rgb(0, 0, 0));
        mat.emissive = emissive;
        quad(part(mat), a, b, c, d);
    }
    // Text / screen image: shows its texture as it is (additive over a dark surface).
    void image(const std::string& texture, V3 a, V3 b, V3 c, V3 d) {
        if (texture.empty()) return;
        Material mat;
        mat.color = 0xFFFFFFFFu;
        mat.texture = texture;
        mat.blend = MaterialBlend::Additive;
        mat.wrap = WrapMode::Clamp;
        quad(part(mat), a, b, c, d, {glm::vec2(0, 1), glm::vec2(0, 0), glm::vec2(1, 0), glm::vec2(1, 1)});
    }
    void glass(u32 color, V3 a, V3 b, V3 c, V3 d) {
        Material mat;
        mat.color = color;
        quad(part(mat, true), a, b, c, d);
    }
    // corners in box8 order (bit 0 x, bit 1 y, bit 2 z as 0,1,3,2 / 4,5,7,6)
    static std::array<V3, 8> corners(const Xf& xf, V3 lo, V3 hi) {
        return {xf({lo.x, lo.y, lo.z}), xf({hi.x, lo.y, lo.z}), xf({hi.x, hi.y, lo.z}), xf({lo.x, hi.y, lo.z}),
                xf({lo.x, lo.y, hi.z}), xf({hi.x, lo.y, hi.z}), xf({hi.x, hi.y, hi.z}), xf({lo.x, hi.y, hi.z})};
    }
    void box(const Xf& xf, V3 lo, V3 hi, u32 color, bool bottom = false) {
        const auto c = corners(xf, lo, hi);
        lit(color, c[0], c[3], c[2], c[1]);
        lit(color, c[4], c[5], c[6], c[7]);
        lit(color, c[0], c[4], c[7], c[3]);
        lit(color, c[1], c[2], c[6], c[5]);
        lit(color, c[3], c[7], c[6], c[2]);
        if (bottom) lit(color, c[0], c[1], c[5], c[4]);
    }
    void glowBox(const Xf& xf, V3 lo, V3 hi, u32 emissive) {
        const auto c = corners(xf, lo, hi);
        glow(emissive, c[0], c[3], c[2], c[1]);
        glow(emissive, c[4], c[5], c[6], c[7]);
        glow(emissive, c[0], c[4], c[7], c[3]);
        glow(emissive, c[1], c[2], c[6], c[5]);
        glow(emissive, c[3], c[7], c[6], c[2]);
    }
    // Upright cylinder (smooth sides, flat top) about the xf's y axis.
    void cylinder(const Xf& xf, f32 radius, f32 y0, f32 y1, u32 color, int n = 14) {
        Material mat;
        mat.color = opaque(color);
        mat.emissive = scale(color, 0.5f);
        SubMesh& p = part(mat);
        for (int i = 0; i < n; ++i) {
            const f32 a0 = 2.0f * kPi * f32(i) / f32(n), a1 = 2.0f * kPi * f32(i + 1) / f32(n);
            const V3 r0(std::sin(a0), 0, std::cos(a0)), r1(std::sin(a1), 0, std::cos(a1));
            const V3 p0 = xf(r0 * radius + V3(0, y0, 0)), p1 = xf(r1 * radius + V3(0, y0, 0));
            const V3 q0 = xf(r0 * radius + V3(0, y1, 0)), q1 = xf(r1 * radius + V3(0, y1, 0));
            const u32 b = u32(p.vertices.size());
            const V3 n0 = xf.r * r0, n1 = xf.r * r1;
            p.vertices.push_back({p0, n0, {}});
            p.vertices.push_back({p1, n1, {}});
            p.vertices.push_back({q1, n1, {}});
            p.vertices.push_back({q0, n0, {}});
            p.indices.insert(p.indices.end(), {b, b + 1, b + 2, b, b + 2, b + 3});
            tri(p, xf(V3(0, y1, 0)), q0, q1);
        }
    }
    std::shared_ptr<StaticMesh> take() {
        m.computeBounds();
        return std::make_shared<StaticMesh>(std::move(m));
    }
};

// Plate corners (BL, TL, TR, BR) around `c` spanned by right `r` and up `u`; front = cross(u, r).
std::array<V3, 4> plate(V3 c, V3 r, V3 u, f32 w, f32 h) {
    r *= 0.5f * w, u *= 0.5f * h;
    return {c - r - u, c - r + u, c + r + u, c + r - u};
}
// On the board (facing −z) at depth z.
std::array<V3, 4> boardRect(f32 x0, f32 y0, f32 x1, f32 y1, f32 z) {
    return {V3(x0, y0, z), V3(x0, y1, z), V3(x1, y1, z), V3(x1, y0, z)};
}
std::array<V3, 4> boardLine(glm::vec2 a, glm::vec2 b, f32 width, f32 z) {
    glm::vec2 d = b - a;
    const f32 len = glm::length(d);
    if (len < 1e-5f) return {};
    d /= len;
    const glm::vec2 u(-d.y, d.x);
    const glm::vec2 h = u * (0.5f * width);
    return {V3(a - h, z), V3(a + h, z), V3(b + h, z), V3(b - h, z)};
}

// ---------------------------------------------------------------- text and screen images
class Canvas {
public:
    Canvas(int w, int h, u32 bg) : w_(w), h_(h), px_(std::size_t(w) * std::size_t(h) * 3) { rect(0, 0, w, h, bg); }
    void rect(int x, int y, int w, int h, u32 c) {
        for (int j = std::max(0, y); j < std::min(h_, y + h); ++j)
            for (int i = std::max(0, x); i < std::min(w_, x + w); ++i) {
                u8* p = &px_[(std::size_t(j) * std::size_t(w_) + std::size_t(i)) * 3];
                p[0] = u8(c & 0xFF), p[1] = u8((c >> 8) & 0xFF), p[2] = u8((c >> 16) & 0xFF);
            }
    }
    void frame(int x, int y, int w, int h, int t, u32 c) {
        rect(x, y, w, t, c), rect(x, y + h - t, w, t, c), rect(x, y, t, h, c), rect(x + w - t, y, t, h, c);
    }
    void line(f32 x0, f32 y0, f32 x1, f32 y1, f32 t, u32 c) {
        const int n = int(std::max(std::abs(x1 - x0), std::abs(y1 - y0))) + 1;
        for (int i = 0; i <= n; ++i) {
            const f32 k = f32(i) / f32(n);
            rect(int(x0 + (x1 - x0) * k - t * 0.5f), int(y0 + (y1 - y0) * k - t * 0.5f), int(std::ceil(t)), int(std::ceil(t)), c);
        }
    }
    // align: 0 left, 1 centre, 2 right of x
    void text(f32 x, f32 baseline, std::string_view s, f32 size, u32 c, int align = 0) {
        ui::FontAtlas& f = ui::fonts();
        if (s.empty() || !f.available()) return;
        if (align) x -= f.measure(s, size) * (align == 1 ? 0.5f : 1.0f);
        quads_.clear();
        f.layout(std::round(x), std::round(baseline), s, size, quads_);
        const u8* atlas = f.pixels();
        constexpr u32 N = ui::FontAtlas::kSize;
        for (const ui::GlyphQuad& q : quads_) {
            const int x0 = int(q.x0), y0 = int(q.y0), gw = int(std::lround(q.x1 - q.x0)), gh = int(std::lround(q.y1 - q.y0));
            const u32 ax = u32(std::lround(q.u0 * f32(N))), ay = u32(std::lround(q.v0 * f32(N)));
            for (int j = 0; j < gh; ++j)
                for (int i = 0; i < gw; ++i) {
                    const int X = x0 + i, Y = y0 + j;
                    if (X < 0 || Y < 0 || X >= w_ || Y >= h_ || ax + u32(i) >= N || ay + u32(j) >= N) continue;
                    const f32 a = f32(atlas[std::size_t(ay + u32(j)) * N + ax + u32(i)]) / 255.0f;
                    if (a <= 0.0f) continue;
                    u8* p = &px_[(std::size_t(Y) * std::size_t(w_) + std::size_t(X)) * 3];
                    for (int k = 0; k < 3; ++k) p[k] = u8(f32(p[k]) * (1.0f - a) + f32((c >> (8 * k)) & 0xFF) * a);
                }
        }
    }
    [[nodiscard]] f32 measure(std::string_view s, f32 size) const { return ui::fonts().available() ? ui::fonts().measure(s, size) : 0.0f; }
    [[nodiscard]] int width() const { return w_; }
    [[nodiscard]] int height() const { return h_; }
    // Writes the image into the cache (named by its content) and returns the path.
    [[nodiscard]] std::string save() const {
        u64 h = 1469598103934665603ull;
        auto mix = [&](u64 v) { h = (h ^ v) * 1099511628211ull; };
        mix(u64(w_)), mix(u64(h_));
        for (u8 b : px_) mix(b);
        const fs::path dir = userCacheDir() / "ctc";
        std::error_code ec;
        fs::create_directories(dir, ec);
        const fs::path file = dir / std::format("{:016x}.png", h);
        if (!fs::exists(file, ec) && !phx::writePngRgb(pathString(file), u32(w_), u32(h_), px_.data())) {
            log::warn("CTC: cannot write {}", pathString(file));
            return {};
        }
        return pathString(file);
    }

private:
    int w_, h_;
    std::vector<u8> px_;
    std::vector<ui::GlyphQuad> quads_;
};

// Text on black, sized to the text (additive: only the letters show).
struct Label {
    std::string texture;
    f32 aspect = 1.0f; // width / height
};
Label makeLabel(std::string_view text, u32 color = rgb(240, 240, 235), f32 px = 44.0f) {
    if (!ui::fonts().available()) return {};
    const int h = int(px * 1.45f);
    Canvas probe(1, 1, 0);
    const int w = std::clamp(int(probe.measure(text, px)) + int(px * 0.4f), 8, 2048);
    Canvas c(w, h, rgb(0, 0, 0));
    c.text(f32(w) * 0.5f, px * 1.05f, text, px, color, 1);
    return {c.save(), f32(w) / f32(h)};
}

// ---------------------------------------------------------------- seven-segment displays
constexpr std::array<u8, 10> kDigits{0x3F, 0x06, 0x5B, 0x4F, 0x66, 0x6D, 0x7D, 0x07, 0x7F, 0x6F}; // bits a..g
struct SevenSeg {
    ObjectId h[2] = {kNoObject, kNoObject}, v[2] = {kNoObject, kNoObject}; // [off, on]
    f32 w = 0, hgt = 0;
    // segment centres / orientation (true: vertical) relative to the digit centre
    [[nodiscard]] std::array<std::pair<glm::vec2, bool>, 7> layout() const {
        const f32 t = hgt * 0.1f;
        return {{{{0, hgt * 0.5f - t * 0.5f}, false}, {{w * 0.5f - t * 0.5f, hgt * 0.25f}, true}, {{w * 0.5f - t * 0.5f, -hgt * 0.25f}, true},
                 {{0, -hgt * 0.5f + t * 0.5f}, false}, {{-w * 0.5f + t * 0.5f, -hgt * 0.25f}, true}, {{-w * 0.5f + t * 0.5f, hgt * 0.25f}, true},
                 {{0, 0}, false}}};
    }
};
SevenSeg makeSevenSeg(ObjectLibrary& lib, const std::string& key, f32 w, f32 h, u32 on, u32 off) {
    SevenSeg s;
    s.w = w, s.hgt = h;
    const f32 t = h * 0.1f;
    for (int state = 0; state < 2; ++state) {
        const u32 e = state ? on : off;
        Mesh mh, mv;
        const auto a = boardRect(-w * 0.5f + t, -t * 0.42f, w * 0.5f - t, t * 0.42f, 0.0f);
        mh.glow(e, a[0], a[1], a[2], a[3]);
        const auto b = boardRect(-t * 0.42f, -h * 0.25f + t * 0.55f, t * 0.42f, h * 0.25f - t * 0.55f, 0.0f);
        mv.glow(e, b[0], b[1], b[2], b[3]);
        s.h[state] = lib.addMesh(std::format("ctc:{}:h{}", key, state), mh.take());
        s.v[state] = lib.addMesh(std::format("ctc:{}:v{}", key, state), mv.take());
    }
    return s;
}

// ---------------------------------------------------------------- the board's schematic
// The route laid out in up to three lines; stations get a fixed width, the line between them a
// share by the square root of its length (long plain stretches shrink, as on real boards).
struct BoardRow {
    double s0 = 0, s1 = 0;
    f32 y = 0;
    std::vector<std::pair<double, f32>> knots; // (track position, board x), ascending
    [[nodiscard]] f32 x(double s) const {
        if (knots.empty()) return 0.0f;
        if (s <= knots.front().first) return knots.front().second;
        for (std::size_t i = 1; i < knots.size(); ++i)
            if (s <= knots[i].first) {
                const auto [a, xa] = knots[i - 1];
                const auto [b, xb] = knots[i];
                return xa + (xb - xa) * f32((s - a) / std::max(1e-9, b - a));
            }
        return knots.back().second;
    }
    [[nodiscard]] double s(f32 x) const {
        if (knots.empty()) return s0;
        if (x <= knots.front().second) return knots.front().first;
        for (std::size_t i = 1; i < knots.size(); ++i)
            if (x <= knots[i].second) {
                const auto [a, xa] = knots[i - 1];
                const auto [b, xb] = knots[i];
                return a + (b - a) * double((x - xa) / std::max(1e-6f, xb - xa));
            }
        return knots.back().first;
    }
};

// Element on the board with one object per state.
struct BoardItem {
    std::vector<ObjectId> states;
    int state = 0;
};

struct Button {
    std::string label, tooltip;
    Xf xf;              // button centre on the panel (local y = the panel normal)
    int color = 0;      // index into Impl::buttonObjects
    std::function<void()> act;
    std::function<bool(const Simulation&)> lit;
    bool on = false, big = false;
};

struct Box2 { // obstacle footprint (oriented)
    glm::vec2 c, half;
    f32 angle = 0; // yaw
};

} // namespace

struct ControlCenter::Impl {
    const Route& route;
    ObjectLibrary& lib;
    std::string name = "철도교통관제센터", title;
    std::string operatorName; // the railway that runs it (the screens' corner: "<it> CTC"), route content (.ctc.json "operator")
    std::string clockZone;    // the board clock's time zone label (.ctc.json "clockZone"), none if empty
    RigidPose frame;
    double trackPos = 0.0;
    std::vector<ObjectId> bodies, glowBodies, all;
    std::vector<Drawable> draw;
    // board
    std::vector<BoardRow> rows;
    std::vector<BoardItem> sectionItems; // per route section: free, occupied, proceed, hold, stop, slow, selected
    std::vector<double> sectionEnd;
    struct EdgeItem {
        u32 edge;
        BoardItem item; // dim (not set), set, occupied, selected
        bool connecting;
        std::vector<u32> switches; // the switches with this edge among their options (filled on first use)
    };
    std::vector<EdgeItem> edgeItems;
    bool edgeSwitchesFilled = false;
    // board drawing (update()): redrawn at 20 Hz (the lamps blink at 1 Hz), scratch kept between
    double drawAge = 1e9;
    std::vector<std::string> trafficNumbers;       // per Simulation::traffic entry: its number window's text
    std::vector<char> edgeOccupied;                // per track edge
    std::vector<std::vector<const TrainSim*>> lineTrains; // per signal line: the trains that can be on it
    std::vector<char> lines;
    std::array<ObjectId, 3> signalLamp{kNoObject, kNoObject, kNoObject}; // red, yellow, green
    std::vector<glm::vec2> signalAt; // per section (board x, y), NaN = not drawn
    ObjectId numberFrame = kNoObject;
    SevenSeg trainDigits, clockDigits;
    // panel
    std::vector<Button> buttons;
    std::array<std::array<ObjectId, 2>, 7> buttonObjects{}; // [colour][off, on]
    std::array<ObjectId, 2> mushroom{kNoObject, kNoObject};
    int hovered = -1, pressed = -1;
    bool boardHover = false;
    std::optional<std::size_t> boardHoverSection;
    // selection
    std::optional<std::size_t> section, station, sw, ilRoute;
    std::vector<bool> routeSet; // per Route::interlocking
    double time = 0.0;
    // walking
    std::vector<Box2> obstacles;
    std::vector<Action> pending; // given at the panel, handed out by update()

    Impl(const Route& r, ObjectLibrary& l) : route(r), lib(l) {}

    ObjectId add(const std::string& key, Mesh& m) {
        if (m.m.parts.empty()) return kNoObject;
        const ObjectId id = lib.addMesh("ctc:" + key, m.take());
        all.push_back(id);
        return id;
    }

    // ------------------------------------------------------------ layout helpers
    [[nodiscard]] const BoardRow* rowFor(double s) const {
        for (const BoardRow& r : rows)
            if (s >= r.s0 && s <= r.s1) return &r;
        return rows.empty() ? nullptr : (s < rows.front().s0 ? &rows.front() : &rows.back());
    }
    [[nodiscard]] glm::vec2 boardPoint(double s, double offset = 0.0) const {
        const BoardRow* r = rowFor(s);
        if (!r) return {0, 2.6f};
        return {r->x(s), r->y - std::clamp(f32(offset) * 0.035f, -0.4f, 0.4f)};
    }
    // Lines of a track piece [a, b] (offset function) on every row it crosses.
    template <class Off>
    void trackPiece(Mesh& m, u32 e, double a, double b, Off off, bool varying, f32 width, f32 z, f32 gap = 0.0f) const {
        for (const BoardRow& r : rows) {
            const double lo = std::max(a, r.s0), hi = std::min(b, r.s1);
            if (hi <= lo) continue;
            const int n = varying ? 10 : 1;
            glm::vec2 prev(r.x(lo), r.y - std::clamp(f32(off(lo)) * 0.035f, -0.4f, 0.4f));
            for (int i = 1; i <= n; ++i) {
                const double s = lo + (hi - lo) * double(i) / double(n);
                glm::vec2 p(r.x(s), r.y - std::clamp(f32(off(s)) * 0.035f, -0.4f, 0.4f));
                glm::vec2 a2 = prev, b2 = p;
                if (gap > 0.0f && !varying) a2.x += gap, b2.x -= gap;
                if (b2.x > a2.x || varying) {
                    const auto q = boardLine(a2, b2, width, z);
                    m.glow(e, q[0], q[1], q[2], q[3]);
                }
                prev = p;
            }
        }
    }

    void layoutRows() {
        const double end = route.endPosition();
        std::vector<const Station*> st;
        for (const Station& s : route.stations) st.push_back(&s);
        double first = st.empty() ? 0.0 : st.front()->trackPos - 1500.0, last = st.empty() ? end : st.back()->trackPos + 1500.0;
        first = std::max(0.0, first), last = std::min(std::max(first + 100.0, end), last);
        const int nRows = st.size() > 24 ? 3 : st.size() > 11 ? 2 : 1;
        const std::size_t perRow = st.empty() ? 0 : (st.size() + std::size_t(nRows) - 1) / std::size_t(nRows);
        const f32 x0 = -kBoardHalfW + 0.55f, x1 = kBoardHalfW - 0.55f;
        for (int r = 0; r < nRows; ++r) {
            BoardRow row;
            const std::size_t a = std::size_t(r) * perRow, b = std::min(st.size(), a + perRow);
            row.s0 = r == 0 ? first : 0.5 * (st[a - 1]->trackPos + st[a]->trackPos);
            row.s1 = r == nRows - 1 ? last : 0.5 * (st[b - 1]->trackPos + st[b]->trackPos);
            row.y = nRows == 1 ? 2.55f : nRows == 2 ? (r == 0 ? 3.25f : 1.85f) : 3.6f - 1.0f * f32(r);
            // spans: [gap, station, gap, station, ..., gap]
            std::vector<std::pair<double, double>> stationSpans;
            for (std::size_t i = a; i < b; ++i) {
                const double s = st[i]->trackPos;
                double half = 450.0;
                if (i > 0) half = std::min(half, (s - st[i - 1]->trackPos) / 3.0);
                if (i + 1 < st.size()) half = std::min(half, (st[i + 1]->trackPos - s) / 3.0);
                stationSpans.push_back({std::max(row.s0, s - half), std::min(row.s1, s + half)});
            }
            const f32 width = x1 - x0;
            const f32 stationW = stationSpans.empty() ? 0.0f : std::min(1.5f, width * 0.45f / f32(stationSpans.size()));
            double gapWeight = 0.0;
            double cursor = row.s0;
            std::vector<double> gaps;
            for (const auto& [s0, s1] : stationSpans) gaps.push_back(std::sqrt(std::max(1.0, s0 - cursor))), cursor = s1;
            gaps.push_back(std::sqrt(std::max(1.0, row.s1 - cursor)));
            for (double g : gaps) gapWeight += g;
            const f32 gapW = width - stationW * f32(stationSpans.size());
            f32 x = x0;
            row.knots.push_back({row.s0, x});
            for (std::size_t i = 0; i < stationSpans.size(); ++i) {
                x += gapW * f32(gaps[i] / gapWeight);
                row.knots.push_back({stationSpans[i].first, x});
                x += stationW;
                row.knots.push_back({stationSpans[i].second, x});
            }
            row.knots.push_back({row.s1, x1});
            // strictly ascending positions
            for (std::size_t i = 1; i < row.knots.size(); ++i) row.knots[i].first = std::max(row.knots[i].first, row.knots[i - 1].first + 1e-3);
            rows.push_back(std::move(row));
        }
    }

    // ------------------------------------------------------------ building
    void buildRoom(Mesh& m, Mesh& g) {
        const u32 carpet = rgb(70, 78, 92), wall = rgb(196, 194, 188), panelDark = rgb(34, 36, 42), ceiling = rgb(226, 226, 222);
        const u32 alu = rgb(168, 172, 178), wood = rgb(120, 92, 66);
        // floor (raised floor, carpet tiles) and the grid between the tiles
        m.lit(carpet, V3(-kRoomX, 0, kRoomBack), V3(-kRoomX, 0, kRoomFront), V3(kRoomX, 0, kRoomFront), V3(kRoomX, 0, kRoomBack));
        for (f32 x = -kRoomX + 0.6f; x < kRoomX; x += 0.6f)
            m.lit(rgb(60, 66, 78), V3(x - 0.008f, 0.002f, kRoomBack), V3(x - 0.008f, 0.002f, kRoomFront), V3(x + 0.008f, 0.002f, kRoomFront),
                  V3(x + 0.008f, 0.002f, kRoomBack));
        // walls (seen from inside)
        auto wallQuad = [&](V3 a, V3 b, f32 y0, f32 y1, u32 c) { m.lit(c, V3(a.x, y0, a.z), V3(a.x, y1, a.z), V3(b.x, y1, b.z), V3(b.x, y0, b.z)); };
        wallQuad(V3(kRoomX, 0, kRoomBack), V3(-kRoomX, 0, kRoomBack), 0, kRoomHeight, wall);                // back
        wallQuad(V3(-kRoomX, 0, kRoomBack), V3(-kRoomX, 0, kRoomFront), 1.1f, kRoomHeight, wall);           // left
        wallQuad(V3(kRoomX, 0, kRoomFront), V3(kRoomX, 0, kRoomBack), 1.1f, kRoomHeight, wall);
        wallQuad(V3(-kRoomX, 0, kRoomBack), V3(-kRoomX, 0, kRoomFront), 0, 1.1f, wood);                      // wainscot
        wallQuad(V3(kRoomX, 0, kRoomFront), V3(kRoomX, 0, kRoomBack), 0, 1.1f, wood);
        wallQuad(V3(-kRoomX, 0, kRoomFront), V3(kRoomX, 0, kRoomFront), 0, kRoomHeight, panelDark);         // board wall
        // acoustic panels on the side walls (vertical fabric bays)
        for (f32 z = kRoomBack + 1.0f; z < kRoomFront - 1.0f; z += 2.2f)
            for (int side = -1; side <= 1; side += 2) {
                const f32 x = f32(side) * (kRoomX - 0.03f);
                const V3 a(x, 1.3f, side < 0 ? z : z + 1.9f), b(x, 1.3f, side < 0 ? z + 1.9f : z);
                m.lit(rgb(150, 156, 164), V3(a.x, 1.3f, a.z), V3(a.x, 4.8f, a.z), V3(b.x, 4.8f, b.z), V3(b.x, 1.3f, b.z));
            }
        // ceiling with recessed light panels
        m.lit(ceiling, V3(-kRoomX, kRoomHeight, kRoomBack), V3(kRoomX, kRoomHeight, kRoomBack), V3(kRoomX, kRoomHeight, kRoomFront),
              V3(-kRoomX, kRoomHeight, kRoomFront));
        for (f32 z = kRoomBack + 1.5f; z < kRoomFront - 1.0f; z += 2.4f)
            for (f32 x = -kRoomX + 1.6f; x < kRoomX - 1.0f; x += 2.4f) {
                const f32 y = kRoomHeight - 0.01f;
                g.glow(rgb(236, 236, 226), V3(x, y, z), V3(x + 1.2f, y, z), V3(x + 1.2f, y, z + 0.6f), V3(x, y, z + 0.6f));
            }
        // tiers: platforms on arcs around kArcCentre (stepped like a lecture hall)
        auto arcZ = [](f32 R, f32 x) { return std::abs(x) >= R ? -1e9f : kArcCentre.y + std::sqrt(R * R - x * x); };
        auto tier = [&](f32 R, f32 h, f32 minZ) {
            constexpr int n = 64;
            for (int i = 0; i < n; ++i) {
                const f32 xa = -kRoomX + 2.0f * kRoomX * f32(i) / f32(n), xb = -kRoomX + 2.0f * kRoomX * f32(i + 1) / f32(n);
                const f32 za = std::max(arcZ(R, xa), minZ), zb = std::max(arcZ(R, xb), minZ);
                if (za <= kRoomBack && zb <= kRoomBack) continue;
                const f32 ca = std::max(za, kRoomBack), cb = std::max(zb, kRoomBack);
                m.lit(carpet, V3(xa, h, kRoomBack), V3(xa, h, ca), V3(xb, h, cb), V3(xb, h, kRoomBack));
                const f32 lo = h > kTier1H ? kTier1H : 0.0f;
                m.lit(rgb(52, 56, 64), V3(xb, lo, cb), V3(xb, h, cb), V3(xa, h, ca), V3(xa, lo, ca)); // riser
                m.lit(alu, V3(xa, h + 0.004f, ca - 0.05f), V3(xa, h + 0.004f, ca), V3(xb, h + 0.004f, cb), V3(xb, h + 0.004f, cb - 0.05f)); // nosing
                // a faint step light in the riser
                g.glow(rgb(90, 110, 140), V3(xb, h - 0.06f, cb + 0.002f), V3(xb, h - 0.04f, cb + 0.002f), V3(xa, h - 0.04f, ca + 0.002f),
                       V3(xa, h - 0.06f, ca + 0.002f));
            }
        };
        tier(kTier1, kTier1H, -1e9f);
        tier(kTier2, kTier2H, kGlassZ);
        // glass partition in front of the visitor gallery, door in the middle
        for (f32 x = -kRoomX; x < kRoomX - 0.01f; x += 1.3f) {
            const f32 xe = std::min(kRoomX, x + 1.3f);
            m.box(at(V3(x, kTier2H, kGlassZ)), V3(-0.03f, 0, -0.03f), V3(0.03f, 2.6f, 0.03f), alu);
            if (xe <= -kDoorHalf || x >= kDoorHalf)
                m.glass(rgb(170, 200, 215, 46), V3(x, kTier2H + 0.05f, kGlassZ), V3(x, kTier2H + 2.6f, kGlassZ), V3(xe, kTier2H + 2.6f, kGlassZ),
                        V3(xe, kTier2H + 0.05f, kGlassZ));
        }
        m.box(at(V3(0, kTier2H + 2.6f, kGlassZ)), V3(-kRoomX, 0, -0.04f), V3(kRoomX, 0.08f, 0.04f), alu);
        m.box(at(V3(0, kTier2H, kGlassZ)), V3(-kRoomX, 0, -0.04f), V3(-kDoorHalf, 0.1f, 0.04f), alu);
        m.box(at(V3(0, kTier2H, kGlassZ)), V3(kDoorHalf, 0, -0.04f), V3(kRoomX, 0.1f, 0.04f), alu);
        // gallery benches and the entrance door in the back wall
        for (f32 x : {-7.0f, -3.5f, 3.5f, 7.0f}) {
            m.box(at(V3(x, kTier2H, -8.8f)), V3(-1.2f, 0.0f, -0.22f), V3(1.2f, 0.45f, 0.22f), rgb(96, 100, 110));
            obstacles.push_back({{x, -8.8f}, {1.2f, 0.22f}, 0});
        }
        m.box(at(V3(0, kTier2H, kRoomBack + 0.02f)), V3(-0.95f, 0, 0), V3(0.95f, 2.3f, 0.05f), rgb(130, 132, 136));
        g.glow(rgb(30, 200, 80), V3(0.55f, kTier2H + 2.45f, kRoomBack + 0.1f), V3(0.55f, kTier2H + 2.65f, kRoomBack + 0.1f),
               V3(-0.55f, kTier2H + 2.65f, kRoomBack + 0.1f), V3(-0.55f, kTier2H + 2.45f, kRoomBack + 0.1f)); // exit sign (비상구)
        if (const Label l = makeLabel("비상구 EXIT", rgb(255, 255, 255), 36.0f); !l.texture.empty()) {
            const auto p = plate(V3(0, kTier2H + 2.55f, kRoomBack + 0.11f), V3(-1, 0, 0), V3(0, 1, 0), 0.17f * l.aspect, 0.17f);
            g.image(l.texture, p[0], p[1], p[2], p[3]);
        }
        if (const Label l = makeLabel("관제실 견학 홀", rgb(225, 230, 240), 44.0f); !l.texture.empty()) {
            const auto p = plate(V3(0, kTier2H + 2.95f, kGlassZ - 0.06f), V3(1, 0, 0), V3(0, 1, 0), 0.28f * l.aspect, 0.28f);
            m.box(at(V3(0, kTier2H + 2.95f, kGlassZ - 0.03f)), V3(-0.18f * l.aspect, -0.2f, -0.02f), V3(0.18f * l.aspect, 0.2f, 0.0f), panelDark);
            g.image(l.texture, p[0], p[1], p[2], p[3]);
        }
    }

    // A dispatcher console (관제 콘솔): desk, four monitors on a rail, keyboard, mouse, the
    // dispatch telephone and a gooseneck microphone for the train radio, and a chair.
    void console(Mesh& m, Mesh& g, const Xf& xf, f32 floorY, const std::array<std::string, 4>& screens, bool chair = true) {
        const u32 top = rgb(58, 60, 66), body = rgb(150, 154, 160), dark = rgb(28, 29, 32), trim = rgb(196, 198, 200);
        const Xf d = xf * at(V3(0, floorY, 0));
        m.box(d, V3(-1.25f, 0.72f, -0.45f), V3(1.25f, 0.76f, 0.45f), top, true);   // worktop
        m.box(d, V3(-1.22f, 0.0f, 0.05f), V3(1.22f, 0.72f, 0.42f), body);           // pedestal / cable duct
        m.box(d, V3(-1.25f, 0.70f, -0.47f), V3(1.25f, 0.76f, -0.45f), trim);        // front edge
        m.box(d, V3(-1.2f, 0.76f, 0.30f), V3(1.2f, 0.80f, 0.40f), dark);           // monitor rail
        for (int i = 0; i < 4; ++i) {
            const f32 x = -0.9f + 0.6f * f32(i);
            const f32 turn = (f32(i) - 1.5f) * -0.12f; // the outer screens turn in towards the seat
            const Xf mon = d * yaw(turn, V3(x, 0.0f, 0.32f));
            m.box(mon, V3(-0.04f, 0.80f, -0.03f), V3(0.04f, 0.92f, 0.03f), dark);       // stand
            m.box(mon, V3(-0.29f, 0.90f, -0.03f), V3(0.29f, 1.25f, 0.0f), dark, true);   // bezel
            const auto p = plate(mon(V3(0, 1.075f, -0.035f)), mon.r * V3(1, 0, 0), mon.r * V3(0, 1, 0), 0.55f, 0.32f);
            g.image(screens[std::size_t(i)], p[0], p[1], p[2], p[3]);
        }
        m.box(d, V3(-0.25f, 0.76f, -0.30f), V3(0.25f, 0.78f, -0.12f), rgb(40, 40, 44));   // keyboard
        m.box(d, V3(0.33f, 0.76f, -0.26f), V3(0.39f, 0.785f, -0.17f), rgb(40, 40, 44));    // mouse
        // dispatch telephone (지령전화): base, handset, a small display
        m.box(d, V3(-0.95f, 0.76f, -0.25f), V3(-0.62f, 0.83f, 0.02f), rgb(54, 56, 60));
        m.box(d, V3(-0.92f, 0.83f, -0.1f), V3(-0.65f, 0.87f, -0.03f), rgb(30, 30, 33));
        const auto ph = plate(d(V3(-0.785f, 0.832f, -0.17f)), d.r * V3(1, 0, 0), d.r * V3(0, 0, 1), 0.16f, 0.06f);
        g.glow(rgb(60, 150, 200), ph[0], ph[1], ph[2], ph[3]);
        // radio microphone (열차무선)
        m.box(d, V3(0.70f, 0.76f, -0.10f), V3(0.82f, 0.79f, 0.02f), rgb(40, 40, 44));
        m.box(d, V3(0.75f, 0.79f, -0.06f), V3(0.77f, 1.05f, -0.04f), rgb(20, 20, 22));
        m.box(d, V3(0.74f, 1.03f, -0.16f), V3(0.78f, 1.07f, -0.04f), rgb(20, 20, 22));
        if (chair) {
            // office chair: five-star base, gas column, seat, back and arms
            const Xf c = d * at(V3(0.0f, 0.0f, -0.95f));
            for (int k = 0; k < 5; ++k)
                m.box(c * yaw(2.0f * kPi * f32(k) / 5.0f), V3(-0.025f, 0.04f, 0.0f), V3(0.025f, 0.08f, 0.32f), rgb(36, 36, 40));
            m.cylinder(c, 0.03f, 0.08f, 0.44f, rgb(120, 122, 126));
            m.box(c, V3(-0.25f, 0.44f, -0.24f), V3(0.25f, 0.52f, 0.24f), rgb(44, 48, 60), true);
            m.box(c * tilt(-0.12f, V3(0, 0.55f, -0.26f)), V3(-0.23f, 0.0f, -0.04f), V3(0.23f, 0.6f, 0.02f), rgb(44, 48, 60), true);
            for (int s = -1; s <= 1; s += 2) m.box(c, V3(f32(s) * 0.27f - 0.025f, 0.52f, -0.18f), V3(f32(s) * 0.27f + 0.025f, 0.70f, 0.12f), rgb(36, 36, 40));
        }
    }

    void obstacleFrom(const Xf& xf, V3 lo, V3 hi) {
        const V3 c = xf(0.5f * (lo + hi));
        const V3 ax = xf.r * V3(1, 0, 0);
        obstacles.push_back({{c.x, c.z}, {0.5f * (hi.x - lo.x), 0.5f * (hi.z - lo.z)}, std::atan2(-ax.z, ax.x)});
    }

    // Arc position: `R` from kArcCentre at angle a, facing outwards (towards the board).
    static Xf arcXf(f32 R, f32 a) { return yaw(a, V3(kArcCentre.x + R * std::sin(a), 0.0f, kArcCentre.y + R * std::cos(a))); }

    void buildConsoles(Mesh& m, Mesh& g, const std::array<std::string, 4>& screensA, const std::array<std::string, 4>& screensB) {
        struct Row { f32 R, floor; int n; };
        for (const Row& r : {Row{kRowA, 0.0f, 7}, Row{kRowB, kTier1H, 5}, Row{kRowC, kTier2H, 2}}) {
            const f32 step = 2.62f / r.R;
            for (int i = 0; i < r.n; ++i) {
                const f32 a = (f32(i) - 0.5f * f32(r.n - 1)) * step;
                const Xf xf = arcXf(r.R, a);
                console(m, g, xf, r.floor, (i + int(r.R)) % 2 ? screensA : screensB);
                obstacleFrom(xf, V3(-1.25f, 0, -0.47f), V3(1.25f, 0, 0.45f));
                obstacleFrom(xf, V3(-0.3f, 0, -1.2f), V3(0.3f, 0, -0.7f)); // the chair
            }
        }
    }

    // ------------------------------------------------------------ the route control panel
    void buildPanel(Mesh& m, Mesh& g) {
        // on the centre console of the front row: a sloped push-button desk in front of the monitors
        const Xf desk = arcXf(kRowA, 0.0f);
        const Xf base = desk * tilt(0.32f, V3(0.0f, 0.765f, -0.02f));
        const u32 panelC = rgb(70, 82, 96);
        m.box(desk, V3(-1.15f, 0.76f, -0.12f), V3(1.15f, 0.79f, 0.26f), rgb(40, 42, 48));
        m.box(base, V3(-1.15f, 0.0f, -0.08f), V3(1.15f, 0.05f, 0.30f), panelC, true);
        // title on the panel
        auto label = [&](const Xf& xf, V3 c, std::string_view text, f32 h, u32 col = rgb(235, 238, 240)) {
            if (const Label l = makeLabel(text, col, 40.0f); !l.texture.empty()) {
                const auto p = plate(xf(c), xf.r * V3(1, 0, 0), xf.r * V3(0, 0, 1), h * l.aspect, h);
                g.image(l.texture, p[0], p[1], p[2], p[3]);
            }
        };
        label(base, V3(0, 0.0515f, 0.27f), "진로 제어반 · CTC ROUTE CONTROL", 0.03f, rgb(250, 220, 120));
        // button objects per colour (square illuminated push buttons): off = dim, on = lit
        const std::array<u32, 7> colours{rgb(235, 235, 230), rgb(40, 220, 80), rgb(245, 200, 30), rgb(240, 40, 30), rgb(40, 190, 240),
                                         rgb(255, 130, 20), rgb(150, 150, 255)};
        for (std::size_t c = 0; c < colours.size(); ++c)
            for (int s = 0; s < 2; ++s) {
                Mesh b;
                b.box(Xf{}, V3(-0.034f, 0.0f, -0.034f), V3(0.034f, 0.012f, 0.034f), rgb(30, 30, 32));
                b.glowBox(Xf{}, V3(-0.027f, 0.012f, -0.027f), V3(0.027f, 0.026f, 0.027f), scale(colours[c], s ? 1.0f : 0.22f));
                buttonObjects[c][std::size_t(s)] = add(std::format("button{}:{}", c, s), b);
            }
        for (int s = 0; s < 2; ++s) { // emergency mushroom (red, in a yellow guard ring)
            Mesh b;
            b.cylinder(Xf{}, 0.06f, 0.0f, 0.012f, rgb(230, 190, 20));
            b.cylinder(Xf{}, 0.018f, 0.012f, 0.04f, rgb(40, 40, 40));
            Material mat;
            mat.color = opaque(rgb(200, 20, 15));
            mat.emissive = s ? rgb(255, 40, 25) : rgb(110, 10, 8);
            SubMesh& p = b.part(mat);
            constexpr int n = 18;
            for (int i = 0; i < n; ++i) {
                const f32 a0 = 2.0f * kPi * f32(i) / n, a1 = 2.0f * kPi * f32(i + 1) / n;
                const V3 r0(std::sin(a0), 0, std::cos(a0)), r1(std::sin(a1), 0, std::cos(a1));
                const u32 q = u32(p.vertices.size());
                p.vertices.push_back({r0 * 0.045f + V3(0, 0.04f, 0), r0, {}});
                p.vertices.push_back({r1 * 0.045f + V3(0, 0.04f, 0), r1, {}});
                p.vertices.push_back({r1 * 0.04f + V3(0, 0.065f, 0), V3(0, 1, 0), {}});
                p.vertices.push_back({r0 * 0.04f + V3(0, 0.065f, 0), V3(0, 1, 0), {}});
                p.indices.insert(p.indices.end(), {q, q + 1, q + 2, q, q + 2, q + 3});
                tri(p, V3(0, 0.07f, 0), r0 * 0.04f + V3(0, 0.065f, 0), r1 * 0.04f + V3(0, 0.065f, 0));
            }
            mushroom[std::size_t(s)] = add(std::format("mushroom:{}", s), b);
        }
        // layout: groups of buttons with labels in front of each
        auto button = [&](f32 x, f32 z, int colour, std::string text, std::string tip, std::function<void()> act,
                          std::function<bool(const Simulation&)> lit = {}) {
            Button b;
            b.label = text, b.tooltip = std::move(tip), b.color = colour, b.act = std::move(act), b.lit = std::move(lit);
            b.xf = base * at(V3(x, 0.05f, z));
            label(base, V3(x, 0.0515f, z - 0.06f), text, 0.022f);
            buttons.push_back(std::move(b));
        };
        auto group = [&](f32 x0, f32 x1, f32 z, std::string_view text) {
            label(base, V3(0.5f * (x0 + x1), 0.0515f, z), text, 0.022f, rgb(160, 200, 255));
            const auto p = plate(base(V3(0.5f * (x0 + x1), 0.051f, z - 0.018f)), base.r * V3(1, 0, 0), base.r * V3(0, 0, 1), x1 - x0, 0.004f);
            g.glow(rgb(90, 120, 160), p[0], p[1], p[2], p[3]);
        };
        // selection
        group(-1.08f, -0.52f, 0.215f, "선택");
        button(-1.0f, 0.13f, 0, "◀ 역", "이전 역의 출발 구간 선택", [this] { selectStation(-1); });
        button(-0.86f, 0.13f, 0, "역 ▶", "다음 역의 출발 구간 선택", [this] { selectStation(+1); });
        button(-0.72f, 0.13f, 0, "◀ 구간", "이전 폐색 구간", [this] { selectSection(-1); });
        button(-0.58f, 0.13f, 0, "구간 ▶", "다음 폐색 구간", [this] { selectSection(+1); });
        // route / signal orders for the selected section
        group(-0.42f, 0.42f, 0.215f, "진로 · 신호 취급");
        auto order = [this](DispatchOrder o, std::optional<double> lim, bool keepOrder) {
            return [this, o, lim, keepOrder] {
                if (!section) return;
                pending.push_back({Action::Kind::Dispatch, *section, o, lim, false});
                if (keepOrder) pending.back().order = DispatchOrder(255); // resolved by update(): keep the current order
            };
        };
        auto isOrder = [this](DispatchOrder o) {
            return [this, o](const Simulation& sim) { return section && *section < sim.dispatchState.size() && sim.dispatchState[*section].order == o; };
        };
        button(-0.35f, 0.13f, 1, "출발 허가", "선택 구간 진로 취급: 출발 신호 진행 (출발 허가)", order(DispatchOrder::Proceed, std::nullopt, false), isOrder(DispatchOrder::Proceed));
        button(-0.21f, 0.13f, 2, "보류", "선택 구간 신호 정지 현시 (출발·진입 보류)", order(DispatchOrder::Hold, std::nullopt, false), isOrder(DispatchOrder::Hold));
        button(-0.07f, 0.13f, 3, "정지 지시", "선택 구간 열차 즉시 정지", order(DispatchOrder::Stop, std::nullopt, false), isOrder(DispatchOrder::Stop));
        auto isSlow = [this](double v) {
            return [this, v](const Simulation& sim) {
                return section && *section < sim.dispatchState.size() && sim.dispatchState[*section].speedLimit &&
                       std::abs(*sim.dispatchState[*section].speedLimit - v / 3.6) < 0.1;
            };
        };
        button(0.07f, 0.13f, 4, "서행 30", "선택 구간 서행 지시 30 km/h", order(DispatchOrder::None, 30.0 / 3.6, true), isSlow(30.0));
        button(0.21f, 0.13f, 4, "서행 60", "선택 구간 서행 지시 60 km/h", order(DispatchOrder::None, 60.0 / 3.6, true), isSlow(60.0));
        button(0.35f, 0.13f, 0, "해정", "선택 구간 지시 해제 (진로 해정)", order(DispatchOrder::None, std::nullopt, false));
        // switches
        group(0.5f, 1.08f, 0.215f, "전철기");
        button(0.57f, 0.13f, 0, "◀ 선택", "이전 전철기", [this] { selectSwitch(-1); });
        button(0.71f, 0.13f, 0, "선택 ▶", "다음 전철기", [this] { selectSwitch(+1); });
        auto throwSw = [this](bool reverse) {
            return [this, reverse] {
                if (sw) pending.push_back({Action::Kind::Switch, *sw, DispatchOrder::None, std::nullopt, reverse});
            };
        };
        auto isPos = [this](u8 p) { return [this, p](const Simulation& sim) { return sw && *sw < sim.switchPositions.size() && sim.switchPositions[*sw] == p; }; };
        button(0.86f, 0.13f, 1, "정위", "선택 전철기 정위 전환", throwSw(false), isPos(0));
        button(1.0f, 0.13f, 2, "반위", "선택 전철기 반위 전환", throwSw(true), isPos(1));
        // all-stop (일괄 정지) and release, on the right of the desk
        Button stop;
        stop.label = "일괄 정지", stop.tooltip = "전 열차 정지: 열차가 있는 모든 구간에 정지 지시", stop.big = true;
        stop.xf = desk * at(V3(0.98f, 0.76f, -0.30f));
        stop.act = [this] { pending.push_back({Action::Kind::Dispatch, ~std::size_t(0), DispatchOrder::Stop, std::nullopt, false}); };
        stop.lit = [](const Simulation& sim) {
            return std::ranges::any_of(sim.dispatchState, [](const SectionDispatch& d) { return d.order == DispatchOrder::Stop; });
        };
        buttons.push_back(std::move(stop));
        label(desk, V3(0.98f, 0.7615f, -0.40f), "일괄 정지", 0.024f, rgb(255, 120, 100));
        // second row: between the dispatch telephone (x < −0.62) and the microphone (x > 0.70);
        // with interlocking routes their four buttons come first
        const bool routes = !route.interlocking.empty();
        button(routes ? 0.22f : -0.2f, -0.02f, 5, "일괄 해제", "모든 구간의 정지·보류 지시 해제", [this] {
            pending.push_back({Action::Kind::Dispatch, ~std::size_t(0) - 1, DispatchOrder::None, std::nullopt, false});
        });
        button(routes ? 0.36f : 0.2f, -0.02f, 6, "선택 취소", "선택 해제", [this] { section.reset(), sw.reset(), station.reset(), ilRoute.reset(); });
        // interlocking routes (진로, a compiled world's): select, set, release
        routeSet.assign(route.interlocking.size(), false);
        if (routes) {
            auto selectRoute = [this](int dir) {
                const int n = int(route.interlocking.size());
                ilRoute = std::size_t(std::clamp(ilRoute ? int(*ilRoute) + dir : (dir > 0 ? 0 : n - 1), 0, n - 1));
                if (const auto& e = route.interlocking[*ilRoute].entry) section = e;
            };
            button(-0.50f, -0.02f, 0, "◀ 진로", "이전 진로 (연동 진로)", [selectRoute] { selectRoute(-1); });
            button(-0.36f, -0.02f, 0, "진로 ▶", "다음 진로 (연동 진로)", [selectRoute] { selectRoute(+1); });
            button(-0.22f, -0.02f, 1, "진로 설정", "선택 진로 설정: 경합 진로 확인, 전철기 전환·쇄정, 진입 신호 진행", [this] {
                if (ilRoute) pending.push_back({Action::Kind::Route, *ilRoute, DispatchOrder::None, std::nullopt, false});
            }, [this](const Simulation&) { return ilRoute && routeSet[*ilRoute]; });
            button(-0.08f, -0.02f, 0, "진로 해정", "선택 진로 해정: 전철기 쇄정 해제, 진입 신호 정지", [this] {
                if (ilRoute) pending.push_back({Action::Kind::Route, *ilRoute, DispatchOrder::None, std::nullopt, true});
            });
        }
        obstacleFrom(desk, V3(-1.15f, 0, -0.12f), V3(1.15f, 0, 0.3f));
    }

    void selectStation(int dir) {
        if (route.stations.empty()) return;
        const int n = int(route.stations.size());
        int i = station ? int(*station) + dir : (dir > 0 ? 0 : n - 1);
        i = std::clamp(i, 0, n - 1);
        station = std::size_t(i);
        // its departure section (the one the departure signal guards), else the one after it
        std::optional<std::size_t> dep;
        for (std::size_t k = 0; k < route.sections.size(); ++k)
            if (route.sections[k].departureStation == station) dep = k;
        if (!dep) {
            const auto at = route.sectionAt(route.stations[std::size_t(i)].trackPos);
            if (at) dep = std::min(*at + 1, route.sections.size() - 1);
        }
        if (dep) section = dep;
    }
    void selectSection(int dir) {
        if (route.sections.empty()) return;
        const long n = long(route.sections.size());
        long i = section ? long(*section) + dir : 0;
        section = std::size_t(std::clamp(i, 0l, n - 1));
        station.reset();
    }
    void selectSwitch(int dir) {
        const auto& s = route.network.switches;
        if (s.empty()) return;
        std::vector<std::size_t> order(s.size());
        for (std::size_t i = 0; i < s.size(); ++i) order[i] = i;
        std::ranges::sort(order, {}, [&](std::size_t i) { return s[i].s(route.network.nodes); });
        long k = 0;
        if (sw) k = long(std::ranges::find(order, *sw) - order.begin()) + dir;
        sw = order[std::size_t(std::clamp(k, 0l, long(order.size()) - 1))];
    }

    // ------------------------------------------------------------ the display board
    void buildBoard(Mesh& m, Mesh& g) {
        constexpr f32 z = kBoardZ;
        // cube wall: dark screens with thin bezels, frame
        m.box(at(V3(0, 0, kBoardZ)), V3(-kBoardHalfW - 0.25f, kBoardY0 - 0.25f, 0.0f), V3(kBoardHalfW + 0.25f, kBoardY1 + 0.25f, 0.45f), rgb(24, 25, 28));
        const auto face = boardRect(-kBoardHalfW, kBoardY0, kBoardHalfW, kBoardY1, z - 0.001f);
        g.glow(rgb(6, 9, 16), face[0], face[1], face[2], face[3]);
        for (int i = 1; i < 14; ++i) {
            const f32 x = -kBoardHalfW + kCubeW * f32(i);
            const auto q = boardRect(x - 0.004f, kBoardY0, x + 0.004f, kBoardY1, z - 0.002f);
            m.lit(rgb(40, 40, 44), q[0], q[1], q[2], q[3]);
        }
        for (int j = 1; j < 3; ++j) {
            const f32 y = kBoardY0 + kCubeH * f32(j);
            const auto q = boardRect(-kBoardHalfW, y - 0.004f, kBoardHalfW, y + 0.004f, z - 0.002f);
            m.lit(rgb(40, 40, 44), q[0], q[1], q[2], q[3]);
        }
        // console riser below the board (the cube bases)
        m.box(at(V3(0, 0, kBoardZ - 0.1f)), V3(-kBoardHalfW - 0.25f, 0.0f, -0.25f), V3(kBoardHalfW + 0.25f, kBoardY0 - 0.25f, 0.55f), rgb(54, 56, 62));
        obstacles.push_back({{0.0f, kBoardZ}, {kBoardHalfW + 0.3f, 0.45f}, 0});

        // title, legend
        auto boardLabel = [&](f32 cx, f32 cy, f32 h, std::string_view text, u32 col, int align = 1) {
            if (const Label l = makeLabel(text, col, 44.0f); !l.texture.empty()) {
                const f32 w = h * l.aspect;
                const f32 x = align == 0 ? cx + 0.5f * w : align == 2 ? cx - 0.5f * w : cx;
                const auto p = boardRect(x - 0.5f * w, cy - 0.5f * h, x + 0.5f * w, cy + 0.5f * h, z - 0.006f);
                g.image(l.texture, p[0], p[1], p[2], p[3]);
            }
        };
        boardLabel(-kBoardHalfW + 0.15f, kBoardY1 - 0.14f, 0.16f, title + " 열차운행 표시반", rgb(230, 235, 245), 0);
        struct Legend { u32 c; const char* t; };
        f32 lx = kBoardHalfW - 3.9f;
        for (const Legend& l : {Legend{rgb(235, 40, 30), "점유"}, Legend{rgb(40, 210, 70), "진로 설정"}, Legend{rgb(240, 190, 30), "보류"},
                                Legend{rgb(255, 100, 0), "정지 지시"}, Legend{rgb(60, 200, 230), "서행"}}) {
            const auto q = boardRect(lx, kBoardY0 + 0.1f, lx + 0.16f, kBoardY0 + 0.14f, z - 0.006f);
            g.glow(l.c, q[0], q[1], q[2], q[3]);
            boardLabel(lx + 0.2f, kBoardY0 + 0.12f, 0.1f, l.t, rgb(210, 215, 225), 0);
            lx += 0.78f;
        }

        // stations: platforms and names
        for (std::size_t i = 0; i < route.stations.size(); ++i) {
            const Station& s = route.stations[i];
            const BoardRow* r = rowFor(s.trackPos);
            if (!r) continue;
            const f32 x = r->x(s.trackPos);
            const f32 half = std::max(0.12f, 0.5f * (r->x(s.trackPos + 180.0) - r->x(s.trackPos - 180.0)));
            auto box = [&](f32 y0, f32 y1) {
                const f32 t = 0.012f;
                for (const auto& q : {boardRect(x - half, y0, x + half, y0 + t, z - 0.004f), boardRect(x - half, y1 - t, x + half, y1, z - 0.004f),
                                      boardRect(x - half, y0, x - half + t, y1, z - 0.004f), boardRect(x + half - t, y0, x + half, y1, z - 0.004f)})
                    g.glow(rgb(150, 150, 160), q[0], q[1], q[2], q[3]);
            };
            box(r->y - 0.17f, r->y - 0.07f);
            box(r->y + 0.07f, r->y + 0.1f);
            boardLabel(x, r->y - 0.29f, 0.13f, s.shownName(), s.stopsHere() ? rgb(255, 255, 255) : rgb(170, 175, 185));
            if (s.departure || s.arrival) {
                const double t = s.departure ? *s.departure : *s.arrival; // value_or(*arrival) would read an empty arrival
                boardLabel(x, r->y - 0.40f, 0.08f, std::format("{:02}:{:02}", int(t / 3600) % 24, int(t / 60) % 60), rgb(150, 170, 200));
            }
        }
        // kilometre ticks every 10 km
        for (const BoardRow& r : rows)
            for (double s = std::ceil(r.s0 / 10000.0) * 10000.0; s < r.s1; s += 10000.0) {
                const f32 x = r.x(s);
                const auto q = boardRect(x - 0.004f, r.y + 0.36f, x + 0.004f, r.y + 0.42f, z - 0.004f);
                g.glow(rgb(90, 100, 120), q[0], q[1], q[2], q[3]);
                boardLabel(x, r.y + 0.47f, 0.07f, std::format("{}k", int(s / 1000.0)), rgb(110, 120, 140));
            }

        // block sections on the main track: one object per state
        const std::array<u32, 7> sectionColours{rgb(120, 126, 134), rgb(235, 40, 30), rgb(40, 210, 70), rgb(240, 190, 30), rgb(255, 100, 0),
                                                 rgb(60, 200, 230), rgb(255, 255, 255)};
        const double routeEnd = route.endPosition();
        sectionEnd.resize(route.sections.size());
        signalAt.assign(route.sections.size(), glm::vec2(NAN));
        for (std::size_t i = 0; i < route.sections.size(); ++i) {
            const double a = route.sections[i].trackPos, b = std::min(route.sectionEnd(i), routeEnd);
            sectionEnd[i] = b;
            const std::size_t li = route.sections[i].line;
            const SignalLine* line = li < route.signalLines.size() ? &route.signalLines[li] : nullptr;
            auto off = [line](double x) { return line ? line->offsetAt(x) : 0.0; };
            const bool varying = line && line->path;
            BoardItem item;
            for (std::size_t st = 0; st < sectionColours.size(); ++st) {
                Mesh sm;
                trackPiece(sm, sectionColours[st], a, std::min(b, line ? line->s1 : b), off, varying, st == 0 ? 0.028f : 0.04f, z - 0.01f, varying ? 0.0f : 0.012f);
                item.states.push_back(add(std::format("sec{}:{}", i, st), sm));
            }
            sectionItems.push_back(std::move(item));
            if (const BoardRow* r = rowFor(a); r && a >= r->s0 && a <= r->s1)
                signalAt[i] = {r->x(a) + 0.02f, r->y - std::clamp(f32(off(a)) * 0.035f, -0.4f, 0.4f) + 0.05f};
        }
        if (route.sections.empty()) { // no signalling: the line alone
            trackPiece(g, sectionColours[0], 0.0, routeEnd, [](double) { return 0.0; }, false, 0.028f, z - 0.01f);
        }
        // other tracks of the network: parallel tracks and turnouts
        const TrackNetwork& net = route.network;
        for (u32 e = 0; e < net.edges.size(); ++e) {
            const TrackEdge& ed = net.edges[e];
            if (ed.line != 0) continue; // another line (branch): not on this diagram yet
            if (std::abs(ed.offset) < 1e-3 && !ed.path) continue; // rail 0: the sections
            if (e < route.edgeLine.size() && route.edgeLine[e] > 0) continue; // a signalled track: its sections
            EdgeItem it{e, {}, ed.connecting()};
            const std::array<u32, 4> c{rgb(60, 62, 68), rgb(150, 156, 164), rgb(235, 40, 30), rgb(255, 255, 255)};
            for (std::size_t st = 0; st < c.size(); ++st) {
                Mesh em;
                trackPiece(em, c[st], ed.s0, ed.s1, [&](double s) { return ed.offsetAt(s); }, bool(ed.path), st == 1 ? 0.024f : 0.03f, z - 0.009f);
                it.item.states.push_back(add(std::format("edge{}:{}", e, st), em));
            }
            edgeItems.push_back(std::move(it));
        }
        // signal lamps (shared): red, yellow, green
        const std::array<u32, 3> lampC{rgb(255, 30, 20), rgb(255, 200, 20), rgb(30, 255, 80)};
        for (std::size_t k = 0; k < 3; ++k) {
            Mesh lm;
            const auto q = boardRect(-0.018f, -0.018f, 0.018f, 0.018f, 0.0f);
            lm.glow(lampC[k], q[0], q[1], q[2], q[3]);
            const auto pole = boardRect(-0.025f, -0.004f, -0.018f, 0.004f, 0.0f);
            lm.glow(rgb(140, 140, 150), pole[0], pole[1], pole[2], pole[3]);
            signalLamp[k] = add(std::format("lamp{}", k), lm);
        }
        // train number window (열번창) and digits
        {
            Mesh fm;
            const auto q = boardRect(-0.17f, -0.065f, 0.17f, 0.065f, 0.0f);
            fm.glow(rgb(0, 0, 0), q[0], q[1], q[2], q[3]);
            for (const auto& e : {boardRect(-0.17f, -0.065f, 0.17f, -0.058f, -0.001f), boardRect(-0.17f, 0.058f, 0.17f, 0.065f, -0.001f),
                                  boardRect(-0.17f, -0.065f, -0.163f, 0.065f, -0.001f), boardRect(0.163f, -0.065f, 0.17f, 0.065f, -0.001f)})
                fm.glow(rgb(200, 200, 210), e[0], e[1], e[2], e[3]);
            numberFrame = add("numberframe", fm);
        }
        trainDigits = makeSevenSeg(lib, "train", 0.06f, 0.095f, rgb(255, 170, 20), rgb(26, 16, 2));
        clockDigits = makeSevenSeg(lib, "clock", 0.2f, 0.34f, rgb(255, 40, 30), rgb(30, 4, 3));
        for (ObjectId id : {trainDigits.h[0], trainDigits.h[1], trainDigits.v[0], trainDigits.v[1], clockDigits.h[0], clockDigits.h[1],
                            clockDigits.v[0], clockDigits.v[1]})
            all.push_back(id);
        // clock housing above the board
        m.box(at(V3(0, kBoardY1 + 0.32f, kBoardZ - 0.05f)), V3(-1.05f, 0.0f, -0.05f), V3(1.05f, 0.5f, 0.05f), rgb(18, 18, 20));
        if (!clockZone.empty()) boardLabel(1.45f, kBoardY1 + 0.57f, 0.13f, clockZone, rgb(200, 205, 215), 0);
    }

    // ------------------------------------------------------------ screen images
    std::array<std::string, 4> screenSet(int variant) {
        std::array<std::string, 4> out;
        const int W = 960, H = 560;
        auto header = [&](Canvas& c, std::string_view t) {
            c.rect(0, 0, W, 44, rgb(28, 70, 140));
            c.text(14, 31, t, 24, rgb(240, 245, 255));
            c.text(W - 14, 31, operatorName.empty() ? std::string("CTC") : operatorName + " CTC", 20, rgb(180, 200, 230), 2);
        };
        // 1: line overview (운행 감시) with the route's stations
        {
            Canvas c(W, H, rgb(8, 14, 26));
            header(c, "열차운행 감시 — " + title);
            const f32 y0 = 170, y1 = 380;
            for (f32 y : {y0, y1}) c.line(30, y, W - 30, y, 4, rgb(140, 146, 156));
            const std::size_t n = route.stations.size();
            for (std::size_t i = 0; i < n; ++i) {
                const f32 x = 50 + f32(W - 100) * (n > 1 ? f32(i) / f32(n - 1) : 0.5f);
                c.rect(int(x) - 16, int(y0) - 30, 32, 60, rgb(40, 50, 70));
                c.rect(int(x) - 16, int(y1) - 30, 32, 60, rgb(40, 50, 70));
                c.text(x, y0 + 60, route.stations[i].shownName(), 18, rgb(230, 230, 230), 1);
            }
            c.line(260, y0, 340, y0, 6, rgb(235, 40, 30));
            c.line(600, y1, 690, y1, 6, rgb(235, 40, 30));
            c.line(340, y0, 420, y0, 6, rgb(40, 210, 70));
            c.text(30, H - 24, "점유 2  진로 1  보류 0  정지 0", 18, rgb(170, 190, 220));
            out[0] = c.save();
        }
        // 2: timetable (운행 시각표)
        {
            Canvas c(W, H, rgb(10, 12, 18));
            header(c, variant ? "운행 시각표 (하행)" : "열차 운행 현황");
            const std::array<const char*, 4> cols{"역", "도착", "출발", "정차"};
            for (int k = 0; k < 4; ++k) c.text(30.0f + 230.0f * f32(k), 80, cols[std::size_t(k)], 20, rgb(150, 190, 255));
            c.rect(20, 90, W - 40, 2, rgb(60, 80, 120));
            auto hm = [](std::optional<double> t) { return t ? std::format("{:02}:{:02}:{:02}", int(*t / 3600) % 24, int(*t / 60) % 60, int(*t) % 60) : std::string("—"); };
            for (std::size_t i = 0; i < route.stations.size() && i < 14; ++i) {
                const Station& s = route.stations[i];
                const f32 y = 122.0f + 31.0f * f32(i);
                if (i % 2) c.rect(20, int(y) - 22, W - 40, 30, rgb(18, 22, 32));
                c.text(30, y, s.shownName(), 20, rgb(230, 230, 230));
                c.text(260, y, hm(s.arrival), 20, rgb(220, 220, 200));
                c.text(490, y, hm(s.departure), 20, rgb(220, 220, 200));
                c.text(720, y, s.stopsHere() ? std::format("{:.0f}초", s.stopDuration) : "통과", 20, rgb(200, 210, 220));
            }
            out[1] = c.save();
        }
        // 3: train radio (LTE-R 무선 지령)
        {
            Canvas c(W, H, rgb(14, 16, 22));
            header(c, "LTE-R 열차무선 지령");
            const std::array<const char*, 8> keys{"개별 호출", "그룹 호출", "전 열차 방송", "비상 호출", "역 호출", "기지 호출", "녹취 재생", "통화 종료"};
            for (int k = 0; k < 8; ++k) {
                const int x = 30 + (k % 4) * 228, y = 80 + (k / 4) * 110;
                c.rect(x, y, 210, 90, k == 3 ? rgb(130, 20, 20) : rgb(36, 52, 78));
                c.frame(x, y, 210, 90, 2, rgb(90, 120, 170));
                c.text(f32(x + 105), f32(y + 55), keys[std::size_t(k)], 22, rgb(235, 240, 250), 1);
            }
            c.text(30, 340, "통화 이력", 20, rgb(150, 190, 255));
            for (int k = 0; k < 4; ++k)
                c.text(30, 380.0f + 34.0f * f32(k), std::format("{:02}:{:02}  열차 → 관제  {}", 8 + k, 12 + 7 * k, k % 2 ? "출발 허가 요청" : "신호 확인"), 19,
                       rgb(200, 205, 215));
            out[2] = c.save();
        }
        // 4: power supply (급전 SCADA) or the station track layout (역 구내 배선)
        {
            Canvas c(W, H, rgb(6, 10, 14));
            header(c, variant ? "전력 SCADA — 급전 계통" : "역 구내 배선 — 진로 제어");
            if (variant) {
                for (int k = 0; k < 6; ++k) {
                    const f32 x = 80 + 150.0f * f32(k);
                    c.line(x, 120, x, 420, 4, rgb(40, 200, 90));
                    c.rect(int(x) - 20, 240, 40, 40, rgb(40, 200, 90));
                    c.text(x, 460, std::format("SS{}", k + 1), 18, rgb(200, 220, 200), 1);
                }
                c.line(40, 120, W - 40, 120, 6, rgb(240, 200, 40));
                c.text(40, 100, "AT 급전 25 kV", 18, rgb(240, 220, 120));
            } else {
                c.line(30, 300, W - 30, 300, 5, rgb(150, 156, 164));
                c.line(30, 200, W - 30, 200, 5, rgb(150, 156, 164));
                c.line(260, 300, 360, 200, 5, rgb(150, 156, 164));
                c.line(600, 200, 700, 300, 5, rgb(150, 156, 164));
                c.line(360, 200, 600, 200, 7, rgb(40, 210, 70));
                c.rect(380, 150, 200, 30, rgb(60, 70, 90));
                c.rect(380, 320, 200, 30, rgb(60, 70, 90));
                for (int k = 0; k < 4; ++k) c.rect(140 + k * 220, 280, 14, 14, k == 1 ? rgb(30, 255, 80) : rgb(255, 30, 20));
                c.text(480, 140, "1번선", 18, rgb(220, 220, 220), 1);
                c.text(480, 380, "2번선", 18, rgb(220, 220, 220), 1);
            }
            out[3] = c.save();
        }
        return out;
    }

    // ------------------------------------------------------------ building exterior
    void buildExterior(Mesh& m, Mesh& g) {
        const f32 X = 16.0f, Z0 = -13.0f, Z1 = 13.0f, H = 14.5f;
        const u32 concrete = rgb(206, 204, 198), base = rgb(140, 140, 142), glassC = rgb(40, 64, 84);
        // outer walls (seen from outside)
        auto face = [&](V3 a, V3 b, f32 y0, f32 y1, u32 c) { m.lit(c, V3(a.x, y0, a.z), V3(a.x, y1, a.z), V3(b.x, y1, b.z), V3(b.x, y0, b.z)); };
        face(V3(-X, 0, Z0), V3(X, 0, Z0), 0, H, concrete);
        face(V3(X, 0, Z1), V3(-X, 0, Z1), 0, H, concrete);
        face(V3(X, 0, Z0), V3(X, 0, Z1), 0, H, concrete);
        face(V3(-X, 0, Z1), V3(-X, 0, Z0), 0, H, concrete);
        m.lit(rgb(120, 120, 118), V3(-X, H, Z0), V3(-X, H, Z1), V3(X, H, Z1), V3(X, H, Z0)); // roof
        face(V3(-X, 0, Z0 - 0.01f), V3(X, 0, Z0 - 0.01f), 0, 0.6f, base);
        // curtain-wall bands on every side (upper floors) with mullions
        auto band = [&](V3 a, V3 b, f32 y0, f32 y1, V3 out) {
            const V3 o = out * 0.05f;
            m.lit(glassC, V3(a.x, y0, a.z) + o, V3(a.x, y1, a.z) + o, V3(b.x, y1, b.z) + o, V3(b.x, y0, b.z) + o);
            const V3 d = b - a;
            const f32 len = glm::length(d);
            for (f32 t = 0; t <= len; t += 1.5f) {
                const V3 p = a + d * (t / len) + out * 0.08f;
                m.lit(rgb(150, 156, 160), V3(p.x, y0, p.z), V3(p.x, y1, p.z), V3(p.x, y1, p.z) + glm::normalize(d) * 0.08f,
                      V3(p.x, y0, p.z) + glm::normalize(d) * 0.08f);
            }
        };
        for (f32 y : {7.0f, 10.6f}) {
            band(V3(-X, 0, Z0), V3(X, 0, Z0), y, y + 2.6f, V3(0, 0, -1));
            band(V3(X, 0, Z1), V3(-X, 0, Z1), y, y + 2.6f, V3(0, 0, 1));
            band(V3(X, 0, Z0), V3(X, 0, Z1), y, y + 2.6f, V3(1, 0, 0));
            band(V3(-X, 0, Z1), V3(-X, 0, Z0), y, y + 2.6f, V3(-1, 0, 0));
        }
        // entrance on the −z side: glass doors under a canopy
        m.lit(glassC, V3(-2.4f, 0, Z0 - 0.06f), V3(-2.4f, 3.2f, Z0 - 0.06f), V3(2.4f, 3.2f, Z0 - 0.06f), V3(2.4f, 0, Z0 - 0.06f));
        g.glow(rgb(70, 66, 50), V3(-2.3f, 0.1f, Z0 - 0.07f), V3(-2.3f, 3.0f, Z0 - 0.07f), V3(2.3f, 3.0f, Z0 - 0.07f), V3(2.3f, 0.1f, Z0 - 0.07f));
        m.box(at(V3(0, 3.6f, Z0)), V3(-4.0f, 0.0f, -3.5f), V3(4.0f, 0.35f, 0.0f), rgb(180, 182, 186), true);
        for (int s = -1; s <= 1; s += 2) m.box(at(V3(f32(s) * 3.7f, 0, Z0 - 3.2f)), V3(-0.15f, 0, -0.15f), V3(0.15f, 3.6f, 0.15f), rgb(170, 172, 176));
        // name on the facade (lit letters)
        if (const Label l = makeLabel("철도교통관제센터", rgb(255, 255, 255), 64.0f); !l.texture.empty()) {
            const f32 h = 1.3f;
            m.box(at(V3(0, 4.9f, Z0)), V3(-0.55f * h * l.aspect, -0.85f, -0.12f), V3(0.55f * h * l.aspect, 0.95f, 0.0f), rgb(28, 54, 110));
            const auto p = plate(V3(0, 5.0f, Z0 - 0.13f), V3(1, 0, 0), V3(0, 1, 0), h * l.aspect, h);
            g.image(l.texture, p[0], p[1], p[2], p[3]);
        }
        if (const Label l = makeLabel("RAILWAY TRAFFIC CONTROL CENTER", rgb(220, 230, 245), 40.0f); !l.texture.empty()) {
            const auto p = plate(V3(0, 4.25f, Z0 - 0.13f), V3(1, 0, 0), V3(0, 1, 0), 0.4f * l.aspect, 0.4f);
            g.image(l.texture, p[0], p[1], p[2], p[3]);
        }
        // roof: parapet, cooling units, the LTE-R radio mast with its antennas and a beacon
        m.box(at(V3(0, H, 0)), V3(-X, 0, Z0), V3(X, 0.9f, Z0 + 0.25f), concrete);
        m.box(at(V3(0, H, 0)), V3(-X, 0, Z1 - 0.25f), V3(X, 0.9f, Z1), concrete);
        for (f32 x : {-9.0f, -5.5f}) m.box(at(V3(x, H, 6.0f)), V3(-1.4f, 0, -1.1f), V3(1.4f, 1.8f, 1.1f), rgb(176, 178, 180));
        const Xf mast = at(V3(9.0f, H, 3.0f));
        for (int k = 0; k < 4; ++k) {
            const f32 a = kPi * 0.5f * f32(k) + kPi * 0.25f;
            m.box(mast * yaw(a), V3(-0.05f, 0, 0.6f), V3(0.05f, 18.0f, 0.7f), rgb(200, 200, 204));
        }
        for (f32 y = 1.5f; y < 18.0f; y += 1.5f) m.box(mast, V3(-0.5f, y, -0.5f), V3(0.5f, y + 0.06f, 0.5f), rgb(190, 190, 194));
        for (int k = 0; k < 3; ++k) m.box(mast * yaw(2.0f * kPi * f32(k) / 3.0f), V3(-0.15f, 15.5f, 0.55f), V3(0.15f, 17.3f, 0.65f), rgb(235, 235, 235));
        g.glowBox(mast, V3(-0.12f, 18.0f, -0.12f), V3(0.12f, 18.3f, 0.12f), rgb(255, 40, 20)); // aviation light
    }
};

ControlCenter::ControlCenter() = default;
ControlCenter::~ControlCenter() = default;

Expected<std::unique_ptr<ControlCenter>> ControlCenter::build(const Route& route, ObjectLibrary& lib, const fs::path& config) {
    JSON cfg;
    if (!config.empty()) {
        auto j = JSON::parseFile(config);
        if (!j) return Unexpected(pathString(config) + ": " + j.error());
        cfg = std::move(*j);
    }
    if (route.blocks.empty()) return Unexpected("the route has no track");
    std::unique_ptr<ControlCenter> c(new ControlCenter());
    c->impl_ = std::make_unique<Impl>(route, lib);
    Impl& d = *c->impl_;
    d.name = cfg.str("name", d.name);
    d.title = cfg.str("title", route.file.stem().string());
    d.operatorName = cfg.str("operator", "");
    d.clockZone = cfg.str("clockZone", "");
    ui::fonts().addSystemFaces(); // labels need the Korean face (no-op once loaded)

    // placement: beside a station (by number or name), `offset` m to the right (− left)
    std::size_t st = 0;
    if (const JSON& s = cfg["station"]; s.isNumber()) st = std::size_t(std::max(0.0, s.number()));
    else if (s.isString())
        for (std::size_t i = 0; i < route.stations.size(); ++i)
            if (route.stations[i].name == s.string() || route.stations[i].shownName() == s.string()) st = i;
    double s0 = route.stations.empty() ? 0.0 : route.stations[std::min(st, route.stations.size() - 1)].trackPos;
    s0 = std::clamp(s0 + cfg.num("along", 0.0), 0.0, route.endPosition() - 1.0);
    const double offset = cfg.num("offset", 95.0);
    const TrackPose p = route.poseAt(s0);
    glm::dvec3 side(p.side.x, 0.0, p.side.z);
    side = glm::length(side) > 1e-6 ? glm::normalize(side) : glm::dvec3(1, 0, 0);
    const glm::dvec3 Z = side * (offset >= 0 ? 1.0 : -1.0); // the board faces away from the track
    const glm::dvec3 Y(0, 1, 0), X = glm::normalize(glm::cross(Y, Z));
    d.frame.rotation = glm::dmat3(X, Y, Z);
    // the entrance side (−z) faces the track; the building's front is 13 m from its centre
    d.frame.position = p.position + side * offset + Y * cfg.num("elevation", -0.3);
    d.trackPos = s0;

    d.layoutRows();
    Mesh body, glow, ext, extGlow, board, boardGlow;
    d.buildRoom(body, glow);
    d.buildConsoles(body, glow, d.screenSet(0), d.screenSet(1));
    d.buildPanel(body, glow);
    d.buildBoard(board, boardGlow);
    d.buildExterior(ext, extGlow);
    for (auto [mesh, light, key] : {std::tuple{&body, false, "room"}, std::tuple{&board, false, "boardframe"}, std::tuple{&ext, false, "exterior"},
                                    std::tuple{&glow, true, "roomglow"}, std::tuple{&boardGlow, true, "board"}, std::tuple{&extGlow, true, "exteriorglow"}}) {
        const ObjectId id = d.add(key, *mesh);
        if (id != kNoObject) (light ? d.glowBodies : d.bodies).push_back(id);
    }
    log::info("CTC: {} beside {} ({:.0f} m, {} sections, {} switches, {} board rows)", d.name,
              route.stations.empty() ? std::string("the start") : route.stations[std::min(st, route.stations.size() - 1)].shownName(), s0,
              route.sections.size(), route.network.switches.size(), d.rows.size());
    return c;
}

const RigidPose& ControlCenter::frame() const { return impl_->frame; }
double ControlCenter::trackPosition() const { return impl_->trackPos; }
const std::string& ControlCenter::name() const { return impl_->name; }
glm::dvec3 ControlCenter::entrance() const { return {0.0, kTier2H + kEyeHeight, -9.0}; }
double ControlCenter::entranceYaw() const { return 0.0; }
const std::vector<Drawable>& ControlCenter::drawables() const { return impl_->draw; }
const std::vector<ObjectId>& ControlCenter::objects() const { return impl_->all; }

namespace {
f32 floorAt(f32 x, f32 z) {
    auto arcZ = [](f32 R, f32 x) { return std::abs(x) >= R ? -1e9f : kArcCentre.y + std::sqrt(R * R - x * x); };
    if (z <= std::max(arcZ(kTier2, x), kGlassZ)) return kTier2H;
    if (z <= arcZ(kTier1, x)) return kTier1H;
    return 0.0f;
}
} // namespace

glm::dvec3 ControlCenter::walk(const glm::dvec3& eye, glm::dvec2 move, double dt) const {
    glm::vec2 p(f32(eye.x), f32(eye.z));
    const f32 r = kBodyRadius;
    auto blocked = [&](glm::vec2 q) {
        if (q.x < -kRoomX + r || q.x > kRoomX - r || q.y < kRoomBack + r || q.y > kRoomFront - r) return true;
        // the glass partition, except at its door
        if (std::abs(q.y - kGlassZ) < r + 0.04f && std::abs(q.x) > kDoorHalf - r) return true;
        for (const Box2& b : impl_->obstacles) {
            const glm::vec2 d = q - b.c;
            const f32 c = std::cos(b.angle), s = std::sin(b.angle);
            const glm::vec2 l(c * d.x - s * d.y, s * d.x + c * d.y);
            if (std::abs(l.x) < b.half.x + r && std::abs(l.y) < b.half.y + r) return true;
        }
        return false;
    };
    // axis by axis: slides along walls and desks; one can't climb onto anything but the tiers
    const glm::vec2 m(f32(move.x), f32(move.y));
    if (const glm::vec2 q(p.x + m.x, p.y); !blocked(q)) p = q;
    if (const glm::vec2 q(p.x, p.y + m.y); !blocked(q)) p = q;
    const f32 target = floorAt(p.x, p.y) + kEyeHeight;
    const f32 y = f32(eye.y) + (target - f32(eye.y)) * std::min(1.0f, f32(dt) * 10.0f); // steps: eased
    return {p.x, y, p.y};
}

void ControlCenter::update(const Simulation& sim, double dt, const std::string& playerNumber) {
    Impl& d = *impl_;
    d.time += dt;
    const bool blink = std::fmod(d.time, 1.0) < 0.5;

    actions.insert(actions.end(), d.pending.begin(), d.pending.end());
    d.pending.clear();
    // a set route with an entry signal releases once its proceed order is gone (the train entered)
    for (std::size_t i = 0; i < d.routeSet.size(); ++i)
        if (const auto& e = d.route.interlocking[i].entry; d.routeSet[i] && e && *e < sim.dispatchState.size() && sim.dispatchState[*e].order != DispatchOrder::Proceed)
            d.routeSet[i] = false;
    // keep-order slow orders: resolve against the current state
    for (Action& a : actions)
        if (a.kind == Action::Kind::Dispatch && a.order == DispatchOrder(255))
            a.order = a.index < sim.dispatchState.size() ? sim.dispatchState[a.index].order : DispatchOrder::None;
    // all-stop / all-release placeholders → one action per section
    std::vector<Action> expanded;
    for (const Action& a : actions) {
        if (a.kind == Action::Kind::Dispatch && a.index == ~std::size_t(0)) { // stop every section with a train in it
            for (std::size_t i = 0; i < sim.sections.size() && i < d.sectionEnd.size(); ++i) {
                bool occ = false;
                sim.forEachTrain([&](const TrainSim& t, auto&&, bool) { occ = occ || sim.occupiesLine(t, sim.sections[i].line, sim.sections[i].trackPos, d.sectionEnd[i]); });
                if (occ) expanded.push_back({Action::Kind::Dispatch, i, DispatchOrder::Stop, std::nullopt, false});
            }
        } else if (a.kind == Action::Kind::Dispatch && a.index == ~std::size_t(0) - 1) {
            for (std::size_t i = 0; i < sim.dispatchState.size(); ++i)
                if (sim.dispatchState[i].order != DispatchOrder::None || sim.dispatchState[i].speedLimit)
                    expanded.push_back({Action::Kind::Dispatch, i, DispatchOrder::None, std::nullopt, false});
        } else {
            expanded.push_back(a);
        }
    }
    actions = std::move(expanded);

    // the board: what the trains occupy, the lamps, the number windows (20 Hz is enough to look at)
    if ((d.drawAge += dt) < 0.05) return;
    d.drawAge = 0.0;
    d.draw.clear();
    for (ObjectId id : d.bodies) d.draw.push_back({id, {}, kRoomBrightness});
    for (ObjectId id : d.glowBodies) d.draw.push_back({id, {}, 1.0f});

    // block sections (the trains' lines once, not per section)
    for (auto& l : d.lineTrains) l.clear();
    sim.forEachTrain([&](const TrainSim& t, auto&&, bool) {
        sim.linesOf(t, d.lines);
        if (d.lineTrains.size() < d.lines.size()) d.lineTrains.resize(d.lines.size());
        for (std::size_t l = 0; l < d.lines.size(); ++l)
            if (d.lines[l]) d.lineTrains[l].push_back(&t);
    });
    for (std::size_t i = 0; i < d.sectionItems.size() && i < sim.sections.size(); ++i) {
        BoardItem& it = d.sectionItems[i];
        bool occ = false;
        const std::size_t line = sim.sections[i].line;
        if (line < d.lineTrains.size())
            for (const TrainSim* t : d.lineTrains[line])
                if (sim.occupiesLine(*t, line, sim.sections[i].trackPos, d.sectionEnd[i])) {
                    occ = true;
                    break;
                }
        const SectionDispatch& o = i < sim.dispatchState.size() ? sim.dispatchState[i] : SectionDispatch{};
        int s = 0;
        if (o.order == DispatchOrder::Stop) s = blink || occ ? 4 : 0;
        else if (occ) s = 1;
        else if (o.order == DispatchOrder::Hold) s = 3;
        else if (o.order == DispatchOrder::Proceed) s = 2;
        else if (o.speedLimit) s = 5;
        if (d.section == i && blink) s = 6;
        if (d.boardHoverSection == i && !blink && s == 0) s = 6;
        if (it.states[std::size_t(s)] != kNoObject) d.draw.push_back({it.states[std::size_t(s)], {}, 1.0f});
        // signal lamp at the section's start
        if (const glm::vec2 at = d.signalAt[i]; !std::isnan(at.x)) {
            const Section& sec = sim.sections[i];
            const int top = sec.aspects.empty() ? 0 : *std::ranges::max_element(sec.aspects);
            const int k = sec.currentAspect <= 0 ? 0 : sec.currentAspect >= top ? 2 : 1;
            RigidPose pose;
            pose.position = glm::dvec3(at.x, at.y, kBoardZ - 0.012);
            d.draw.push_back({d.signalLamp[std::size_t(k)], pose, 1.0f});
        }
    }
    // other tracks
    const TrackNetwork& net = d.route.network;
    if (!d.edgeSwitchesFilled) { // (once: every edge against every switch was most of a frame on a big network)
        std::unordered_map<u32, std::vector<u32>> byEdge;
        for (u32 k = 0; k < net.switches.size(); ++k)
            for (const auto option : net.switches[k].options) byEdge[u32(option)].push_back(k);
        for (Impl::EdgeItem& e : d.edgeItems)
            if (const auto it = byEdge.find(e.edge); it != byEdge.end()) e.switches = it->second;
        d.edgeSwitchesFilled = true;
    }
    // the edges under the trains (each train's chain once, not every train for every edge)
    d.edgeOccupied.assign(net.edges.size(), 0);
    sim.forEachTrain([&](const TrainSim& t, auto&&, bool) {
        for (const u32 e : t.trackChain())
            if (e < net.edges.size() && !d.edgeOccupied[e] && t.occupiesEdge(e, net.edges[e].s0, net.edges[e].s1)) d.edgeOccupied[e] = 1;
    });
    for (Impl::EdgeItem& e : d.edgeItems) {
        const bool occ = d.edgeOccupied[e.edge] != 0;
        bool set = true, selected = false;
        for (const u32 k : e.switches) {
            const TrackSwitch& s = net.switches[k];
            const u8 pos = k < sim.switchPositions.size() ? sim.switchPositions[k] : s.initial;
            set = set && pos < s.options.size() && s.options[pos] == e.edge;
            selected = selected || d.sw == k;
        }
        int st = occ ? 2 : (set || !e.connecting) ? 1 : 0;
        if (selected && blink && e.connecting) st = 3;
        if (e.item.states[std::size_t(st)] != kNoObject) d.draw.push_back({e.item.states[std::size_t(st)], {}, 1.0f});
    }

    // train number windows
    auto drawNumber = [&](const SevenSeg& seg, std::string_view text, glm::vec2 centre, f32 z, f32 pitch, bool offDigits) {
        const auto lay = seg.layout();
        const int n = int(text.size());
        for (int i = 0; i < n; ++i) {
            const char ch = text[std::size_t(i)];
            const f32 cx = centre.x + (f32(i) - 0.5f * f32(n - 1)) * pitch;
            if (ch == ':') {
                for (f32 dy : {-0.18f, 0.18f}) {
                    RigidPose p;
                    p.position = glm::dvec3(cx, centre.y + dy * seg.hgt, z);
                    d.draw.push_back({seg.v[blink ? 1 : 0], p, 1.0f}); // the colon blinks
                }
                continue;
            }
            const u8 bits = ch >= '0' && ch <= '9' ? kDigits[std::size_t(ch - '0')] : 0;
            if (!bits && !offDigits) continue;
            for (int k = 0; k < 7; ++k) {
                const bool on = (bits >> k) & 1;
                if (!on && !offDigits) continue;
                const auto [off, vertical] = lay[std::size_t(k)];
                RigidPose p;
                p.position = glm::dvec3(cx + off.x, centre.y + off.y, z);
                d.draw.push_back({vertical ? seg.v[on ? 1 : 0] : seg.h[on ? 1 : 0], p, 1.0f});
            }
        }
    };
    // a train's number window: the digits of its name (its last four), else `fallback`
    auto window = [](std::string_view name, std::string fallback, bool digitsOnly = true) {
        std::string n;
        for (char c : name)
            if (!digitsOnly || (c >= '0' && c <= '9')) n += c;
        if (n.empty()) n = std::move(fallback);
        if (n.size() > 4) n = n.substr(n.size() - 4);
        while (n.size() < 4) n.insert(n.begin(), ' ');
        return n;
    };
    auto drawTrain = [&](const TrainSim& t, std::string_view number) {
        const glm::vec2 at = d.boardPoint(t.routePosition(t.front)) + glm::vec2(-0.1f, 0.2f);
        RigidPose frame;
        frame.position = glm::dvec3(at.x, at.y, kBoardZ - 0.014);
        d.draw.push_back({d.numberFrame, frame, 1.0f});
        drawNumber(d.trainDigits, number, at, f32(kBoardZ - 0.016), 0.075f, true);
    };
    if (sim.playerOnTrack()) drawTrain(*sim.train, window(playerNumber, "1", false));
    for (const PlayerTrain& p : sim.players)
        if (p.present) drawTrain(*p.train, window(p.name, std::to_string(p.id)));
    if (d.trafficNumbers.size() != sim.traffic.size()) { // (the names do not change: made once)
        d.trafficNumbers.resize(sim.traffic.size());
        for (std::size_t k = 0; k < sim.traffic.size(); ++k) d.trafficNumbers[k] = window(sim.traffic[k].name(), std::to_string(901 + k));
    }
    for (std::size_t k = 0; k < sim.traffic.size(); ++k)
        if (sim.traffic[k].active()) drawTrain(sim.traffic[k].train(), d.trafficNumbers[k]);
    // clock
    {
        const int t = int(std::floor(sim.time)) % 86400;
        const std::string hms = std::format("{:02}:{:02}:{:02}", t / 3600, t / 60 % 60, t % 60);
        drawNumber(d.clockDigits, hms, {0.0f, kBoardY1 + 0.57f}, kBoardZ - 0.11f, 0.25f, true);
    }
    // buttons
    for (std::size_t i = 0; i < d.buttons.size(); ++i) {
        Button& b = d.buttons[i];
        b.on = d.pressed == int(i) || (b.lit && b.lit(sim));
        RigidPose p;
        const Xf xf = b.xf * at(V3(0, d.pressed == int(i) ? -0.006f : 0.0f, 0));
        p.rotation = glm::dmat3(xf.r), p.position = glm::dvec3(xf.t);
        const f32 bright = d.hovered == int(i) ? 1.5f : 1.0f;
        if (b.big) d.draw.push_back({d.mushroom[b.on && blink ? 1 : 0], p, bright});
        else d.draw.push_back({d.buttonObjects[std::size_t(b.color)][b.on ? 1 : 0], p, bright});
    }
}

namespace {
// Ray against a box in `xf`'s frame; distance along the ray or a negative value.
double hitBox(const Xf& xf, V3 lo, V3 hi, const glm::dvec3& o, const glm::dvec3& dir) {
    const glm::mat3 inv = glm::transpose(xf.r);
    const V3 lo2 = inv * (V3(o) - xf.t), ld = inv * V3(dir);
    f32 t0 = 0.0f, t1 = 1e9f;
    for (int a = 0; a < 3; ++a) {
        if (std::abs(ld[a]) < 1e-9f) {
            if (lo2[a] < lo[a] || lo2[a] > hi[a]) return -1.0;
            continue;
        }
        f32 ta = (lo[a] - lo2[a]) / ld[a], tb = (hi[a] - lo2[a]) / ld[a];
        if (ta > tb) std::swap(ta, tb);
        t0 = std::max(t0, ta), t1 = std::min(t1, tb);
        if (t0 > t1) return -1.0;
    }
    return t0;
}
} // namespace

namespace {
struct Pick {
    int button = -1;
    std::optional<std::size_t> section, sw;
    bool board = false;
};
Pick pickAt(const ControlCenter::Impl& d, const glm::dvec3& o, const glm::dvec3& dir) {
    Pick p;
    double best = 3.5; // arm's reach for buttons
    for (std::size_t i = 0; i < d.buttons.size(); ++i) {
        const Button& b = d.buttons[i];
        const V3 half = b.big ? V3(0.06f, 0.0f, 0.06f) : V3(0.036f, 0.0f, 0.036f);
        const double t = hitBox(b.xf, V3(-half.x, -0.01f, -half.z), V3(half.x, b.big ? 0.08f : 0.035f, half.z), o, dir);
        if (t >= 0.0 && t < best) best = t, p.button = int(i);
    }
    if (p.button >= 0 || dir.z <= 1e-6) return p;
    // the board: where the ray meets its face
    const double t = (kBoardZ - o.z) / dir.z;
    if (t <= 0.0 || t > 40.0) return p;
    const glm::dvec3 h = o + dir * t;
    if (std::abs(h.x) > kBoardHalfW || h.y < kBoardY0 || h.y > kBoardY1) return p;
    p.board = true;
    const BoardRow* row = nullptr;
    for (const BoardRow& r : d.rows)
        if (std::abs(f32(h.y) - r.y) < 0.45f && (!row || std::abs(f32(h.y) - r.y) < std::abs(f32(h.y) - row->y))) row = &r;
    if (!row) return p;
    const double s = row->s(f32(h.x));
    // a switch near the pointer (its toe within 12 cm on the board)
    f32 bestSw = 0.12f;
    for (std::size_t k = 0; k < d.route.network.switches.size(); ++k) {
        const double ss = d.route.network.switches[k].s(d.route.network.nodes);
        if (ss < row->s0 || ss > row->s1) continue;
        const f32 dx = std::abs(row->x(ss) - f32(h.x));
        if (dx < bestSw && std::abs(f32(h.y) - row->y) > 0.04f) bestSw = dx, p.sw = k;
    }
    if (!p.sw) { // the signalled track drawn nearest the pointer
        std::size_t best = 0;
        f32 bestDy = 1e9f;
        for (std::size_t li = 0; li < d.route.lineCount(); ++li) {
            const SignalLine* l = li < d.route.signalLines.size() ? &d.route.signalLines[li] : nullptr;
            if (l && (s < l->s0 || s > l->s1)) continue;
            const f32 y = row->y - std::clamp(f32(l ? l->offsetAt(s) : 0.0) * 0.035f, -0.4f, 0.4f);
            if (std::abs(y - f32(h.y)) < bestDy) bestDy = std::abs(y - f32(h.y)), best = li;
        }
        p.section = d.route.sectionAt(s, best);
    }
    return p;
}
} // namespace

void ControlCenter::hover(const glm::dvec3& o, const glm::dvec3& dir) {
    Impl& d = *impl_;
    const Pick p = pickAt(d, o, dir);
    d.hovered = p.button;
    d.boardHover = p.board;
    d.boardHoverSection = p.section;
}

bool ControlCenter::press(const glm::dvec3& o, const glm::dvec3& dir) {
    Impl& d = *impl_;
    const Pick p = pickAt(d, o, dir);
    if (p.button >= 0) {
        d.pressed = p.button;
        if (d.buttons[std::size_t(p.button)].act) d.buttons[std::size_t(p.button)].act();
        return true;
    }
    if (p.sw) {
        d.sw = p.sw;
        return true;
    }
    if (p.section) {
        d.section = p.section, d.station.reset();
        return true;
    }
    return false;
}

void ControlCenter::release() { impl_->pressed = -1; }
bool ControlCenter::capturing() const { return impl_->pressed >= 0; }

std::string ControlCenter::tooltip() const {
    const Impl& d = *impl_;
    if (d.hovered >= 0) return d.buttons[std::size_t(d.hovered)].tooltip;
    if (d.boardHoverSection) return std::format("구간 {} (클릭: 선택)", *d.boardHoverSection);
    return {};
}

bool ControlCenter::routeSet(std::size_t route) const { return route < impl_->routeSet.size() && impl_->routeSet[route]; }

void ControlCenter::markRoute(std::size_t route, bool set) {
    if (route < impl_->routeSet.size()) impl_->routeSet[route] = set;
}

std::optional<std::size_t> ControlCenter::switchLockedBy(std::size_t sw) const {
    for (std::size_t i = 0; i < impl_->routeSet.size(); ++i)
        if (impl_->routeSet[i])
            for (const auto& [k, rev] : impl_->route.interlocking[i].switches)
                if (k == sw) return i;
    return std::nullopt;
}

std::string ControlCenter::status(const Simulation& sim) const {
    const Impl& d = *impl_;
    std::string out = "[관제] ";
    if (d.section && *d.section < sim.sections.size()) {
        const std::size_t i = *d.section;
        const Section& sc = d.route.sections[i];
        out += std::format("구간 {}/{} {:.2f} km", i, sim.sections.size() - 1, sim.sections[i].trackPos / 1000.0);
        if (sc.line < d.route.signalLines.size() && d.route.signalLines.size() > 1) out += " · " + d.route.signalLines[sc.line].name;
        if (!sc.name.empty()) out += sc.kind == Section::Kind::Block ? std::format(" · 폐색 {}호", sc.name) : " · " + sc.name;
        if (const auto& dep = d.route.sections[i].departureStation; dep && *dep < d.route.stations.size()) out += " · " + d.route.stations[*dep].shownName() + " 출발";
        bool occ = false;
        sim.forEachTrain([&](const TrainSim& t, auto&&, bool) { occ = occ || sim.occupiesLine(t, sim.sections[i].line, sim.sections[i].trackPos, d.sectionEnd[i]); });
        out += occ ? " · 점유" : " · 비점유";
        const SectionDispatch& o = sim.dispatchState[i];
        out += o.order == DispatchOrder::Proceed ? " · 출발 허가" : o.order == DispatchOrder::Hold ? " · 보류" : o.order == DispatchOrder::Stop ? " · 정지 지시" : "";
        if (o.speedLimit) out += std::format(" · 서행 {:.0f} km/h", *o.speedLimit * 3.6);
        const Section& sec = sim.sections[i];
        const int top = sec.aspects.empty() ? 0 : *std::ranges::max_element(sec.aspects);
        out += sec.currentAspect <= 0 ? " · 신호 정지" : sec.currentAspect >= top ? " · 신호 진행" : " · 신호 주의";
    } else {
        out += "구간 미선택 (표시반의 선로나 제어반의 선택 버튼)";
    }
    if (d.ilRoute && *d.ilRoute < d.route.interlocking.size())
        out += std::format("   진로 {}{}", d.route.interlocking[*d.ilRoute].name, d.routeSet[*d.ilRoute] ? " (설정)" : "");
    if (d.sw && *d.sw < d.route.network.switches.size()) {
        const TrackSwitch& s = d.route.network.switches[*d.sw];
        out += std::format("   전철기 {} {}{}", s.name.empty() ? std::to_string(*d.sw) : s.name,
                           *d.sw < sim.switchPositions.size() && sim.switchPositions[*d.sw] ? "반위" : "정위", sim.switchLocked(*d.sw) ? " (쇄정)" : "");
    }
    return out;
}

} // namespace ots::ctc
