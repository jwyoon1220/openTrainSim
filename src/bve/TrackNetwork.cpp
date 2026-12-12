#include "bve/TrackNetwork.hpp"

#include "bve/Route.hpp"

#include <algorithm>
#include <cmath>
#include <map>
#include <tuple>

namespace ots {

// ---------------------------------------------------------------- paths

namespace {

// Lateral offset of a turnout lead d metres past the toe: a circular curve of radius R up to
// the frog angle a, then straight on.
double lead(double d, double R, double a) {
    const double xc = R * std::sin(a), yc = R * (1.0 - std::cos(a));
    if (d <= xc) return R - std::sqrt(std::max(R * R - d * d, 0.0));
    return yc + (d - xc) * std::tan(a);
}

double leadInverse(double y, double R, double a) {
    const double xc = R * std::sin(a), yc = R * (1.0 - std::cos(a));
    if (y <= yc) return std::sqrt(std::max(R * R - (R - y) * (R - y), 0.0));
    return xc + (y - yc) / std::tan(a);
}

} // namespace

u64 TrackPath::contentHash() const {
    if (hash_) return hash_;
    u64 h = 1469598103934665603ull;
    auto mix = [&](const void* p, std::size_t n) {
        for (std::size_t i = 0; i < n; ++i) h = (h ^ static_cast<const unsigned char*>(p)[i]) * 1099511628211ull;
    };
    const double v[] = {s0, length, from, to, radius, angle, speed, bladeStart, bladeEnd, connecting ? 1.0 : 0.0};
    mix(v, sizeof v);
    if (!profile.empty()) mix(profile.data(), profile.size() * sizeof(glm::dvec2));
    return hash_ = h ? h : 1;
}

double TrackPath::offsetAt(double s) const {
    if (!profile.empty()) { // a parallel track: piecewise linear through the surveyed offsets
        if (s <= profile.front().x) return profile.front().y;
        if (s >= profile.back().x) return profile.back().y;
        const auto it = std::ranges::upper_bound(profile, s, {}, [](const glm::dvec2& p) { return p.x; });
        const glm::dvec2 &a = *(it - 1), &b = *it;
        return a.y + (b.y - a.y) * (s - a.x) / std::max(b.x - a.x, 1e-9);
    }
    const double d = std::clamp(s - s0, 0.0, length);
    const double delta = to - from, h = std::abs(delta);
    const double y = d <= 0.5 * length ? lead(d, radius, angle) : h - lead(length - d, radius, angle);
    return from + (delta < 0.0 ? -y : y);
}

double TrackPath::reach(double dy) const { return s0 + leadInverse(dy, radius, angle); }

std::shared_ptr<TrackPath> makeTrackPath(double s0, double from, double to, double radius, double angle) {
    auto p = std::make_shared<TrackPath>();
    p->s0 = s0, p->from = from, p->to = to, p->radius = radius, p->angle = angle;
    p->length = 2.0 * leadInverse(0.5 * std::abs(to - from), radius, angle);
    p->speed = std::sqrt(0.04 * 9.8 * radius); // v = √(f·g·R), f = 0.04 g, no cant
    return p;
}

// ---------------------------------------------------------------- graph

void TrackNetwork::build(const std::vector<Piece>& pieces, const std::vector<double>& lineEnds, double spacing, const std::vector<TrackJoin>& joins) {
    edges.clear(), nodes.clear(), switches.clear(), foulings.clear(), looseJoins.clear();
    foulingSpacing = spacing;
    constexpr double kEps = 1e-3;
    // a turnout ends on a surveyed (profile) track if their offsets agree this closely there
    constexpr double kSnap = 0.15;
    auto endOf = [&](u32 line) { return line < lineEnds.size() ? lineEnds[line] : lineEnds.empty() ? 0.0 : lineEnds.front(); };
    // junction points per line: (s, offset)
    std::vector<std::tuple<u32, double, double>> joinPoints;
    for (const TrackJoin& j : joins) joinPoints.emplace_back(j.lineA, j.sA, j.offA), joinPoints.emplace_back(j.lineB, j.sB, j.offB);
    // split parallel tracks where a path ends on them, or a junction lies on them
    std::vector<Piece> parts;
    for (const Piece& p : pieces) {
        Piece q = p;
        q.s0 = std::max(q.s0, 0.0), q.s1 = std::min(q.s1, endOf(q.line));
        if (q.s1 - q.s0 < kEps) continue;
        if (q.path && q.path->connecting) {
            parts.push_back(q);
            continue;
        }
        std::vector<double> cuts{q.s0, q.s1};
        auto offsetOf = [&](double s) { return q.path ? q.path->offsetAt(s) : q.offset; };
        const double tol = q.path ? kSnap : kEps;
        for (const Piece& o : pieces) {
            if (!o.path || !o.path->connecting || o.line != q.line) continue;
            if (o.s0 > q.s0 + kEps && o.s0 < q.s1 - kEps && std::abs(o.path->from - offsetOf(o.s0)) < tol) cuts.push_back(o.s0);
            if (o.s1 > q.s0 + kEps && o.s1 < q.s1 - kEps && std::abs(o.path->to - offsetOf(o.s1)) < tol) cuts.push_back(o.s1);
        }
        for (const auto& [line, js, jo] : joinPoints)
            if (line == q.line && js > q.s0 + kEps && js < q.s1 - kEps && std::abs(jo - offsetOf(js)) < kSnap) cuts.push_back(js);
        std::ranges::sort(cuts);
        for (std::size_t i = 0; i + 1 < cuts.size(); ++i)
            if (cuts[i + 1] - cuts[i] > kEps) parts.push_back({cuts[i], cuts[i + 1], q.offset, q.path, q.line});
    }
    // nodes at the ends, identified by line, s to the millimetre and the offset within kSnap (a
    // turnout meets a surveyed track whose offset there is a few centimetres off its nominal one)
    std::map<std::pair<u32, long long>, std::vector<u32>> ids;
    constexpr long long kSnapS = 500; // mm along the track: a surveyed track's end vs a turnout's
    auto find = [&](u32 line, double s, double offset) -> std::optional<u32> {
        const long long key = std::llround(s * 1000.0);
        for (auto it = ids.lower_bound({line, key - kSnapS}); it != ids.end() && it->first.first == line && it->first.second <= key + kSnapS; ++it)
            for (const u32 n : it->second)
                if (std::abs(nodes[n].offset - offset) < kSnap) return n;
        return std::nullopt;
    };
    auto node = [&](u32 line, double s, double offset) {
        if (const auto n = find(line, s, offset)) return *n;
        ids[{line, std::llround(s * 1000.0)}].push_back(u32(nodes.size()));
        nodes.push_back({line, s, offset, {}, {}});
        return u32(nodes.size() - 1);
    };
    for (const Piece& p : parts) {
        TrackEdge e;
        e.line = p.line, e.s0 = p.s0, e.s1 = p.s1, e.offset = p.offset, e.path = p.path;
        e.node0 = node(p.line, p.s0, e.offsetAt(p.s0));
        e.node1 = node(p.line, p.s1, e.offsetAt(p.s1));
        // a piece of a parallel track shorter than the node snap (a cut a few centimetres from a
        // turnout end): both its ends are one node already, so it would only make a loop there
        // and a switch that does not exist
        if (e.node0 == e.node1 && !e.connecting()) continue;
        const u32 id = u32(edges.size());
        nodes[e.node0].plus.push_back(id);
        nodes[e.node1].minus.push_back(id);
        edges.push_back(std::move(e));
    }
    // junctions: one node for both lines (the first line's frame); the other line's edges lie on
    // the opposite sides when its s runs the other way
    for (const TrackJoin& j : joins) {
        const auto a = find(j.lineA, j.sA, j.offA), b = find(j.lineB, j.sB, j.offB);
        if (!a || !b || *a == *b) {
            looseJoins.push_back(j);
            continue;
        }
        TrackNode& A = nodes[*a];
        TrackNode& B = nodes[*b];
        for (const u32 e : B.plus) (j.same ? A.plus : A.minus).push_back(e);
        for (const u32 e : B.minus) (j.same ? A.minus : A.plus).push_back(e);
        for (const u32 e : B.plus) edges[e].node0 = *a;
        for (const u32 e : B.minus) edges[e].node1 = *a;
        B.plus.clear(), B.minus.clear();
    }
    looseEnds.clear();
    for (const TrackEdge& e : edges) {
        if (!e.connecting()) continue;
        for (const u32 n : {e.node0, e.node1})
            if (nodes[n].plus.size() + nodes[n].minus.size() < 2 && nodes[n].s > kEps && nodes[n].s < endOf(nodes[n].line) - kEps) looseEnds.push_back({nodes[n].s, nodes[n].offset});
    }
    // switches: a direction with two ways on; the through (parallel) track is normal
    for (u32 n = 0; n < nodes.size(); ++n) {
        for (const int dir : {1, -1}) {
            std::vector<u32>& ways = dir > 0 ? nodes[n].plus : nodes[n].minus;
            const std::vector<u32>& from = dir > 0 ? nodes[n].minus : nodes[n].plus;
            if (ways.size() < 2 || from.empty()) continue;
            std::ranges::stable_sort(ways, {}, [&](u32 e) { return edges[e].line != nodes[n].line ? 2 : edges[e].path ? 1 : 0; });
            switches.push_back({{}, n, dir, ways, 0});
        }
    }
    // fouling zones: every pair of overlapping edges (one at least a path) closer than the spacing
    constexpr double kStep = 0.25;
    for (u32 i = 0; i < edges.size(); ++i)
        for (u32 j = i + 1; j < edges.size(); ++j) {
            const TrackEdge &a = edges[i], &b = edges[j];
            if (!a.connecting() && !b.connecting()) continue; // parallel tracks never foul one another
            if (a.line != b.line) continue;
            const double lo = std::max(a.s0, b.s0), hi = std::min(a.s1, b.s1);
            if (hi - lo < kStep) continue;
            auto close = [&](double s) { return std::abs(a.offsetAt(s) - b.offsetAt(s)) < spacing; };
            std::optional<double> start;
            auto finish = [&](double end, bool clearEnd) {
                TrackFouling f{i, j, *start, end, {}};
                if (*start > lo + 1e-6) f.marks.push_back(*start); // closing in mid-way (a diamond)
                if (clearEnd) f.marks.push_back(end);
                foulings.push_back(std::move(f));
                start.reset();
            };
            for (double s = lo;; s = std::min(s + kStep, hi)) {
                if (close(s) && !start) start = s;
                else if (!close(s) && start) finish(s, true);
                if (s >= hi) break;
            }
            if (start) finish(hi, false);
        }
    // a switch stays locked while a train is between its toe and the fouling points beyond it
    for (TrackSwitch& sw : switches) {
        const double toe = nodes[sw.node].s;
        for (const TrackFouling& f : foulings) {
            const bool involved = std::ranges::find(sw.options, f.a) != sw.options.end() || std::ranges::find(sw.options, f.b) != sw.options.end();
            if (!involved) continue;
            if (sw.dir > 0 ? f.lo > toe + 1.0 : f.hi < toe - 1.0) continue; // only the zones that begin at this toe
            const double reach = sw.dir > 0 ? f.hi - toe : toe - f.lo;
            if (reach > 0.0 && reach < 2000.0) sw.clearance = std::max(sw.clearance, reach + 5.0);
        }
    }
    sideFoulings.assign(edges.size(), {});
    for (u32 k = 0; k < foulings.size(); ++k) {
        const TrackFouling& f = foulings[k];
        if (edges[f.a].main() == edges[f.b].main()) continue;
        sideFoulings[edges[f.a].main() ? f.b : f.a].push_back(k);
    }
}

void TrackNetwork::lockJunctions(const Route& route) {
    constexpr double kStep = 0.5, kMaxReach = 500.0;
    // the point `d` metres from a switch's node along one of its ways (the switches as they start)
    auto along = [&](u32 node, u32 edge, double d) -> std::optional<glm::dvec3> {
        int dir = edges[edge].node0 == node ? 1 : -1;
        double s = dir > 0 ? edges[edge].s0 : edges[edge].s1;
        for (int hops = 0; hops < 64; ++hops) {
            const TrackEdge& e = edges[edge];
            const double room = dir > 0 ? e.s1 - s : s - e.s0;
            if (d <= room) return pose(route, edge, s + dir * d).position;
            d -= room;
            const auto st = next(edge, dir);
            if (!st) return std::nullopt;
            edge = st->edge, dir = st->dir;
            s = dir > 0 ? edges[edge].s0 : edges[edge].s1;
        }
        return std::nullopt;
    };
    for (TrackSwitch& sw : switches) {
        if (sw.clearance > 0.0 || sw.options.size() < 2) continue;
        // no fouling zone begins here (a junction of two lines): locked until the ways are the
        // fouling spacing apart
        double reach = 0.0;
        for (std::size_t k = 1; k < sw.options.size(); ++k)
            for (double d = kStep; d <= kMaxReach; d += kStep) {
                const auto a = along(sw.node, sw.options[0], d), b = along(sw.node, sw.options[k], d);
                if (!a || !b || glm::distance(*a, *b) >= foulingSpacing) {
                    reach = std::max(reach, d);
                    break;
                }
                if (d + kStep > kMaxReach) reach = kMaxReach;
            }
        sw.clearance = reach + 5.0;
    }
}

std::optional<TrackStep> TrackNetwork::next(u32 edge, int dir, const std::vector<u8>* positions) const {
    const u32 at = nodeAhead(edge, dir);
    const TrackNode& n = nodes[at];
    // arriving from one side, the ways on are on the other
    const bool fromMinus = std::ranges::find(n.minus, edge) != n.minus.end();
    const std::vector<u32>& ways = fromMinus ? n.plus : n.minus;
    if (ways.empty()) return std::nullopt;
    u32 pick = ways.front();
    if (ways.size() > 1)
        if (const auto sw = switchAt(at, fromMinus ? 1 : -1)) {
            const TrackSwitch& s = switches[*sw];
            const u8 pos = positions && *sw < positions->size() ? (*positions)[*sw] : s.initial;
            pick = s.options[std::min<std::size_t>(pos, s.options.size() - 1)];
        }
    return TrackStep{pick, edges[pick].node0 == at ? 1 : -1};
}

std::optional<std::size_t> TrackNetwork::switchAhead(u32 edge, int dir) const {
    const u32 at = nodeAhead(edge, dir);
    const bool fromMinus = std::ranges::find(nodes[at].minus, edge) != nodes[at].minus.end();
    return switchAt(at, fromMinus ? 1 : -1);
}

std::optional<u32> TrackNetwork::edgeAt(double s, double offset, u32 line) const {
    for (u32 i = 0; i < edges.size(); ++i) {
        const TrackEdge& e = edges[i];
        if (e.line == line && !e.path && std::abs(e.offset - offset) < 1e-3 && s >= e.s0 && s <= e.s1) return i;
    }
    // a surveyed track (its offset varies along it): the one passing within half a metre
    for (u32 i = 0; i < edges.size(); ++i) {
        const TrackEdge& e = edges[i];
        if (e.line == line && e.path && !e.path->connecting && s >= e.s0 && s <= e.s1 && std::abs(e.offsetAt(s) - offset) < 0.5) return i;
    }
    return std::nullopt;
}

std::optional<std::size_t> TrackNetwork::switchAt(u32 node, int dir) const {
    for (std::size_t i = 0; i < switches.size(); ++i)
        if (switches[i].node == node && switches[i].dir == dir) return i;
    return std::nullopt;
}

TrackPose TrackNetwork::pose(const Route& route, u32 edge, double s) const {
    const TrackEdge& e = edges[edge];
    TrackPose p = route.poseOn(e.line, s);
    double o = e.offsetAt(s);
    if (std::abs(o) < 1e-6 && !e.path) return p;
    // curve spacing widening of parallel tracks (as the track mesh: 50/R m outwards)
    if (!e.path && p.curveRadius != 0.0) // inner side: right of rail 0 on a right-hand curve
        o += (o > 0.0 ? 1.0 : -1.0) * curveSpacingWidening(p.curveRadius, p.cant, 0.0, (o > 0.0) == (p.curveRadius > 0.0));
    const double slope = e.path ? e.offsetAt(s + 0.5) - e.offsetAt(s - 0.5) : 0.0; // lateral m per m
    p.position += p.side * o;
    if (slope != 0.0) {
        p.direction = glm::normalize(p.direction + p.side * slope);
        p.side = glm::normalize(glm::cross(p.up, p.direction));
        p.up = glm::cross(p.direction, p.side);
        if (e.connecting()) p.cant = 0.0;
    }
    return p;
}

} // namespace ots
