#include "route/WorldRoute.hpp"

#include "content/PackageSet.hpp"
#include "i18n/Catalog.hpp"
#include "rail/Cache.hpp"
#include "rail/Compiler.hpp"
#include "rail/PathFinder.hpp"
#include "route/DesignRules.hpp"
#include "route/NativeRoute.hpp"
#include "route/TrackBuilder.hpp"
#include "util/JSON.hpp"
#include "util/Platform.hpp"
#include "util/Text.hpp"

#include "phx/core/Log.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <map>
#include <unordered_map>
#include <numbers>
#include <optional>
#include <ranges>


namespace ots {

using namespace ots::rail;
using content::Address;

namespace {

std::string jsonString(std::string_view s) {
    std::string o = "\"";
    for (const char c : s) {
        if (c == '"' || c == '\\') o += '\\', o += c;
        else if (static_cast<unsigned char>(c) < 0x20) o += std::format("\\u{:04x}", int(c));
        else o += c;
    }
    return o + '"';
}

// "<edge address>@<m>[:backward]"
Expected<DirectedTrackPosition> positionOf(const RailSnapshot& s, std::string text, std::string_view what) {
    Direction d = Direction::Forward;
    if (text.ends_with(":backward")) d = Direction::Backward, text.resize(text.size() - 9);
    const auto a = content::parseAddress(text);
    if (!a || a->subtype != "edge") return Unexpected(std::format("drive.{}: '{}' is not an edge position (<facility>:edge.<name>@<m>[:backward])", what, text));
    const auto e = s.findEdge(*a);
    if (!e) return Unexpected(std::format("drive.{}: no edge {} in the compiled world", what, a->primary().str() + ":edge." + a->subname));
    const double len = s.topology.edge(*e).length, at = a->offsetMm ? double(*a->offsetMm) / 1000.0 : 0.0;
    if (at < 0.0 || at > len + 1e-6) return Unexpected(std::format("drive.{}: {:.1f} m is off the edge (0–{:.1f} m)", what, at, len));
    return DirectedTrackPosition{{*e, std::min(at, len)}, d};
}

// One step of the path: its edge run from offset a to b (b < a: backward), from route position u.
struct Run {
    EdgeHandle edge;
    bool forward = true;
    double a = 0.0, b = 0.0, u = 0.0;
    [[nodiscard]] double length() const { return std::abs(b - a); }
    // route position of an edge offset on this run
    [[nodiscard]] double routeAt(double offset) const { return u + (forward ? offset - a : a - offset); }
};

// A piece of an element on the route: [u0, u1] with a value (curvature, grade) ramping v0 → v1.
struct Piece {
    double u0, u1, v0, v1;
};

// The pieces of a run's horizontal (curvature) or vertical (grade) elements, in travel order,
// both signed for the travel direction (backwards a right curve is a left one, a rise a fall).
template <class Element, class Value>
std::vector<Piece> piecesOf(const Run& r, const Alignment& al, const std::vector<Element>& elements, Value value) {
    std::vector<Piece> out;
    const double lo = std::min(r.a, r.b), hi = std::max(r.a, r.b);
    const double xlo = al.toPlan(lo), xhi = al.toPlan(hi);
    double xs = 0.0;
    for (std::size_t i = 0; i <= elements.size(); ++i) {
        // past the last element its end value holds (a vertical profile shorter than the edge)
        const bool tail = i == elements.size();
        const double len = tail ? std::max(0.0, al.planLength() - xs) : elements[i].length;
        const double xe = tail ? al.planLength() : xs + len;
        const double p0 = std::max(xs, xlo), p1 = std::min(xe, xhi);
        if (p1 > p0 + 1e-9) {
            auto at = [&](double x) {
                if (tail) return elements.empty() ? 0.0 : value(elements.back(), 1.0);
                return value(elements[i], len > 0.0 ? (x - xs) / len : 0.0);
            };
            const double s0 = al.toPath(p0), s1 = al.toPath(p1);
            if (r.forward) out.push_back({r.routeAt(s0), r.routeAt(s1), at(p0), at(p1)});
            else out.push_back({r.routeAt(s1), r.routeAt(s0), -at(p1), -at(p0)});
        }
        xs = xe;
        if (tail || xs >= xhi) break;
    }
    if (!r.forward) std::ranges::reverse(out);
    return out;
}

std::string kmh(double ms) { return std::format("{:.0f}", ms * 3.6); }

// The horizontal and vertical elements of a run of edges as a native route's (or line's)
// "curves" and "grades": straights and arcs as curves without transition, clothoids as their
// transition, vertical curves by their length and grade change; backwards a right curve is a
// left one and a rise a fall.
std::pair<std::string, std::string> alignmentJSON(const RailSnapshot& s, const std::vector<Run>& runs) {
    std::string curves, grades;
    {
        double k = 0.0;
        bool first = true;
        for (const Run& run : runs) {
            const EdgeGeometry& g = s.geometry[run.edge.index()];
            const Alignment& al = s.alignment(run.edge);
            const bool cant = !g.cant.empty();
            for (const Piece& p : piecesOf(run, al, g.horizontal, [](const HorizontalElement& e, double f) { return e.k0 + (e.k1 - e.k0) * f; })) {
                const bool ramp = std::abs(p.v1 - p.v0) > 1e-12;
                if (!ramp && !first && std::abs(p.v1 - k) < 1e-12) continue; // no change
                std::string c = std::format("{{\"at\": {:.4f}, \"radius\": {:.4f}, \"transition\": {:.4f}", p.u0, std::abs(p.v1) > 1e-9 ? 1.0 / p.v1 : 0.0, ramp ? p.u1 - p.u0 : 0.0);
                if (cant) {
                    const double off = run.forward ? run.a + (p.u1 - run.u) : run.a - (p.u1 - run.u);
                    c += std::format(", \"cant\": {:.1f}", std::abs(al.at(off).cant) * 1000.0);
                }
                curves += std::string(curves.empty() ? "" : ",\n    ") + c + "}";
                k = p.v1, first = false;
            }
        }
        double gr = 0.0;
        first = true;
        for (const Run& run : runs) {
            const EdgeGeometry& g = s.geometry[run.edge.index()];
            for (const Piece& p : piecesOf(run, s.alignment(run.edge), g.vertical, [](const VerticalElement& e, double f) { return e.grade0 + (e.grade1 - e.grade0) * f; })) {
                const double dg = p.v1 - p.v0;
                if (std::abs(dg) > 1e-9) { // a vertical curve: centred, its radius from its length
                    grades += std::format("{}{{\"at\": {:.4f}, \"permille\": {:.4f}, \"verticalRadius\": {:.1f}}}", grades.empty() ? "" : ",\n    ", 0.5 * (p.u0 + p.u1),
                                          p.v1 * 1000.0, (p.u1 - p.u0) / std::abs(dg));
                } else if (first || std::abs(p.v1 - gr) > 1e-9) {
                    grades += std::format("{}{{\"at\": {:.4f}, \"permille\": {:.4f}}}", grades.empty() ? "" : ",\n    ", p.u0, p.v1 * 1000.0);
                }
                gr = p.v1, first = false;
            }
        }
    }
    return {curves, grades};
}


// Bumped when the conversion changes what trains run on (part of WorldRouteText::hash).
constexpr int kWorldRouteVersion = 1;

// ---------------------------------------------------------------- the tracks beside the path
// Edges off the path that run beside it (within kSideReach, within kSideAngle of its direction)
// become surveyed tracks of the native route (`tracks[].profile`: offsets from rail 0), joined
// end to end where one is the other's straightest continuation (a strand). Where a strand leaves
// or joins another track (the path or another strand), a native turnout stands at that node,
// its radius from the strand's sharpest curve there; a strand that is all turnout (a crossover
// edge between two tracks) becomes a crossover.
constexpr double kSideReach = 60.0, kSideAngle = 30.0 * std::numbers::pi / 180.0, kSideStep = 5.0;

struct SideTracks {
    std::string tracks, turnouts, platforms;
    std::size_t strands = 0, switches = 0;
    // a world switch as a native one: its toe (track position, offset) and the world state that
    // takes the native turnout's lead (native reverse)
    struct SwitchLink {
        SwitchHandle sw;
        u8 reverseState = 1;
        double at = 0.0, offset = 0.0;
    };
    std::vector<SwitchLink> switchLinks;
    std::string lines, branchStations; // other lines (지선) and the stations on them
    // per edge drawn as a track beside rail 0: (its name, the rail 0 positions it spans)
    std::vector<std::optional<std::tuple<std::string, double, double>>> edgeTrack;
    std::size_t branches = 0;
};

SideTracks sideTracks(const RailSnapshot& s, const std::vector<Run>& runs, const i18n::Catalog& names) {
    SideTracks out;
    const Topology& topo = s.topology;
    const ENUFrame enu(s.geodetic({runs.front().edge, runs.front().a}));
    auto local = [&](TrackPosition p) {
        const glm::dvec3 e = enu.fromECEF(s.ecef(p));
        return glm::dvec2(e.x, e.y);
    };
    // rail 0 as a polyline (2 m), bucketed in 100 m cells for projection
    struct Vertex {
        double u;
        glm::dvec2 p;
    };
    std::vector<Vertex> line;
    std::vector<char> onPath(s.edges.size(), 0);
    for (const Run& r : runs) {
        onPath[r.edge.index()] = 1;
        const int n = std::max(1, int(std::ceil(r.length() / 2.0)));
        for (int i = (line.empty() ? 0 : 1); i <= n; ++i) {
            const double t = r.length() * i / n;
            line.push_back({r.u + t, local({r.edge, r.forward ? r.a + t : r.a - t})});
        }
    }
    constexpr double kCell = 100.0;
    auto cellOf = [](glm::dvec2 p) { return std::pair{i64(std::floor(p.x / kCell)), i64(std::floor(p.y / kCell))}; };
    struct CellHash {
        std::size_t operator()(const std::pair<i64, i64>& c) const { return std::hash<i64>{}(c.first * 73856093 ^ c.second * 19349663); }
    };
    std::unordered_map<std::pair<i64, i64>, std::vector<u32>, CellHash> grid;
    for (u32 i = 0; i + 1 < line.size(); ++i) {
        const auto a = cellOf(line[i].p), b = cellOf(line[i + 1].p);
        for (i64 x = std::min(a.first, b.first); x <= std::max(a.first, b.first); ++x)
            for (i64 y = std::min(a.second, b.second); y <= std::max(a.second, b.second); ++y) grid[{x, y}].push_back(i);
    }
    // whether q is in or next to a cell rail 0 runs through (else nothing of it is within reach)
    auto nearLine = [&](glm::dvec2 q) {
        const auto [cx, cy] = cellOf(q);
        for (i64 x = cx - 1; x <= cx + 1; ++x)
            for (i64 y = cy - 1; y <= cy + 1; ++y)
                if (grid.contains({x, y})) return true;
        return false;
    };
    struct Proj {
        double u = 0.0, offset = 0.0;
        glm::dvec2 dir{0.0};
    };
    // the nearest point of rail 0 strictly beside q (not past its ends)
    auto project = [&](glm::dvec2 q) -> std::optional<Proj> {
        const auto [cx, cy] = cellOf(q);
        std::optional<Proj> best;
        double bestD = kSideReach;
        for (i64 x = cx - 1; x <= cx + 1; ++x)
            for (i64 y = cy - 1; y <= cy + 1; ++y) {
                const auto it = grid.find({x, y});
                if (it == grid.end()) continue;
                for (const u32 i : it->second) {
                    const glm::dvec2 a = line[i].p, d = line[i + 1].p - a;
                    const double len2 = glm::dot(d, d);
                    if (len2 <= 0.0) continue;
                    const double t = glm::dot(q - a, d) / len2;
                    if ((t < 0.0 && i > 0) || (t > 1.0 && i + 2 < line.size())) continue; // a neighbouring segment has it
                    if (t < -1e-9 || t > 1.0 + 1e-9) continue;                          // beyond the path's ends
                    const glm::dvec2 dir = d / std::sqrt(len2), foot = a + d * t;
                    const double dist = glm::length(q - foot);
                    if (dist < bestD) bestD = dist, best = Proj{line[i].u + (line[i + 1].u - line[i].u) * t, glm::dot(q - foot, glm::dvec2(dir.y, -dir.x)), dir};
                }
            }
        return best;
    };

    // ---- candidate edges: every sample beside rail 0, running along it
    struct Sample {
        double u, offset;
    };
    std::vector<std::vector<Sample>> samples(s.edges.size());
    std::vector<char> side(s.edges.size(), 0);
    for (u32 e = 0; e < s.edges.size(); ++e) {
        if (onPath[e]) continue;
        const double len = topo.edge(EdgeHandle(e)).length;
        // first coarsely (a cell apart): an edge nowhere near rail 0 is not sampled every 5 m
        {
            const int coarse = std::max(1, int(std::ceil(len / kCell)));
            bool near = false;
            for (int i = 0; i <= coarse && !near; ++i) near = nearLine(local({EdgeHandle(e), len * i / coarse}));
            if (!near) continue;
        }
        const int n = std::max(1, int(std::ceil(len / kSideStep)));
        // beside rail 0 and along it where it is beside it; past the path's ends (a track that
        // reaches a little beyond where the drive starts or ends) only the part beside it counts
        std::vector<Sample> v;
        glm::dvec2 prev = local({EdgeHandle(e), 0.0});
        bool ok = true;
        int outside = 0;
        for (int i = 0; i <= n && ok; ++i) {
            const glm::dvec2 q = i ? local({EdgeHandle(e), len * i / n}) : prev;
            if (const auto pr = project(q)) {
                const glm::dvec2 d = q - prev;
                if (i > 0 && glm::length(d) > 1e-6 && std::abs(glm::dot(glm::normalize(d), pr->dir)) < std::cos(kSideAngle)) ok = false;
                else v.push_back({pr->u, pr->offset});
            } else if (++outside * 2 > n + 1) {
                ok = false; // (more than half outside: it is not beside rail 0, whatever the rest)
            }
            prev = q;
        }
        if (ok && v.size() >= 2 && outside * 2 <= n + 1) samples[e] = std::move(v), side[e] = 1;
    }

    // ---- straightest continuation through each port
    auto heading = [&](PortHandle p, bool leaving) { // map direction at the port, leaving the edge through it (or entering)
        const Topology::Port& pt = topo.port(p);
        const double len = topo.edge(pt.edge).length;
        const bool end = pt.end == EdgeEnd::End;
        // over 10 m (1 m read the OSM line's kinks at the node itself, and a turnout's legs as each other)
        const double reach = std::min(len, 10.0);
        const glm::dvec2 a = local({pt.edge, end ? len - reach : 0.0}), b = local({pt.edge, end ? len : reach});
        const glm::dvec2 d = glm::normalize(b - a); // along the edge, at that end
        return (end == leaving) ? d : -d;
    };
    // the line's own way on through a port: a turnout's normal leg (every condition 0: the exporter
    // writes the straighter leg as normal), else (a crossing, a plain node) the straightest
    auto straightest = [&](PortHandle p) -> std::optional<PortHandle> {
        std::optional<PortHandle> best;
        double bestDot = -2.0;
        const glm::dvec2 h = heading(p, true);
        std::vector<const Topology::Transition*> normal;
        for (const Topology::Transition& t : topo.transitionsFrom(p)) {
            const auto c = topo.conditions(t);
            if (!c.empty() && std::ranges::all_of(c, [](const SwitchCond& x) { return x.state == 0; })) normal.push_back(&t);
        }
        if (normal.size() == 1) return normal.front()->to;
        for (const Topology::Transition& t : topo.transitionsFrom(p)) {
            const double d = glm::dot(h, -heading(t.to, true)); // entering the next edge through t.to
            if (d > bestDot) bestDot = d, best = t.to;
        }
        return best;
    };
    auto other = [](PortHandle p) { return PortHandle(p.index() ^ 1u); };
    // the track (strand index, or −1 for rail 0) holding an edge
    std::vector<int> strandOf(s.edges.size(), -2);
    for (u32 e = 0; e < s.edges.size(); ++e)
        if (onPath[e]) strandOf[e] = -1;
    // ---- strands
    struct Strand {
        std::vector<EdgeHandle> edges;
        std::vector<Sample> profile; // by u
        PortHandle lowEnd, highEnd;  // the strand's end ports at its low-u and high-u ends
    };
    std::vector<Strand> strands;
    for (u32 e0 = 0; e0 < s.edges.size(); ++e0) {
        if (!side[e0] || strandOf[e0] != -2) continue;
        // walk back to the chain's first edge, then forward
        auto mutualNext = [&](PortHandle p) -> std::optional<PortHandle> { // through port p (leaving) onto a side edge, both ways straightest
            const auto q = straightest(p);
            if (!q || !side[topo.port(*q).edge.index()]) return std::nullopt;
            const auto back = straightest(*q);
            if (!back || *back != p) return std::nullopt;
            return q;
        };
        PortHandle start = Topology::Builder::port(EdgeHandle(e0), EdgeEnd::Start);
        for (std::size_t guard = 0; guard < s.edges.size(); ++guard) {
            const auto q = mutualNext(start);
            if (!q || topo.port(*q).edge.index() == e0) break;
            start = other(*q);
        }
        Strand st;
        PortHandle in = start; // the port the strand enters its current edge through... its far end is other(in)
        for (std::size_t guard = 0; guard <= s.edges.size(); ++guard) {
            const EdgeHandle e = topo.port(in).edge;
            if (strandOf[e.index()] != -2) break;
            strandOf[e.index()] = int(strands.size());
            st.edges.push_back(e);
            const auto q = mutualNext(other(in));
            if (!q) break;
            in = *q;
        }
        const PortHandle first = start, last = other(in);
        for (const EdgeHandle e : st.edges) st.profile.insert(st.profile.end(), samples[e.index()].begin(), samples[e.index()].end());
        std::ranges::sort(st.profile, {}, &Sample::u);
        const bool rising = samples[topo.port(first).edge.index()].front().u <= samples[topo.port(last).edge.index()].back().u;
        st.lowEnd = rising ? first : last, st.highEnd = rising ? last : first;
        strands.push_back(std::move(st));
    }
    auto offsetOn = [&](int track, double u) {
        if (track < 0) return 0.0;
        const auto& pr = strands[std::size_t(track)].profile;
        const auto it = std::ranges::lower_bound(pr, u, {}, &Sample::u);
        if (it == pr.begin()) return pr.front().offset;
        if (it == pr.end()) return pr.back().offset;
        const auto a = it - 1;
        return it->u - a->u > 1e-9 ? a->offset + (it->offset - a->offset) * (u - a->u) / (it->u - a->u) : it->offset;
    };
    // where a strand's end meets another track: (that track, u of the node)
    auto meets = [&](PortHandle end) -> std::optional<std::pair<int, double>> {
        for (const Topology::Transition& t : topo.transitionsFrom(end)) {
            const EdgeHandle e = topo.port(t.to).edge;
            if (strandOf[e.index()] == -2) continue;
            if (const auto pr = project(local({topo.port(end).edge, topo.port(end).end == EdgeEnd::End ? topo.edge(topo.port(end).edge).length : 0.0})))
                return std::pair{strandOf[e.index()], pr->u};
        }
        return std::nullopt;
    };
    // the world switch (and the state of it) that takes a train from the track it meets onto
    // the strand at this end: the condition on the move into `end`
    auto switchAt = [&](PortHandle end) -> std::optional<SwitchCond> {
        for (const Topology::Transition& t : topo.transitionsFrom(end))
            for (const Topology::Transition& back : topo.transitionsFrom(t.to))
                if (back.to == end)
                    for (const SwitchCond& c : topo.conditions(back)) return c;
        return std::nullopt;
    };
    auto link = [&](PortHandle end, double at, double offset) {
        if (const auto c = switchAt(end)) out.switchLinks.push_back({c->sw, c->state, at, offset});
    };
    // the sharpest curve of a strand within 60 m of a node (the turnout's lead curve)
    auto leadRadius = [&](const Strand& st, double u0) {
        double k = 0.0;
        for (const EdgeHandle e : st.edges) {
            // (only the edges that come within reach of the node: a strand may run on for kilometres)
            const auto& v = samples[e.index()];
            if (!v.empty()) {
                const auto [mn, mx] = std::ranges::minmax(v | std::views::transform(&Sample::u));
                if (mn > u0 + 60.0 + kSideStep || mx < u0 - 60.0 - kSideStep) continue;
            }
            const Alignment& al = s.alignment(e);
            const double len = al.length();
            for (double x = 0.0; x <= len; x += 1.0) {
                const auto pr = project(local({e, x}));
                if (pr && std::abs(pr->u - u0) < 60.0) k = std::max(k, std::abs(al.at(x).curvature));
            }
        }
        return k > 1e-6 ? 1.0 / k : 0.0;
    };
    const double gauge = s.attributes.empty() || !s.attributes.front().gauges[0] ? 1.435 : s.attributes.front().gauges[0] / 1000.0;
    // the turnout's radius and number as written (radius 0: the native default, number 12)
    struct Lead {
        double radius = 0.0, number = 12.0;
    };
    auto leadOf = [&](double radius) {
        Lead l;
        if (radius > 0.0) l.radius = std::round(radius * 10.0) / 10.0, l.number = std::round(std::clamp(std::sqrt(radius / (2.0 * gauge)), 6.0, 46.0) * 10.0) / 10.0;
        return l;
    };
    // how far the native builder lays the turnout from its toe (route/NativeRoute.cpp, "turnouts")
    auto leadLength = [&](const Lead& l, double from, double to) {
        const double R = l.radius > 0.0 ? l.radius : rules::turnoutRadius(l.number, gauge);
        return makeTrackPath(0.0, from, to, R, rules::crossingAngle(l.number))->length;
    };
    auto turnout = [&](std::string_view type, double at, double from, double to, const Lead& l, std::string_view direction, std::string_view name) {
        std::string t = std::format("{{\"type\": \"{}\", \"at\": {:.4f}, \"from\": {:.4f}, \"to\": {:.4f}", type, at, from, to);
        if (l.radius > 0.0) t += std::format(", \"radius\": {:.1f}, \"number\": {:.1f}", l.radius, l.number);
        if (!direction.empty()) t += std::format(", \"direction\": \"{}\"", direction);
        t += std::format(", \"name\": {}}}", jsonString(name));
        out.turnouts += std::string(out.turnouts.empty() ? "" : ",\n    ") + t;
        ++out.switches;
    };
    auto nameOf = [&](const Strand& st) {
        const Part& part = s.parts[s.edgePart[st.edges.front().index()]];
        std::string n = names.name(part.id);
        std::vector<std::string> subs; // the edges' local names, each once (a track through several parts repeats them)
        for (const EdgeHandle e : st.edges)
            if (std::ranges::find(subs, s.edges[e.index()].subname) == subs.end()) subs.push_back(s.edges[e.index()].subname);
        for (std::size_t k = 0; k < subs.size(); ++k) n += (k ? "·" : " ") + subs[k];
        return n;
    };
    std::vector<char> emitted(strands.size(), 0); // drawn as a track or a crossover
    struct Crossover {
        double at, from, to;
        Lead lead;
        std::string name;
    };
    std::vector<Crossover> crossovers; // emitted after the strands: two the other way about at one place are a scissors
    for (std::size_t i = 0; i < strands.size(); ++i) {
        Strand& st = strands[i];
        if (st.profile.size() < 2) continue;
        const auto lo = meets(st.lowEnd), hi = meets(st.highEnd);
        // trim the turnout ends: the strand's own track starts where its offset settles
        std::size_t a = 0, b = st.profile.size() - 1;
        auto settled = [&](std::size_t k, int step) { // offset no longer changing (< 1 cm per 5 m)
            const std::size_t j = std::size_t(int(k) + step);
            return j < st.profile.size() && std::abs(st.profile[j].offset - st.profile[k].offset) < 0.01;
        };
        if (lo) while (a < b && !settled(a, 1)) ++a;
        if (hi) while (b > a && !settled(b, -1)) --b;
        const std::string name = nameOf(st);
        const double loFrom = lo ? offsetOn(lo->first, lo->second) : 0.0, hiFrom = hi ? offsetOn(hi->first, hi->second) : 0.0;
        if (b <= a || st.profile[b].u - st.profile[a].u < 10.0) {
            // all turnout: a crossover between the two tracks it joins
            if (lo && hi && lo->first != hi->first) {
                const Lead l = leadOf(leadRadius(st, lo->second));
                // (between two tracks lying on one another — one surveyed track running on as
                // another — there is nothing to draw)
                if (std::abs(hiFrom - loFrom) >= 0.5) crossovers.push_back({lo->second, loFrom, hiFrom, l, name});
                emitted[i] = 1;
                link(st.lowEnd, lo->second, loFrom), link(st.highEnd, lo->second + leadLength(l, loFrom, hiFrom), hiFrom);
            }
            continue;
        }
        // A native turnout is laid by its own dimensions, which need not be the world's: the
        // track starts where the native lead ends (the builder joins a surveyed track there only
        // when it starts within 0.5 m), at the offset the world's track has settled to.
        const bool loTurnout = lo && std::abs(st.profile[a].offset - loFrom) > 1.0, hiTurnout = hi && std::abs(st.profile[b].offset - hiFrom) > 1.0;
        const Lead loLead = leadOf(loTurnout ? leadRadius(st, lo->second) : 0.0), hiLead = leadOf(hiTurnout ? leadRadius(st, hi->second) : 0.0);
        const double u0 = loTurnout ? lo->second + leadLength(loLead, loFrom, st.profile[a].offset) : st.profile[a].u;
        const double u1 = hiTurnout ? hi->second - leadLength(hiLead, st.profile[b].offset, hiFrom) : st.profile[b].u;
        if (u1 - u0 < 10.0) continue; // the native turnouts would overlap: too short to draw
        {
            const double o0 = st.profile[a].offset, o1 = st.profile[b].offset;
            while (a < b && st.profile[a + 1].u <= u0) ++a;
            while (b > a && st.profile[b - 1].u >= u1) --b;
            if (b <= a) continue; // (all its samples inside the leads)
            st.profile[a] = {u0, o0}, st.profile[b] = {u1, o1};
        }
        // the profile as a polyline: a sample is kept where leaving it out would move the track by
        // more than 1 mm (Douglas–Peucker on the samples)
        std::vector<char> keep(st.profile.size(), 0);
        keep[a] = keep[b] = 1;
        std::vector<std::pair<std::size_t, std::size_t>> todo{{a, b}};
        while (!todo.empty()) {
            const auto [i0, i1] = todo.back();
            todo.pop_back();
            const Sample &p0 = st.profile[i0], &p1 = st.profile[i1];
            double worst = 0.001;
            std::size_t at = 0;
            for (std::size_t k = i0 + 1; k < i1; ++k) {
                const double f = p1.u - p0.u > 1e-9 ? (st.profile[k].u - p0.u) / (p1.u - p0.u) : 0.0;
                const double d = std::abs(st.profile[k].offset - (p0.offset + (p1.offset - p0.offset) * f));
                if (d > worst) worst = d, at = k;
            }
            if (at) keep[at] = 1, todo.emplace_back(i0, at), todo.emplace_back(at, i1);
        }
        std::string prof;
        double lastU = -1e300;
        for (std::size_t k = a; k <= b; ++k)
            if (keep[k] && st.profile[k].u - lastU > 0.01) {
                prof += std::format("{}[{:.3f}, {:.4f}]", prof.empty() ? "" : ", ", st.profile[k].u, st.profile[k].offset);
                lastU = st.profile[k].u;
            }
        if (std::ranges::count(prof, '[') < 2) continue; // (fewer than two points left: nothing to draw)
        // its way: the edges' allowed direction against rail 0's (a double track's other line runs
        // down); either way allowed: up
        int up = 0, down = 0;
        for (const EdgeHandle e : st.edges) {
            const auto& v = samples[e.index()];
            const bool rising = v.back().u >= v.front().u; // the edge runs with rail 0
            const AllowedDirection al = s.attributes[e.index()].allowed;
            if (al == AllowedDirection::Forward) ++(rising ? up : down);
            if (al == AllowedDirection::Backward) ++(rising ? down : up);
        }
        out.tracks += std::format("{}{{\"name\": {}, \"profile\": [{}]{}}}", out.tracks.empty() ? "" : ",\n    ", jsonString(name), prof,
                                  down > 0 && up == 0 ? ", \"direction\": \"down\"" : "");
        emitted[i] = 1;
        if (out.edgeTrack.empty()) out.edgeTrack.resize(s.edges.size());
        for (const EdgeHandle e : st.edges) {
            const auto& v = samples[e.index()];
            const auto [mn, mx] = std::ranges::minmax(v | std::views::transform(&Sample::u));
            out.edgeTrack[e.index()] = std::tuple{name, mn, mx};
        }
        ++out.strands;
        if (loTurnout) turnout("single", lo->second, loFrom, st.profile[a].offset, loLead, "facing", name), link(st.lowEnd, lo->second, loFrom);
        if (hiTurnout) turnout("single", hi->second, hiFrom, st.profile[b].offset, hiLead, "trailing", name), link(st.highEnd, hi->second, hiFrom);
        // platforms beside it (drawn; trains do not stop there)
        for (const PlatformDef& pf : s.platforms) {
            if (strandOf[pf.edge.index()] != int(i) || pf.to - pf.from < 10.0) continue;
            const auto p0 = project(local({pf.edge, pf.from})), p1 = project(local({pf.edge, pf.to}));
            if (!p0 || !p1) continue;
            const int dir = p1->u >= p0->u ? 1 : -1; // the edge runs with rail 0, or against it
            const double mid = 0.5 * (p0->u + p1->u);
            out.platforms += std::format("{}{{\"from\": {:.3f}, \"to\": {:.3f}, \"track\": {:.4f}, \"side\": \"{}\"}}", out.platforms.empty() ? "" : ", ", std::min(p0->u, p1->u),
                                         std::max(p0->u, p1->u), offsetOn(int(i), mid), pf.side * dir < 0 ? "left" : "right");
        }
    }

    // ---- other lines (지선, 연결선): the edges off the tracks above that leave from them, as
    // chains of straightest continuations, each a native line starting on the track it leaves
    // (and ending on one it joins). Two levels deep, at most 20 km a chain.
    // crossovers: two between the same tracks, slanting the other way about from the same place,
    // are a scissors crossover (their leads cross at a diamond in the middle)
    std::vector<char> paired(crossovers.size(), 0);
    for (std::size_t i = 0; i < crossovers.size(); ++i) {
        if (paired[i]) continue;
        const Crossover& c = crossovers[i];
        bool scissors = false;
        for (std::size_t k = i + 1; k < crossovers.size() && !scissors; ++k)
            if (!paired[k] && std::abs(crossovers[k].at - c.at) < 5.0 && std::abs(crossovers[k].from - c.to) < 0.2 && std::abs(crossovers[k].to - c.from) < 0.2)
                paired[k] = 1, scissors = true;
        turnout(scissors ? "scissors" : "crossover", c.at, c.from, c.to, c.lead, "", c.name);
    }
    // a strand not drawn (a turnout lead to nowhere beside the path, too short) is free for a line
    for (std::size_t i = 0; i < strands.size(); ++i)
        if (!emitted[i])
            for (const EdgeHandle e : strands[i].edges) side[e.index()] = 0, strandOf[e.index()] = -2;
    struct OnLine {
        std::string line;    // "" rail 0's line (the path or a track beside it)
        double s0 = 0.0;     // a branch edge: its line's position at the edge's start in travel order
        bool forward = true; // run from its start to its end along the line
    };
    std::vector<std::optional<OnLine>> onLine(s.edges.size());
    for (u32 e = 0; e < s.edges.size(); ++e)
        if (onPath[e] || side[e]) onLine[e] = OnLine{};
    // where a port lies on its line: (line, position, track offset) and the line's direction there
    auto attach = [&](PortHandle p) -> std::optional<std::tuple<std::string, double, double, glm::dvec2>> {
        const Topology::Port& pt = topo.port(p);
        const OnLine& on = *onLine[pt.edge.index()];
        const double len = topo.edge(pt.edge).length, at = pt.end == EdgeEnd::End ? len : 0.0;
        if (on.line.empty()) {
            const auto pr = project(local({pt.edge, at}));
            if (!pr) return std::nullopt;
            const int st = strandOf[pt.edge.index()];
            return std::tuple{std::string("본선"), pr->u, st >= 0 ? offsetOn(st, pr->u) : 0.0, pr->dir};
        }
        const double along = on.forward ? at : len - at;
        const glm::dvec2 a = local({pt.edge, std::max(0.0, at - 0.5)}), b = local({pt.edge, std::min(len, at + 0.5)});
        return std::tuple{on.line, on.s0 + along, 0.0, glm::normalize(b - a) * (on.forward ? 1.0 : -1.0)};
    };
    auto bothStraightest = [&](PortHandle exit) -> std::optional<PortHandle> {
        const auto q = straightest(exit);
        if (!q || onLine[topo.port(*q).edge.index()]) return std::nullopt;
        const auto back = straightest(*q);
        return back && *back == exit ? q : std::nullopt;
    };
    std::vector<std::string> used;
    for (int depth = 0; depth < 2; ++depth) {
        // the ports of the tracks of the level above
        std::vector<PortHandle> from;
        for (u32 e = 0; e < s.edges.size(); ++e)
            if (onLine[e] && (depth == 0 ? onLine[e]->line.empty() : !onLine[e]->line.empty() && onLine[e]->s0 >= 0.0))
                for (const EdgeEnd end : {EdgeEnd::Start, EdgeEnd::End}) from.push_back(Topology::Builder::port(EdgeHandle(e), end));
        std::vector<u32> made; // this level's edges (marked once the level is done)
        for (const PortHandle p : from) {
            for (const Topology::Transition& t : topo.transitionsFrom(p)) {
                const EdgeHandle f = topo.port(t.to).edge;
                if (onLine[f.index()]) continue;
                // the chain from f on
                std::vector<Run> chain;
                double u = 0.0;
                PortHandle in = t.to;
                for (std::size_t guard = 0; guard < 64 && u < 20000.0; ++guard) {
                    const EdgeHandle e = topo.port(in).edge;
                    const double len = topo.edge(e).length;
                    const bool fwd = topo.port(in).end == EdgeEnd::Start;
                    chain.push_back({e, fwd, fwd ? 0.0 : len, fwd ? len : 0.0, u});
                    onLine[e.index()] = OnLine{"?", -1.0, fwd}; // taken (named below)
                    u += len;
                    const auto q = bothStraightest(other(in));
                    if (!q) break;
                    in = *q;
                }
                const auto start = attach(p);
                if (!start || u < 20.0) {
                    for (const Run& r : chain) onLine[r.edge.index()].reset(); // not drawn: free again
                    continue;
                }
                const Part& part = s.parts[s.edgePart[f.index()]];
                std::string name = std::format("{} {}", names.name(part.id), s.edges[f.index()].subname);
                while (std::ranges::find(used, name) != used.end()) name += "′";
                used.push_back(name);
                for (const Run& r : chain) onLine[r.edge.index()] = OnLine{name, r.u, r.forward}, made.push_back(r.edge.index());
                // its first direction against the line it leaves: the same way or the other
                const auto& [pl, pat, ptrack, pdir] = *start;
                const glm::dvec2 a = local({f, chain.front().a}), b = local({f, chain.front().forward ? std::min(1.0, topo.edge(f).length) : std::max(0.0, topo.edge(f).length - 1.0)});
                const int heading = glm::dot(b - a, pdir) >= 0.0 ? 1 : -1;
                std::string l = std::format("{{\"name\": {}, \"length\": {:.4f}, \"start\": {{\"line\": {}, \"at\": {:.4f}, \"track\": {:.4f}, \"heading\": {}}}", jsonString(name), u,
                                            jsonString(pl), pat, ptrack, heading);
                // the end: on a track it joins (the main, a line before it), else open
                const PortHandle exit = other(in);
                for (const Topology::Transition& et : topo.transitionsFrom(exit)) {
                    const EdgeHandle g = topo.port(et.to).edge;
                    if (!onLine[g.index()] || onLine[g.index()]->line == name || onLine[g.index()]->line == "?") continue;
                    if (const auto end = attach(et.to)) {
                        const auto& [el, eat, etrack, edir] = *end;
                        const glm::dvec2 c = local({chain.back().edge, chain.back().b}),
                                         dd = local({chain.back().edge, chain.back().forward ? std::max(0.0, chain.back().b - 1.0) : std::min(topo.edge(chain.back().edge).length, chain.back().b + 1.0)});
                        l += std::format(", \"end\": {{\"line\": {}, \"at\": {:.4f}, \"track\": {:.4f}, \"heading\": {}}}", jsonString(el), eat, etrack, glm::dot(c - dd, edir) >= 0.0 ? 1 : -1);
                        if (el == "본선") link(exit, eat, etrack);
                    }
                    break;
                }
                if (pl == "본선") link(t.to, pat, ptrack);
                double vmax = 0.0;
                for (const Run& r : chain)
                    if (const double v = s.attributes[r.edge.index()].maxSpeed; v > 0.0) vmax = vmax > 0.0 ? std::min(vmax, v) : v;
                if (vmax > 0.0) l += std::format(", \"kmh\": {}", kmh(vmax));
                const auto [curves, grades] = alignmentJSON(s, chain);
                l += std::format(", \"curves\": [{}], \"grades\": [{}]}}", curves, grades);
                out.lines += std::string(out.lines.empty() ? "" : ",\n    ") + l;
                ++out.branches;
                // stations: a facility's platform on it (its front stops 10 m before the far end)
                std::vector<u32> seen;
                for (const PlatformDef& pf : s.platforms) {
                    const auto it = std::ranges::find(chain, pf.edge, &Run::edge);
                    if (it == chain.end() || s.parts[pf.part].section || std::ranges::find(seen, pf.part) != seen.end() || pf.to - pf.from < 20.0) continue;
                    seen.push_back(pf.part);
                    const double u0 = it->routeAt(pf.from), u1 = it->routeAt(pf.to);
                    out.branchStations += std::format("{}{{\"name\": {}, \"address\": {}, \"line\": {}, \"at\": {:.4f}, \"tolerance\": 25, \"platform\": \"{}\"}}",
                                                      out.branchStations.empty() ? "" : ",\n    ", jsonString(s.parts[pf.part].id.name), jsonString(s.parts[pf.part].id.str()),
                                                      jsonString(name), std::max(std::min(u0, u1) + 10.0, std::max(u0, u1) - 10.0),
                                                      (it->forward ? pf.side : -pf.side) < 0 ? "left" : "right");
                }
            }
        }
        (void)made;
    }
    return out;
}

} // namespace

bool isWorldFile(const std::filesystem::path& file) {
    const std::string name = file.filename().string();
    return name.size() > 11 && iequals(std::string_view(name).substr(name.size() - 11), ".world.json");
}

Expected<WorldRouteText> worldRouteJSON(const std::filesystem::path& worldFile, const std::filesystem::path& cacheDir, std::string_view locale) {
    auto parsed = JSON::parseFile(worldFile);
    if (!parsed) return Unexpected(std::format("{}: {}", worldFile.string(), parsed.error()));
    const JSON& j = *parsed;
    auto cfg = content::parseWorld(j, worldFile.parent_path());
    if (!cfg) return Unexpected(std::format("{}: {}", worldFile.string(), cfg.error()));
    const JSON& drive = j["drive"];
    if (!drive.isObject()) return Unexpected(std::format("{}: no \"drive\" section (from, to): nothing to run", worldFile.string()));

    // ---- compile
    WorldRouteText out;
    std::vector<std::unique_ptr<content::Source>> sources;
    for (const auto& p : cfg->packages) {
        auto src = content::openSource(p);
        if (!src) return Unexpected(std::format("{}: {}", worldFile.string(), src.error()));
        sources.push_back(std::move(*src));
    }
    const content::PackageSet set = content::loadPackageSet(std::move(sources));
    if (!set.problems.empty()) return Unexpected(std::format("{}: {}", worldFile.string(), set.problems.front()));
    content::MacroNetwork macro;
    content::Report report;
    content::readMacroNetwork(set, macro, report);
    const CompileOptions options{cfg->select, cfg->scenarios};
    CompileResult r = cacheDir.empty() ? compile(set, macro, options) : compileCached(set, macro, options, cacheDir);
    if (!r.snapshot) {
        std::string why;
        for (const std::string& e : r.report.errors) why += "\n  " + e;
        return Unexpected(std::format("{}: the world does not compile ({} errors):{}", worldFile.string(), r.report.errors.size(), why));
    }
    const RailSnapshot& s = *r.snapshot;
    out.warnings = r.report.warnings;
    // facility names for the signals (the stations get theirs through "packages", as native routes do)
    i18n::Catalog catalog;
    std::vector<std::string> problems;
    i18n::loadCatalog(set, catalog, problems);
    catalog.select(!locale.empty() ? std::string(locale) : drive.str("locale", "ko_kr"));

    // ---- the path (driven from one cab: no reversals on rail 0)
    auto from = positionOf(s, drive.str("from"), "from");
    if (!from) return Unexpected(std::format("{}: {}", worldFile.string(), from.error()));
    auto to = positionOf(s, drive.str("to"), "to");
    if (!to) return Unexpected(std::format("{}: {}", worldFile.string(), to.error()));
    VehicleProfile vehicle;
    const JSON& v = drive["vehicle"];
    vehicle.gauge = u16(v.num("gauge", 1435.0));
    for (const JSON& e : v["electrification"].items()) vehicle.electric = true, vehicle.electrification.push_back(e.string());
    vehicle.dualMode = v.flag("dualMode", false);
    for (const JSON& e : v["signalling"].items()) vehicle.signalling.push_back(e.string());
    if (!v.has("signalling")) // not given: it carries whatever the world's lines need
        for (const EdgeAttributes& a : s.attributes)
            if (!a.signalling.empty() && std::ranges::find(vehicle.signalling, a.signalling) == vehicle.signalling.end()) vehicle.signalling.push_back(a.signalling);
    vehicle.reversible = false;
    // Keep to the line: a move through a turnout set other than normal (its diverging track, a
    // crossover) counts kDiverge extra metres. Pure shortest length crossed to the other line of a
    // double track wherever it was a few metres shorter (the inside of a curve), over a string of
    // turnouts and back. Where the way really needs it (a platform track for `via`, a junction) it
    // still diverges. (The switch's normal leg is the through track: the exporter writes the
    // straighter leg as normal; a heading measured at the node itself is too noisy to judge.)
    constexpr double kDiverge = 500.0;
    const Topology& topo = s.topology;
    auto diverge = [&](const Topology::Transition& x) -> double {
        for (const SwitchCond& c : topo.conditions(x))
            if (c.state != 0) return kDiverge;
        return 0.0;
    };
    auto request = [&](DirectedTrackPosition a, TrackPosition b) {
        PathRequest rq{a, b, vehicle};
        rq.transitionCost = diverge;
        return rq;
    };
    // `via`: facilities the drive stops at, in order. Each is passed over one of its platform
    // tracks: the one (its platform's middle) after which the rest of the way to `to` is
    // shortest. A big station's through tracks have no platforms; the shortest path alone would
    // run past it.
    std::vector<TrackPosition> stops;
    {
        DirectedTrackPosition at = *from;
        for (const JSON& vj : drive["via"].items()) {
            const std::string via = vj.string();
            std::optional<std::pair<double, DirectedTrackPosition>> best;
            for (const PlatformDef& pf : s.platforms) {
                if (s.parts[pf.part].id.str() != via) continue;
                const TrackPosition mid{pf.edge, 0.5 * (pf.from + pf.to)};
                const auto leg = findPath(s, request(at, mid));
                if (!leg || leg->steps.empty()) continue;
                const DirectedTrackPosition there{mid, leg->steps.back().dir};
                const auto rest = findPath(s, request(there, to->at));
                if (!rest) continue;
                if (const double cost = leg->cost + rest->cost; !best || cost < best->first) best = {cost, there};
            }
            if (!best) { // none of its platforms is on a track run this way: the path just runs through it
                phx::log::warn("{}: drive: via {}: no platform track of it on the way (its platforms' tracks are run the other way); passing through", worldFile.string(), via);
                continue;
            }
            stops.push_back(best->second.at), at = best->second;
        }
    }
    // the path: leg by leg (a leg ends on the edge the next starts on)
    Expected<Path> path = Unexpected(std::string("no path"));
    {
        DirectedTrackPosition at = *from;
        Path whole;
        std::vector<TrackPosition> goals = stops;
        goals.push_back(to->at);
        for (const TrackPosition& goal : goals) {
            auto leg = findPath(s, request(at, goal));
            if (!leg) return Unexpected(std::format("{}: drive: {}", worldFile.string(), leg.error()));
            std::size_t k = 0;
            if (!whole.steps.empty() && !leg->steps.empty() && leg->steps.front() == whole.steps.back()) k = 1; // the shared edge once
            whole.steps.insert(whole.steps.end(), leg->steps.begin() + std::ptrdiff_t(k), leg->steps.end());
            whole.switches.insert(whole.switches.end(), leg->switches.begin(), leg->switches.end());
            whole.length += leg->length, whole.reversals += leg->reversals, whole.costlyTransitions += leg->costlyTransitions;
            whole.warnings.insert(whole.warnings.end(), leg->warnings.begin(), leg->warnings.end());
            at = {goal, leg->steps.back().dir};
        }
        // where the drive leaves the straight way (each should be one it needs: a platform, a junction)
        std::string where;
        double km = 0.0;
        for (std::size_t i = 0; i + 1 < whole.steps.size(); ++i) {
            const Step &a = whole.steps[i], &b = whole.steps[i + 1];
            km += topo.edge(a.edge).length;
            for (const Topology::Transition& x : topo.transitionsFrom(Topology::exitPort(a.edge, a.dir)))
                if (const Topology::Port& pt = topo.port(x.to); pt.edge == b.edge && diverge(x) > 0.0)
                    where += std::format(" {} → {} (~{:.1f} km);", s.edges[a.edge.index()].str(), s.edges[b.edge.index()].str(), km / 1000.0);
        }
        phx::log::info("{}: drive: {:.1f} km, {} diverging moves (turnouts off the straight way):{}", worldFile.string(), whole.length / 1000.0, whole.costlyTransitions,
                       where);
        path = std::move(whole);
    }
    out.warnings.insert(out.warnings.end(), path->warnings.begin(), path->warnings.end());

    std::vector<Run> runs;
    double u = 0.0;
    for (std::size_t i = 0; i < path->steps.size(); ++i) {
        const Step& st = path->steps[i];
        const double len = s.topology.edge(st.edge).length;
        const bool fwd = st.dir == Direction::Forward;
        Run run{st.edge, fwd, i == 0 ? from->at.offset : (fwd ? 0.0 : len), i + 1 == path->steps.size() ? to->at.offset : (fwd ? len : 0.0), u};
        u += run.length();
        runs.push_back(run);
    }
    const double length = u;
    for (const Run& run : runs)
        for (double x = std::ceil(run.u / 25.0) * 25.0; x < run.u + run.length() || (&run == &runs.back() && x <= length + 1e-9); x += 25.0) {
            const double t = std::min(x, length) - run.u;
            out.trace.emplace_back(std::min(x, length), s.geodetic({run.edge, run.forward ? run.a + t : run.a - t}));
            if (x >= length) break;
        }
    if (out.trace.empty() || out.trace.back().first < length - 1e-9)
        out.trace.emplace_back(length, s.geodetic({runs.back().edge, runs.back().b}));
    // the line it runs along and its chainage (the first line reference covering a place, the last
    // one kept while it still does), every 25 m: a new span where the line or the chainage's
    // direction or run changes
    {
        std::optional<u32> ref;
        double lastC = 0.0, lastX = 0.0;
        for (const Run& run : runs)
            for (double x = std::ceil(run.u / 25.0) * 25.0; x < run.u + run.length() || (&run == &runs.back() && x <= length + 1e-9); x += 25.0) {
                const double t = std::min(x, length) - run.u;
                const TrackPosition at{run.edge, run.forward ? run.a + t : run.a - t};
                std::optional<u32> use;
                std::optional<double> c;
                for (u32 r = 0; r < s.lrs.size() && !c; ++r) {
                    if (ref && r != *ref) continue;
                    if (const auto q = s.lrs.chainagesAt(r, at); !q.empty()) use = r, c = q.front().chainage;
                }
                for (u32 r = 0; r < s.lrs.size() && !c; ++r)
                    if (const auto q = s.lrs.chainagesAt(r, at); !q.empty()) use = r, c = q.front().chainage;
                if (c) {
                    const rail::LRSReference& lr = s.lrs.reference(*use);
                    const double km = lr.unit == "m" ? *c / 1000.0 : *c;
                    const double xs = std::min(x, length);
                    if (use != ref || out.chainage.empty()) {
                        out.chainage.push_back({xs, catalog.name(lr.line), km, 1});
                    } else if (xs > lastX) {
                        ChainageSpan& sp = out.chainage.back();
                        const double slope = (km - lastC) / ((xs - lastX) / 1000.0); // ±1 along a line
                        if (xs - sp.from <= 26.0) sp.dir = slope < 0.0 ? -1 : 1; // (its first step gives the direction)
                        // a jump (an equation: the chainage restarts): another span
                        if (std::abs(km - (sp.km0 + double(sp.dir) * (xs - sp.from) / 1000.0)) > 0.02) out.chainage.push_back({xs, sp.line, km, sp.dir});
                    }
                    ref = use, lastC = km, lastX = xs;
                } else {
                    ref.reset();
                }
                if (x >= length) break;
            }
    }
    if (length < 50.0) return Unexpected(std::format("{}: drive: the path is only {:.1f} m long", worldFile.string(), length));

    // ---- alignment
    const auto [curves, grades] = alignmentJSON(s, runs);

    // ---- attributes along the path: speed limits, train protection, gauge
    std::string limits, safety;
    {
        double prev = -1.0;
        std::string sys;
        for (const Run& run : runs) {
            const EdgeAttributes& a = s.attributes[run.edge.index()];
            if (a.maxSpeed != prev) {
                limits += std::format("{}{{\"at\": {:.4f}{}}}", limits.empty() ? "" : ", ", run.u, a.maxSpeed > 0.0 ? ", \"kmh\": " + kmh(a.maxSpeed) : "");
                prev = a.maxSpeed;
            }
            if (a.signalling != sys) {
                safety += std::format("{}{{\"at\": {:.4f}, \"system\": {}}}", safety.empty() ? "" : ", ", run.u, jsonString(a.signalling));
                sys = a.signalling;
            }
        }
    }
    const u16 gauge = s.attributes[runs.front().edge.index()].gauges[0];

    // ---- stations: each facility's first platform along the path; the train's front stops
    // 10 m before the platform's far end (as native routes place them)
    std::string stations;
    {
        struct Stop {
            double lo, hi;
            int side;
            u32 part;
        };
        std::vector<Stop> stops;
        std::unordered_multimap<u32, const Run*> runsOn; // (the runs on each edge: not every run for every platform)
        for (const Run& run : runs) runsOn.emplace(run.edge.index(), &run);
        for (const PlatformDef& pf : s.platforms) {
            const Part& part = s.parts[pf.part];
            if (part.section) continue;
            for (const auto [it, end] = runsOn.equal_range(pf.edge.index()); const auto& [edge, rp] : std::ranges::subrange(it, end)) {
                const Run& run = *rp;
                const double lo = std::max(std::min(run.a, run.b), pf.from), hi = std::min(std::max(run.a, run.b), pf.to);
                if (hi - lo < 20.0) continue;
                const double u0 = std::min(run.routeAt(lo), run.routeAt(hi)), u1 = std::max(run.routeAt(lo), run.routeAt(hi));
                stops.push_back({u0, u1, run.forward ? pf.side : -pf.side, pf.part});
            }
        }
        std::ranges::sort(stops, {}, &Stop::hi);
        std::vector<u32> seen;
        for (std::size_t i = 0; i < stops.size(); ++i) {
            const Stop& st = stops[i];
            if (std::ranges::find(seen, st.part) != seen.end()) continue;
            seen.push_back(st.part);
            const Part& part = s.parts[st.part];
            const double at = std::max(st.lo + 10.0, st.hi - 10.0);
            const bool terminal = length - st.hi < 50.0;
            stations += std::format("{}{{\"name\": {}, \"address\": {}, \"at\": {:.4f}, \"platformLength\": {:.4f}, \"platform\": \"{}\"{}}}", stations.empty() ? "" : ",\n    ",
                                    jsonString(part.id.name), jsonString(part.id.str()), at, st.hi - st.lo, st.side < 0 ? "left" : st.side > 0 ? "right" : "both",
                                    terminal ? ", \"terminal\": true" : "");
        }
    }

    const SideTracks sides = sideTracks(s, runs, catalog);
    if (!sides.branchStations.empty()) stations += (stations.empty() ? "" : ",\n    ") + sides.branchStations;

    // ---- the session key: infraHash, the drive as the path finder sees it, the converter
    {
        std::string key = std::format("world-route {} {:016x} {} {} {}", kWorldRouteVersion, s.infraHash, drive.str("from"), drive.str("to"), vehicle.gauge);
        for (const JSON& vj : drive["via"].items()) key += " via " + vj.string();
        for (const std::string& e : vehicle.electrification) key += " e:" + e;
        for (const std::string& e : vehicle.signalling) key += " s:" + e;
        key += vehicle.dualMode ? " dual" : "";
        out.hash = fnv1a(key);
    }

    // ---- signals along the path: facing the train (its way), and facing against it (the down
    // way, rail 0's 역방향 signals)
    std::string signals, reverseSignals;
    for (const SignalDef& sg : s.signals) {
        const char* kind = sg.kind == "home" ? "home" : sg.kind == "starting" ? "starting" : sg.kind == "block" || sg.kind == "protecting" ? "block" : nullptr; // (엄호: a block signal on the way)
        if (!kind) continue; // shunting signals: not for a train running through
        for (const Run& run : runs) {
            if (run.edge != sg.at.edge) continue;
            if (sg.at.offset < std::min(run.a, run.b) - 1e-6 || sg.at.offset > std::max(run.a, run.b) + 1e-6) continue;
            const bool with = run.forward == (sg.facing == Direction::Forward);
            const std::string name = std::string(kind) == "block" ? "" : std::format("{} {}{}", catalog.name(s.parts[s.edgePart[sg.at.edge.index()]].id), with ? "" : "역방향 ",
                                                                                  kind == std::string("home") ? "장내" : "출발");
            std::string& list = with ? signals : reverseSignals;
            list += std::format("{}{{\"at\": {:.4f}, \"kind\": \"{}\", \"name\": {}}}", list.empty() ? "" : ", ", run.routeAt(sg.at.offset), kind, jsonString(name));
        }
    }

    // ---- interlocking routes: those whose switches are all native switches, or stay as the
    // path set them (a switch with no track beside the path cannot be thrown)
    {
        std::vector<std::optional<u8>> fixed(s.switches.size());
        for (const SwitchCond& c : path->switches) fixed[c.sw.index()] = c.state;
        std::vector<std::optional<std::size_t>> index(s.routes.size());
        for (u32 r = 0; r < s.routes.size(); ++r) {
            const RouteDef& rd = s.routes[r];
            WorldRouteText::RouteLink l;
            l.name = std::format("{} {}", catalog.name(s.parts[s.edgePart[rd.path.front().edge.index()]].id), rd.id.subname);
            bool usable = true;
            for (const SwitchCond& c : rd.switches) {
                const auto it = std::ranges::find(sides.switchLinks, c.sw, &SideTracks::SwitchLink::sw);
                if (it != sides.switchLinks.end()) l.switches.emplace_back(it->at, it->offset, c.state == it->reverseState);
                else if (!fixed[c.sw.index()] || *fixed[c.sw.index()] != c.state) usable = false;
            }
            if (!usable) continue;
            const SignalDef& sg = s.signals[rd.entry];
            for (const Run& run : runs)
                if (run.edge == sg.at.edge && run.forward == (sg.facing == Direction::Forward) && sg.at.offset >= std::min(run.a, run.b) - 1e-6 &&
                    sg.at.offset <= std::max(run.a, run.b) + 1e-6)
                    l.entry = run.routeAt(sg.at.offset);
            // its track from the entry signal on: rail 0 where the path runs, a track beside it
            for (std::size_t k = 0; k < rd.path.size(); ++k) {
                const Step& st = rd.path[k];
                const double len = s.topology.edge(st.edge).length;
                double a = st.dir == Direction::Forward ? 0.0 : len, b = st.dir == Direction::Forward ? len : 0.0;
                if (k == 0 && sg.at.edge == st.edge) a = sg.at.offset;
                const auto run = std::ranges::find(runs, st.edge, &Run::edge);
                if (run != runs.end()) {
                    const double u0 = run->routeAt(std::clamp(a, std::min(run->a, run->b), std::max(run->a, run->b)));
                    const double u1 = run->routeAt(std::clamp(b, std::min(run->a, run->b), std::max(run->a, run->b)));
                    l.path.emplace_back("본선", std::min(u0, u1), std::max(u0, u1));
                } else if (st.edge.index() < sides.edgeTrack.size() && sides.edgeTrack[st.edge.index()]) {
                    l.path.push_back(*sides.edgeTrack[st.edge.index()]);
                }
            }
            index[r] = out.routes.size();
            out.routes.push_back(std::move(l));
        }
        for (u32 r = 0; r < s.routes.size(); ++r)
            if (index[r])
                for (const u32 c : s.routes[r].conflicts)
                    if (index[c]) out.routes[*index[r]].conflicts.push_back(*index[c]);
    }

    // ---- environment: the sun is given as seen on the map; the route's z axis is the path's
    // start direction
    const double startAzimuth = s.alignment(runs.front().edge).at(runs.front().a).azimuth + (runs.front().forward ? 0.0 : std::numbers::pi);
    out.startAzimuth = std::remainder(startAzimuth * 180.0 / std::numbers::pi, 360.0);
    const JSON& env = drive["environment"];
    std::string environment = std::format("\"sunAzimuth\": {:.3f}, \"sunElevation\": {:.3f}", env.num("sunAzimuth", 150.0) - startAzimuth * 180.0 / std::numbers::pi,
                                          env.num("sunElevation", 40.0));
    for (const char* key : {"ambient", "diffuse", "fogStart", "fogEnd"})
        if (env.has(key)) environment += std::format(", \"{}\": {}", key, env.num(key, 0.0));

    std::string packages;
    for (const auto& p : cfg->packages) packages += std::string(packages.empty() ? "" : ", ") + jsonString(std::filesystem::absolute(p).generic_string());

    std::string head = std::format("  \"name\": {},\n  \"length\": {:.4f},\n  \"gauge\": {:.3f},\n", jsonString(drive.str("name", worldFile.stem().stem().string())), length,
                                   gauge ? gauge / 1000.0 : 1.435);
    if (drive.has("train")) head += std::format("  \"train\": {},\n", jsonString(drive.str("train")));
    if (drive.has("startTime")) head += std::format("  \"startTime\": {},\n", jsonString(drive.str("startTime")));
    if (drive.has("locale")) head += std::format("  \"locale\": {},\n", jsonString(drive.str("locale")));
    out.json = std::format("// generated from {} (drive {} → {}), infraHash {:016x}\n{{\n{}  \"packages\": [{}],\n  \"environment\": {{{}}},\n  \"speedLimits\": [{}],\n"
                           "  \"safety\": [{}],\n  \"curves\": [\n    {}\n  ],\n  \"grades\": [\n    {}\n  ],\n  \"stations\": [\n    {}\n  ],\n"
                           "  \"tracks\": [\n    {}\n  ],\n  \"turnouts\": [\n    {}\n  ],\n  \"platforms\": [{}],\n  \"lines\": [\n    {}\n  ],\n"
                           "  \"signals\": {{\"stations\": false, \"at\": [{}], \"reverse\": [{}]}}\n}}\n",
                           worldFile.filename().string(), drive.str("from"), drive.str("to"), s.infraHash, head, packages, environment, limits, safety, curves, grades, stations,
                           sides.tracks, sides.turnouts, sides.platforms, sides.lines, signals, reverseSignals);
    return out;
}

Expected<LoadedRoute> loadWorldRoute(const std::filesystem::path& worldFile, ObjectLibrary& lib, const RouteLoadOptions& opt) {
    auto text = worldRouteJSON(worldFile, userCacheDir() / "world", opt.locale);
    if (!text) return Unexpected(text.error());
    for (const std::string& w : text->warnings) phx::log::warn("{}: {}", worldFile.filename().string(), w);
    auto j = JSON::parse(text->json);
    if (!j) return Unexpected(std::format("{}: the generated route does not parse: {}", worldFile.string(), j.error()));
    // relative paths (the default train folder) resolve against the world file
    auto route = buildNativeRoute(*j, worldFile, lib, opt);
    if (!route) return route;
    route->route.file = worldFile;
    route->route.mapAzimuth = text->startAzimuth;
    {
        // the interlocking routes on the built route: switches by their toe, the entry signal by
        // its position on rail 0
        Route& r = route->route;
        const TrackNetwork& net = r.network;
        std::vector<std::optional<std::size_t>> index(text->routes.size());
        for (std::size_t i = 0; i < text->routes.size(); ++i) {
            const WorldRouteText::RouteLink& l = text->routes[i];
            Route::InterlockingRoute ir{l.name, std::nullopt, {}, {}};
            bool ok = true;
            for (const auto& [at, offset, reverse] : l.switches) {
                const auto it = std::ranges::find_if(net.switches, [&](const TrackSwitch& sw) {
                    const TrackNode& n = net.nodes[sw.node];
                    return n.line == 0 && std::abs(n.s - at) < 0.5 && std::abs(n.offset - offset) < 0.2;
                });
                if (it == net.switches.end()) ok = false;
                else ir.switches.emplace_back(std::size_t(it - net.switches.begin()), reverse);
            }
            if (!ok) {
                phx::log::warn("{}: interlocking route {}: a switch is not on the built route", worldFile.filename().string(), l.name);
                continue;
            }
            for (const auto& [track, a, b] : l.path)
                for (std::size_t li = 0; li < r.lineCount(); ++li)
                    if ((li == 0 && track == "본선") || (li < r.signalLines.size() && r.signalLines[li].name == track)) {
                        ir.path.emplace_back(li, a, b);
                        break;
                    }
            if (l.entry) {
                const auto [first, end] = r.lineSections(0, 1);
                for (std::size_t k = first; k < end; ++k)
                    if (std::abs(r.sections[k].trackPos - *l.entry) < 1.0) ir.entry = k;
            }
            index[i] = r.interlocking.size();
            r.interlocking.push_back(std::move(ir));
        }
        for (std::size_t i = 0; i < text->routes.size(); ++i)
            if (index[i])
                for (const std::size_t c : text->routes[i].conflicts)
                    if (index[c]) r.interlocking[*index[i]].conflicts.push_back(*index[c]);
    }
    if (const auto j2 = JSON::parseFile(worldFile)) {
        if ((*j2)["drive"]["utcOffset"].isNumber()) route->route.utcOffset = (*j2)["drive"].num("utcOffset", 0.0);
        if ((*j2)["drive"]["geoidHeight"].isNumber()) route->route.geoidHeight = (*j2)["drive"].num("geoidHeight", 0.0);
    }
    route->route.chainageSpans = text->chainage;
    for (const auto& [at, g] : text->trace)
        if (route->route.mapAnchors.empty() || at - route->route.mapAnchors.back().trackPos >= 250.0 - 1e-9 || at == text->trace.back().first)
            route->route.mapAnchors.push_back({at, g.lat, g.lon, g.height});
    return route;
}

Expected<u64> worldRouteHash(const std::filesystem::path& worldFile) {
    // a world run directly (no "drive"): the whole railway is the match condition, its infraHash
    if (const auto j = JSON::parseFile(worldFile); j && !(*j)["drive"].isObject()) {
        auto cfg = content::parseWorld(*j, worldFile.parent_path());
        if (!cfg) return Unexpected(cfg.error());
        std::vector<std::unique_ptr<content::Source>> sources;
        for (const auto& p : cfg->packages) {
            auto src = content::openSource(p);
            if (!src) return Unexpected(src.error());
            sources.push_back(std::move(*src));
        }
        const content::PackageSet set = content::loadPackageSet(std::move(sources));
        content::MacroNetwork macro;
        content::Report report;
        content::readMacroNetwork(set, macro, report);
        const CompileResult r = compileCached(set, macro, {cfg->select, cfg->scenarios}, userCacheDir() / "world");
        if (!r.snapshot) return Unexpected(std::string("the world does not compile"));
        return fnv1a(std::format("world-runtime {} {:016x}", kWorldRouteVersion, r.snapshot->infraHash));
    }
    auto text = worldRouteJSON(worldFile, userCacheDir() / "world");
    if (!text) return Unexpected(text.error());
    return text->hash;
}

} // namespace ots
