// ots_world_export: a surveyed line → a detailed infrastructure package of the railway world
// (docs/world-export.md, docs/world-compile.md "상세 파일").
//
//   ots_world_export <survey.json> <macro package dir> --out <package dir> --package <id>
//                    [--line <line id>] [--reference main] [--geoid 25.0] [--zone 350]
//
// From what ots_survey and ots_osm_import already made:
//   • survey.json: which OpenStreetMap ways are the surveyed tracks (the reference and the
//     others), the OSM file; <output>.terrain.json: the reference's chainage and rail height
//     every 500 m (anchors);
//   • the macro package: the facilities (stations, yards) and links (sections) with their
//     addresses and UUIDs.
// It writes one detailed part per facility on the line and per link between two of them:
//   topology   OSM ways split where tracks meet (switches: toe, normal, reverse; crossings)
//              and where the parts meet (ports, connected in connections.json)
//   geometry   in each part's own transverse Mercator plane: every node gets one tangent (a
//              switch's legs leave along its toe), every edge follows its OSM centre line with
//              short circular arcs (pure pursuit) and ends on a biarc that meets the next node's
//              position and tangent exactly; the vertical profile is the surveyed rail height
//              (+ the geoid's height: ellipsoidal) in 25 m grades
//   platforms  OSM platform outlines beside the tracks
//   signals    automatic block signals every 1.2 km on the running lines (by their direction)
//   attributes gauge, 25 kV AC, ATS, the OSM speed limit of each way
//   references the line's chainage (km from its last facility)
#include "phx/core/Log.hpp"
#include "rail/Alignment.hpp"
#include "rail/Frame.hpp"
#include "route/DesignRules.hpp"
#include "util/JSON.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <numbers>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

using namespace ots;
namespace fs = std::filesystem;
using glm::dvec2;
constexpr double kPi = std::numbers::pi;
constexpr double kDeg = kPi / 180.0;

// ---------------------------------------------------------------- input

struct OsmWay {
    long long id = 0;
    std::map<std::string, std::string> tags;
    std::vector<long long> nodes;
};
struct Osm {
    std::map<long long, OsmWay> ways;
    std::unordered_map<long long, dvec2> node; // lat, lon
};

std::optional<Osm> loadOsm(const fs::path& file) {
    const auto j = JSON::parseFile(file);
    if (!j) return phx::log::error("{}: {}", file.string(), j.error()), std::nullopt;
    Osm o;
    for (const JSON& e : (*j)["elements"].items()) {
        if (e.str("type") != "way") continue;
        OsmWay w;
        w.id = static_cast<long long>(e.num("id", 0.0));
        for (const auto& [k, v] : e["tags"].members()) w.tags[k] = v.isString() ? v.string() : std::format("{:g}", v.number());
        const auto& g = e["geometry"].items();
        const auto& n = e["nodes"].items();
        if (n.size() != g.size() || n.size() < 2) continue;
        for (std::size_t i = 0; i < n.size(); ++i) {
            const long long id = static_cast<long long>(n[i].number());
            w.nodes.push_back(id);
            o.node[id] = {g[i].num("lat", 0.0), g[i].num("lon", 0.0)};
        }
        o.ways[w.id] = std::move(w);
    }
    return o;
}

std::vector<long long> idsOf(const JSON& list) {
    std::vector<long long> out;
    for (const JSON& v : list.items()) out.push_back(static_cast<long long>(v.number()));
    return out;
}

// ---------------------------------------------------------------- the reference: chainage and height

// The reference track's centre line (a chain of ways) in a plane around the line's middle, and
// the surveyed route position t and rail height along it (the terrain anchors).
struct Reference {
    rail::TransverseMercator map{0.0, 0.0};
    std::vector<dvec2> p;  // plane (x east, y north)
    std::vector<double> u; // arc length
    std::vector<double> anchorU, anchorT, anchorH;

    [[nodiscard]] dvec2 project(dvec2 ll) const {
        const glm::dvec2 q = map.forward(ll.x, ll.y);
        return {q.x, q.y};
    }
    [[nodiscard]] dvec2 latLon(dvec2 xy) const {
        const rail::Geodetic g = map.inverse(xy);
        return {g.lat, g.lon};
    }
    // arc length of the nearest point and the side distance (+ left of the line's direction)
    [[nodiscard]] std::pair<double, double> nearest(dvec2 q) const {
        double best = 1e18, bu = 0.0, side = 0.0;
        for (std::size_t i = 0; i + 1 < p.size(); ++i) {
            const dvec2 a = p[i], d = p[i + 1] - p[i];
            const double l2 = glm::dot(d, d);
            if (l2 < 1e-12) continue;
            const double k = std::clamp(glm::dot(q - a, d) / l2, 0.0, 1.0);
            const dvec2 f = a + d * k;
            const double dist = glm::length(q - f);
            if (dist < best) best = dist, bu = u[i] + k * (u[i + 1] - u[i]), side = d.x * (q.y - a.y) - d.y * (q.x - a.x) > 0.0 ? dist : -dist;
        }
        return {bu, side};
    }
    [[nodiscard]] static double interp(const std::vector<double>& xs, const std::vector<double>& ys, double x) {
        if (x <= xs.front()) return ys.front() + (x - xs.front()) * (ys[1] - ys[0]) / std::max(1e-9, xs[1] - xs[0]);
        if (x >= xs.back()) return ys.back() + (x - xs.back()) * (ys.back() - ys[ys.size() - 2]) / std::max(1e-9, xs.back() - xs[xs.size() - 2]);
        const std::size_t i = std::size_t(std::upper_bound(xs.begin(), xs.end(), x) - xs.begin()) - 1;
        return ys[i] + (x - xs[i]) / (xs[i + 1] - xs[i]) * (ys[i + 1] - ys[i]);
    }
    [[nodiscard]] dvec2 pointAtU(double x) const {
        x = std::clamp(x, 0.0, u.back());
        const std::size_t i = std::min(p.size() - 2, std::size_t(std::upper_bound(u.begin(), u.end(), x) - u.begin()) - 1);
        return p[i] + (p[i + 1] - p[i]) * ((x - u[i]) / std::max(1e-9, u[i + 1] - u[i]));
    }
    [[nodiscard]] double tOf(dvec2 ll) const { return interp(anchorU, anchorT, nearest(project(ll)).first); }
    [[nodiscard]] double heightAtT(double t) const { return interp(anchorT, anchorH, t); }
};

std::optional<Reference> makeReference(const Osm& osm, const std::vector<long long>& ways, const JSON& anchors) {
    // chain the ways end to end
    std::map<long long, std::vector<long long>> at;
    for (const long long w : ways) {
        const auto it = osm.ways.find(w);
        if (it == osm.ways.end()) return phx::log::error("reference way {} is not in the OSM file", w), std::nullopt;
        at[it->second.nodes.front()].push_back(w), at[it->second.nodes.back()].push_back(w);
    }
    long long startNode = 0;
    for (const auto& [n, ws] : at)
        if (ws.size() == 1) startNode = n;
    std::vector<long long> chain;
    std::set<long long> used;
    long long node = startNode;
    while (true) {
        long long next = 0;
        for (const long long w : at[node])
            if (!used.contains(w)) next = w;
        if (!next) break;
        used.insert(next);
        const OsmWay& w = osm.ways.at(next);
        const bool fwd = w.nodes.front() == node;
        for (std::size_t i = 0; i < w.nodes.size(); ++i) {
            const long long id = fwd ? w.nodes[i] : w.nodes[w.nodes.size() - 1 - i];
            if (chain.empty() || chain.back() != id) chain.push_back(id);
        }
        node = fwd ? w.nodes.back() : w.nodes.front();
    }
    if (used.size() != ways.size()) return phx::log::error("the reference ways do not form one chain ({} of {})", used.size(), ways.size()), std::nullopt;
    Reference r;
    const dvec2 mid = osm.node.at(chain[chain.size() / 2]);
    r.map = rail::TransverseMercator(mid.x, mid.y, 1.0);
    for (const long long id : chain) {
        const dvec2 q = r.project(osm.node.at(id));
        if (!r.p.empty() && glm::length(q - r.p.back()) < 1e-6) continue;
        r.u.push_back(r.p.empty() ? 0.0 : r.u.back() + glm::length(q - r.p.back()));
        r.p.push_back(q);
    }
    for (const JSON& a : anchors.items()) {
        r.anchorU.push_back(r.nearest(r.project({a.num("lat", 0.0), a.num("lon", 0.0)})).first);
        r.anchorT.push_back(a.num("track", 0.0));
        r.anchorH.push_back(a.num("elevation", 0.0));
    }
    if (r.anchorU.size() < 2) return phx::log::error("the terrain file needs anchors"), std::nullopt;
    if (r.anchorU.back() < r.anchorU.front()) { // the chain runs against the route: turn it round
        std::ranges::reverse(r.p);
        const double total = r.u.back();
        std::ranges::reverse(r.u);
        for (double& x : r.u) x = total - x;
        for (double& x : r.anchorU) x = total - x;
    }
    for (std::size_t i = 1; i < r.anchorU.size(); ++i)
        if (r.anchorU[i] <= r.anchorU[i - 1]) r.anchorU[i] = r.anchorU[i - 1] + 1e-3; // monotonic
    return r;
}

// ---------------------------------------------------------------- cant

// The applied cant along the line by chainage (KR C-14020 3.4, route/DesignRules): from the
// reference's curvature (its centre line smoothed over ±60 m, measured over 60 m chords) and the
// line's design speed, the design cant (10 mm steps, none up to 20 mm, at most 160 mm on
// ballast, the excess cant of a train at half the speed ≤ 110 mm). There are no transition
// curves, so the cant runs out on the straight at 0.6 m a millimetre (3.4 (4) ②): each curve's
// cant reaches out before and after it at that rate. Signed: + where the line, run towards
// growing chainage, curves right (its left rail high).
struct CantProfile {
    double t0 = 0.0, step = 10.0;
    std::vector<double> mm;
    [[nodiscard]] double at(double t) const {
        if (mm.empty()) return 0.0;
        const double x = std::clamp((t - t0) / step, 0.0, double(mm.size() - 1));
        const std::size_t i = std::min(mm.size() - 2, std::size_t(x));
        return mm[i] + (mm[i + 1] - mm[i]) * (x - double(i));
    }
};

CantProfile makeCant(const Reference& ref, double speed) {
    CantProfile c;
    const double total = ref.u.back(), step = 10.0;
    const int n = int(total / step) + 1;
    const std::size_t count = static_cast<std::size_t>(n);
    std::vector<dvec2> raw(count), smooth(count);
    for (int i = 0; i < n; ++i) raw[std::size_t(i)] = ref.pointAtU(i * step);
    constexpr int kSmooth = 6; // ±60 m
    for (int i = 0; i < n; ++i) {
        dvec2 s(0.0);
        int m = 0;
        for (int j = std::max(0, i - kSmooth); j <= std::min(n - 1, i + kSmooth); ++j) s += raw[std::size_t(j)], ++m;
        smooth[std::size_t(i)] = s / double(m);
    }
    // chainage of each sample (the reference's u runs with the chainage: makeReference turned it)
    std::vector<double> t(count), target(count, 0.0);
    for (int i = 0; i < n; ++i) t[std::size_t(i)] = Reference::interp(ref.anchorU, ref.anchorT, i * step);
    constexpr int kChord = 3; // ±30 m
    for (int i = kChord; i + kChord < n; ++i) {
        const dvec2 a = smooth[std::size_t(i - kChord)], b = smooth[std::size_t(i)], d = smooth[std::size_t(i + kChord)];
        const double ab = glm::length(b - a), bd = glm::length(d - b), ad = glm::length(d - a);
        if (ab * bd * ad < 1e-9) continue;
        const double ccw = 2.0 * ((b.x - a.x) * (d.y - a.y) - (b.y - a.y) * (d.x - a.x)) / (ab * bd * ad); // + turning left
        const double right = -ccw;
        if (std::abs(right) < 1e-6) continue;
        target[std::size_t(i)] = std::copysign(rules::designCant(1.0 / std::abs(right), speed, rules::Bed::Ballast), right);
    }
    // run-outs: each sign's envelope falls off at 1 mm per 0.6 m both ways
    const double fall = step / rules::cantRampLength(1.0);
    std::vector<double> pos(count), neg(count);
    for (int i = 0; i < n; ++i) pos[std::size_t(i)] = std::max(0.0, target[std::size_t(i)]), neg[std::size_t(i)] = std::max(0.0, -target[std::size_t(i)]);
    for (std::vector<double>* v : {&pos, &neg}) {
        for (int i = 1; i < n; ++i) (*v)[std::size_t(i)] = std::max((*v)[std::size_t(i)], (*v)[std::size_t(i - 1)] - fall);
        for (int i = n - 2; i >= 0; --i) (*v)[std::size_t(i)] = std::max((*v)[std::size_t(i)], (*v)[std::size_t(i + 1)] - fall);
    }
    // by chainage on an even grid
    c.t0 = std::min(t.front(), t.back()), c.step = step;
    const double t1 = std::max(t.front(), t.back());
    const bool rising = t.back() >= t.front();
    for (double x = c.t0; x <= t1 + step; x += step) {
        const double u = Reference::interp(ref.anchorT, ref.anchorU, x);
        const double f = std::clamp(u / step, 0.0, double(n - 1));
        const std::size_t i = std::min(std::size_t(n - 2), std::size_t(f));
        auto lerp = [&](const std::vector<double>& v) { return v[i] + (v[i + 1] - v[i]) * (f - double(i)); };
        const double value = lerp(pos) - lerp(neg);
        c.mm.push_back(rising ? value : -value);
    }
    return c;
}

// ---------------------------------------------------------------- the track graph

struct Segment {
    std::vector<long long> nodes; // OSM node ids (and cut nodes: negative)
    int track = -1;               // index into the track names, -1: a crossover
    long long way = 0;
    double maxSpeed = 0.0;
};

double speedOf(const OsmWay& w) {
    const auto it = w.tags.find("maxspeed");
    if (it == w.tags.end()) return 0.0;
    return std::atof(it->second.c_str());
}

// ---------------------------------------------------------------- plane geometry

double azimuthOf(dvec2 d) { return std::atan2(d.x, d.y); } // clockwise from north
dvec2 dirOf(double az) { return {std::sin(az), std::cos(az)}; }
double wrap(double a) {
    while (a > kPi) a -= 2 * kPi;
    while (a < -kPi) a += 2 * kPi;
    return a;
}

struct Element {
    double length = 0.0, curvature = 0.0; // + right
};

