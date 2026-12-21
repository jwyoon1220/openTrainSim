#include "bve/MeshSimplify.hpp"
#include "world/WorldCatenary.hpp"

#include "route/MeshMaker.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <string>

namespace ots::world {

namespace {
constexpr f32 kMastLodDistance = 400.0f; // m: the full lattice nearer, its stand-in beyond
}

using rail::EdgeHandle;

namespace {

constexpr double kStep = 2.5;         // edge samples (m)
constexpr double kReach = 25.0;       // a station supports tracks this far to its side
constexpr double kStagger = 0.2;      // contact wire zigzag (m)
constexpr double kMinSpan = 25.0, kMaxSpan = 60.0, kStraightSpan = 50.0;

struct Station {
    glm::dvec3 p, dir, side, up; // the station's point (on the track that made it), along, right, up
    std::vector<double> offsets; // the tracks it carries, right of p
    int parity = 0;              // stagger of the tracks it carries: + (0) or − (1)
};

struct Support {
    double x;        // along the edge
    int station;     // -1: an edge end (no mast)
};

// The span between two supports: contact wire from stagger zA to zB, the messenger sagging
// between the mast heads, droppers every 5 m (frame: origin on the track at the first support,
// z to the second).
StaticMesh spanMesh(const track::Catenary& c, double length, double zA, double zB) {
    MeshMaker m;
    SubMesh& contact = m.part(rgb(150, 105, 62));
    SubMesh& messenger = m.part(rgb(92, 92, 95));
    const f32 H = f32(c.height), L = f32(length);
    auto x = [&](f32 z) { return f32(zA + (zB - zA) * double(z / L)); };
    auto my = [&](f32 z) {
        const f32 q = 2.0f * z / L - 1.0f;
        return H + f32(c.system) * (0.3f + 0.7f * q * q);
    };
    m.rod(contact, {x(0.0f), H, 0.0f}, {x(L), H, L}, 0.012f, 4);
    const int n = std::max(2, int(std::ceil(length / 5.0)));
    for (int i = 0; i < n; ++i) {
        const f32 z0 = L * f32(i) / f32(n), z1 = L * f32(i + 1) / f32(n);
        m.rod(messenger, {x(z0), my(z0), z0}, {x(z1), my(z1), z1}, 0.01f, 4);
    }
    for (f32 z = 5.0f; z < L - 2.5f; z += 5.0f) m.rod(messenger, {x(z), H, z}, {x(z), my(z), z}, 0.006f, 4);
    return m.take();
}

} // namespace

CatenaryStats addCatenary(const WorldTrack& track, ObjectLibrary& lib, u32 part, std::vector<ScenePlacement>& out) {
    const rail::RailSnapshot& s = track.snapshot;
    track::Catenary cat;
    cat.on = true;
    CatenaryStats stats;
    auto upAt = [&](const glm::dvec3& p) { return glm::normalize(rail::enuToEngine(track.anchor.upAt(rail::engineToEnu(p)))); };

    // the electrified edges, longest first
    std::vector<u32> edges;
    for (u32 e = s.parts[part].firstEdge; e < s.parts[part].firstEdge + s.parts[part].edgeCount; ++e)
        if (!s.attributes[e].electrification.empty()) edges.push_back(e);
    std::ranges::sort(edges, [&](u32 a, u32 b) { return s.topology.edge(EdgeHandle(a)).length > s.topology.edge(EdgeHandle(b)).length; });

    std::vector<Station> stations;
    for (const u32 ei : edges) {
        const EdgeHandle e(ei);
        const double len = s.topology.edge(e).length;
        if (len < 1.0) continue;
        const rail::Alignment& al = s.alignment(e);
        const int n = std::max(1, int(std::ceil(len / kStep)));
        std::vector<glm::dvec3> pts(static_cast<std::size_t>(n) + 1);
        for (int i = 0; i <= n; ++i) pts[std::size_t(i)] = track.engineAt({e, len * i / n});
        auto xAt = [&](int i) { return len * i / n; };
        auto dirAt = [&](int i) {
            const glm::dvec3 d = pts[std::size_t(std::min(i + 1, n))] - pts[std::size_t(std::max(i - 1, 0))];
            const glm::dvec3 up = upAt(pts[std::size_t(i)]);
            return glm::normalize(d - up * glm::dot(d, up));
        };
        // where the stations made so far cut this edge
        std::vector<Support> sup{{0.0, -1}, {len, -1}};
        for (std::size_t si = 0; si < stations.size(); ++si) {
            const Station& st = stations[si];
            if (glm::length(st.p - pts.front()) > len + 2.0 * kReach && glm::length(st.p - pts.back()) > len + 2.0 * kReach) continue;
            for (int i = 0; i < n; ++i) {
                const double d0 = glm::dot(pts[std::size_t(i)] - st.p, st.dir), d1 = glm::dot(pts[std::size_t(i) + 1] - st.p, st.dir);
                if ((d0 > 0.0) == (d1 > 0.0) || std::abs(d1 - d0) < 1e-9) continue;
                const double f = d0 / (d0 - d1);
                const glm::dvec3 q = pts[std::size_t(i)] + (pts[std::size_t(i) + 1] - pts[std::size_t(i)]) * f;
                const double lateral = glm::dot(q - st.p, st.side);
                if (std::abs(lateral) > kReach || std::abs(glm::dot(q - st.p, st.up)) > 3.0 || std::abs(glm::dot(dirAt(i), st.dir)) < std::cos(0.52)) continue;
                const double x = xAt(i) + (xAt(i + 1) - xAt(i)) * f;
                if (x < 3.0 || x > len - 3.0) break; // (at a node: the edge meeting there takes it)
                sup.push_back({x, int(si)});
                stations[si].offsets.push_back(lateral);
                break;
            }
        }
        std::ranges::sort(sup, {}, &Support::x);
        // new stations where the supports stand further apart than the curve allows
        std::vector<Support> added;
        for (std::size_t k = 0; k + 1 < sup.size(); ++k) {
            const double a = sup[k].x, b = sup[k + 1].x;
            double kMax = 0.0;
            for (double x = a; x <= b; x += 5.0) kMax = std::max(kMax, std::abs(al.at(x).curvature));
            const double span = kMax > 1e-6 ? std::clamp(std::sqrt(2.4 / kMax), kMinSpan, kMaxSpan) : kStraightSpan;
            const int extra = int(std::ceil((b - a) / span)) - 1;
            for (int j = 1; j <= extra; ++j) {
                const double x = a + (b - a) * j / (extra + 1);
                const int i = std::clamp(int(std::round(x / len * n)), 0, n);
                Station st;
                st.p = track.engineAt({e, x}), st.up = upAt(st.p), st.dir = dirAt(i), st.side = glm::normalize(glm::cross(st.dir, st.up));
                st.offsets.push_back(0.0);
                stations.push_back(st);
                added.push_back({x, int(stations.size() - 1)});
            }
        }
        sup.insert(sup.end(), added.begin(), added.end());
        std::ranges::sort(sup, {}, &Support::x);
        // the stagger: alternating along the edge at the masts, the centre at the edge's ends
        std::vector<double> zig(sup.size(), 0.0);
        int count = 0;
        for (std::size_t k = 0; k < sup.size(); ++k)
            if (sup[k].station >= 0) {
                const int parity = count++ % 2;
                zig[k] = parity == 0 ? kStagger : -kStagger;
                if (stations[std::size_t(sup[k].station)].offsets.size() == 1) stations[std::size_t(sup[k].station)].parity = parity;
            }
        // the spans
        for (std::size_t k = 0; k + 1 < sup.size(); ++k) {
            const glm::dvec3 a = track.engineAt({e, sup[k].x}), b = track.engineAt({e, sup[k + 1].x});
            const double length = std::round(glm::length(b - a) / 0.05) * 0.05;
            if (length < 0.5) continue;
            const glm::dvec3 fwd = glm::normalize(b - a), up0 = upAt(a);
            const glm::dvec3 right = glm::normalize(glm::cross(up0, fwd)), up = glm::cross(fwd, right);
            const double zA = zig[k], zB = zig[k + 1];
            const ObjectId id = lib.addProcedural(std::format("world-span/{:.2f}/{:+.1f}/{:+.1f}", length, zA, zB),
                                                  [cat, length, zA, zB] { return spanMesh(cat, length, zA, zB); });
            out.push_back({id, a, glm::dmat3(right, up, fwd), std::nullopt});
            ++stats.spans;
        }
    }
    // every track of the partition (electrified or not), sampled: the masts keep clear of them
    struct Sampled {
        std::vector<glm::dvec3> pts;
        glm::dvec3 lo{1e300}, hi{-1e300};
    };
    std::vector<Sampled> all;
    for (u32 ei = s.parts[part].firstEdge; ei < s.parts[part].firstEdge + s.parts[part].edgeCount; ++ei) {
        const double len = s.topology.edge(EdgeHandle(ei)).length;
        const int n = std::max(1, int(std::ceil(len / kStep)));
        Sampled sm;
        for (int i = 0; i <= n; ++i) {
            const glm::dvec3 q = track.engineAt({EdgeHandle(ei), len * i / n});
            sm.pts.push_back(q), sm.lo = glm::min(sm.lo, q), sm.hi = glm::max(sm.hi, q);
        }
        all.push_back(std::move(sm));
    }
    // the masts
    for (const Station& st : stations) {
        std::vector<double> offsets;
        for (const double o : st.offsets) offsets.push_back(std::round(o * 10.0) / 10.0);
        std::ranges::sort(offsets);
        offsets.erase(std::unique(offsets.begin(), offsets.end(), [](double a, double b) { return std::abs(a - b) < 1.0; }), offsets.end());
        // where the other tracks cross the mast's line (within 30 m to the side, at any angle)
        std::vector<double> obstacles;
        for (const Sampled& sm : all) {
            if (glm::any(glm::lessThan(st.p + 40.0, sm.lo)) || glm::any(glm::greaterThan(st.p - 40.0, sm.hi))) continue;
            for (std::size_t i = 0; i + 1 < sm.pts.size(); ++i) {
                const double d0 = glm::dot(sm.pts[i] - st.p, st.dir), d1 = glm::dot(sm.pts[i + 1] - st.p, st.dir);
                if ((d0 > 0.0) == (d1 > 0.0) || std::abs(d1 - d0) < 1e-9) continue;
                const glm::dvec3 q = sm.pts[i] + (sm.pts[i + 1] - sm.pts[i]) * (d0 / (d0 - d1));
                const double lateral = glm::dot(q - st.p, st.side);
                if (std::abs(lateral) > 30.0 || std::abs(glm::dot(q - st.p, st.up)) > 4.0) continue;
                if (std::ranges::none_of(offsets, [&](double o) { return std::abs(o - lateral) < 1.0; })) obstacles.push_back(std::round(lateral * 2.0) / 2.0);
            }
        }
        std::ranges::sort(obstacles);
        obstacles.erase(std::unique(obstacles.begin(), obstacles.end()), obstacles.end());
        // (only those near enough to matter shape the mast)
        std::erase_if(obstacles, [&](double o) { return o < offsets.front() - 9.0 || o > offsets.back() + 9.0; });
        std::string key = std::format("world-mast/{}", st.parity);
        for (const double o : offsets) key += std::format("/{:.1f}", o);
        if (!obstacles.empty()) key += "/x";
        for (const double o : obstacles) key += std::format("/{:.1f}", o);
        if (!obstacles.empty()) ++stats.moved;
        auto intrudes = [&](const std::vector<double>& masts) {
            return std::ranges::any_of(masts, [&](double x) {
                return std::ranges::any_of(obstacles, [&](double o) { return std::abs(o - x) < 2.5; }) || std::ranges::any_of(offsets, [&](double o) { return std::abs(o - x) < 2.5; });
            });
        };
        stats.intrudingBefore += intrudes(track::mastPositions(offsets));
        stats.intrudingAfter += intrudes(track::mastPositions(offsets, obstacles));
        const double phase = st.parity == 0 ? 0.0 : cat.span;
        const ObjectId id = lib.addProcedural(key, [offsets, cat, phase, obstacles] { return track::buildMast(offsets, cat, phase, obstacles); });
        // far away a stand-in of 4 % of its triangles (a lattice mast is thousands; the far view
        // kept a thousand of them resident: most of the geometry heap)
        if (lib[id].lod == kNoObject) {
            lib[id].lod = lib.addProcedural(key + "/far", [offsets, cat, phase, obstacles] { return simplifiedMesh(track::buildMast(offsets, cat, phase, obstacles), 0.04f); });
            lib[id].lodDistance = kMastLodDistance;
        }
        out.push_back({id, st.p, glm::dmat3(st.side, st.up, st.dir), std::nullopt});
        ++stats.masts;
    }
    return stats;
}

} // namespace ots::world
