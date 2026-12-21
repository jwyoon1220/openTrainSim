#include "world/WorldTurnouts.hpp"

#include "phx/core/Log.hpp"
#include "bve/FunctionScript.hpp"
#include "route/MeshMaker.hpp"
#include "route/TrackBuilder.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <map>
#include <optional>
#include <tuple>

namespace ots::world {

using rail::EdgeHandle;

namespace {

constexpr double kGauge = 1.435, kFace = 0.7175; // gauge, gauge face from the centre line
constexpr double kStep = 0.5, kReach = 80.0;    // leg samples, how far along they are looked at
constexpr f32 kBladeLen = 9.0f, kBladeGap = 0.12f; // switch blade: length (toe → heel), opening at the toe
// The swing-nose crossing (노스가동 크로싱), forward distances from the crossing point P (where the
// gauge faces of the two inner rails meet): the inner rails are cut from kCutBack before P to the
// nose's heel; the throat (the two incoming rails closest) at kThroat before P, the nose's point
// kTip after it, the wing rails reaching kWing past P; the point swings kNoseThrow each way.
constexpr double kCutBack = 3.0, kThroat = 1.0, kTip = 0.3, kNoseLen = 6.0, kWing = 3.0;
constexpr double kHeadW = 0.065, kNoseThrow = 0.03;
// Long bearers (분기 침목): from the toe to where the legs' own sleepers (2.5 m) no longer
// overlap (their centres kBearerApart apart), every kBearerPitch, square to the through leg,
// reaching kBearerOver past the outermost rails.
constexpr double kBearerApart = 2.8, kBearerPitch = 0.6, kBearerOver = 0.5, kBearerFirst = 0.3, kBearerMax = 50.0;
constexpr double kRailHalf = 0.5 * kGauge + 0.0325;                    // rail centre from the track's centre line
constexpr f32 kSleeperTop = f32(track::kSleeperTopY), kSleeperH = f32(track::kSleeperHeight); // (the track's)


struct Leg {
    std::vector<glm::dvec2> xz; // (right, forward) in the toe's frame, every kStep along the leg
    std::vector<double> y;      // and its height there above the toe's plane (the grade, the earth's curve)
};

// x of a leg at forward distance z (its samples run forward): linear between them.
std::optional<double> xAt(const Leg& l, double z) {
    for (std::size_t i = 0; i + 1 < l.xz.size(); ++i) {
        const glm::dvec2 a = l.xz[i], b = l.xz[i + 1];
        if ((a.y <= z && b.y >= z) && b.y - a.y > 1e-9) return a.x + (b.x - a.x) * (z - a.y) / (b.y - a.y);
    }
    return std::nullopt;
}

// A leg's height above the toe's plane at forward distance z (0 beyond its samples).
double yAt(const Leg& l, double z) {
    for (std::size_t i = 0; i + 1 < l.xz.size(); ++i) {
        const glm::dvec2 a = l.xz[i], b = l.xz[i + 1];
        if ((a.y <= z && b.y >= z) && b.y - a.y > 1e-9) return l.y[i] + (l.y[i + 1] - l.y[i]) * (z - a.y) / (b.y - a.y);
    }
    return l.y.empty() ? 0.0 : (z <= l.xz.front().y ? l.y.front() : l.y.back());
}

// The distance along a leg (from the toe) where it reaches forward distance z.
std::optional<double> alongAt(const Leg& l, double z) {
    for (std::size_t i = 0; i + 1 < l.xz.size(); ++i)
        if (l.xz[i].y <= z && l.xz[i + 1].y >= z && l.xz[i + 1].y - l.xz[i].y > 1e-9)
            return kStep * (double(i) + (z - l.xz[i].y) / (l.xz[i + 1].y - l.xz[i].y));
    return std::nullopt;
}

// One turnout as found from the compiled track.
struct Turnout {
    u32 sw = 0;
    glm::dvec3 origin{0.0}, right{1, 0, 0}, up{0, 1, 0}, fwd{0, 0, 1};
    std::array<rail::PortHandle, 2> legPort{}; // per state
    std::array<Leg, 2> legs;                   // per state
    int through = 0;                           // the state of the through leg
    double side = 1.0;                         // the diverging leg's side (+1 right)
    std::optional<double> frogZ;               // P, forward from the toe
    double bearerEnd = 0.0;                    // the long bearers from the toe to here (forward)
    [[nodiscard]] const Leg& thr() const { return legs[std::size_t(through)]; }
    [[nodiscard]] const Leg& div() const { return legs[std::size_t(1 - through)]; }
    // the track's height at forward distance z (the through leg's): the parts follow the grade
    // rather than the toe's flat plane
    [[nodiscard]] double h(double z) const { return yAt(thr(), z); }
    // the gauge-face lines of the two inner rails: the through leg's on its diverging side, the
    // diverging leg's on its through side
    [[nodiscard]] std::optional<double> innerT(double z) const {
        const auto x = xAt(thr(), z);
        return x ? std::optional(*x + side * kFace) : std::nullopt;
    }
    [[nodiscard]] std::optional<double> innerD(double z) const {
        const auto x = xAt(div(), z);
        return x ? std::optional(*x - side * kFace) : std::nullopt;
    }
};

// Every turnout whose toe lies on an edge of `part`, once each.
std::vector<Turnout> findTurnouts(const WorldTrack& track, u32 part) {
    const rail::RailSnapshot& s = track.snapshot;
    const rail::Topology& topo = s.topology;
    std::vector<Turnout> found;
    auto upAt = [&](const glm::dvec3& p) { return glm::normalize(rail::enuToEngine(track.anchor.upAt(rail::engineToEnu(p)))); };
    std::map<u32, bool> done;
    for (u32 ei = s.parts[part].firstEdge; ei < s.parts[part].firstEdge + s.parts[part].edgeCount; ++ei)
        for (const rail::EdgeEnd end : {rail::EdgeEnd::Start, rail::EdgeEnd::End}) {
            const rail::PortHandle from = rail::Topology::Builder::port(EdgeHandle(ei), end);
            const auto ways = topo.transitionsFrom(from);
            if (ways.size() != 2) continue;
            std::optional<u32> sw;
            std::array<std::optional<rail::PortHandle>, 2> legPort;
            for (const auto& t : ways)
                for (const rail::SwitchCond& c : topo.conditions(t))
                    if (c.state < 2) sw = c.sw.index(), legPort[c.state] = t.to;
            if (!sw || !legPort[0] || !legPort[1] || done.contains(*sw)) continue;
            done[*sw] = true;
            Turnout T;
            T.sw = *sw, T.legPort = {*legPort[0], *legPort[1]};
            auto legPoint = [&](rail::PortHandle p, double d) {
                const rail::Topology::Port& q = topo.port(p);
                const double len = topo.edge(q.edge).length;
                d = std::min(d, len);
                return track.engineAt({q.edge, q.end == rail::EdgeEnd::Start ? d : len - d});
            };
            T.origin = legPoint(T.legPort[0], 0.0), T.up = upAt(T.origin);
            glm::dvec3 fwd = legPoint(T.legPort[0], 3.0) + legPoint(T.legPort[1], 3.0) - 2.0 * T.origin;
            T.fwd = glm::normalize(fwd - T.up * glm::dot(fwd, T.up));
            // (right = up × fwd, as every other placement: fwd × up mirrors the mesh, its faces
            // wind backwards and the turnout shows its insides, dark)
            T.right = glm::normalize(glm::cross(T.up, T.fwd));
            for (int k = 0; k < 2; ++k) {
                const double len = topo.edge(topo.port(T.legPort[std::size_t(k)]).edge).length;
                for (double d = 0.0; d <= std::min(len, kReach) + 1e-9; d += kStep) {
                    const glm::dvec3 q = legPoint(T.legPort[std::size_t(k)], d) - T.origin;
                    T.legs[std::size_t(k)].xz.push_back({glm::dot(q, T.right), glm::dot(q, T.fwd)});
                    T.legs[std::size_t(k)].y.push_back(glm::dot(q, T.up));
                }
            }
            // the through leg: the one nearer the toe's line 20 m on
            auto offAt = [&](const Leg& l) { const auto x = xAt(l, std::min(20.0, l.xz.back().y)); return x ? std::abs(*x) : 1e9; };
            T.through = offAt(T.legs[0]) <= offAt(T.legs[1]) ? 0 : 1;
            const auto dx = xAt(T.div(), std::min(20.0, T.div().xz.back().y));
            T.side = dx && *dx < 0.0 ? -1.0 : 1.0;
            // the crossing point: where the inner rails' gauge faces meet (the legs one gauge apart),
            // with room for the nose on both legs
            for (const glm::dvec2& p : T.div().xz)
                if (const auto tx = xAt(T.thr(), p.y); tx && std::abs(p.x - *tx) >= kGauge) {
                    if (T.innerT(p.y + kNoseLen) && T.innerD(p.y + kNoseLen) && p.y > kCutBack) T.frogZ = p.y;
                    break;
                }
            // the long bearers: until the legs are kBearerApart apart (or the shorter one ends)
            T.bearerEnd = std::min(T.thr().xz.back().y, T.div().xz.back().y);
            for (const glm::dvec2& p : T.div().xz)
                if (const auto tx = xAt(T.thr(), p.y); tx && std::abs(p.x - *tx) >= kBearerApart) {
                    T.bearerEnd = p.y;
                    break;
                }
            T.bearerEnd = std::min(T.bearerEnd, kBearerMax);
            found.push_back(std::move(T));
        }
    return found;
}

// A plain rail (the track's own profile and colours) along a polyline of head-centre points
// (x, z), at the track's height there (`h`).
template <class H>
void railAlong(MeshMaker& m, const std::vector<glm::dvec2>& pts, H&& h) {
    std::vector<glm::dvec3> c;
    for (const glm::dvec2& p : pts) c.push_back({p.x, h(p.y), p.y});
    track::sweepRail(m, c);
}

// The fixed parts: the point machine at the toe; at a crossing the incoming inner rails to the throat and on from there as the wing rails, each beside the far
// flank of the nose (the through leg's beside the diverging flank, and the other way), and the
// nose's own point machine (노스 전철기). A swing-nose crossing leaves no gap in the set route, so
// no check rails.
StaticMesh turnoutFixed(const Turnout& T) {
    MeshMaker m;
    SubMesh& machine = m.part(rgb(64, 78, 92));
    const f32 sd = f32(T.side);
    const f32 mx = -sd * 1.85f;
    m.box({mx - 0.25f, -0.40f, 0.2f}, {mx + 0.25f, 0.02f, 1.3f}, rgb(64, 78, 92));
    m.box({std::min(mx, mx + sd * 0.3f) - 0.12f, -0.45f, 0.1f}, {std::max(mx, mx + sd * 0.3f) + 0.12f, -0.38f, 1.4f}, rgb(150, 148, 142)); // its base
    m.rod(machine, {mx + sd * 0.25f, -0.2f, 0.7f}, {sd * f32(kFace), -0.2f, 0.7f}, 0.02f, 6);
    // the long bearers, each under both legs, with a pad under every rail on it
    SubMesh& concrete = m.part(rgb(176, 173, 165));
    for (double z = kBearerFirst; z <= T.bearerEnd; z += kBearerPitch) {
        const auto tx = xAt(T.thr(), z), dx = xAt(T.div(), z);
        if (!tx || !dx) break;
        const double lo = std::min(*tx, *dx) - kRailHalf - 0.0725 - kBearerOver, hi = std::max(*tx, *dx) + kRailHalf + 0.0725 + kBearerOver;
        const f32 y = f32(T.h(z)), b0 = kSleeperTop - kSleeperH + y, b1 = kSleeperTop + y;
        m.box8(concrete, {{{f32(lo), b0, f32(z - 0.13)}, {f32(hi), b0, f32(z - 0.13)}, {f32(hi), b1, f32(z - 0.13)}, {f32(lo), b1, f32(z - 0.13)},
                           {f32(lo), b0, f32(z + 0.13)}, {f32(hi), b0, f32(z + 0.13)}, {f32(hi), b1, f32(z + 0.13)}, {f32(lo), b1, f32(z + 0.13)}}});
        // every rail on it fastened as on the plain track (the two inner ones only where they are
        // apart: under the crossing the rails are the turnout's own)
        for (const double c : {*tx - kRailHalf, *tx + kRailHalf, *dx - kRailHalf, *dx + kRailHalf}) track::railFastening(m, c, y, z);
    }
    if (!T.frogZ) return m.take();
    const double P = *T.frogZ, s = T.side, h = 0.5 * kHeadW;
    // (head centres: half a head outward of the gauge face; the through leg's inner rail's
    // outward is +side, the diverging leg's −side)
    auto cT = [&](double z) { return *T.innerT(z) + s * h; };
    auto cD = [&](double z) { return *T.innerD(z) - s * h; };
    std::vector<glm::dvec2> wingT, wingD;
    for (double z = P - kCutBack; z < P - kThroat - 1e-6; z += kStep) wingT.push_back({cT(z), z}), wingD.push_back({cD(z), z});
    wingT.push_back({cT(P - kThroat), P - kThroat}), wingD.push_back({cD(P - kThroat), P - kThroat});
    // past the throat each runs outside the nose's far flank, touching it with the nose thrown
    // that way (kNoseThrow off its middle pose)
    for (double z = P + kTip; z <= P + kWing + 1e-6; z += kStep) {
        wingT.push_back({*T.innerD(z) + s * (kNoseThrow + h), z});
        wingD.push_back({*T.innerT(z) - s * (kNoseThrow + h), z});
    }
    const auto hT = [&](double z) { return T.h(z); };
    railAlong(m, wingT, hT), railAlong(m, wingD, hT);
    const double xp = *T.innerT(P);
    // the nose's point machine outside the through leg, its rod across to the nose's point
    if (const auto tm = xAt(T.thr(), P + 1.0)) {
        const f32 nx = f32(*tm) - sd * 1.85f, z = f32(P + 1.0), y = f32(T.h(P + 1.0));
        m.box({nx - 0.25f, -0.40f + y, z - 0.55f}, {nx + 0.25f, 0.02f + y, z + 0.55f}, rgb(64, 78, 92));
        m.rod(machine, {nx + sd * 0.25f, -0.2f + y, z}, {f32(xp), -0.2f + y, z}, 0.02f, 6);
    }
    return m.take();
}

// A switch blade about its heel (origin), in the closed pose: the track's rail profile, its
// centre half a head inside the stock rail's gauge face (side s), planed down towards the toe
// kBladeLen back (−z): narrow and low there, the full rail at the heel.
StaticMesh bladeMesh(f32 s) {
    MeshMaker m;
    std::vector<glm::dvec3> c;
    std::vector<glm::dvec2> k;
    for (int i = 0; i <= 16; ++i) {
        const double u = double(i) / 16.0; // 0 toe … 1 heel
        const double w = 0.35 + 0.65 * u;
        c.push_back({-s * 0.5 * kHeadW * w, 0.0, -kBladeLen * (1.0 - u)});
        k.push_back({w, 0.8 + 0.2 * u});
    }
    track::sweepRail(m, c, k);
    return m.take();
}

// The swing nose about its heel (origin, the middle of the two inner rails kNoseLen past P) in
// its middle pose: the two inner rails (the track's profile) from the point kTip past P to the
// heel, their gauge faces outward (they overlap near the point, where they join). `pts`: per
// sample (z, through leg's face, diverging leg's face, height), relative to the heel; `side`:
// the diverging side.
StaticMesh noseMesh(const std::vector<std::array<double, 4>>& pts, double side) {
    MeshMaker m;
    const double h = 0.5 * kHeadW;
    for (const auto& [face, dir] : {std::pair{1, side}, std::pair{2, -side}}) {
        std::vector<glm::dvec3> c;
        for (const auto& q : pts) c.push_back({q[std::size_t(face)] + dir * h, q[3], q[0]});
        track::sweepRail(m, c);
    }
    return m.take();
}

} // namespace

std::map<u32, std::vector<RailCut>> turnoutRailCuts(const WorldTrack& track) {
    const rail::RailSnapshot& s = track.snapshot;
    const rail::Topology& topo = s.topology;
    std::map<u32, std::vector<RailCut>> cuts;
    for (u32 p = 0; p < s.parts.size(); ++p)
        for (const Turnout& T : findTurnouts(track, p)) {
            // both legs' own sleepers where the long bearers lie (a little either side)
            for (int k = 0; k < 2; ++k) {
                const auto d1 = alongAt(T.legs[std::size_t(k)], T.bearerEnd);
                const rail::Topology::Port& q = topo.port(T.legPort[std::size_t(k)]);
                const double len = topo.edge(q.edge).length, e = std::min(len, (d1 ? *d1 : T.bearerEnd) + 0.3);
                if (q.end == rail::EdgeEnd::Start) cuts[q.edge.index()].push_back({0, 0.0, e});
                else cuts[q.edge.index()].push_back({0, len - e, len});
            }
            if (!T.frogZ) continue;
            const double P = *T.frogZ;
            // each leg's inner rail from kCutBack before P to the nose's heel; the leg's rail side
            // on its edge: the toe frame's when the edge runs away from the toe, else the other
            for (int k = 0; k < 2; ++k) {
                const Leg& l = T.legs[std::size_t(k)];
                const auto d0 = alongAt(l, P - kCutBack), d1 = alongAt(l, P + kNoseLen);
                if (!d0 || !d1) continue;
                const rail::Topology::Port& q = topo.port(T.legPort[std::size_t(k)]);
                const double len = topo.edge(q.edge).length;
                const bool away = q.end == rail::EdgeEnd::Start;
                const int inner = int(k == T.through ? T.side : -T.side);
                cuts[q.edge.index()].push_back({away ? inner : -inner, away ? *d0 : len - *d1, away ? *d1 : len - *d0});
            }
        }
    return cuts;
}

TurnoutStats addTurnouts(const WorldTrack& track, ObjectLibrary& lib, u32 part, std::vector<ScenePlacement>& out) {
    const rail::RailSnapshot& s = track.snapshot;
    TurnoutStats stats;
    for (const Turnout& T : findTurnouts(track, part)) {
        const glm::dmat3 rot(T.right, T.up, T.fwd);
        const std::string key = std::format("world-turnout/{}", T.sw);
        out.push_back({lib.addProcedural(key, [T] { return turnoutFixed(T); }), T.origin, rot, std::nullopt});
        // the moving parts: an animated object read with `switchposition` (the throw of this
        // switch: 0 its state 0 … 1 its state 1); `divSet` is how far the diverging leg is set
        const std::string divSet = T.through == 0 ? "switchposition" : "(1-switchposition)";
        auto def = std::make_shared<AnimatedDef>();
        auto addPart = [&](const std::string& name, StaticMesh mesh, glm::vec3 pivot, const std::string& angle) {
            AnimatedPart ap;
            ap.states.push_back(lib.addMesh(key + "/" + name, std::make_shared<StaticMesh>(std::move(mesh))));
            ap.position = pivot;
            std::string err;
            ap.rotateFn[1] = Function::compile(angle, &err);
            if (!ap.rotateFn[1]) phx::log::error("turnout {}: cannot compile the throw function '{}': {}", s.switches[T.sw].str(), angle, err);
            def->parts.push_back(std::move(ap));
        };
        // switch blades: each swings about its heel; a turn φ about y moves its toe (kBladeLen
        // back) by −kBladeLen·φ along x, and opening moves it inwards (−b) by kBladeGap. The
        // diverging-side blade is closed while the through leg is set, the other while the
        // diverging one is.
        const f32 sd = f32(T.side);
        for (const f32 b : {-1.0f, 1.0f}) {
            const std::string open = b == sd ? divSet : std::format("(1-{})", divSet);
            addPart(b < 0 ? "blade-l" : "blade-r", bladeMesh(b), {b * f32(kFace), f32(T.h(kBladeLen)), kBladeLen}, std::format("{:.7f}*{}", b * kBladeGap / kBladeLen, open));
        }
        // the swing nose: its point lies against the wing rail of the route set, closing the gap
        // there (the through leg's wing is beside the nose's diverging flank: the point goes to
        // the diverging side while the through leg is set, to the through side while the
        // diverging one is). A turn φ about the heel moves the point (kNoseLen − kTip back) by
        // −(kNoseLen − kTip)·φ.
        if (T.frogZ) {
            const double P = *T.frogZ;
            const double hx = 0.5 * (*T.innerT(P + kNoseLen) + *T.innerD(P + kNoseLen)), hz = P + kNoseLen;
            std::vector<std::array<double, 4>> pts;
            for (double z = P + kTip; z <= hz + 1e-6; z += kStep) {
                // the faces, kept a point's width apart at the point
                double ft = *T.innerT(z), fd = *T.innerD(z);
                if (std::abs(fd - ft) < 0.02) ft = 0.5 * (ft + fd) - T.side * 0.01, fd = ft + T.side * 0.02;
                pts.push_back({z - hz, ft - hx, fd - hx, T.h(z) - T.h(hz)}); // (the gauge faces are the nose's flanks)
            }
            const double reach = kNoseLen - kTip;
            addPart("nose", noseMesh(pts, T.side), {f32(hx), f32(T.h(hz)), f32(hz)}, std::format("{:.7f}*(2*{}-1)", T.side * kNoseThrow / reach, divSet));
        }
        ScenePlacement moving{lib.addAnimated(key + "/moving", std::move(def), f32((T.frogZ ? *T.frogZ : 0.0) + kNoseLen + 5.0)), T.origin, rot, std::nullopt};
        moving.animated = ScenePlacement::Animated{.key = (u64(1) << 63) | T.sw, .sw = T.sw};
        out.push_back(std::move(moving));
        ++stats.switches, stats.frogs += T.frogZ.has_value();
        if (std::getenv("OTS_TURNOUT_DEBUG"))
            phx::log::info("turnout {}: through leg {}, diverging {}, crossing at {} m", s.switches[T.sw].str(), T.through, T.side > 0 ? "right" : "left",
                           T.frogZ ? std::format("{:.1f}", *T.frogZ) : std::string("-"));
    }
    return stats;
}

} // namespace ots::world