// From (p, az) along a circular arc through q, its start tangent az: the curvature and length.
Element arcTo(dvec2 p, double az, dvec2 q) {
    const dvec2 c = q - p;
    const double len = glm::length(c);
    if (len < 1e-9) return {0.0, 0.0};
    const double beta = wrap(azimuthOf(c) - az); // half the turn (azimuth, + right)
    if (std::abs(beta) < 1e-9) return {len, 0.0};
    const double k = 2.0 * std::sin(beta) / len;
    return {2.0 * beta / k, k};
}

void advance(dvec2& p, double& az, const Element& e) {
    if (std::abs(e.curvature) < 1e-12) {
        p += dirOf(az) * e.length;
        return;
    }
    const double turn = e.curvature * e.length;
    const double chord = 2.0 * std::sin(0.5 * turn) / e.curvature;
    p += dirOf(az + 0.5 * turn) * chord;
    az += turn;
}

// The biarc from (p0, a0) to (p1, a1) (both tangents along the travel): two arcs meeting with
// one tangent, the equal-length-tangents solution.
std::vector<Element> biarc(dvec2 p0, double a0, dvec2 p1, double a1) {
    const dvec2 t0 = dirOf(a0), t1 = dirOf(a1), v = p1 - p0;
    const dvec2 t = t0 + t1;
    const double denom = 2.0 * (1.0 - glm::dot(t0, t1));
    double d;
    if (denom < 1e-10) d = glm::dot(v, v) / std::max(1e-9, 4.0 * glm::dot(v, t1));
    else d = (-glm::dot(v, t) + std::sqrt(glm::dot(v, t) * glm::dot(v, t) + denom * glm::dot(v, v))) / denom;
    const dvec2 joint = 0.5 * (p0 + t0 * d + p1 - t1 * d);
    std::vector<Element> out;
    const Element e1 = arcTo(p0, a0, joint);
    dvec2 p = p0;
    double az = a0;
    if (e1.length > 1e-6) out.push_back(e1), advance(p, az, e1);
    const Element e2 = arcTo(p, az, p1);
    if (e2.length > 1e-6) out.push_back(e2);
    return out;
}

// A centre line (plane points) followed from (p0, a0) to (p1, a1): circular arcs of 5 m with the
// line's own curvature, corrected by how far off the line and how askew the track runs (critically
// damped over ~25 m), then a biarc onto the end.
std::vector<Element> follow(const std::vector<dvec2>& raw, dvec2 p0, double a0, dvec2 p1, double a1, int smoothHalf = 8) {
    // the OSM line resampled every 5 m and smoothed (±40 m, triangular weights, the ends kept):
    // its vertices are a metre or so off here and there, which a follower would turn into wobbles
    std::vector<dvec2> line;
    {
        std::vector<double> c{0.0};
        for (std::size_t i = 1; i < raw.size(); ++i) c.push_back(c.back() + glm::length(raw[i] - raw[i - 1]));
        const double total = c.back();
        const int n = std::max(2, int(std::ceil(total / 5.0)) + 1);
        std::vector<dvec2> even(static_cast<std::size_t>(n));
        for (int i = 0; i < n; ++i) {
            const double s = total * i / (n - 1);
            const std::size_t k = std::min(raw.size() - 2, std::size_t(std::upper_bound(c.begin(), c.end(), s) - c.begin()) - 1);
            even[std::size_t(i)] = raw[k] + (raw[k + 1] - raw[k]) * ((s - c[k]) / std::max(1e-9, c[k + 1] - c[k]));
        }
        line = even;
        const int half = smoothHalf; // (8: ±40 m)
        for (int i = 1; i + 1 < n; ++i) {
            const int w = std::min({half, i, n - 1 - i}); // narrower towards the ends
            dvec2 sum(0.0);
            double wsum = 0.0;
            for (int j = -w; j <= w; ++j) {
                const double wt = double(w + 1 - std::abs(j));
                sum += even[std::size_t(i + j)] * wt, wsum += wt;
            }
            line[std::size_t(i)] = sum / wsum;
        }
    }
    std::vector<double> cum{0.0};
    for (std::size_t i = 1; i < line.size(); ++i) cum.push_back(cum.back() + glm::length(line[i] - line[i - 1]));
    const double total = cum.back();
    const double tail = std::clamp(0.3 * total, 25.0, 120.0);
    if (total < 2.0 * tail + 20.0) return biarc(p0, a0, p1, a1);
    const double look = std::clamp(0.25 * total, 20.0, 80.0);
    auto pointAt = [&](double s) {
        s = std::clamp(s, 0.0, total);
        const std::size_t i = std::min(line.size() - 2, std::size_t(std::upper_bound(cum.begin(), cum.end(), s) - cum.begin()) - 1);
        const double k = (s - cum[i]) / std::max(1e-9, cum[i + 1] - cum[i]);
        return line[i] + (line[i + 1] - line[i]) * k;
    };
    // the line's own curvature (+ right) and azimuth along it, every 5 m (its points are 5 m apart)
    const std::size_t m = line.size();
    std::vector<double> lineK(m, 0.0), lineAz(m, 0.0);
    for (std::size_t i = 0; i < m; ++i) {
        const std::size_t a = i >= 2 ? i - 2 : 0, c = std::min(m - 1, i + 2);
        lineAz[i] = azimuthOf(line[std::min(m - 1, i + 1)] - line[i > 0 ? i - 1 : 0]);
        if (c - a < 2) continue;
        const dvec2 A = line[a], B = line[i], C = line[c];
        const double ab = glm::length(B - A), bc = glm::length(C - B), ac = glm::length(C - A);
        if (ab * bc * ac > 1e-9) lineK[i] = -2.0 * ((B.x - A.x) * (C.y - A.y) - (B.y - A.y) * (C.x - A.x)) / (ab * bc * ac);
    }
    { // the curvature smoothed (σ 15 m): the OSM line's small kinks are not curves to follow
        std::vector<double> sk(m);
        for (std::size_t i = 0; i < m; ++i) {
            double sum = 0.0, ws = 0.0;
            for (int j = -8; j <= 8; ++j) {
                const std::size_t q = std::size_t(std::clamp(int(i) + j, 0, int(m) - 1));
                const double x = j * 5.0 / 15.0, w = std::exp(-0.5 * x * x);
                sum += lineK[q] * w, ws += w;
            }
            sk[i] = sum / ws;
        }
        lineK = sk;
    }
    auto sampleAt = [&](const std::vector<double>& v, double sv) {
        const double x = std::clamp(sv / 5.0, 0.0, double(m - 1));
        const std::size_t i = std::min(m - 2, std::size_t(x));
        return v[i] + (v[i + 1] - v[i]) * (x - double(i));
    };
    auto azAt = [&](double sv) {
        const double x = std::clamp(sv / 5.0, 0.0, double(m - 1));
        const std::size_t i = std::min(m - 2, std::size_t(x));
        return lineAz[i] + wrap(lineAz[i + 1] - lineAz[i]) * (x - double(i));
    };
    (void)look;
    // following: the line's curvature, and feedback on how far off it and how askew the track runs
    // (critically damped over ~25 m: it settles on the line without overshooting)
    constexpr double kP = 1.0 / (25.0 * 25.0), kD = 2.0 / 25.0;
    std::vector<Element> out;
    dvec2 p = p0;
    double az = a0, s = 0.0;
    while (s < total - tail) {
        // where we are along the line: search a little around the last place
        double best = 1e18, bs = s;
        for (double q = std::max(0.0, s - 10.0); q <= std::min(total, s + 15.0); q += 0.5)
            if (const double d = glm::length(pointAt(q) - p); d < best) best = d, bs = q;
        s = bs;
        if (s >= total - tail) break;
        const double la = azAt(s);
        const dvec2 tng = dirOf(la), v = p - pointAt(s);
        const double left = tng.x * v.y - tng.y * v.x; // + when the track is left of the line (east x, north y)
        Element e{5.0, sampleAt(lineK, s) + kP * left + kD * wrap(la - az)};
        // curvature in steps of 1e-6 /m (R 1 000 000 m): runs of equal steps become one element,
        // and the position advances by exactly what is written
        e.curvature = std::round(e.curvature / 1e-6) * 1e-6;
        advance(p, az, e);
        if (!out.empty() && out.back().curvature == e.curvature && out.back().length < 500.0) out.back().length += e.length;
        else out.push_back(e);
        s += 5.0;
    }
    for (const Element& e : biarc(p, az, p1, a1)) out.push_back(e);
    return out;
}

// The worst rate of change of curvature (1/m²) between neighbouring elements, over the mean of
// their lengths (an element's curvature taken at its middle).
double worstCurvatureRate(const std::vector<Element>& els) {
    double worst = 0.0;
    for (std::size_t i = 1; i < els.size(); ++i)
        worst = std::max(worst, std::abs(els[i].curvature - els[i - 1].curvature) / std::max(1.0, 0.5 * (els[i].length + els[i - 1].length)));
    return worst;
}

// Faired once: the curvature resampled every 2.5 m and smoothed (Gaussian, σ), so
// it changes gradually as along a transition curve instead of jumping between the pursuit's arcs.
// The smoothing moves the end a little; two smooth corrections (half and full sine waves of
// curvature, zero and level at both ends) and the length of the last piece are solved (Newton) to land
// exactly on (p1, a1) again. None if that does not converge.
std::size_t fairFailures = 0; // fair() kept the pursuit's elements

std::optional<std::vector<Element>> fairOnce(const std::vector<Element>& els, dvec2 p0, double a0, dvec2 p1, double a1, std::optional<double> kA, std::optional<double> kB,
                                             double sigma) {
    double total = 0.0;
    for (const Element& e : els) total += e.length;
    constexpr double step = 2.5;
    if (total < 5.0) return std::nullopt;
    const bool shortEdge = total < 40.0;
    std::vector<double> k;
    {
        std::size_t i = 0;
        double into = 0.0;
        for (double s = 0.5 * step; s < total; s += step) {
            while (i + 1 < els.size() && s > into + els[i].length) into += els[i].length, ++i;
            k.push_back(els[i].curvature);
        }
    }
    const int n = int(k.size()), half = int(std::ceil(2.5 * sigma / step));
    std::vector<double> sm(k.size());
    for (int i = 0; i < n; ++i) { // (past the ends: the end's curvature carried on)
        double sum = 0.0, ws = 0.0;
        for (int j = -half; j <= half; ++j) {
            const double x = j * step / sigma, wt = std::exp(-0.5 * x * x);
            sum += k[std::size_t(std::clamp(i + j, 0, n - 1))] * wt, ws += wt;
        }
        sm[std::size_t(i)] = sum / ws;
    }
    // the curvature asked for at the ends (the edges meeting there carry on with it), blended in
    // over ~15 m
    if (shortEdge) { // between switches: the curvature runs straight from one end's to the other's
        double turn = 0.0;
        for (const Element& e : els) turn += e.curvature * e.length;
        const double mean = turn / total, ka = kA.value_or(mean), kb = kB.value_or(mean);
        for (int i = 0; i < n; ++i) {
            const double x = n > 1 ? double(i) / (n - 1) : 0.5;
            sm[std::size_t(i)] = ka + (kb - ka) * x;
        }
        kA.reset(), kB.reset();
    }
    const double front = sm.front(), back = sm.back();
    for (int i = 0; i < n; ++i) {
        const double s = (i + 0.5) * step, r = n * step - s;
        if (kA) sm[std::size_t(i)] += (*kA - front) * std::exp(-(s - 0.5 * step) / 15.0);
        if (kB) sm[std::size_t(i)] += (*kB - back) * std::exp(-(r - 0.5 * step) / 15.0);
    }
    const double T = n * step;
    auto bump = [](double x) { const double s = std::sin(3.14159265358979 * x); return s * s; }; // 0 with no slope at both ends
    auto run = [&](const glm::dvec3& q, std::vector<Element>* out) { // q: amplitudes and the last piece's length
        dvec2 p = p0;
        double az = a0;
        for (int i = 0; i < n; ++i) {
            const double s = (i + 0.5) * step, x = s / T;
            Element e{i + 1 < n ? step : std::max(0.1, q.z), sm[std::size_t(i)] + bump(x) * (q.x + q.y * std::cos(3.14159265358979 * x))};
            advance(p, az, e);
            if (out) {
                if (!out->empty() && out->back().curvature == e.curvature) out->back().length += e.length;
                else out->push_back(e);
            }
        }
        return glm::dvec3(p - p1, wrap(az - a1));
    };
    glm::dvec3 q(0.0, 0.0, total - (n - 1) * step);
    for (int it = 0; it < 12; ++it) {
        const glm::dvec3 r = run(q, nullptr);
        if (glm::length(glm::dvec2(r)) < 1e-7 && std::abs(r.z) < 1e-9) break;
        glm::dmat3 J;
        for (int c = 0; c < 3; ++c) {
            glm::dvec3 dq(0.0);
            dq[c] = c < 2 ? 1e-7 : 1e-4;
            J[c] = (run(q + dq, nullptr) - r) / dq[c];
        }
        if (std::abs(glm::determinant(J)) < 1e-30) return std::nullopt;
        q -= glm::inverse(J) * r;
    }
    const glm::dvec3 r = run(q, nullptr);
    if (glm::length(glm::dvec2(r)) > 1e-5 || std::abs(r.z) > 1e-7 || q.z < 0.1 || q.z > 3.0 * step) return std::nullopt;
    std::vector<Element> out;
    run(q, &out);
    return out;
}

// Points along elements every 2 m (at most) from (p, az).
std::vector<dvec2> traceElements(const std::vector<Element>& v, dvec2 p, double az) {
    std::vector<dvec2> pts{p};
    for (const Element& e : v)
        for (double s = 0.0; s < e.length;) {
            const double d = std::min(2.0, e.length - s);
            advance(p, az, {d, e.curvature});
            pts.push_back(p), s += d;
        }
    return pts;
}

// How far a's points are from b's (the worst nearest distance; both run the same way).
double offsetFrom(const std::vector<dvec2>& a, const std::vector<dvec2>& b) {
    double worst = 0.0;
    std::size_t j = 0;
    for (const dvec2& p : a) {
        double best = 1e18;
        const std::size_t lo = j > 40 ? j - 40 : 0, hi = std::min(b.size() - 1, j + 80);
        for (std::size_t q = lo; q < hi; ++q) { // (to the segment q → q+1)
            const dvec2 d = b[q + 1] - b[q];
            const double l2 = glm::dot(d, d), u = l2 > 1e-12 ? std::clamp(glm::dot(p - b[q], d) / l2, 0.0, 1.0) : 0.0;
            if (const double dist = glm::length(p - (b[q] + d * u)); dist < best) best = dist, j = q;
        }
        worst = std::max(worst, best);
    }
    return worst;
}

