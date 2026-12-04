#include "rail/MacroRouting.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <limits>
#include <map>
#include <queue>
#include <span>
#include <unordered_map>

namespace ots::rail {

namespace {

constexpr double kInf = std::numeric_limits<double>::infinity();

// The offset on edge e nearest (horizontally) to a point given in the edge's own frame.
std::pair<double, double> nearestOn(const RailSnapshot& s, EdgeHandle e, glm::dvec2 target) {
    const Alignment& a = s.alignment(e);
    const double len = a.length();
    auto dist = [&](double off) { return glm::length(a.at(off).en - target); };
    double best = 0.0, bestD = dist(0.0);
    for (double off = 5.0; off < len; off += 5.0)
        if (const double d = dist(off); d < bestD) best = off, bestD = d;
    if (const double d = dist(len); d < bestD) best = len, bestD = d;
    // golden-section refinement in the 10 m around it (one new evaluation per step)
    constexpr double kG = 0.6180339887498949;
    double lo = std::max(0.0, best - 5.0), hi = std::min(len, best + 5.0);
    double m1 = hi - kG * (hi - lo), m2 = lo + kG * (hi - lo), d1 = dist(m1), d2 = dist(m2);
    for (int i = 0; i < 40; ++i) {
        if (d1 < d2) hi = m2, m2 = m1, d2 = d1, m1 = hi - kG * (hi - lo), d1 = dist(m1);
        else lo = m1, m1 = m2, d1 = d2, m2 = lo + kG * (hi - lo), d2 = dist(m2);
    }
    const double off = 0.5 * (lo + hi), d = dist(off);
    return d < bestD ? std::pair{off, d} : std::pair{best, bestD};
}

// Shortest run along the track from `from` (either way) to `to`, every transition allowed
// (switches set as needed), never onto an edge of a part in `blocked`. The search stays near the
// two facilities, so its state is a hash map, not an array over the whole world.
// The shortest run from any of `from` to any of `to` (both ways out of every start, no reversing).
std::optional<double> trackDistance(const RailSnapshot& s, std::span<const TrackPosition> from, std::span<const TrackPosition> to, const std::vector<bool>& blockedPart) {
    const Topology& t = s.topology;
    std::unordered_map<u32, double> dist; // state 2e + dir: about to run edge e that way from its entry
    using Item = std::pair<double, u32>;
    std::priority_queue<Item, std::vector<Item>, std::greater<>> q;
    std::unordered_map<u32, std::vector<double>> goals; // edge → offsets of the targets on it
    for (const TrackPosition& g : to) goals[g.edge.index()].push_back(g.offset);
    auto relaxExit = [&](EdgeHandle e, Direction d, double cost) {
        for (const Topology::Transition& x : t.transitionsFrom(Topology::exitPort(e, d))) {
            const Topology::Port& p = t.port(x.to);
            if (blockedPart[s.edgePart[p.edge.index()]] && !goals.contains(p.edge.index())) continue;
            const u32 st = p.edge.index() * 2 + (p.end == EdgeEnd::Start ? 0 : 1);
            const auto [it, added] = dist.try_emplace(st, cost);
            if (added || cost < it->second) it->second = cost, q.push({cost, st});
        }
    };
    // the goal is reached from either end of its edge: keep the best and stop once nothing cheaper is left
    double best = kInf;
    for (const TrackPosition& f : from) {
        if (const auto it = goals.find(f.edge.index()); it != goals.end())
            for (const double o : it->second) best = std::min(best, std::abs(o - f.offset));
        const double len = t.edge(f.edge).length;
        relaxExit(f.edge, Direction::Forward, len - f.offset);
        relaxExit(f.edge, Direction::Backward, f.offset);
    }
    while (!q.empty()) {
        const auto [c, st] = q.top();
        q.pop();
        if (c >= best) break;
        if (c > dist[st]) continue;
        const EdgeHandle e(st / 2);
        const Direction d = st % 2 ? Direction::Backward : Direction::Forward;
        const double l = t.edge(e).length;
        if (const auto it = goals.find(e.index()); it != goals.end()) {
            for (const double o : it->second) best = std::min(best, c + (d == Direction::Forward ? o : l - o));
            continue;
        }
        relaxExit(e, d, c + l);
    }
    if (best == kInf) return std::nullopt;
    return best;
}

} // namespace

const char* name(LinkValidation v) {
    switch (v) {
    case LinkValidation::Confirmed: return "confirmed";
    case LinkValidation::Mismatch: return "mismatch";
    default: return "unverified";
    }
}

std::optional<MacroRoutingGraph::Route> MacroRoutingGraph::route(u32 from, u32 to, bool microOnly) const {
    if (from >= facilities || to >= facilities) return std::nullopt;
    // arcs by facility (CSR): O(arcs) once, not per facility visited
    std::vector<u32> first(facilities + 1, 0), arcOf(arcs.size() * 2);
    for (const Arc& a : arcs) ++first[a.a + 1], ++first[a.b + 1];
    for (std::size_t f = 0; f < facilities; ++f) first[f + 1] += first[f];
    {
        std::vector<u32> fill(first.begin(), first.end() - 1);
        for (u32 i = 0; i < arcs.size(); ++i) arcOf[fill[arcs[i].a]++] = i, arcOf[fill[arcs[i].b]++] = i;
    }
    std::vector<double> dist(facilities, kInf);
    std::vector<std::size_t> via(facilities, arcs.size());
    using Item = std::pair<double, u32>;
    std::priority_queue<Item, std::vector<Item>, std::greater<>> q;
    dist[from] = 0.0, q.push({0.0, from});
    while (!q.empty()) {
        const auto [c, f] = q.top();
        q.pop();
        if (c > dist[f]) continue;
        for (u32 k = first[f]; k < first[f + 1]; ++k) {
            const u32 i = arcOf[k];
            const Arc& a = arcs[i];
            if (microOnly && !a.micro) continue;
            const u32 other = a.a == f ? a.b : a.b == f ? a.a : u32(facilities);
            if (other == facilities || c + a.length >= dist[other]) continue;
            dist[other] = c + a.length, via[other] = i, q.push({dist[other], other});
        }
    }
    if (dist[to] == kInf) return std::nullopt;
    Route r;
    r.length = dist[to];
    for (u32 f = to; f != from;) {
        r.facilities.push_back(f);
        const Arc& a = arcs[via[f]];
        r.estimated = r.estimated || !a.micro;
        f = a.a == f ? a.b : a.a;
    }
    r.facilities.push_back(from);
    std::ranges::reverse(r.facilities);
    return r;
}

MacroVerification verifyMacro(const RailSnapshot& s, const content::MacroNetwork& net, content::Report& report) {
    MacroVerification v;
    v.links.assign(net.links.size(), LinkValidation::Unverified);
    v.microLength.assign(net.links.size(), std::numeric_limits<double>::quiet_NaN());
    // anchors
    std::vector<std::optional<std::size_t>> anchorOf(net.facilities.size());
    for (std::size_t f = 0; f < net.facilities.size(); ++f) {
        const content::Facility& fac = net.facilities[f];
        const auto part = s.findPart(fac.id);
        if (!part) continue;
        const Part& p = s.parts[*part];
        const glm::dvec2 target = s.frames[p.frame].map().forward(fac.lat, fac.lon);
        FacilityAnchor best{f, *part, {}, kInf};
        for (u32 e = p.firstEdge; e < p.firstEdge + p.edgeCount; ++e) {
            const auto [off, d] = nearestOn(s, EdgeHandle(e), target);
            if (d < best.distanceM) best.at = {EdgeHandle(e), off}, best.distanceM = d;
        }
        if (best.distanceM == kInf) continue;
        for (u32 e = p.firstEdge; e < p.firstEdge + p.edgeCount; ++e) {
            const auto [off, d] = nearestOn(s, EdgeHandle(e), target);
            if (d <= best.distanceM + 25.0) best.tracks.push_back({EdgeHandle(e), off}); // the station's tracks side by side
        }
        if (best.distanceM > fac.accuracyM + 50.0)
            report.warnings.push_back(std::format("{}: its track is {:.0f} m from its macro position (accuracy {:.0f} m)", fac.id.str(), best.distanceM, fac.accuracyM));
        anchorOf[f] = v.anchors.size();
        v.anchors.push_back(best);
    }
    // links
    std::vector<bool> facilityPart(s.parts.size(), false);
    for (const Part& p : s.parts) facilityPart[std::size_t(&p - s.parts.data())] = !p.section;
    std::map<Address, std::size_t> facilityByAddress;
    for (std::size_t i = 0; i < net.facilities.size(); ++i) facilityByAddress.try_emplace(net.facilities[i].id, i);
    auto facilityIndex = [&](const Address& a) -> std::optional<std::size_t> {
        const auto it = facilityByAddress.find(a);
        if (it == facilityByAddress.end()) return std::nullopt;
        return it->second;
    };
    v.graph.facilities = net.facilities.size();
    for (std::size_t li = 0; li < net.links.size(); ++li) {
        const content::MacroLink& l = net.links[li];
        const auto a = facilityIndex(l.a), b = facilityIndex(l.b);
        if (!a || !b) continue;
        const content::Facility& fa = net.facilities[*a];
        const content::Facility& fb = net.facilities[*b];
        const double geodesic = content::geodesicDistance(fa.lat, fa.lon, fb.lat, fb.lon);
        MacroRoutingGraph::Arc arc{u32(*a), u32(*b), li, l.lengthM.value_or(geodesic), false};
        if (anchorOf[*a] && anchorOf[*b]) {
            const FacilityAnchor& x = v.anchors[*anchorOf[*a]];
            const FacilityAnchor& y = v.anchors[*anchorOf[*b]];
            // other facilities block the run (a link joins neighbours); sections never do
            facilityPart[x.part] = facilityPart[y.part] = false;
            const auto run = trackDistance(s, x.tracks, y.tracks, facilityPart);
            facilityPart[x.part] = !s.parts[x.part].section, facilityPart[y.part] = !s.parts[y.part].section;
            if (!run) {
                v.links[li] = LinkValidation::Mismatch;
                report.errors.push_back(std::format("{}: the track does not join {} and {} (without passing another facility)", l.id.str(), l.a.str(), l.b.str()));
            } else {
                v.microLength[li] = *run;
                const double want = l.lengthM.value_or(*run);
                const double tol = 1.0 + fa.accuracyM + fb.accuracyM + 0.02 * want;
                if (std::abs(*run - want) > tol) {
                    v.links[li] = LinkValidation::Mismatch;
                    report.errors.push_back(std::format("{}: the track runs {:.0f} m, lengthM is {:.0f} m (tolerance {:.0f} m)", l.id.str(), *run, want, tol));
                } else {
                    v.links[li] = LinkValidation::Confirmed;
                    arc.length = *run, arc.micro = true;
                }
            }
        }
        v.graph.arcs.push_back(arc);
    }
    // lines (§9.1)
    for (const content::RailwayLine& l : net.lines) {
        std::vector<EdgeHandle> path;
        bool ok = true;
        for (const Address& t : l.traversal) {
            const auto e = s.findEdge(t);
            if (!e) report.errors.push_back(std::format("{}: traversal edge {} is not compiled", l.id.str(), t.str())), ok = false;
            else path.push_back(*e);
        }
        if (!ok) continue;
        for (std::size_t k = 1; k < path.size(); ++k) {
            bool joined = false;
            for (const Direction d : {Direction::Forward, Direction::Backward})
                for (const Topology::Transition& x : s.topology.transitionsFrom(Topology::exitPort(path[k - 1], d)))
                    joined = joined || s.topology.port(x.to).edge == path[k];
            if (!joined) report.errors.push_back(std::format("{}: traversal {} does not lead onto {}", l.id.str(), s.edges[path[k - 1].index()].str(), s.edges[path[k].index()].str()));
        }
        for (const content::RailwayLine::Connection& c : l.connections) {
            if (c.port && !path.empty()) {
                const auto pi = s.findPort(*c.port);
                const NamedPort* p = pi ? &s.ports[*pi] : nullptr;
                if (!p) report.errors.push_back(std::format("{}: connection port {} is not compiled", l.id.str(), c.port->str()));
                else if (EdgeHandle(p->port.index() / 2) != path.front() && EdgeHandle(p->port.index() / 2) != path.back())
                    report.errors.push_back(std::format("{}: connection port {} is not on the first or last edge of its traversal", l.id.str(), c.port->str()));
            }
            const auto other = std::ranges::find_if(net.lines, [&](const content::RailwayLine& o) { return o.id == c.line; });
            if (other == net.lines.end() || other->traversal.empty()) continue;
            const auto part = s.findPart(c.facility);
            const bool passes = part && std::ranges::any_of(other->traversal, [&](const Address& t) {
                                    const auto e = s.findEdge(t);
                                    return e && s.edgePart[e->index()] == *part;
                                });
            if (!passes) report.warnings.push_back(std::format("{}: {}'s traversal does not pass {}", l.id.str(), c.line.str(), c.facility.str()));
        }
    }
    return v;
}

} // namespace ots::rail
