#include "world/WorldTurnouts.hpp"

#include "phx/core/Log.hpp"
#include "route/MeshMaker.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <map>
#include <optional>

namespace ots::world {

using rail::EdgeHandle;

namespace {

constexpr double kGauge = 1.435, kFace = 0.7175; // gauge, gauge face from the centre line
constexpr double kStep = 0.5, kReach = 80.0;    // leg samples, how far along they are looked at

struct Leg {
    std::vector<glm::dvec2> xz; // (right, forward) in the toe's frame
};

// x of a leg at forward distance z (its samples run forward): linear between them.
std::optional<double> xAt(const Leg& l, double z) {
    for (std::size_t i = 0; i + 1 < l.xz.size(); ++i) {
        const glm::dvec2 a = l.xz[i], b = l.xz[i + 1];
        if ((a.y <= z && b.y >= z) && b.y - a.y > 1e-9) return a.x + (b.x - a.x) * (z - a.y) / (b.y - a.y);
    }
    return std::nullopt;
}

// A prism along z from z0 to z1: x from xa0..xa1 at z0 to xb0..xb1 at z1, y lo..hi.
void bar(MeshMaker& m, SubMesh& p, f32 z0, f32 xa0, f32 xa1, f32 z1, f32 xb0, f32 xb1, f32 lo, f32 hi) {
    m.box8(p, {{{xa0, lo, z0}, {xa1, lo, z0}, {xa1, hi, z0}, {xa0, hi, z0}, {xb0, lo, z1}, {xb1, lo, z1}, {xb1, hi, z1}, {xb0, hi, z1}}});
}

StaticMesh turnoutMesh(const Leg& thr, const Leg& div, double side, bool reverse, std::optional<double> frogZ) {
    MeshMaker m;
    SubMesh& steel = m.part(rgb(112, 104, 96));
    SubMesh& dark = m.part(rgb(58, 56, 54));
    SubMesh& machine = m.part(rgb(64, 78, 92));
    const f32 sd = f32(side);
    // switch blades: tapered rails along the gauge face of each stock rail, 0.01 m at the toe to
    // 0.07 m at the heel; the one closed against its stock rail leads the way set (normal: the
    // through leg, its blade on the diverging side; reverse: the other)
    const f32 bladeLen = 9.0f;
    for (const f32 s : {-1.0f, 1.0f}) {
        const bool closed = reverse ? s != sd : s == sd;
        const f32 gap = closed ? 0.0f : 0.12f;
        const f32 face = s * (f32(kFace) - gap);
        // (x grows inward from the stock rail's face: −s)
        bar(m, steel, 0.0f, std::min(face, face - s * 0.01f), std::max(face, face - s * 0.01f), bladeLen, std::min(face - s * 0.07f, face), std::max(face - s * 0.07f, face),
            -0.15f, -0.005f);
    }
    // point machine (전철기) beside the toe, the side away from the diverging leg, and its rod
    const f32 mx = -sd * 1.85f;
    m.box({std::min(mx - 0.25f, mx + 0.25f), -0.40f, 0.2f}, {std::max(mx - 0.25f, mx + 0.25f), 0.02f, 1.3f}, rgb(64, 78, 92));
    m.box({std::min(mx, mx + sd * 0.3f) - 0.12f, -0.45f, 0.1f}, {std::max(mx, mx + sd * 0.3f) + 0.12f, -0.38f, 1.4f}, rgb(150, 148, 142)); // its base
    m.rod(machine, {mx + sd * 0.25f, -0.2f, 0.7f}, {sd * f32(kFace), -0.2f, 0.7f}, 0.02f, 6);
    m.rod(machine, {-sd * f32(kFace), -0.2f, 0.7f}, {sd * f32(kFace), -0.2f, 0.7f}, 0.018f, 6); // stretcher between the blades
    if (!frogZ) return m.take();
    // the frog: the nose between the two inner rails from the crossing point on (3 m), the dark
    // crossing block under it, and the check rails on the outer rails opposite (5 m)
    const double zf = *frogZ;
    const auto t0 = xAt(thr, zf), d0 = xAt(div, zf), t1 = xAt(thr, zf + 3.0), d1 = xAt(div, zf + 3.0);
    if (!t0 || !d0) return m.take();
    const double xp = *t0 + side * kFace; // where the inner rails cross
    if (t1 && d1) {
        const double ia = *t1 + side * kFace, ib = *d1 - side * kFace; // the inner rails 3 m on
        bar(m, steel, f32(zf), f32(xp - 0.01), f32(xp + 0.01), f32(zf + 3.0), f32(std::min(ia, ib) + 0.02), f32(std::max(ia, ib) - 0.02), -0.15f, -0.003f);
        bar(m, dark, f32(zf - 1.5), f32(xp - 0.35), f32(xp + 0.35), f32(zf + 3.5), f32(std::min(ia, ib) - 0.35), f32(std::max(ia, ib) + 0.35), -0.18f, -0.12f);
    }
    for (const auto& [leg, sgn] : {std::pair<const Leg*, double>{&thr, -side}, std::pair<const Leg*, double>{&div, side}}) {
        const auto a = xAt(*leg, zf - 2.5), b = xAt(*leg, zf + 2.5);
        if (!a || !b) continue;
        // the check rail: 45 mm flangeway inside the outer rail's gauge face
        const double fa = *a + sgn * (kFace - 0.045), fb = *b + sgn * (kFace - 0.045);
        bar(m, steel, f32(zf - 2.5), f32(std::min(fa, fa - sgn * 0.06)), f32(std::max(fa, fa - sgn * 0.06)), f32(zf + 2.5), f32(std::min(fb, fb - sgn * 0.06)),
            f32(std::max(fb, fb - sgn * 0.06)), -0.16f, 0.01f);
    }
    return m.take();
}

} // namespace

TurnoutStats addTurnouts(const WorldTrack& track, ObjectLibrary& lib, u32 part, std::vector<ScenePlacement>& out) {
    const rail::RailSnapshot& s = track.snapshot;
    const rail::Topology& topo = s.topology;
    TurnoutStats stats;
    auto upAt = [&](const glm::dvec3& p) { return glm::normalize(rail::enuToEngine(track.anchor.upAt(rail::engineToEnu(p)))); };
    // each switch once: from the port its facing transitions leave by (two ways, by its state)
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
            // the legs from the node, sampled
            auto legPoint = [&](rail::PortHandle p, double d) {
                const rail::Topology::Port& q = topo.port(p);
                const double len = topo.edge(q.edge).length;
                d = std::min(d, len);
                return track.engineAt({q.edge, q.end == rail::EdgeEnd::Start ? d : len - d});
            };
            const glm::dvec3 o = legPoint(*legPort[0], 0.0), up = upAt(o);
            glm::dvec3 fwd = legPoint(*legPort[0], 3.0) + legPoint(*legPort[1], 3.0) - 2.0 * o;
            fwd = glm::normalize(fwd - up * glm::dot(fwd, up));
            const glm::dvec3 right = glm::normalize(glm::cross(fwd, up));
            std::array<Leg, 2> legs;
            for (int k = 0; k < 2; ++k) {
                const double len = topo.edge(topo.port(*legPort[std::size_t(k)]).edge).length;
                for (double d = 0.0; d <= std::min(len, kReach) + 1e-9; d += kStep) {
                    const glm::dvec3 q = legPoint(*legPort[std::size_t(k)], d) - o;
                    legs[std::size_t(k)].xz.push_back({glm::dot(q, right), glm::dot(q, fwd)});
                }
            }
            // the through leg: the one nearer the toe's line 20 m on
            auto offAt = [&](const Leg& l) { const auto x = xAt(l, std::min(20.0, l.xz.back().y)); return x ? std::abs(*x) : 1e9; };
            const int t = offAt(legs[0]) <= offAt(legs[1]) ? 0 : 1;
            const Leg &thr = legs[std::size_t(t)], &div = legs[std::size_t(1 - t)];
            const auto dx = xAt(div, std::min(20.0, div.xz.back().y));
            const double side = dx && *dx < 0.0 ? -1.0 : 1.0;
            // the crossing: where the legs' centres are one gauge apart
            std::optional<double> frogZ;
            for (const glm::dvec2& p : div.xz)
                if (const auto tx = xAt(thr, p.y); tx && std::abs(p.x - *tx) >= kGauge) {
                    frogZ = p.y;
                    break;
                }
            const bool reverse = int(track.switches[*sw]) != t; // (the state picks a leg: the diverging one is reverse)
            const ObjectId id = lib.addProcedural(std::format("world-turnout/{}/{}", *sw, reverse ? 1 : 0), [thr, div, side, reverse, frogZ] { return turnoutMesh(thr, div, side, reverse, frogZ); });
            out.push_back({id, o, glm::dmat3(right, up, fwd), std::nullopt});
            ++stats.switches, stats.frogs += frogZ.has_value();
            if (std::getenv("OTS_TURNOUT_DEBUG"))
                phx::log::info("turnout {}: through leg {}, diverging {}, frog at {} m, 20 m on the legs {:.2f} / {:.2f} m apart", s.switches[*sw].str(), t, side > 0 ? "right" : "left",
                               frogZ ? std::format("{:.1f}", *frogZ) : std::string("-"), offAt(thr), offAt(div));
        }
    return stats;
}

} // namespace ots::world