constexpr double kFairShift = 0.5; // m the fairing may move the track off the pursuit's line

// The fairing tried from the smoothest down: σ 12 m then 6 m, with the ends' curvature asked for
// then without; the first whose track stays within 0.5 m of the pursuit's. Else the pursuit's.
std::vector<Element> fair(const std::vector<Element>& els, dvec2 p0, double a0, dvec2 p1, double a1, std::optional<double> kA = std::nullopt,
                          std::optional<double> kB = std::nullopt, double maxShift = kFairShift) {
    const std::vector<dvec2> base = traceElements(els, p0, a0);
    for (const double sigma : {12.0, 6.0})
        for (const bool ends : {true, false}) {
            if (!ends && !kA && !kB) continue;
            const auto r = fairOnce(els, p0, a0, p1, a1, ends ? kA : std::nullopt, ends ? kB : std::nullopt, sigma);
            if (r && offsetFrom(traceElements(*r, p0, a0), base) <= maxShift) return *r;
        }
    double total = 0.0;
    for (const Element& e : els) total += e.length;
    if (total >= 5.0) ++fairFailures;
    return els;
}

// ---------------------------------------------------------------- output helpers

std::string q(const std::string& s) { return "\"" + s + "\""; }
std::string num(double v, int digits = 4) {
    std::string s = std::format("{:.{}f}", v, digits);
    while (s.find('.') != std::string::npos && (s.back() == '0' || s.back() == '.')) {
        const bool dot = s.back() == '.';
        s.pop_back();
        if (dot) break;
    }
    return s == "-0" ? "0" : s;
}
bool writeFile(const fs::path& file, const std::string& text) {
    std::error_code ec;
    fs::create_directories(file.parent_path(), ec);
    std::ofstream f(file, std::ios::binary);
    f << text;
    return bool(f);
}

struct MacroFacility {
    std::string id, uuid;
    dvec2 ll;
    double t = 0.0, side = 0.0;
};
struct MacroLink {
    std::string id, uuid, a, b;
};

// A part of the package: a facility (a zone around it) or a link between two (a section).
struct Part {
    std::string id, uuid;
    bool section = false;
    double lo = 0.0, hi = 0.0; // route positions it owns [lo, hi)
    dvec2 origin;              // lat, lon
};

int usage() {
    std::fprintf(stderr, "usage: ots_world_export <survey.json> <macro package dir> --out <dir> --package <id> [--line <line id>] [--reference main] "
                         "[--geoid 25.0] [--zone 350] [--yard-width 600] [--no-cant] [--neutral-every 25000] [--track-spacing 4.0] [--exclude <facility,…>]\n");
    return 2;
}

} // namespace

