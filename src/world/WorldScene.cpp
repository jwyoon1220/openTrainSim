#include "world/WorldScene.hpp"

#include "route/NativeRoute.hpp"

#include <algorithm>
#include <cmath>
#include <format>

namespace ots::world {

using rail::EdgeHandle;

namespace {
constexpr double kPiece = 25.0;          // track piece length (m), as native route blocks
constexpr double kPlatformPiece = 10.0;  // platform piece (m)
constexpr double kPlatformEdge = 1.7;    // track centre to platform edge (m)
constexpr double kPlatformHeight = 1.15, kPlatformWidth = 4.0;
constexpr double kSignalSide = -2.8;     // signals on the left of the way they face (m)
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

void WorldScene::build(u32 p) {
    const rail::RailSnapshot& s = track_.snapshot;
    std::vector<ScenePlacement>& out = parts_[p].placements;
    out.clear();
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
        // track: pieces of one arc and one grade each (the alignment's turn and rise over them)
        for (double a = 0.0; a < len - 1e-6; a += kPiece) {
            const double l = std::min(kPiece, len - a);
            const rail::AlignmentPoint q0 = al.at(a), q1 = al.at(a + l);
            track::BlockSpec spec;
            spec.start = 0.0, spec.length = l, spec.gauge = g ? g / 1000.0 : gauge, spec.ground = false;
            spec.k = std::remainder(q1.azimuth - q0.azimuth, 2.0 * 3.14159265358979323846) / l;
            spec.k0 = q0.curvature, spec.k1 = q1.curvature;
            spec.pitch = (q1.height - q0.height) / l;
            spec.cant0 = q0.curvature >= 0.0 ? q0.cant : -q0.cant, spec.cant1 = q1.curvature >= 0.0 ? q1.cant : -q1.cant;
            spec.strands.push_back({});
            const auto [pos, rot] = frame(e, a, true);
            out.push_back({registry_.get(spec), pos, rot, std::nullopt});
        }
    }
    // platforms beside their edges
    for (const rail::PlatformDef& pf : s.platforms) {
        if (pf.part != p) continue;
        const double len = s.topology.edge(pf.edge).length;
        const int side = pf.side < 0 ? -1 : 1;
        const ObjectId piece = lib_.addProcedural(std::format("world-platform-{}", side), [side] { return nativePlatformPiece(side, kPlatformHeight, kPlatformWidth, false); });
        for (double a = std::max(0.0, pf.from); a < std::min(len, pf.to) - 1e-6; a += kPlatformPiece) {
            const auto [pos, rot] = frame(pf.edge, a, true);
            out.push_back({piece, pos + rot[0] * (side * kPlatformEdge), rot, std::nullopt});
        }
    }
    // signal heads, facing the trains they are for, on the left of their way
    for (u32 i = 0; i < s.signals.size(); ++i) {
        const rail::SignalDef& sg = s.signals[i];
        if (s.edgePart[sg.at.edge.index()] != p) continue;
        const auto [pos, rot] = frame(sg.at.edge, sg.at.offset, sg.facing == rail::Direction::Forward);
        out.push_back({signalHeads_[0], pos + rot[0] * kSignalSide, rot, i});
    }
}

} // namespace ots::world
