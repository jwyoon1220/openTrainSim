#include "world/WorldScene.hpp"

#include "phx/core/Log.hpp"
#include "route/NativeRoute.hpp"
#include "route/ScreenDoors.hpp"
#include "world/WorldCatenary.hpp"
#include "world/WorldTurnouts.hpp"
#include "world/WorldTerrain.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <cstdlib>
#include <set>
#include <map>

namespace ots::world {

using rail::EdgeHandle;

namespace {
constexpr double kPiece = 25.0;          // track piece length (m), as native route blocks
constexpr double kPlatformPiece = 10.0;  // platform piece (m)
constexpr double kPlatformEdge = 1.7;    // track centre to platform edge (m)
constexpr double kPlatformHeight = 1.15, kPlatformWidth = 4.0;
constexpr double kPlatformLampEvery = 20.0, kPlatformLampFirst = 6.0; // lamp posts (m)
constexpr double kSignalSide = -2.8;     // signals on the left of the way they face (m)
constexpr double kShuntSide = -1.9;      // shunting signals (dwarfs) closer in
constexpr double kKmPostSide = -2.5; // 거리표: left of growing chainage (m from the track centre)
} // namespace

WorldScene::WorldScene(const WorldTrack& track, ObjectLibrary& lib) : track_(track), lib_(lib), registry_(lib) {
    const rail::RailSnapshot& s = track.snapshot;
    // every partition's bounds from its edges' ends and middles (the skeleton: always resident)
    parts_.resize(s.parts.size());
    for (u32 p = 0; p < s.parts.size(); ++p) {
        std::vector<glm::dvec3> pts;
        for (u32 e = s.parts[p].firstEdge; e < s.parts[p].firstEdge + s.parts[p].edgeCount; ++e) {
            const double len = s.topology.edge(EdgeHandle(e)).length;
            for (const double f : {0.0, 0.5, 1.0}) pts.push_back(track.engineAt({EdgeHandle(e), len * f}));
        }
        if (pts.empty()) continue;
        glm::dvec3 c(0.0);
        for (const glm::dvec3& q : pts) c += q;
        c /= double(pts.size());
        double r = 0.0;
        for (const glm::dvec3& q : pts) r = std::max(r, glm::length(q - c));
        parts_[p].centre = c, parts_[p].radius = r;
    }
    for (int a = 0; a <= 4; ++a)
        signalHeads_[std::size_t(a)] = lib.addProcedural(std::format("world-signal-{}", a), [a] { return nativeSignalMesh(a); });
    for (int a = 0; a < 2; ++a) shuntHeads_[std::size_t(a)] = lib.addProcedural(std::format("world-shunt-signal-{}", a), [a] { return nativeShuntSignalMesh(a == 1); });
    shunt_.resize(s.signals.size());
    for (u32 i = 0; i < s.signals.size(); ++i) shunt_[i] = s.signals[i].kind == "shunt";
}

std::size_t WorldScene::loadedParts() const { return std::size_t(std::ranges::count_if(parts_, &Partition::loaded)); }

void WorldScene::update(const glm::dvec3& camera, double load, double drop) {
    for (u32 p = 0; p < parts_.size(); ++p) {
        Partition& part = parts_[p];
        const double d = glm::length(part.centre - camera) - part.radius;
        if (!part.loaded && d < load) build(p), part.loaded = true;
        else if (part.loaded && d > drop) part.loaded = false, part.placements.clear(), part.placements.shrink_to_fit();
    }
}

void WorldScene::setTerrain(const WorldTerrain* terrain) {
    terrain_ = terrain;
    for (u32 p = 0; p < parts_.size(); ++p)
        if (parts_[p].loaded) build(p);
}

void WorldScene::build(u32 p) {
    const rail::RailSnapshot& s = track_.snapshot;
    std::vector<ScenePlacement>& out = parts_[p].placements;
    out.clear();
    ++parts_[p].version;
    if (terrain_) terrain_->addTiles(p, out); // the ground first
    // the frame of the track at an edge position: on the rail, horizontal forward, local up
    auto frame = [&](EdgeHandle e, double at, bool forward) {
        const double len = s.topology.edge(e).length;
        const glm::dvec3 pos = track_.engineAt({e, at});
        const glm::dvec3 a = track_.engineAt({e, std::max(0.0, at - 0.5)}), b = track_.engineAt({e, std::min(len, at + 0.5)});
        const glm::dvec3 up = glm::normalize(rail::enuToEngine(track_.anchor.upAt(rail::engineToEnu(pos))));
        glm::dvec3 z = (b - a) * (forward ? 1.0 : -1.0);
        z = glm::normalize(z - up * glm::dot(z, up));
        return std::pair{pos, glm::dmat3(glm::cross(up, z), up, z)};
    };
    const double gauge = 1.435;
    for (u32 ei = s.parts[p].firstEdge; ei < s.parts[p].firstEdge + s.parts[p].edgeCount; ++ei) {
        const EdgeHandle e(ei);
        const double len = s.topology.edge(e).length;
        const rail::Alignment& al = s.alignment(e);
        const u16 g = s.attributes[ei].gauges[0];
        // track: straight pieces laid along chords of the alignment, as long as its curve lets them
        // be (1 cm sag at most: 25 m on a straight, ≈ 9 m at R 1000, 5 m below R 300), tilted along
        // the grade and rolled by the cant. A surveyed line's curvature changes all the time; this way every piece of one
        // length is the same mesh, instanced everywhere (a few meshes for a whole railway).
        const double gaugeM = g ? g / 1000.0 : gauge;
        for (double a = 0.0; a < len - 1e-3;) {
            const double k = std::abs(al.at(a).curvature);
            double l = 25.0;
            for (const double c : {25.0, 20.0, 15.0, 10.0, 5.0})
                if (k * c * c / 8.0 <= 0.01) {
                    l = c;
                    break;
                } else l = 5.0;
            if (len - a < l + 2.0) l = std::round((len - a) * 2.0) / 2.0; // the rest (half-metre steps)
            if (l < 0.5) break;
            const glm::dvec3 p0 = track_.engineAt({e, a}), p1 = track_.engineAt({e, std::min(len, a + l)});
            const glm::dvec3 up = glm::normalize(rail::enuToEngine(track_.anchor.upAt(rail::engineToEnu(p0))));
            const glm::dvec3 fwd = glm::normalize(p1 - p0);
            glm::dvec3 right = glm::normalize(glm::cross(up, fwd)), upT = glm::cross(fwd, right);
            // cant: the piece rolls about its centre line, the outer rail up (+: the left one)
            if (const double cant = al.at(std::min(len, a + 0.5 * l)).cant; std::abs(cant) > 1e-4) {
                const double roll = std::asin(std::clamp(cant / 1.5, -0.2, 0.2)), c = std::cos(roll), sn = std::sin(roll);
                const glm::dvec3 r2 = right * c - upT * sn, u2 = upT * c + right * sn;
                right = r2, upT = u2;
            }
            track::BlockSpec spec;
            spec.start = 0.0, spec.length = glm::length(p1 - p0), spec.gauge = gaugeM, spec.ground = false;
            spec.length = std::round(spec.length * 100.0) / 100.0;
            spec.strands.push_back({});
            out.push_back({registry_.get(spec), p0, glm::dmat3(right, upT, fwd), std::nullopt});
            a += l;
        }
    }
    // the turnouts' blades, point machines, frogs and check rails (world/WorldTurnouts)
    if (const TurnoutStats ts = addTurnouts(track_, lib_, p, out); ts.switches > 0 && std::getenv("OTS_WORLD_DEBUG"))
        phx::log::info("world part {}: {} turnouts, {} with a frog", s.parts[p].id.str(), ts.switches, ts.frogs);
    // the overhead contact line over the electrified edges (world/WorldCatenary)
    if (const CatenaryStats c = addCatenary(track_, lib_, p, out); c.moved > 0 && std::getenv("OTS_WORLD_DEBUG"))
        phx::log::info("world part {}: {} masts, {} keeping clear of other tracks; within 2.5 m of a track: {} → {}", s.parts[p].id.str(), c.masts, c.moved,
                       c.intrudingBefore, c.intrudingAfter);
    // platforms beside their edges
    for (u32 pi = 0; pi < s.platforms.size(); ++pi) {
        const rail::PlatformDef& pf = s.platforms[pi];
        if (pf.part != p) continue;
        const double len = s.topology.edge(pf.edge).length;
        const int side = pf.side < 0 ? -1 : 1;
        const ObjectId piece = lib_.addProcedural(std::format("world-platform-{}", side), [side] { return nativePlatformPiece(side, kPlatformHeight, kPlatformWidth, false); });
        for (double a = std::max(0.0, pf.from); a < std::min(len, pf.to) - 1e-6; a += kPlatformPiece) {
            const auto [pos, rot] = frame(pf.edge, a, true);
            out.push_back({piece, pos + rot[0] * (side * kPlatformEdge), rot, std::nullopt});
            if (!pf.screenDoors) continue;
            // screen doors: the fixed frame, and the leaves the renderer slides with the doors' opening
            out.push_back({psd::frameObject(lib_, side, kPlatformHeight), pos + rot[0] * (side * kPlatformEdge), rot, std::nullopt});
            for (const double c : psd::kDoorways) {
                const auto [lp, lr] = frame(pf.edge, std::min(len, a + c), true);
                for (const int dir : {-1, 1}) {
                    ScenePlacement leaf{psd::leafObject(lib_, side, kPlatformHeight, dir), lp + lr[0] * (side * kPlatformEdge), lr, std::nullopt};
                    leaf.door = ScenePlacement::DoorLeaf{pi, f32(dir)};
                    out.push_back(leaf);
                }
            }
        }
        // lamp posts down the platform's middle, every 20 m, their arms over the platform edge
        const ObjectId lamp = lib_.addProcedural(std::format("world-platform-lamp-{}", side), [side] { return nativePlatformLamp(side); });
        for (double a = std::max(0.0, pf.from) + kPlatformLampFirst; a < std::min(len, pf.to) - 5.0; a += kPlatformLampEvery) {
            const auto [pos, rot] = frame(pf.edge, a, true);
            ScenePlacement lp{lamp, pos + rot[0] * (side * (kPlatformEdge + 0.5 * kPlatformWidth)) + rot[1] * kPlatformHeight, rot, std::nullopt};
            lp.lamp = glm::dvec3(-side * kPlatformLampArm, kPlatformLampHeight - 0.2, 0.0); // under the head
            out.push_back(lp);
        }
    }
    // 거리표 along the line references of its edges: km posts and metre posts (every 200 m) on the
    // left of growing chainage; on a double line (both tracks with one chainage) once
    std::vector<std::pair<double, glm::dvec3>> posts; // (chainage, where) placed in this part
    for (u32 r = 0; r < s.lrs.size(); ++r) {
        const rail::LRSReference& ref = s.lrs.reference(r);
        const double unit = ref.unit == "m" ? 0.001 : 1.0;
        for (const rail::LRSInterval& iv : ref.intervals) {
            if (s.edgePart[iv.edge.index()] != p || iv.c1 == iv.c0) continue;
            const double k0 = iv.c0 * unit, k1 = iv.c1 * unit;
            for (const KmPost& kp : kmPostsBetween(k0, k1)) {
                const double at = iv.lo + (kp.km - k0) / (k1 - k0) * (iv.hi - iv.lo);
                const auto [pos, rot] = frame(iv.edge, at, k1 > k0);
                const glm::dvec3 where = pos + rot[0] * kKmPostSide;
                if (std::ranges::any_of(posts, [&](const auto& q) { return std::abs(q.first - kp.km) < 1e-6 && glm::length(q.second - where) < 30.0; })) continue;
                posts.emplace_back(kp.km, where);
                out.push_back({kmPostObject(lib_, kp), where, rot, std::nullopt});
            }
        }
    }
    // signal heads, facing the trains they are for, on the left of their way
    for (u32 i = 0; i < s.signals.size(); ++i) {
        const rail::SignalDef& sg = s.signals[i];
        if (s.edgePart[sg.at.edge.index()] != p) continue;
        const auto [pos, rot] = frame(sg.at.edge, sg.at.offset, sg.facing == rail::Direction::Forward);
        out.push_back({signalObject(i, 0), pos + rot[0] * (shunt_[i] ? kShuntSide : kSignalSide), rot, i});
        if (!sg.track.empty() && !shunt_[i]) // 선번호표지 under the head
            out.push_back({lib_.addProcedural("world-track-number/" + sg.track, [t = sg.track] { return nativeTrackNumberMesh(t); }), pos + rot[0] * kSignalSide, rot, std::nullopt});
    }
    // signs (표지): beside the track on the left of their way, as the signals; the buffer stop on it
    for (const rail::SignDef& sg : s.signs) {
        if (s.edgePart[sg.at.edge.index()] != p) continue;
        const auto [pos, rot] = frame(sg.at.edge, sg.at.offset, sg.facing == rail::Direction::Forward);
        const ObjectId id = lib_.addProcedural(std::format("world-sign-{}{}", sg.kind, sg.text.empty() ? std::string() : "-" + sg.text), [k = sg.kind, t = sg.text] { return nativeSignMesh(k, t); });
        const double side = sg.kind == "buffer" ? 0.0 : sg.kind == "stop" ? kShuntSide : kSignalSide;
        out.push_back({id, pos + rot[0] * side, rot, std::nullopt});
    }
    if (static const bool debug = std::getenv("OTS_WORLD_DEBUG") != nullptr; debug) {
        std::map<std::string, std::pair<std::size_t, std::set<ObjectId>>> kinds; // placements, distinct objects
        for (const ScenePlacement& q : out) {
            const std::string path = lib_[q.object].path.string();
            auto& k = kinds[path.substr(0, std::min(path.find_first_of("0123456789_-/"), std::size_t(24)))];
            ++k.first, k.second.insert(q.object);
        }
        std::string line;
        for (const auto& [name, k] : kinds) line += std::format(" {}: {} ({} distinct)", name, k.first, k.second.size());
        phx::log::info("world part {}:{}", s.parts[p].id.str(), line);
    }
}

} // namespace ots::world