int main(int argc, char** argv) {
    std::vector<std::string> pos;
    std::string out, package, lineId = "kr.national.line.gyeongbu", refId = "main";
    double geoid = 25.0, zone = 350.0, yardWidth = 600.0, neutralEvery = 25000.0, trackSpacing = 4.0;
    bool withCant = true;
    std::set<std::string> exclude; // --exclude a,b: facilities joined only by tracks not surveyed (left to the macro)
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto value = [&] { return i + 1 < argc ? std::string(argv[++i]) : std::string(); };
        if (a == "--out") out = value();
        else if (a == "--package") package = value();
        else if (a == "--line") lineId = value();
        else if (a == "--reference") refId = value();
        else if (a == "--geoid") geoid = std::atof(value().c_str());
        else if (a == "--zone") zone = std::atof(value().c_str());
        else if (a == "--yard-width") yardWidth = std::atof(value().c_str());
        else if (a == "--no-cant") withCant = false;
        else if (a == "--neutral-every") neutralEvery = std::atof(value().c_str());
        else if (a == "--track-spacing") trackSpacing = std::atof(value().c_str());
        else if (a == "--exclude") {
            std::string v = value();
            for (std::size_t p0 = 0; p0 <= v.size();) {
                const std::size_t p1 = std::min(v.find(',', p0), v.size());
                if (p1 > p0) exclude.insert(v.substr(p0, p1 - p0));
                p0 = p1 + 1;
            }
        }
        else pos.push_back(a);
    }
    if (pos.size() != 2 || out.empty() || package.empty()) return usage();
    const fs::path surveyFile = pos[0], macroDir = pos[1], outDir = out, dir = surveyFile.parent_path();
    const auto cfg = JSON::parseFile(surveyFile);
    if (!cfg) return phx::log::error("{}", cfg.error()), 1;
    const auto osm = loadOsm(dir / cfg->str("osm", "osm.json"));
    if (!osm) return 1;
    const auto terrain = JSON::parseFile(dir / (cfg->str("output") + ".terrain.json"));
    if (!terrain) return phx::log::error("{}.terrain.json: {} (run ots_survey first)", cfg->str("output"), terrain.error()), 1;
    const auto macro = JSON::parseFile(macroDir / "macro.json");
    const auto macroManifest = JSON::parseFile(macroDir / "manifest.json");
    if (!macro || !macroManifest) return phx::log::error("{}: no macro package", macroDir.string()), 1;

    // ---- tracks: the reference, the other surveyed tracks, the crossovers between them
    std::vector<std::string> trackNames{(*cfg)["reference"].str("name", "reference")};
    std::vector<std::vector<long long>> trackWays{idsOf((*cfg)["reference"]["ways"])};
    std::vector<bool> trackScreenDoors{(*cfg)["reference"].flag("screenDoors", false)}; // its platforms have screen doors
    for (const JSON& t : (*cfg)["tracks"].items())
        trackNames.push_back(t.str("name")), trackWays.push_back(idsOf(t["ways"])), trackScreenDoors.push_back(t.flag("screenDoors", false));
    const auto ref = makeReference(*osm, trackWays[0], (*terrain)["anchors"]);
    if (!ref) return 1;
    const double routeLength = ref->anchorT.back();
    const double designSpeed = cfg->num("lineSpeed", 120.0);
    const CantProfile cantRef = withCant ? makeCant(*ref, designSpeed) : CantProfile{};

    std::vector<Segment> segs;
    std::map<long long, int> wayTrack;
    for (std::size_t t = 0; t < trackWays.size(); ++t)
        for (const long long w : trackWays[t])
            if (osm->ways.contains(w) && !wayTrack.contains(w)) wayTrack[w] = int(t);
    std::set<long long> trackNodes;
    for (const auto& [w, t] : wayTrack)
        for (const long long n : osm->ways.at(w).nodes) trackNodes.insert(n);
    for (const auto& [id, w] : osm->ways) { // crossovers joining two surveyed tracks
        const auto svc = w.tags.find("service"), rw = w.tags.find("railway");
        if (wayTrack.contains(id) || svc == w.tags.end() || svc->second != "crossover" || rw == w.tags.end() || rw->second != "rail") continue;
        if (trackNodes.contains(w.nodes.front()) && trackNodes.contains(w.nodes.back())) wayTrack[id] = -1;
    }
    // sidings, yard tracks and spurs joined to those (repeatedly: a yard's ladders and fans), within
    // --yard-width of the reference: the yards and the stations' loops (-2: no chainage, no signals)
    std::size_t sidings = 0;
    if (yardWidth > 0.0) {
        for (const auto& [w, t] : wayTrack)
            for (const long long n : osm->ways.at(w).nodes) trackNodes.insert(n);
        auto inside = [&](const OsmWay& w) {
            for (const long long n : w.nodes) {
                const auto [u, side] = ref->nearest(ref->project(osm->node.at(n)));
                const double t = Reference::interp(ref->anchorU, ref->anchorT, u);
                if (std::abs(side) > yardWidth || t < -500.0 || t > ref->anchorT.back() + 500.0) return false;
            }
            return true;
        };
        for (bool grew = true; grew;) {
            grew = false;
            for (const auto& [id, w] : osm->ways) {
                if (wayTrack.contains(id)) continue;
                const auto svc = w.tags.find("service"), rw = w.tags.find("railway");
                if (rw == w.tags.end() || rw->second != "rail" || svc == w.tags.end()) continue;
                if (svc->second != "siding" && svc->second != "yard" && svc->second != "spur" && svc->second != "crossover") continue;
                if (std::ranges::none_of(w.nodes, [&](long long n) { return trackNodes.contains(n); }) || !inside(w)) continue;
                wayTrack[id] = -2, ++sidings, grew = true;
                for (const long long n : w.nodes) trackNodes.insert(n);
            }
        }
    }
    // split every way where another one meets it
    std::map<long long, int> uses;
    for (const auto& [w, t] : wayTrack) {
        std::set<long long> mine(osm->ways.at(w).nodes.begin(), osm->ways.at(w).nodes.end());
        for (const long long n : mine) ++uses[n];
    }
    for (const auto& [w, t] : wayTrack) {
        const OsmWay& way = osm->ways.at(w);
        Segment cur{{way.nodes.front()}, t, w, speedOf(way)};
        for (std::size_t i = 1; i < way.nodes.size(); ++i) {
            cur.nodes.push_back(way.nodes[i]);
            if (i + 1 == way.nodes.size() || uses[way.nodes[i]] > 1) {
                segs.push_back(cur);
                cur = Segment{{way.nodes[i]}, t, w, cur.maxSpeed};
            }
        }
    }
    std::unordered_map<long long, dvec2> ll = osm->node; // node positions (cut nodes added below)
    // ---- 복선: a double track's two lines (the surveyed tracks named "… 상행" / "… 하행") are
    // one pair at one track spacing (`--track-spacing`, 4.0 m), not two lines OSM drew apart: each
    // node of one line is set at half the spacing from the middle between it and the other line
    // (both measured as drawn), where the two run alongside (within 10°) 1.0–6.5 m apart (fully
    // from 1.8 to 5.5 m; where they part for a station's platforms they are left as drawn).
    // Moving the nodes moves the switches and crossovers on them along.
    std::vector<int> partnerOf(trackNames.size(), -1); // a double track's other line
    for (std::size_t a = 0; a < trackNames.size(); ++a)
        if (const std::size_t up = trackNames[a].find("상행"); up != std::string::npos) {
            const std::string partner = trackNames[a].substr(0, up) + "하행" + trackNames[a].substr(up + std::string("상행").size());
            if (const auto it = std::ranges::find(trackNames, partner); it != trackNames.end())
                partnerOf[a] = int(it - trackNames.begin()), partnerOf[std::size_t(it - trackNames.begin())] = int(a);
        }
    if (trackSpacing > 0.0) {
        std::size_t moved = 0;
        double worstBefore = 0.0;
        for (std::size_t a = 0; a < trackNames.size(); ++a) {
            const std::string& na = trackNames[a];
            const std::size_t up = na.find("상행");
            if (up == std::string::npos) continue;
            const std::string partner = na.substr(0, up) + "하행" + na.substr(up + std::string("상행").size());
            const auto it = std::ranges::find(trackNames, partner);
            if (it == trackNames.end()) continue;
            const std::size_t b = std::size_t(it - trackNames.begin());
            // the two lines as drawn, in the reference's plane
            auto polylines = [&](std::size_t track) {
                std::vector<std::vector<std::pair<long long, dvec2>>> out;
                for (const long long w : trackWays[track]) {
                    if (!osm->ways.contains(w) || wayTrack.at(w) != int(track)) continue;
                    std::vector<std::pair<long long, dvec2>> l;
                    for (const long long n : osm->ways.at(w).nodes) l.push_back({n, ref->project(osm->node.at(n))});
                    out.push_back(std::move(l));
                }
                return out;
            };
            const auto A = polylines(a), B = polylines(b);
            std::set<long long> onA, onB;
            for (const auto& l : A)
                for (const auto& [n, p] : l) onA.insert(n);
            for (const auto& l : B)
                for (const auto& [n, p] : l) onB.insert(n);
            // the nearest point of the other line, alongside
            auto nearestOn = [&](const std::vector<std::vector<std::pair<long long, dvec2>>>& other, dvec2 p, dvec2 dir) -> std::optional<dvec2> {
                std::optional<dvec2> best;
                double bd = 7.0;
                for (const auto& l : other)
                    for (std::size_t i = 0; i + 1 < l.size(); ++i) {
                        const dvec2 s0 = l[i].second, d = l[i + 1].second - s0;
                        const double l2 = glm::dot(d, d);
                        if (l2 < 1e-6) continue;
                        const double u = std::clamp(glm::dot(p - s0, d) / l2, 0.0, 1.0);
                        const dvec2 q = s0 + d * u;
                        const double dist = glm::length(p - q);
                        if (dist < bd && std::abs(glm::dot(glm::normalize(d), dir)) > std::cos(10.0 * kDeg)) bd = dist, best = q;
                    }
                return best;
            };
            std::map<long long, dvec2> target; // new plane positions
            for (const auto* side : {&A, &B}) {
                const auto& other = side == &A ? B : A;
                const auto& otherNodes = side == &A ? onB : onA;
                for (const auto& l : *side)
                    for (std::size_t i = 0; i < l.size(); ++i) {
                        const auto [n, p] = l[i];
                        if (otherNodes.contains(n) || target.contains(n)) continue; // (a node of both: a diamond)
                        const dvec2 dir = glm::normalize(l[std::min(i + 1, l.size() - 1)].second - l[i > 0 ? i - 1 : 0].second);
                        if (!(glm::length(dir) > 0.5)) continue;
                        const auto q = nearestOn(other, p, dir);
                        if (!q) continue;
                        const double d = glm::length(p - *q);
                        if (d < 1.0 || d > 6.5) continue;
                        const double w = std::clamp(std::min((d - 1.0) / 0.8, (6.5 - d) / 1.0), 0.0, 1.0);
                        const dvec2 mid = 0.5 * (p + *q), out = (p - *q) / d;
                        target[n] = p + (mid + out * (0.5 * trackSpacing) - p) * w;
                        if (w >= 1.0) worstBefore = std::max(worstBefore, std::abs(d - trackSpacing));
                    }
            }
            for (const auto& [n, p] : target) ll[n] = ref->latLon(p), ++moved;
        }
        phx::log::info("double track: {} nodes set at {:.1f} m from their pair's other line (they were up to {:.2f} m off it)", moved, trackSpacing, worstBefore);
    }
    phx::log::info("tracks: {} surveyed + crossovers + {} siding / yard ways → {} segments", trackNames.size(), sidings, segs.size());

    // ---- the parts: a zone around every macro facility on the tracks, links between them
    std::vector<MacroFacility> facilities;
    for (const JSON& f : (*macro)["facilities"].items()) {
        MacroFacility m{f.str("id"), f.str("uuid"), {f["position"]["lla"][0].number(), f["position"]["lla"][1].number()}};
        if (exclude.contains(m.id)) continue;
        const auto [u, side] = ref->nearest(ref->project(m.ll));
        m.t = Reference::interp(ref->anchorU, ref->anchorT, u), m.side = side;
        if (std::abs(side) > 300.0 || m.t < -200.0 || m.t > routeLength + 200.0) continue;
        // on one of our tracks (a station of a line beside ours is not ours)
        double nearestTrack = 1e18;
        const dvec2 mp = ref->project(m.ll);
        for (const long long n : trackNodes) nearestTrack = std::min(nearestTrack, glm::length(ref->project(ll.at(n)) - mp));
        if (nearestTrack > 120.0) continue;
        facilities.push_back(m);
    }
    std::ranges::sort(facilities, {}, &MacroFacility::t);
    std::vector<MacroLink> links;
    for (const JSON& k : (*macro)["links"].items()) links.push_back({k.str("id"), k.str("uuid"), k.str("a"), k.str("b")});
    auto linkBetween = [&](const std::string& a, const std::string& b) -> const MacroLink* {
        for (const MacroLink& k : links)
            if ((k.a == a && k.b == b) || (k.a == b && k.b == a)) return &k;
        return nullptr;
    };
    std::vector<Part> parts;
    for (std::size_t i = 0; i < facilities.size(); ++i) {
        const MacroFacility& f = facilities[i];
        double lo = f.t - zone, hi = f.t + zone;
        if (i > 0) lo = std::max(lo, 0.5 * (facilities[i - 1].t + f.t) + (linkBetween(facilities[i - 1].id, f.id) ? 50.0 : 0.0));
        if (i + 1 < facilities.size()) hi = std::min(hi, 0.5 * (f.t + facilities[i + 1].t) - (linkBetween(f.id, facilities[i + 1].id) ? 50.0 : 0.0));
        if (i == 0) lo = -1e9;
        if (i + 1 == facilities.size()) hi = 1e9;
        if (!parts.empty()) {
            const Part& prev = parts.back();
            const MacroLink* k = linkBetween(facilities[i - 1].id, f.id);
            if (k && lo - prev.hi > 40.0) parts.push_back({k->id, k->uuid, true, prev.hi, lo, {}});
            else lo = parts.back().hi; // no link, or too short: the facilities meet
        }
        parts.push_back({f.id, f.uuid, false, lo, hi, f.ll});
    }
    // cuts between parts, moved off switches and crossovers (a port must be plain track)
    std::vector<double> cuts;
    {
        std::vector<double> busy; // route positions of switches and crossover segments
        std::map<long long, int> degree;
        for (const Segment& s : segs) ++degree[s.nodes.front()], ++degree[s.nodes.back()];
        for (const auto& [n, d] : degree)
            if (d >= 3) busy.push_back(ref->tOf(ll.at(n)));
        for (const Segment& s : segs)
            if (s.track == -1) // (a siding is plain track: a cut may cross it)
                for (const long long n : s.nodes) busy.push_back(ref->tOf(ll.at(n)));
        std::ranges::sort(busy);
        for (std::size_t i = 0; i + 1 < parts.size(); ++i) {
            const double want = parts[i].hi;
            double best = want;
            // a facility's zone grows outward first (up to 1.2 km into the section: a big
            // station's platforms and ladders stay in it), shrinks only if that finds no plain track
            std::vector<double> tries;
            if (parts[i].section != parts[i + 1].section) {
                const double out = parts[i].section ? -1.0 : 1.0;
                for (double d = 0.0; d <= 1200.0; d += 10.0) tries.push_back(want + out * d);
                for (double d = 10.0; d <= 300.0; d += 10.0) tries.push_back(want - out * d);
            } else
                for (double d = 0.0; d <= 300.0; d += 10.0) tries.push_back(want + d), tries.push_back(want - d);
            for (const double c : tries) {
                if (c <= parts[i].lo + 20.0 || c >= parts[i + 1].hi - 20.0) continue;
                const auto it = std::lower_bound(busy.begin(), busy.end(), c - 60.0);
                if (it == busy.end() || *it > c + 60.0) {
                    best = c;
                    break;
                }
            }
            parts[i].hi = parts[i + 1].lo = best;
            cuts.push_back(best);
            if (std::getenv("OTS_EXPORT_DEBUG")) phx::log::info("cut c{} at {:.1f} (wanted {:.1f}) between {} and {}", cuts.size(), best, want, parts[i].id, parts[i + 1].id);
        }
    }
    for (Part& p : parts)
        if (p.section) p.origin = ref->latLon(ref->pointAtU(Reference::interp(ref->anchorT, ref->anchorU, 0.5 * (p.lo + p.hi))));
    phx::log::info("parts: {} facilities and {} sections, {} cuts", std::ranges::count(parts, false, &Part::section), std::ranges::count(parts, true, &Part::section),
                   cuts.size());

    // ---- split the segments at the cuts (new nodes: the ports)
    std::map<long long, std::string> portName; // cut node → its port's name (the same in both parts)
    std::map<long long, double> cutAt;          // cut node → its cut's route position (exactly: far from the
                                                // reference tOf of the interpolated point is not quite it)
    long long nextCut = -1;
    {
        std::vector<Segment> split;
        for (Segment& s : segs) {
            Segment cur{{s.nodes.front()}, s.track, s.way, s.maxSpeed};
            for (std::size_t i = 1; i < s.nodes.size(); ++i) {
                // every cut this step crosses, in the order it crosses them (a step running against
                // the chainage crosses the higher cut first)
                const dvec2 pa = ll.at(s.nodes[i - 1]), pb = ll.at(s.nodes[i]);
                const double ta = ref->tOf(pa), tb = ref->tOf(pb);
                std::vector<std::pair<double, std::size_t>> crossed; // (fraction along the step, cut)
                for (std::size_t c = 0; c < cuts.size(); ++c)
                    if ((ta - cuts[c]) * (tb - cuts[c]) < 0.0 && std::abs(tb - ta) > 1e-9) crossed.push_back({(cuts[c] - ta) / (tb - ta), c});
                std::ranges::sort(crossed);
                for (const auto& [k, c] : crossed) {
                    const double x = cuts[c];
                    const long long id = nextCut--;
                    ll[id] = pa + (pb - pa) * k;
                    portName[id] = std::format("c{}_{}", c + 1, portName.size() + 1), cutAt[id] = x;
                    cur.nodes.push_back(id);
                    split.push_back(cur);
                    cur = Segment{{id}, s.track, s.way, s.maxSpeed};
                }
                cur.nodes.push_back(s.nodes[i]);
            }
            split.push_back(cur);
        }
        segs = std::move(split);
    }

    // ---- node tangents (global plane): along the pair of edge ends running most opposite
    std::map<long long, std::vector<std::pair<std::size_t, bool>>> ends; // node → (segment, at its start)
    for (std::size_t i = 0; i < segs.size(); ++i) ends[segs[i].nodes.front()].push_back({i, true}), ends[segs[i].nodes.back()].push_back({i, false});
    auto awayDir = [&](std::size_t si, bool atStart) { // from the node into the segment, over ~15 m
        const Segment& s = segs[si];
        const dvec2 n = ref->project(ll.at(atStart ? s.nodes.front() : s.nodes.back()));
        dvec2 far = n;
        for (std::size_t k = 1; k < s.nodes.size(); ++k) {
            far = ref->project(ll.at(atStart ? s.nodes[k] : s.nodes[s.nodes.size() - 1 - k]));
            if (glm::length(far - n) > 15.0) break;
        }
        const dvec2 d = far - n;
        return glm::length(d) > 1e-9 ? d / glm::length(d) : dvec2(0.0, 1.0);
    };
    std::map<long long, dvec2> axis;
    for (const auto& [n, es] : ends) {
        dvec2 a = awayDir(es[0].first, es[0].second);
        double most = 2.0;
        for (std::size_t i = 0; i < es.size(); ++i)
            for (std::size_t j = i + 1; j < es.size(); ++j) {
                const dvec2 di = awayDir(es[i].first, es[i].second), dj = awayDir(es[j].first, es[j].second);
                if (const double d = glm::dot(di, dj); d < most) most = d, a = glm::normalize(di - dj);
            }
        axis[n] = a;
    }

    // ---- per part: its edges, written
    std::map<std::string, std::vector<std::string>> implemented; // part id → components
    std::vector<std::pair<std::string, std::string>> connections;
    std::map<long long, std::vector<std::string>> portParts; // cut node → the parts it joins
    const double tEnd = routeLength;                         // chainage 0 at the line's end (Seoul)
    std::size_t edgesWritten = 0, platformsWritten = 0, signalsWritten = 0, cantEdges = 0, stationSignalsWritten = 0, routesWritten = 0, signsWritten = 0, neutralsWritten = 0, steepJoints = 0, steepBefore = 0, oneWayEdges = 0;
    double rateBefore = 0.0, rateAfter = 0.0, lineRateBefore = 0.0, lineRateAfter = 0.0, sumBefore = 0.0, sumAfter = 0.0;
    std::size_t lineEdges = 0, joins = 0, bigBefore = 0, bigAfter = 0;
    double jumpBefore = 0.0, jumpAfter = 0.0, fairShift = 0.0;
    std::size_t closeBefore = 0, closeAfter = 0;
    double spacingWorst = 1e18, followWorst = 0.0;
    std::vector<double> pairGaps;
    std::size_t followOver = 0, midOver = 0;
    double midWorst = 0.0;
    double maxCantSeen = 0.0;
    double worstEnd = 0.0;
    std::string driveFrom, driveTo;
    for (std::size_t pi = 0; pi < parts.size(); ++pi) {
        const Part& part = parts[pi];
        std::vector<std::size_t> mine;
        for (std::size_t i = 0; i < segs.size(); ++i) {
            const Segment& s = segs[i];
            auto tOfNode = [&](long long n) { const auto c = cutAt.find(n); return c != cutAt.end() ? c->second : ref->tOf(ll.at(n)); };
            const double tm = 0.5 * (tOfNode(s.nodes.front()) + tOfNode(s.nodes.back()));
            if (tm >= part.lo && tm < part.hi) mine.push_back(i);
        }
        if (mine.empty()) {
            phx::log::warn("{}: no track in {:.0f}..{:.0f} m", part.id, part.lo, part.hi);
            continue;
        }
        const double h0 = ref->heightAtT(0.5 * (std::max(part.lo, 0.0) + std::min(part.hi, routeLength))) + geoid;
        const rail::TransverseMercator frame(part.origin.x, part.origin.y, 1.0);
        auto local = [&](dvec2 lla) { const glm::dvec2 v = frame.forward(lla.x, lla.y); return dvec2(v.x, v.y); };
        // a global-plane direction at a node, in this part's plane
        auto localDir = [&](long long node, dvec2 dirGlobal) {
            const dvec2 g = ref->project(ll.at(node));
            const dvec2 a = local(ll.at(node)), b = local(ref->latLon(g + dirGlobal));
            return glm::normalize(b - a);
        };
        auto height = [&](dvec2 lla) { return ref->heightAtT(ref->tOf(lla)) + geoid; };
        std::map<long long, std::string> nodeName;
        auto nameOf = [&](long long n) -> const std::string& {
            auto it = nodeName.find(n);
            if (it == nodeName.end()) it = nodeName.emplace(n, std::format("n{}", nodeName.size() + 1)).first;
            return it->second;
        };
        std::string topo = "{\n  \"edges\": [", geo = "{\n  \"edges\": {", attr, refs, ports, plats, sigs;
        struct Written {
            std::size_t seg;
            std::string name;
            double length;
            std::vector<dvec2> path; // plane points every ~5 m (for platforms and signals)
            std::vector<double> at;  // their distance along the edge
            double t0, t1;
        };
        std::vector<Written> written;
        // the plane line of each edge and its end tangents; a first fairing gives the curvature at
        // its ends, and where two edges of one track meet at a node (or the line runs on through a
        // port into the next part) both are faired again to the curvature they share there, so
        // it does not jump from one edge to the next
        struct Plan {
            std::vector<dvec2> line;
            double a0 = 0.0, a1 = 0.0;
            std::vector<Element> rough, first, final;
        };
        std::vector<Plan> plans(mine.size());
        std::map<long long, std::vector<std::pair<std::size_t, bool>>> ends; // node → (edge, at its start)
        for (std::size_t k = 0; k < mine.size(); ++k) {
            const Segment& s = segs[mine[k]];
            const long long a = s.nodes.front(), b = s.nodes.back();
            Plan& pl = plans[k];
            for (const long long n : s.nodes) pl.line.push_back(local(ll.at(n)));
            const dvec2 awayA = awayDir(mine[k], true), awayB = awayDir(mine[k], false);
            const dvec2 axA = axis.at(a), axB = axis.at(b);
            pl.a0 = azimuthOf(localDir(a, glm::dot(awayA, axA) > 0.0 ? axA : -axA));
            pl.a1 = azimuthOf(-localDir(b, glm::dot(awayB, axB) > 0.0 ? axB : -axB)); // arriving
            ends[a].push_back({k, true}), ends[b].push_back({k, false});
        }
        // 궤도중심간격: OSM draws neighbouring tracks a little off, sometimes nearer than tracks
        // can stand (two lines 3 m apart overlap: sleepers, ballast, trains). Where an edge runs
        // alongside another (within 5°) closer than 4.0 m, both are pushed apart (each half the
        // shortfall, a few rounds), not near their ends (30 m, then easing in over 60 m: switches
        // and crossings, where tracks meet, and the nodes stay put) and not on crossovers.
        {
            constexpr double kSpacing = 3.8; // (the double tracks' pairs are set already: this only parts tracks drawn on top of each other)
            std::vector<std::vector<dvec2>> res(mine.size());
            std::vector<std::vector<double>> weight(mine.size());
            for (std::size_t k = 0; k < mine.size(); ++k) {
                const auto& raw = plans[k].line;
                std::vector<double> c{0.0};
                for (std::size_t i = 1; i < raw.size(); ++i) c.push_back(c.back() + glm::length(raw[i] - raw[i - 1]));
                const double total = c.back();
                const int n = std::max(2, int(std::ceil(total / 5.0)) + 1);
                for (int i = 0; i < n; ++i) {
                    const double sv = total * i / (n - 1);
                    const std::size_t j = std::min(raw.size() - 2, std::size_t(std::upper_bound(c.begin(), c.end(), sv) - c.begin()) - 1);
                    res[k].push_back(raw[j] + (raw[j + 1] - raw[j]) * ((sv - c[j]) / std::max(1e-9, c[j + 1] - c[j])));
                    const double fromEnd = std::min(sv, total - sv);
                    weight[k].push_back(segs[mine[k]].track == -1 ? 0.0 : std::clamp((fromEnd - 30.0) / 60.0, 0.0, 1.0));
                }
            }
            double worstBefore = 1e18;
            for (int round = 0; round < 12; ++round) {
                std::vector<std::vector<dvec2>> push(mine.size());
                for (std::size_t k = 0; k < mine.size(); ++k) push[k].assign(res[k].size(), dvec2(0.0));
                for (std::size_t i = 0; i < mine.size(); ++i)
                    for (std::size_t p = 1; p + 1 < res[i].size(); ++p) {
                        if (weight[i][p] <= 0.0) continue;
                        const dvec2 P = res[i][p], dirP = glm::normalize(res[i][p + 1] - res[i][p - 1]);
                        for (std::size_t j = 0; j < mine.size(); ++j) {
                            if (j == i || segs[mine[j]].track == -1) continue;
                            const auto& B = res[j];
                            for (std::size_t q = 0; q + 1 < B.size(); ++q) {
                                const dvec2 d = B[q + 1] - B[q];
                                const double l2 = glm::dot(d, d);
                                if (l2 < 1e-9) continue;
                                const double u = glm::dot(P - B[q], d) / l2;
                                if (u < 0.0 || u > 1.0) continue;
                                const dvec2 Q = B[q] + d * u;
                                const double dist = glm::length(P - Q);
                                if (dist >= kSpacing || dist < 0.5 || std::abs(glm::dot(dirP, d / std::sqrt(l2))) < std::cos(5.0 * kDeg)) continue;
                                const double wq = weight[j][q] + (weight[j][q + 1] - weight[j][q]) * u;
                                if (wq <= 0.0) continue;
                                if (round == 0) worstBefore = std::min(worstBefore, dist);
                                push[i][p] += (P - Q) / dist * (0.5 * (kSpacing - dist) * std::min(weight[i][p], wq));
                            }
                        }
                    }
                // spread along the track (±40 m) so the following and fairing keep it: a narrow
                // bump would be smoothed away again
                for (std::size_t k = 0; k < mine.size(); ++k) {
                    const int n = int(res[k].size());
                    for (int p = 0; p < n; ++p) {
                        dvec2 sum(0.0);
                        double ws = 0.0;
                        for (int j = -8; j <= 8; ++j) {
                            const int q = p + j;
                            if (q < 0 || q >= n) continue;
                            const double w = 9.0 - std::abs(j);
                            sum += push[k][std::size_t(q)] * w, ws += w;
                        }
                        res[k][std::size_t(p)] += sum / ws * 1.6 * weight[k][std::size_t(p)];
                    }
                }
            }
            for (std::size_t k = 0; k < mine.size(); ++k) plans[k].line = res[k];
            if (worstBefore < 1e17) spacingWorst = std::min(spacingWorst, worstBefore);
        }
        // a double track's 하행 is laid parallel to its 상행 as built: the 상행 edges are fitted
        // (and faired, below) first, then each 하행 edge's line is moved onto the 상행's alignment offset by the track
        // spacing where the two run alongside (as the node pass set them: 2.5–6.5 m apart), not
        // within 30 m of its ends and easing in over the next 60 m (its nodes stay put)
        auto isPartner = [&](std::size_t k) { const int tk = segs[mine[k]].track; return tk >= 0 && partnerOf[std::size_t(tk)] >= 0 && trackNames[std::size_t(tk)].find("하행") != std::string::npos; };
        auto fitEdge = [&](std::size_t k) {
            Plan& pl = plans[k];
            pl.rough = follow(pl.line, pl.line.front(), pl.a0, pl.line.back(), pl.a1, isPartner(k) ? 1 : 8); // (a 하행's line is its 상행's offset: smooth already)
            pl.first = fair(pl.rough, pl.line.front(), pl.a0, pl.line.back(), pl.a1, std::nullopt, std::nullopt, isPartner(k) ? 0.1 : kFairShift);
        };
        for (std::size_t k = 0; k < mine.size(); ++k)
            if (!isPartner(k)) fitEdge(k);
        auto layPartners = [&] {
            if (trackSpacing <= 0.0) return;
            std::vector<std::vector<dvec2>> masters(mine.size());
            for (std::size_t k = 0; k < mine.size(); ++k)
                if (!isPartner(k) && segs[mine[k]].track >= 0 && partnerOf[std::size_t(segs[mine[k]].track)] >= 0)
                    masters[k] = traceElements(plans[k].final, plans[k].line.front(), plans[k].a0);
            for (std::size_t k = 0; k < mine.size(); ++k) {
                if (!isPartner(k)) continue;
                const int master = partnerOf[std::size_t(segs[mine[k]].track)];
                auto& line = plans[k].line; // (5 m points)
                double along = 0.0, total = 0.0;
                for (std::size_t i = 1; i < line.size(); ++i) total += glm::length(line[i] - line[i - 1]);
                std::vector<dvec2> moved = line;
                for (std::size_t i = 0; i < line.size(); ++i) {
                    if (i > 0) along += glm::length(line[i] - line[i - 1]);
                    const double w = std::clamp((std::min(along, total - along) - 30.0) / 60.0, 0.0, 1.0);
                    if (w <= 0.0) continue;
                    const dvec2 p = line[i];
                    double best = 1e18;
                    dvec2 q{}, dir{};
                    for (std::size_t j = 0; j < mine.size(); ++j) {
                        if (segs[mine[j]].track != master || masters[j].size() < 2) continue;
                        const auto& M = masters[j];
                        for (std::size_t s = 0; s + 1 < M.size(); ++s) {
                            const dvec2 d = M[s + 1] - M[s];
                            const double l2 = glm::dot(d, d);
                            if (l2 < 1e-9) continue;
                            const double u = std::clamp(glm::dot(p - M[s], d) / l2, 0.0, 1.0);
                            const dvec2 c = M[s] + d * u;
                            if (const double dist = glm::length(p - c); dist < best) best = dist, q = c, dir = d / std::sqrt(l2);
                        }
                    }
                    if (best < 1.0 || best > 6.5) continue; // (from 1 m: OSM draws some pairs almost on top of each other)
                    const dvec2 normal(-dir.y, dir.x);
                    const double sideSign = glm::dot(p - q, normal) >= 0.0 ? 1.0 : -1.0;
                    // (where the pair parts, for a station, less and less: none from 6.5 m)
                    const double wd = std::clamp(std::min((best - 1.0) / 0.8, (6.5 - best) / 1.0), 0.0, 1.0);
                    moved[i] = p + (q + normal * (sideSign * trackSpacing) - p) * (w * wd);
                }
                // the moves spread over ±20 m (no kinks where they change)
                std::vector<dvec2> smooth = line;
                for (std::size_t i = 0; i < line.size(); ++i) {
                    dvec2 sum(0.0);
                    double ws = 0.0;
                    for (int j = -4; j <= 4; ++j) {
                        const int q = int(i) + j;
                        if (q < 0 || q >= int(line.size())) continue;
                        const double wt = 5.0 - std::abs(j);
                        sum += (moved[std::size_t(q)] - line[std::size_t(q)]) * wt, ws += wt;
                    }
                    smooth[i] = line[i] + sum / ws;
                }
                line = smooth;
            }
        };
        for (std::size_t k = 0; k < mine.size(); ++k) {
            Plan& pl = plans[k];
            if (isPartner(k)) fitEdge(k);
            const double dev = offsetFrom(traceElements(pl.rough, pl.line.front(), pl.a0), pl.line);
            {
                const auto tr = traceElements(pl.rough, pl.line.front(), pl.a0);
                std::vector<dvec2> mid;
                for (const dvec2& q : tr)
                    if (glm::length(q - tr.front()) > 60.0 && glm::length(q - tr.back()) > 60.0) mid.push_back(q);
                if (!mid.empty()) midWorst = std::max(midWorst, offsetFrom(mid, pl.line)), midOver += offsetFrom(mid, pl.line) > 0.5;
            }
            followWorst = std::max(followWorst, dev);
            followOver += dev > 0.5;
            if (std::getenv("OTS_FOLLOW_DEBUG") && dev > 0.5) {
                double len = 0.0;
                for (const Element& e : pl.rough) len += e.length;
                phx::log::info("follow {} e{} ({:.0f} m, track {}): {:.2f} m off its line", part.id, k + 1, len, segs[mine[k]].track, dev);
            }
        }
        // the curvature (+ right) of the reference at a node, for the way an edge runs from there
        auto refCurvature = [&](long long node) {
            const double u = Reference::interp(ref->anchorT, ref->anchorU, ref->tOf(ll.at(node)));
            const dvec2 a = ref->pointAtU(u - 40.0), b = ref->pointAtU(u), c = ref->pointAtU(u + 40.0);
            const double ab = glm::length(b - a), bc = glm::length(c - b), ac = glm::length(c - a);
            if (ab * bc * ac < 1e-9) return 0.0;
            return -2.0 * ((b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x)) / (ab * bc * ac);
        };
        auto endTarget = [&](std::size_t k, bool atStart) -> std::optional<double> {
            const Segment& s = segs[mine[k]];
            const long long n = atStart ? s.nodes.front() : s.nodes.back();
            const double own = atStart ? plans[k].first.front().curvature : plans[k].first.back().curvature;
            const auto& here = ends.at(n);
            if (here.size() == 1 && portName.contains(n) && s.track >= 0) { // the line runs on into the next part
                const double tn = ref->tOf(ll.at(n)), tOther = ref->tOf(ll.at(atStart ? s.nodes.back() : s.nodes.front()));
                const bool along = atStart ? tOther > tn : tn > tOther; // the edge runs towards growing chainage
                return along ? refCurvature(n) : -refCurvature(n);
            }
            if (here.size() != 2) return std::nullopt; // (a switch, an end)
            const auto [j, jStart] = here[0].first == k && here[0].second == atStart ? here[1] : here[0];
            if (segs[mine[j]].track != s.track) return std::nullopt;
            // the neighbour's curvature in this edge's direction
            const double kj = jStart ? plans[j].first.front().curvature : plans[j].first.back().curvature;
            const double theirs = (atStart == jStart) ? -kj : kj;
            return 0.5 * (own + theirs);
        };
        // the 상행 (and every other track) final, then the 하행 laid along its 상행 as built and fitted
        auto finalOf = [&](std::size_t k) {
            plans[k].final = fair(plans[k].rough, plans[k].line.front(), plans[k].a0, plans[k].line.back(), plans[k].a1, endTarget(k, true), endTarget(k, false), isPartner(k) ? 0.1 : kFairShift);
        };
        for (std::size_t k = 0; k < mine.size(); ++k)
            if (!isPartner(k)) finalOf(k);
        layPartners();
        for (std::size_t k = 0; k < mine.size(); ++k)
            if (isPartner(k)) fitEdge(k);
        for (std::size_t k = 0; k < mine.size(); ++k)
            if (isPartner(k)) finalOf(k);
        for (std::size_t k = 0; k < mine.size(); ++k) { // how far the fairing moved the track off the pursuit's
            fairShift = std::max(fairShift, offsetFrom(traceElements(plans[k].final, plans[k].line.front(), plans[k].a0), traceElements(plans[k].rough, plans[k].line.front(), plans[k].a0)));
        }
        // tracks running too close to another (centres under 3.4 m apart, away from the ends where
        // they meet at switches): the pursuit's lines and the faired ones
        {
            auto closePairs = [&](bool faired) {
                std::vector<std::vector<dvec2>> tr(mine.size());
                for (std::size_t k = 0; k < mine.size(); ++k) {
                    const auto pts = traceElements(faired ? plans[k].final : plans[k].rough, plans[k].line.front(), plans[k].a0);
                    for (std::size_t i = 0; i < pts.size(); i += 3) tr[k].push_back(pts[i]); // ~6 m
                }
                std::size_t count = 0;
                for (std::size_t i = 0; i < mine.size(); ++i)
                    for (std::size_t j = i + 1; j < mine.size(); ++j) {
                        const auto& A = tr[i];
                        const auto& B = tr[j];
                        if (A.size() < 2 || B.size() < 2) continue;
                        for (std::size_t p = 0; p < A.size(); ++p) {
                            // away from both edges' ends (switches, crossings)
                            if (glm::length(A[p] - A.front()) < 80.0 || glm::length(A[p] - A.back()) < 80.0) continue;
                            bool near = false;
                            double dmin = 1e18, along = 0.0;
                            for (std::size_t q = 0; q < B.size() && !near; ++q)
                                if (glm::length(A[p] - B[q]) < 3.4 && glm::length(B[q] - B.front()) > 80.0 && glm::length(B[q] - B.back()) > 80.0)
                                    near = true, dmin = glm::length(A[p] - B[q]), along = glm::length(A[p] - A.front());
                            if (near) {
                                ++count;
                                if (faired && std::getenv("OTS_FAIR_DEBUG")) phx::log::info("  at {:.0f} m of {:.0f}: {:.2f} m", along, glm::length(A.back() - A.front()), dmin);
                                if (faired && std::getenv("OTS_FAIR_DEBUG")) phx::log::info("close {}: e{} (way {}, track {}) / e{} (way {}, track {})", part.id, i + 1, segs[mine[i]].way, segs[mine[i]].track, j + 1, segs[mine[j]].way, segs[mine[j]].track);
                                break;
                            }
                        }
                    }
                return count;
            };
            closeBefore += closePairs(false), closeAfter += closePairs(true);
        }
        // the double tracks' spacing as built (final alignments, every ~6 m where the pair runs
        // alongside 2.5–6.5 m apart, away from the edges' ends)
        {
            std::vector<std::vector<dvec2>> tr(mine.size());
            for (std::size_t k = 0; k < mine.size(); ++k)
                if (segs[mine[k]].track >= 0 && partnerOf[std::size_t(segs[mine[k]].track)] >= 0) {
                    const auto pts = traceElements(plans[k].final, plans[k].line.front(), plans[k].a0);
                    for (std::size_t i = 0; i < pts.size(); i += 3) tr[k].push_back(pts[i]);
                }
            for (std::size_t i = 0; i < mine.size(); ++i) {
                if (tr[i].empty()) continue;
                const int pt = partnerOf[std::size_t(segs[mine[i]].track)];
                for (const dvec2& p : tr[i]) {
                    if (glm::length(p - tr[i].front()) < 60.0 || glm::length(p - tr[i].back()) < 60.0) continue;
                    double best = 1e18;
                    for (std::size_t j = 0; j < mine.size(); ++j) {
                        if (segs[mine[j]].track != pt || tr[j].size() < 2) continue;
                        for (std::size_t q = 0; q + 1 < tr[j].size(); ++q) {
                            const dvec2 d = tr[j][q + 1] - tr[j][q];
                            const double u = std::clamp(glm::dot(p - tr[j][q], d) / std::max(1e-9, glm::dot(d, d)), 0.0, 1.0);
                            best = std::min(best, glm::length(p - (tr[j][q] + d * u)));
                        }
                    }
                    if (best < 1.0 || best > 6.5) continue; // (from 1 m: OSM draws some pairs almost on top of each other)
                    pairGaps.push_back(best);
                }
            }
        }
        // how much the curvature jumps where two edges of a track meet (rough → final)
        for (const auto& [n, here] : ends) {
            if (here.size() != 2 || segs[mine[here[0].first]].track != segs[mine[here[1].first]].track || segs[mine[here[0].first]].track < 0) continue;
            auto endK = [&](const std::vector<Element>& v, bool atStart, bool flip) { const double c = atStart ? v.front().curvature : v.back().curvature; return flip ? -c : c; };
            const bool flip = here[0].second == here[1].second;
            const auto& [i, is] = here[0];
            const auto& [j, js] = here[1];
            jumpBefore = std::max(jumpBefore, std::abs(endK(plans[i].rough, is, false) - endK(plans[j].rough, js, flip)));
            jumpAfter = std::max(jumpAfter, std::abs(endK(plans[i].final, is, false) - endK(plans[j].final, js, flip)));
            bigBefore += std::abs(endK(plans[i].rough, is, false) - endK(plans[j].rough, js, flip)) > 1e-3;
            bigAfter += std::abs(endK(plans[i].final, is, false) - endK(plans[j].final, js, flip)) > 1e-3;
            if (std::getenv("OTS_FAIR_DEBUG") && std::abs(endK(plans[i].final, is, false) - endK(plans[j].final, js, flip)) > 1e-3) {
                double li = 0.0, lj = 0.0;
                for (const Element& e : plans[i].final) li += e.length;
                for (const Element& e : plans[j].final) lj += e.length;
                phx::log::info("joint {}: e{} ({:.0f} m) {:.1e} | e{} ({:.0f} m) {:.1e}", part.id, i + 1, li, endK(plans[i].final, is, false), j + 1, lj, endK(plans[j].final, js, flip));
            }
            ++joins;
        }
        for (std::size_t k = 0; k < mine.size(); ++k) {
            const Segment& s = segs[mine[k]];
            const std::string name = std::format("e{}", k + 1);
            const long long a = s.nodes.front(), b = s.nodes.back();
            topo += std::format("{}\n    {{ \"id\": \"{}\", \"from\": \"{}\", \"to\": \"{}\" }}", k ? "," : "", name, nameOf(a), nameOf(b));
            const std::vector<dvec2>& line = plans[k].line;
            const dvec2 d0 = dirOf(plans[k].a0), d1 = dirOf(plans[k].a1);
            const std::vector<Element>& rough = plans[k].rough;
            const std::vector<Element>& els = plans[k].final;
            rateBefore = std::max(rateBefore, worstCurvatureRate(rough)), rateAfter = std::max(rateAfter, worstCurvatureRate(els));
            if (s.track >= 0) {
                const double rb = worstCurvatureRate(rough), ra = worstCurvatureRate(els);
                lineRateBefore = std::max(lineRateBefore, rb), lineRateAfter = std::max(lineRateAfter, ra);
                sumBefore += rb, sumAfter += ra, ++lineEdges;
                steepBefore += rb > 2e-4, steepJoints += ra > 2e-4;
                if (std::getenv("OTS_FAIR_DEBUG") && ra > 2e-4) {
                    double len = 0.0;
                    for (const Element& e : els) len += e.length;
                    phx::log::info("steep {} len {:.0f} rate {:.1e} (rough {:.1e}) {}", name, len, ra, rb, &els == &rough || els.size() == rough.size() ? "kept" : "faired");
                }
            }
            // the vertical profile: 25 m grades from the surveyed rail height
            std::vector<rail::HorizontalElement> hz;
            for (const Element& e : els)
                hz.push_back(std::abs(e.curvature) < 1e-9 ? rail::HorizontalElement{rail::HorizontalElement::Kind::Straight, e.length, 0.0, 0.0}
                                                          : rail::HorizontalElement{rail::HorizontalElement::Kind::Arc, e.length, e.curvature, e.curvature});
            const rail::Alignment plan({line.front().x, line.front().y}, 0.0, azimuthOf(d0), hz);
            const double len = plan.planLength();
            // the vertical profile: the surveyed rail height in ~25 m parabolic pieces whose grades
            // run on without a break; at both nodes the grade is the line's there (the reference's
            // rise per metre of chainage, in the edge's direction), so the parts meeting at a port,
            // and the legs at a switch, carry on with one grade
            const int pieces = std::max(2, int(std::round(len / 25.0)));
            const double L = len / pieces;
            const double z0 = height(ll.at(a)), z1 = height(ll.at(b));
            std::vector<double> z(std::size_t(pieces) + 1);
            z.front() = z0, z.back() = z1;
            for (int v = 1; v < pieces; ++v) {
                const rail::Geodetic g = frame.inverse(plan.atPlan(L * v).en);
                z[std::size_t(v)] = height({g.lat, g.lon});
            }
            const double along = (ref->tOf(ll.at(b)) > ref->tOf(ll.at(a))) ? 1.0 : -1.0;
            auto lineGrade = [&](long long n) { // dz/dt of the rail height at a node
                const double t = ref->tOf(ll.at(n));
                return (ref->heightAtT(t + 5.0) - ref->heightAtT(t - 5.0)) / 10.0;
            };
            std::vector<double> g(std::size_t(pieces) + 1);
            g.front() = lineGrade(a) * along, g.back() = lineGrade(b) * along;
            for (int v = 1; v < pieces; ++v) g[std::size_t(v)] = 0.5 * ((z[std::size_t(v)] - z[std::size_t(v) - 1]) + (z[std::size_t(v) + 1] - z[std::size_t(v)])) / L;
            // the heights these grades reach, the error spread over the inner joints
            double reached = z0;
            for (int v = 0; v < pieces; ++v) reached += 0.5 * L * (g[std::size_t(v)] + g[std::size_t(v) + 1]);
            const double fix = (z1 - reached) / (L * (pieces - 1));
            for (int v = 1; v < pieces; ++v) g[std::size_t(v)] += fix;
            std::string vert;
            for (int v = 0; v < pieces; ++v)
                vert += std::format("{}{{ \"length\": {}, \"permille0\": {}, \"permille1\": {} }}", v ? ", " : "", num(L, 6), num(g[std::size_t(v)] * 1000.0, 6),
                                    num(g[std::size_t(v) + 1] * 1000.0, 6));
            const rail::AlignmentPoint endPt = plan.atPlan(len);
            worstEnd = std::max(worstEnd, glm::length(dvec2(endPt.en.x, endPt.en.y) - line.back()));
            if (const double da = std::abs(wrap(endPt.azimuth - azimuthOf(d1))) / kDeg; da > 0.01)
                phx::log::warn("{}: {} ends {:.3f}° off its node's tangent ({} elements, {:.0f} m)", part.id, name, da, els.size(), len);
            std::string hzText;
            for (std::size_t e = 0; e < els.size(); ++e)
                hzText += std::abs(els[e].curvature) < 1e-9 ? std::format("{}{{ \"type\": \"straight\", \"length\": {} }}", e ? ", " : "", num(els[e].length, 6))
                                                            : std::format("{}{{ \"type\": \"arc\", \"length\": {}, \"radius\": {} }}", e ? ", " : "", num(els[e].length, 6),
                                                                          num(1.0 / els[e].curvature, 3));
            // cant: on the surveyed tracks the line's (by chainage, signed for the edge's way);
            // sidings and crossovers run out from what their end nodes carry over 0.6 m a mm
            std::string cantText;
            if (withCant) {
                auto lineCant = [&](dvec2 lla) { return cantRef.at(ref->tOf(lla)) * along; };
                auto nodeCant = [&](long long nd) { // a surveyed track through the node: its cant there
                    for (const auto& [si, atStart] : ends.at(nd))
                        if (segs[si].track >= 0) return lineCant(ll.at(nd));
                    return 0.0;
                };
                std::vector<glm::dvec2> pts;
                const double ca = s.track >= 0 ? 0.0 : nodeCant(a), cb = s.track >= 0 ? 0.0 : nodeCant(b);
                for (double x = 0.0;; x += 10.0) {
                    const double xc = std::min(x, len);
                    double mm;
                    if (s.track >= 0) {
                        const rail::Geodetic gx = frame.inverse(plan.atPlan(xc).en);
                        mm = lineCant({gx.lat, gx.lon});
                    } else {
                        const double ra = std::max(20.0, rules::cantRampLength(ca)), rb = std::max(20.0, rules::cantRampLength(cb));
                        // (an edge too short for both run-outs: straight from one end's cant to the other's)
                        mm = len < ra + rb ? ca + (cb - ca) * xc / std::max(len, 1e-9)
                                           : ca * std::max(0.0, 1.0 - xc / ra) + cb * std::max(0.0, 1.0 - (len - xc) / rb);
                    }
                    pts.push_back({xc, std::round(mm * 10.0) / 10.0});
                    if (xc >= len) break;
                }
                // only where the run changes slope (and the ends)
                std::vector<glm::dvec2> keep;
                for (std::size_t i = 0; i < pts.size(); ++i) {
                    if (i > 0 && i + 1 < pts.size()) {
                        const glm::dvec2 p0 = keep.back(), p1 = pts[i], p2 = pts[i + 1];
                        const double expect = p0.y + (p2.y - p0.y) * (p1.x - p0.x) / std::max(1e-9, p2.x - p0.x);
                        if (std::abs(expect - p1.y) < 0.6) continue;
                    }
                    keep.push_back(pts[i]);
                }
                if (std::ranges::any_of(keep, [](const glm::dvec2& q) { return std::abs(q.y) >= 0.5; })) {
                    cantText = ", \"cant\": [";
                    for (std::size_t i = 0; i < keep.size(); ++i) cantText += std::format("{}[{}, {}]", i ? ", " : "", num(keep[i].x, 3), num(keep[i].y, 1));
                    cantText += "]";
                    ++cantEdges;
                    maxCantSeen = std::max(maxCantSeen, std::ranges::max(keep, {}, [](const glm::dvec2& q) { return std::abs(q.y); }).y * 1.0);
                }
            }
            geo += std::format("{}\n    \"{}\": {{ \"start\": [{}, {}, {}], \"azimuth\": {}, \"horizontal\": [{}], \"vertical\": [{}]{} }}", k ? "," : "", name, num(line.front().x, 4),
                               num(line.front().y, 4), num(z0, 4), num(azimuthOf(d0) / kDeg, 8), hzText, vert, cantText);
            // attributes: the way's speed limit; crossovers slower
            // and on a running line its direction: 상행 / 하행 are run one way only (double track:
            // keep left), so a path never takes the other line against its traffic
            const double speed = s.track < 0 ? 45.0 : s.maxSpeed;
            std::string dirAttr;
            if (s.track >= 0) {
                const std::string& tn = trackNames[std::size_t(s.track)];
                const bool up = tn.find("상행") != std::string::npos, down = tn.find("하행") != std::string::npos;
                if (up != down) dirAttr = ((ref->tOf(ll.at(b)) > ref->tOf(ll.at(a))) == up) ? "forward" : "backward";
            }
            std::string props;
            if (speed > 0.0) props += std::format("\"maxSpeedKmh\": {}", num(speed, 0));
            if (!dirAttr.empty()) props += std::format("{}\"direction\": \"{}\"", props.empty() ? "" : ", ", dirAttr), ++oneWayEdges;
            if (!props.empty()) attr += std::format("{}\n    \"{}\": {{ {} }}", attr.empty() ? "" : ",", name, props);
            // the edge's path, for platforms and signals
            Written w{mine[k], name, plan.length(), {}, {}, ref->tOf(ll.at(a)), ref->tOf(ll.at(b))};
            for (double x = 0.0;; x += 5.0) {
                const double xc = std::min(x, plan.length());
                const rail::AlignmentPoint p = plan.at(xc);
                w.path.push_back({p.en.x, p.en.y}), w.at.push_back(xc);
                if (xc >= plan.length()) break;
            }
            // the line's chainage along the surveyed tracks
            if (s.track >= 0 && std::abs(w.t1 - w.t0) > 0.5) // (past the reference's ends the chainage stands still)
                refs += std::format("{}\n        {{ \"edge\": \"{}\", \"c0\": {}, \"c1\": {}, \"track\": {} }}", refs.empty() ? "" : ",", name, num((tEnd - w.t0) / 1000.0, 6),
                                    num((tEnd - w.t1) / 1000.0, 6), q(trackNames[std::size_t(s.track)]));
            // ports: the cut nodes
            for (const auto& [n, end] : {std::pair{a, "start"}, std::pair{b, "end"}})
                if (portName.contains(n)) {
                    ports += std::format("{}\n    {{ \"name\": \"{}\", \"at\": \"{}.{}\" }}", ports.empty() ? "" : ",", portName.at(n), name, end);
                    portParts[n].push_back(part.id);
                }
            written.push_back(std::move(w));
            ++edgesWritten;
        }
        topo += "\n  ]";
        // switches and crossings
        std::map<long long, std::vector<std::pair<std::size_t, bool>>> at; // node → (written index, at its start)
        for (std::size_t k = 0; k < written.size(); ++k) {
            const Segment& s = segs[written[k].seg];
            at[s.nodes.front()].push_back({k, true}), at[s.nodes.back()].push_back({k, false});
        }
        std::string sw, tr;
        int switches = 0;
        // the ways on: an edge end a train arrives at → the edge ends it may leave by (for routes)
        using End = std::pair<std::size_t, bool>; // (written index, at its start)
        std::map<End, std::vector<End>> link;
        auto join = [&](End x, End y) { link[x].push_back(y), link[y].push_back(x); };
        for (const auto& [n, es] : at) {
            if (es.size() == 2) join(es[0], es[1]);
            if (es.size() < 3) continue;
            auto endName = [&](std::pair<std::size_t, bool> e) { return written[e.first].name + (e.second ? ".start" : ".end"); };
            const dvec2 ax = axis.at(n);
            std::vector<std::pair<std::size_t, bool>> plus, minus;
            for (const auto& e : es) (glm::dot(awayDir(written[e.first].seg, e.second), ax) > 0.0 ? plus : minus).push_back(e);
            if (es.size() == 3 && (plus.size() == 1 || minus.size() == 1)) {
                const auto toe = plus.size() == 1 ? plus[0] : minus[0];
                auto legs = plus.size() == 1 ? minus : plus;
                // the normal leg runs straighter along the axis
                auto straightness = [&](std::pair<std::size_t, bool> e) { return std::abs(glm::dot(awayDir(written[e.first].seg, e.second), ax)); };
                if (straightness(legs[1]) > straightness(legs[0])) std::swap(legs[0], legs[1]);
                sw += std::format("{}\n    {{ \"id\": \"w{}\", \"toe\": \"{}\", \"normal\": \"{}\", \"reverse\": \"{}\" }}", sw.empty() ? "" : ",", ++switches, endName(toe),
                                  endName(legs[0]), endName(legs[1]));
                join(toe, legs[0]), join(toe, legs[1]);
            } else if (plus.size() == 1 || minus.size() == 1) { // one toe, three or more legs: an n-way switch
                const auto toe = plus.size() == 1 ? plus[0] : minus[0];
                const auto& legs = plus.size() == 1 ? minus : plus;
                const std::string id = std::format("w{}", ++switches);
                sw += std::format("{}\n    {{ \"id\": \"{}\", \"states\": {} }}", sw.empty() ? "" : ",", id, legs.size());
                for (std::size_t l = 0; l < legs.size(); ++l) {
                    tr += std::format("{}\n    {{ \"from\": \"{}\", \"to\": \"{}\", \"when\": {{ \"{}\": {} }} }}", tr.empty() ? "" : ",", endName(toe), endName(legs[l]), id, l);
                    join(toe, legs[l]);
                    tr += std::format(",\n    {{ \"from\": \"{}\", \"to\": \"{}\" }}", endName(legs[l]), endName(toe));
                }
            } else { // a crossing (or a slip OSM draws as one node): each end straight through to the
                     // one most opposite it, one to one. Two tracks that only touch at the node (OSM
                     // drew a double track's lines through one point) leave every end as opposite
                     // two others: then the end of an edge goes on to the start of one, keeping the
                     // way it is drawn (and so its one-way direction), not back along the other line.
                std::vector<bool> taken(minus.size(), false);
                for (const auto& x : plus) {
                    int pick = -1;
                    double most = -0.9;
                    for (std::size_t y = 0; y < minus.size(); ++y) {
                        double d = glm::dot(awayDir(written[x.first].seg, x.second), awayDir(written[minus[y].first].seg, minus[y].second));
                        if (x.second == minus[y].second) d += 0.05; // (start–start or end–end: the drawn way flips)
                        if (!taken[y] && d < most) most = d, pick = int(y);
                    }
                    if (pick < 0) continue;
                    taken[std::size_t(pick)] = true;
                    join(x, minus[std::size_t(pick)]);
                    tr += std::format("{}\n    {{ \"from\": \"{}\", \"to\": \"{}\" }}", tr.empty() ? "" : ",", endName(x), endName(minus[std::size_t(pick)]));
                    tr += std::format(",\n    {{ \"from\": \"{}\", \"to\": \"{}\" }}", endName(minus[std::size_t(pick)]), endName(x));
                }
            }
        }
        if (!sw.empty()) topo += ",\n  \"switches\": [" + sw + "\n  ]";
        if (!tr.empty()) topo += ",\n  \"transitions\": [" + tr + "\n  ]";
        topo += "\n}\n";
        geo += "\n  }\n}\n";
        // platforms: OSM outlines whose centre lies in this part, beside one of its tracks
        int platformCount = 0;
        std::vector<std::tuple<std::size_t, double, double>> platformsOn; // (written index, from, to)
        for (const auto& [id, way] : osm->ways) {
            const auto r = way.tags.find("railway"), pt = way.tags.find("public_transport");
            if (!((r != way.tags.end() && r->second == "platform") || (pt != way.tags.end() && pt->second == "platform"))) continue;
            dvec2 c(0.0);
            for (const long long n : way.nodes) c += ll.at(n) / double(way.nodes.size());
            const double tc = ref->tOf(c);
            if (tc < part.lo || tc >= part.hi) continue;
            std::vector<dvec2> pts;
            for (const long long n : way.nodes) pts.push_back(local(ll.at(n)));
            // the nearest track on either side
            struct Hit {
                std::size_t edge;
                double dist = 1e18;
                int side = 0;
            };
            std::optional<Hit> best[2];
            for (std::size_t k = 0; k < written.size(); ++k) {
                if (segs[written[k].seg].track == -1) continue; // (not on a crossover; a station loop may be a siding)
                const Written& w = written[k];
                double dmin = 1e18;
                int side = 0;
                for (const dvec2& p : pts)
                    for (std::size_t i = 0; i + 1 < w.path.size(); ++i) {
                        const dvec2 d = w.path[i + 1] - w.path[i];
                        const double l2 = glm::dot(d, d);
                        if (l2 < 1e-9) continue;
                        const double kk = glm::dot(p - w.path[i], d) / l2;
                        if (kk < 0.0 || kk > 1.0) continue;
                        const dvec2 f = w.path[i] + d * kk;
                        if (const double dist = glm::length(p - f); dist < dmin) dmin = dist, side = d.x * (p.y - f.y) - d.y * (p.x - f.x) > 0.0 ? -1 : 1;
                    }
                if (dmin < 6.0) {
                    auto& slot = best[side < 0 ? 0 : 1];
                    if (!slot || dmin < slot->dist) slot = Hit{k, dmin, side};
                }
            }
            for (const auto& hit : best) {
                if (!hit) continue;
                const Written& w = written[hit->edge];
                double lo = 1e18, hi = -1e18;
                for (const dvec2& p : pts)
                    for (std::size_t i = 0; i + 1 < w.path.size(); ++i) {
                        const dvec2 d = w.path[i + 1] - w.path[i];
                        const double l2 = glm::dot(d, d);
                        if (l2 < 1e-9) continue;
                        const double kk = glm::dot(p - w.path[i], d) / l2;
                        if (kk < 0.0 || kk > 1.0 || glm::length(p - (w.path[i] + d * kk)) > 20.0) continue;
                        const double x = w.at[i] + kk * (w.at[i + 1] - w.at[i]);
                        lo = std::min(lo, x), hi = std::max(hi, x);
                    }
                if (hi - lo < 20.0) continue;
                platformsOn.emplace_back(hit->edge, std::max(0.0, lo), std::min(w.length, hi));
                const int track = segs[w.seg].track;
                const bool screenDoors = track >= 0 && trackScreenDoors[std::size_t(track)];
                plats += std::format("{}\n    {{ \"id\": \"p{}\", \"edge\": \"{}\", \"from\": {}, \"to\": {}, \"side\": \"{}\"{} }}", plats.empty() ? "" : ",", ++platformCount, w.name,
                                     num(std::max(0.0, lo), 2), num(std::min(w.length, hi), 2), hit->side < 0 ? "left" : "right", screenDoors ? ", \"screenDoors\": true" : "");
                ++platformsWritten;
            }
        }
        // the way trains run an edge: +1 along it only, -1 against it only, 0 both (by the track's
        // name: 상행 / 하행 run one way; crossovers, sidings and the rest both)
        auto runs = [&](const Written& w) {
            const Segment& s = segs[w.seg];
            if (s.track < 0) return 0;
            const std::string& tn = trackNames[std::size_t(s.track)];
            const bool up = tn.find("상행") != std::string::npos, down = tn.find("하행") != std::string::npos;
            if (!up && !down) return 0;
            return (w.t1 > w.t0) == up ? 1 : -1;
        };
        // a station: a facility with switches. Its own signals take over from the block signals.
        const bool station = !part.section && switches > 0;
        // automatic block signals every 1.2 km on the running lines, for their direction
        int signalCount = 0;
        for (const Written& w : written) {
            const Segment& s = segs[w.seg];
            if (s.track < 0 || station) continue;
            const std::string& tn = trackNames[std::size_t(s.track)];
            const bool up = tn.find("상행") != std::string::npos, down = tn.find("하행") != std::string::npos;
            if (!up && !down) continue;
            const double ta = std::min(w.t0, w.t1), tb = std::max(w.t0, w.t1);
            for (double ts = std::ceil(ta / 1200.0) * 1200.0; ts < tb; ts += 1200.0) {
                const double frac = (ts - w.t0) / (w.t1 - w.t0);
                const double off = std::clamp(frac * w.length, 0.0, w.length);
                if (off < 5.0 || off > w.length - 5.0) continue;
                const bool forward = (w.t1 > w.t0) == up; // trains run along the edge
                sigs += std::format("{}\n    {{ \"id\": \"s{}\", \"edge\": \"{}\", \"offset\": {}, \"facing\": \"{}\", \"kind\": \"block\", \"aspects\": 5 }}", sigs.empty() ? "" : ",",
                                    ++signalCount, w.name, num(off, 2), forward ? "forward" : "backward");
                ++signalsWritten;
            }
        }
        // ---- station signalling (철도신호 규정: 장내·출발·입환신호기) and its interlocking routes
        //  * 장내 (home): on a running line where it enters the station (its port), 60 m in,
        //    facing the trains coming in.
        //  * 출발 (starting): 15 m past each end of a platform, for the way(s) the track is run.
        //  * 입환 (shunt): on a siding, 25 m before an end at a switch, facing it.
        //  * Routes: from each, along the track (every way the switches can lie) to the next signal
        //    facing the same way, the station's edge (a port) or a buffer stop; 2.5 km at most.
        std::string routesText;
        int routeCount = 0, stationSignals = 0;
        if (station) {
            struct Sig {
                std::string id;
                std::size_t k;
                double off;
                bool fwd;
                const char* kind;
                std::string track; // 선번호 (starting signals)
            };
            std::vector<Sig> list;
            // 선번호: the platform tracks' numbers, OSM railway:track_ref where the way has one,
            // else counted 1, 2, … across the station from the left of the line (the reference's
            // way; where the station building stands is not known)
            std::map<std::size_t, std::string> trackNo;
            {
                std::vector<std::pair<double, std::size_t>> across; // (side of the reference, written index)
                for (const auto& [k, lo, hi] : platformsOn) {
                    if (trackNo.contains(k) || std::ranges::any_of(across, [&](const auto& a) { return a.second == k; })) continue;
                    const Segment& s = segs[written[k].seg];
                    if (const auto w = osm->ways.find(s.way); w != osm->ways.end())
                        if (const auto tr = w->second.tags.find("railway:track_ref"); tr != w->second.tags.end() && !tr->second.empty() && tr->second.size() <= 3 &&
                                                                                       std::ranges::all_of(tr->second, [](char c) { return c >= '0' && c <= '9'; })) {
                            trackNo[k] = tr->second;
                            continue;
                        }
                    const long long mid = s.nodes[s.nodes.size() / 2];
                    if (const auto p = ll.find(mid); p != ll.end()) across.emplace_back(ref->nearest(ref->project(p->second)).second, k);
                }
                std::ranges::sort(across);
                int next = 1;
                for (const auto& [side, k] : across) {
                    while (std::ranges::any_of(trackNo, [&](const auto& q) { return q.second == std::to_string(next); })) ++next;
                    trackNo[k] = std::to_string(next++);
                }
            }
            auto near = [&](std::size_t k, double off, bool fwd) {
                return std::ranges::any_of(list, [&](const Sig& g) { return g.k == k && g.fwd == fwd && std::abs(g.off - off) < 30.0; });
            };
            auto add = [&](std::size_t k, double off, bool fwd, const char* kind, std::string track = {}) {
                off = std::clamp(off, 3.0, written[k].length - 3.0);
                if (written[k].length < 8.0 || near(k, off, fwd)) return;
                list.push_back({std::format("{}{}", kind[0] == 'h' ? "home" : kind[0] == 's' && kind[1] == 't' ? "start" : "shunt", list.size() + 1), k, off, fwd, kind, std::move(track)});
            };
            for (std::size_t k = 0; k < written.size(); ++k) { // 장내
                const Written& w = written[k];
                if (segs[w.seg].track < 0) continue;
                const Segment& s = segs[w.seg];
                for (const bool atStart : {true, false}) {
                    if (!portName.contains(atStart ? s.nodes.front() : s.nodes.back())) continue;
                    const bool fwd = atStart; // in from the port
                    if (const int r = runs(w); r != 0 && (r > 0) != fwd) continue;
                    const double in = std::min(60.0, w.length * 0.4);
                    add(k, atStart ? in : w.length - in, fwd, "home");
                }
            }
            for (const auto& [k, lo, hi] : platformsOn) { // 출발
                const int r = runs(written[k]);
                const std::string no = trackNo.contains(k) ? trackNo.at(k) : std::string();
                if (r >= 0) add(k, hi + 15.0, true, "starting", no);
                if (r <= 0) add(k, lo - 15.0, false, "starting", no);
            }
            for (std::size_t k = 0; k < written.size(); ++k) { // 입환
                const Written& w = written[k];
                if (segs[w.seg].track != -2 || w.length < 40.0) continue;
                const Segment& s = segs[w.seg];
                if (at[s.nodes.back()].size() >= 3) add(k, w.length - 25.0, true, "shunt");
                if (at[s.nodes.front()].size() >= 3) add(k, 25.0, false, "shunt");
            }
            for (const Sig& g : list) {
                const bool shunt = g.kind[1] == 'h' && g.kind[0] == 's';
                sigs += std::format("{}\n    {{ \"id\": \"{}\", \"edge\": \"{}\", \"offset\": {}, \"facing\": \"{}\", \"kind\": \"{}\", \"aspects\": {}{} }}", sigs.empty() ? "" : ",",
                                    g.id, written[g.k].name, num(g.off, 2), g.fwd ? "forward" : "backward", g.kind, shunt ? 2 : 5,
                                    g.track.empty() ? std::string() : std::format(", \"track\": \"{}\"", g.track));
                ++signalsWritten, ++stationSignals;
            }
            // the routes
            auto firstSignal = [&](std::size_t k, bool fwd, std::optional<double> after) -> const Sig* {
                const Sig* best = nullptr;
                for (const Sig& g : list) {
                    if (g.k != k || g.fwd != fwd) continue;
                    if (after && (fwd ? g.off <= *after + 1e-6 : g.off >= *after - 1e-6)) continue;
                    if (!best || (fwd ? g.off < best->off : g.off > best->off)) best = &g;
                }
                return best;
            };
            for (const Sig& entry : list) {
                int made = 0;
                struct Walk {
                    std::size_t k;
                    bool fwd;
                    std::vector<std::size_t> path;
                    double run;
                };
                std::vector<Walk> todo{{entry.k, entry.fwd, {entry.k}, entry.fwd ? written[entry.k].length - entry.off : entry.off}};
                while (!todo.empty() && made < 16) {
                    Walk wk = std::move(todo.back());
                    todo.pop_back();
                    const Sig* exit = firstSignal(wk.k, wk.fwd, wk.path.size() == 1 ? std::optional<double>(entry.off) : std::nullopt);
                    const Segment& s = segs[written[wk.k].seg];
                    const long long endNode = wk.fwd ? s.nodes.back() : s.nodes.front();
                    const auto nexts = link.find(End{wk.k, !wk.fwd});
                    const bool leaves = portName.contains(endNode), buffer = !leaves && (nexts == link.end() || nexts->second.empty());
                    if (exit || leaves || buffer) {
                        std::string path;
                        for (const std::size_t e : wk.path) path += (path.empty() ? "" : ", ") + q(written[e].name);
                        routesText += std::format("{}\n    {{ \"id\": \"r{}\", \"entry\": \"{}\"{}, \"path\": [{}] }}", routesText.empty() ? "" : ",", ++routeCount, entry.id,
                                                  exit ? std::format(", \"exit\": \"{}\"", exit->id) : std::string(), path);
                        ++made;
                        continue;
                    }
                    if (wk.run > 2500.0 || wk.path.size() > 40) continue;
                    for (const End& to : nexts->second) {
                        if (std::ranges::find(wk.path, to.first) != wk.path.end()) continue;
                        Walk nw{to.first, to.second, wk.path, wk.run + written[to.first].length};
                        nw.path.push_back(to.first);
                        todo.push_back(std::move(nw));
                    }
                }
            }
        }
        stationSignalsWritten += std::size_t(stationSignals), routesWritten += std::size_t(routeCount);

        // the drive: from the first facility's reference track to the last one's platform
        if (pi == 0 || pi + 1 == parts.size())
            for (const Written& w : written)
                if (segs[w.seg].track == 0) {
                    const std::string addr = std::format("{}:edge.{}@{}", part.id, w.name, num(std::min(w.length * 0.5, 100.0), 0));
                    if (pi == 0 && driveFrom.empty()) driveFrom = addr;
                    if (pi + 1 == parts.size()) driveTo = addr;
                }

        // the part's files
        const std::string leaf = part.id.substr(part.id.rfind('.') + 1);
        const fs::path pdir = outDir / (part.section ? "sections" : "facilities") / leaf;
        const std::string notice = "// ots_world_export가 OpenStreetMap 자료(© OpenStreetMap contributors, ODbL 1.0)와 DEM으로 만든 상세 선로입니다. 검증되지 않았습니다.\n";
        writeFile(pdir / (part.section ? "section.json" : "facility.json"),
                  notice + std::format("{{\n  \"id\": \"{}\",\n  \"uuid\": \"{}\",\n  \"frame\": {{ \"origin\": [{}, {}, {}] }},\n  \"completeness\": {{ \"topology\": \"detailed\", "
                                       "\"geometry\": \"approximate\", \"attributes\": \"approximate\", \"references\": \"approximate\"{}{} }},\n  \"verification\": \"unverified\",\n  "
                                       "\"existence\": \"existing\"\n}}\n",
                                       part.id, part.uuid, num(part.origin.x, 8), num(part.origin.y, 8), num(h0, 3), sigs.empty() ? "" : ", \"signals\": \"schematic\"",
                                       plats.empty() ? "" : ", \"platforms\": \"approximate\""));
        writeFile(pdir / "topology.json", notice + topo);
        writeFile(pdir / "geometry.json", notice + geo);
        writeFile(pdir / "attributes.json", notice + std::format("{{\n  \"default\": {{ \"gauge\": 1435, \"electrification\": \"ac25k\", \"signalling\": \"ats\", "
                                                                 "\"maxSpeedKmh\": 150, \"axleLoadT\": 22 }}{}\n}}\n",
                                                                 attr.empty() ? "" : ",\n  \"edges\": {" + attr + "\n  }"));
        std::vector<std::string> comps{"topology", "geometry", "attributes"};
        if (!ports.empty()) writeFile(pdir / "ports.json", notice + "{\n  \"ports\": [" + ports + "\n  ]\n}\n"), comps.push_back("ports");
        // ---- signs (표지) and neutral sections (절연구간)
        std::string signsText, neutralText;
        int signCount = 0, neutralCount = 0;
        auto sign = [&](std::size_t k, double off, bool fwd, std::string_view kind, const std::string& text = {}) {
            const Written& w = written[k];
            if (off < 1.0 || off > w.length - 1.0) return;
            signsText += std::format("{}\n    {{ \"id\": \"g{}\", \"edge\": \"{}\", \"offset\": {}, \"facing\": \"{}\", \"kind\": \"{}\"{} }}", signsText.empty() ? "" : ",",
                                     ++signCount, w.name, num(off, 2), fwd ? "forward" : "backward", kind, text.empty() ? std::string() : std::format(", \"text\": \"{}\"", text));
        };
        auto speedOfEdge = [&](std::size_t k) { const Segment& s = segs[written[k].seg]; return s.track < 0 ? 45.0 : s.maxSpeed; };
        for (std::size_t k = 0; k < written.size(); ++k) {
            const Written& w = written[k];
            const Segment& s = segs[w.seg];
            const int r = runs(w);
            // 절연구간: every neutralEvery m of the line's chainage, on the running lines between
            // stations: 22 m without power (교-교); in the way trains run 타행 100 m before it and its
            // 예고 400 m before that, the 절연구간 sign at its start, 역행 400 m after (a train's length)
            if (neutralEvery > 0.0 && !station && s.track >= 0 && r != 0) {
                const double ta = std::min(w.t0, w.t1), tb = std::max(w.t0, w.t1);
                for (double ts = std::ceil(ta / neutralEvery) * neutralEvery; ts < tb; ts += neutralEvery) {
                    if (w.length < 1300.0) break;
                    const double x = std::clamp((ts - w.t0) / (w.t1 - w.t0) * w.length, 610.0, w.length - 670.0), x1 = x + 22.0;
                    neutralText += std::format("{}\n    {{ \"id\": \"n{}\", \"edge\": \"{}\", \"from\": {}, \"to\": {} }}", neutralText.empty() ? "" : ",", ++neutralCount, w.name,
                                               num(x, 2), num(x1, 2));
                    const bool f = r > 0;
                    sign(k, f ? x - 500.0 : x1 + 500.0, f, "neutral_warning");
                    sign(k, f ? x - 100.0 : x1 + 100.0, f, "neutral_off");
                    sign(k, f ? x : x1, f, "neutral_start");
                    sign(k, f ? x1 + 400.0 : x - 400.0, f, "neutral_on");
                    ++neutralsWritten;
                }
            }
            // 속도제한: where the line speed changes, at the edge's start for the trains entering
            // it (the edge before: the same track's at that node, in this part)
            if (s.track >= 0 && speedOfEdge(k) > 0.0)
                for (const bool atStart : {true, false}) {
                    if (r != 0 && (r > 0) != atStart) continue;
                    const long long n = atStart ? s.nodes.front() : s.nodes.back();
                    if (portName.contains(n)) continue;
                    double before = -1.0;
                    for (const auto& [j, js] : at[n])
                        if (j != k && segs[written[j].seg].track == s.track) before = speedOfEdge(j);
                    if (before < 0.0 || std::abs(before - speedOfEdge(k)) < 1.0) continue;
                    sign(k, atStart ? 5.0 : w.length - 5.0, atStart, "speed", std::format("{:.0f}", speedOfEdge(k)));
                }
            // 차막이: a siding's dead end
            if (s.track == -2)
                for (const bool atStart : {true, false}) {
                    const long long n = atStart ? s.nodes.front() : s.nodes.back();
                    if (n < 0 || portName.contains(n) || at[n].size() != 1) continue;
                    sign(k, atStart ? 2.0 : w.length - 2.0, !atStart, "buffer");
                }
        }
        // 정지위치: 10 m before a platform's end, for each way the track is run
        for (const auto& [k, lo, hi] : platformsOn) {
            const int r = runs(written[k]);
            if (r >= 0) sign(k, hi - 10.0, true, "stop");
            if (r <= 0) sign(k, lo + 10.0, false, "stop");
        }
        signsWritten += std::size_t(signCount);
        if (!signsText.empty() || !neutralText.empty()) {
            std::string body = notice + "{\n  \"signs\": [" + signsText + "\n  ]";
            if (!neutralText.empty()) body += ",\n  \"neutralSections\": [" + neutralText + "\n  ]";
            writeFile(pdir / "signs.json", body + "\n}\n"), comps.push_back("signs");
        }
        if (!plats.empty()) writeFile(pdir / "platforms.json", notice + "{\n  \"platforms\": [" + plats + "\n  ]\n}\n"), comps.push_back("platforms");
        if (!sigs.empty()) writeFile(pdir / "signals.json", notice + "{\n  \"signals\": [" + sigs + "\n  ]\n}\n"), comps.push_back("signals");
        if (!routesText.empty()) writeFile(pdir / "interlocking.json", notice + "{\n  \"routes\": [" + routesText + "\n  ]\n}\n"), comps.push_back("interlocking");
        if (!refs.empty())
            writeFile(pdir / "references.json", notice + std::format("{{\n  \"references\": [\n    {{ \"line\": \"{}\", \"ref\": \"{}\", \"intervals\": [{}\n      ] }}\n  ]\n}}\n", lineId,
                                                                     refId, refs)),
                comps.push_back("references");
        implemented[part.id] = comps;
    }
    for (const auto& [n, ps] : portParts)
        if (ps.size() == 2) connections.emplace_back(ps[0] + ":port." + portName.at(n), ps[1] + ":port." + portName.at(n));

    // ---- the package
    std::string impl;
    for (const Part& p : parts) {
        const auto it = implemented.find(p.id);
        if (it == implemented.end()) continue;
        std::string comps;
        for (const std::string& c : it->second) comps += (comps.empty() ? "" : ", ") + q(c);
        impl += std::format("{}\n    {{ \"resource\": \"{}\", \"components\": [{}] }}", impl.empty() ? "" : ",", p.id, comps);
    }
    const std::string macroId = macroManifest->str("id"), macroVersion = macroManifest->str("version", "0.1.0");
    writeFile(outDir / "manifest.json",
              std::format("// ots_world_export: 상세 선로 패키지 (© OpenStreetMap contributors, ODbL 1.0). 검증되지 않았습니다.\n{{\n  \"format\": \"ots-package\",\n  \"formatVersion\": 1,\n  "
                          "\"id\": \"{}\",\n  \"version\": \"0.1.0\",\n  \"type\": \"infrastructure\",\n  \"defaultLocale\": \"ko_kr\",\n  \"implements\": [{}\n  ],\n  \"requires\": [\n    {{ "
                          "\"id\": \"{}\", \"version\": \">={}\" }}\n  ],\n  \"schema\": {{ \"topology\": 1, \"geometry\": 1 }}\n}}\n",
                          package, impl, macroId, macroVersion));
    std::string conns;
    for (const auto& [a, b] : connections) conns += std::format("{}\n    {{ \"a\": \"{}\", \"b\": \"{}\" }}", conns.empty() ? "" : ",", a, b);
    writeFile(outDir / "connections.json", "{\n  \"connections\": [" + conns + "\n  ]\n}\n");
    phx::log::info("wrote {}: {} parts, {} edges, {} connections, {} platforms, {} signals; edge ends within {:.2e} m of their nodes", outDir.string(), implemented.size(),
                   edgesWritten, connections.size(), platformsWritten, signalsWritten, worstEnd);
    phx::log::info("station signalling: {} home / starting / shunt signals, {} routes", stationSignalsWritten, routesWritten);
    phx::log::info("alignment: curvature rate (1/m²) on the running lines: worst {:.2e} → {:.2e}, mean of the edges' worst {:.2e} → {:.2e}, edges over 2e-4: {} → {} of {}",
                   lineRateBefore, lineRateAfter, sumBefore / std::max<std::size_t>(1, lineEdges), sumAfter / std::max<std::size_t>(1, lineEdges), steepBefore, steepJoints, lineEdges);
    phx::log::info("alignment: curvature jump where two edges of a track meet ({}): worst {:.2e} → {:.2e} /m, over 1e-3: {} → {} ({} edges not faired); the fairing moved the track up to {:.2f} m", joins, jumpBefore, jumpAfter, bigBefore, bigAfter, fairFailures, fairShift);
    if (!pairGaps.empty()) {
        std::ranges::sort(pairGaps);
        double sum = 0.0;
        for (const double g : pairGaps) sum += g;
        const double mean = sum / double(pairGaps.size());
        std::size_t within = 0;
        std::array<std::size_t, 4> bins{};
        for (const double g : pairGaps) {
            const double e = std::abs(g - trackSpacing);
            within += e <= 0.1;
            ++bins[e <= 0.1 ? 0 : e <= 0.3 ? 1 : e <= 1.0 ? 2 : 3];
        }
        phx::log::info("double track as built: off the spacing ≤0.1 m {}, 0.1–0.3 m {}, 0.3–1 m {}, over 1 m {}", bins[0], bins[1], bins[2], bins[3]);
        phx::log::info("double track as built: {} samples, mean {:.2f} m, 1% {:.2f} / median {:.2f} / 99% {:.2f} m, {:.0f}% within ±0.1 m of {:.1f}", pairGaps.size(), mean,
                       pairGaps[pairGaps.size() / 100], pairGaps[pairGaps.size() / 2], pairGaps[pairGaps.size() * 99 / 100], 100.0 * double(within) / double(pairGaps.size()), trackSpacing);
    }
    phx::log::info("alignment: the following runs up to {:.2f} m off the OSM line, {} edges over 0.5 m; 60 m away from the ends up to {:.2f} m, {} edges over 0.5 m", followWorst, followOver, midWorst, midOver);
    phx::log::info("alignment: tracks alongside each other were as close as {:.2f} m (spread to 4.1 m); edge pairs closer than 3.4 m away from their ends: {} → {}",
                   spacingWorst, closeBefore, closeAfter);
    phx::log::info("running lines: {} edges one way (상행 / 하행)", oneWayEdges);
    phx::log::info("signs: {} (절연구간 {} every {:.0f} m)", signsWritten, neutralsWritten, neutralEvery);
    phx::log::info("cant: {} edges canted (design speed {:.0f} km/h, up to {:.0f} mm)", cantEdges, designSpeed, std::abs(maxCantSeen));
    phx::log::info("drive: from {} to {}", driveFrom, driveTo);
    return 0;
}
