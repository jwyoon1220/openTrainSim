#include "rail/Schematic.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <map>
#include <numeric>
#include <queue>

namespace ots::rail {

namespace {

constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();

// Where a node is along the board: the principal axis of the track (m), or chainage.
std::vector<double> nodeX(const RailSnapshot& s, std::optional<u32> ref) {
    const Topology& t = s.topology;
    const std::size_t nodes = t.nodeCount();
    std::vector<glm::dvec3> pos(nodes, glm::dvec3(kNaN));
    for (u32 e = 0; e < t.edgeCount(); ++e) {
        const Topology::Edge& x = t.edge(EdgeHandle(e));
        if (std::isnan(pos[x.from.index()].x)) pos[x.from.index()] = s.ecef({EdgeHandle(e), 0.0});
        if (std::isnan(pos[x.to.index()].x)) pos[x.to.index()] = s.ecef({EdgeHandle(e), x.length});
    }
    // principal axis in a tangent plane at the centroid
    glm::dvec3 c(0.0);
    std::size_t n = 0;
    for (const glm::dvec3& p : pos)
        if (!std::isnan(p.x)) c += p, ++n;
    std::vector<double> u(nodes, 0.0);
    if (!n) return u;
    const ENUFrame frame(toGeodetic(c / double(n)));
    // (a node without an edge has no position: it sits at the mean and takes no part in the fit)
    std::vector<glm::dvec2> en(nodes);
    glm::dvec2 m(0.0);
    for (std::size_t i = 0; i < nodes; ++i)
        if (!std::isnan(pos[i].x)) en[i] = glm::dvec2(frame.fromECEF(pos[i])), m += en[i];
    m /= double(n);
    for (std::size_t i = 0; i < nodes; ++i)
        if (std::isnan(pos[i].x)) en[i] = m;
    double sxx = 0, sxy = 0, syy = 0;
    for (const glm::dvec2& p : en) sxx += (p.x - m.x) * (p.x - m.x), sxy += (p.x - m.x) * (p.y - m.y), syy += (p.y - m.y) * (p.y - m.y);
    const double angle = 0.5 * std::atan2(2.0 * sxy, sxx - syy);
    const glm::dvec2 axis(std::cos(angle), std::sin(angle));
    for (std::size_t i = 0; i < nodes; ++i) u[i] = glm::dot(en[i] - m, axis);
    // the first edge runs left to right
    if (t.edgeCount() && u[t.edge(EdgeHandle(0)).to.index()] < u[t.edge(EdgeHandle(0)).from.index()])
        for (double& v : u) v = -v;
    if (!ref) {
        const double lo = *std::ranges::min_element(u);
        for (double& v : u) v -= lo;
        return u;
    }
    // chainage: seeded from the intervals (extended linearly to the edge ends), spread along edges
    const LRSReference& r = s.lrs.reference(*ref);
    const double unit = r.unit == "km" ? 1000.0 : 1.0;
    std::vector<double> x(nodes, kNaN);
    double slope = 0.0; // sign of d chainage / d u
    for (const LRSInterval& v : r.intervals) {
        const Topology::Edge& e = t.edge(v.edge);
        const double k = (v.c1 - v.c0) / (v.hi - v.lo);
        if (std::isnan(x[e.from.index()])) x[e.from.index()] = v.c0 - k * v.lo;
        if (std::isnan(x[e.to.index()])) x[e.to.index()] = v.c0 + k * (e.length - v.lo);
        slope += (v.c1 - v.c0) * (u[e.to.index()] - u[e.from.index()]);
    }
    const double sign = slope < 0.0 ? -1.0 : 1.0;
    std::queue<u32> q;
    for (u32 i = 0; i < nodes; ++i)
        if (!std::isnan(x[i])) q.push(i);
    if (q.empty()) return u;
    std::vector<std::vector<u32>> edgesAt(nodes);
    for (u32 e = 0; e < t.edgeCount(); ++e) {
        const Topology::Edge& ed = t.edge(EdgeHandle(e));
        edgesAt[ed.from.index()].push_back(e);
        if (ed.to != ed.from) edgesAt[ed.to.index()].push_back(e);
    }
    while (!q.empty()) {
        const u32 a = q.front();
        q.pop();
        for (const u32 e : edgesAt[a]) {
            const Topology::Edge& ed = t.edge(EdgeHandle(e));
            const u32 b = ed.from.index() == a ? ed.to.index() : ed.from.index();
            if (!std::isnan(x[b])) continue;
            x[b] = x[a] + sign * std::copysign(ed.length / unit, u[b] - u[a]);
            q.push(b);
        }
    }
    for (std::size_t i = 0; i < nodes; ++i)
        if (std::isnan(x[i])) x[i] = u[i] / unit;
    return x;
}

} // namespace

Schematic layoutSchematic(const RailSnapshot& s, std::optional<u32> reference) {
    const Topology& t = s.topology;
    const std::vector<double> x = nodeX(s, reference);
    Schematic out;
    const u32 ne = u32(t.edgeCount());
    if (ne == 0) return out;
    std::vector<SchematicEdge> edges(ne);
    for (u32 e = 0; e < ne; ++e) {
        const Topology::Edge& ed = t.edge(EdgeHandle(e));
        edges[e].edge = EdgeHandle(e);
        edges[e].x0 = std::min(x[ed.from.index()], x[ed.to.index()]);
        edges[e].x1 = std::max(x[ed.from.index()], x[ed.to.index()]);
    }
    // straight neighbours: through a transition with no condition or only state 0
    std::vector<std::vector<u32>> straight(ne), any(ne);
    for (u32 p = 0; p < t.portCount(); ++p)
        for (const Topology::Transition& tr : t.transitionsFrom(PortHandle(p))) {
            const u32 a = p / 2, b = t.port(tr.to).edge.index();
            const auto cs = t.conditions(tr);
            const bool st = std::ranges::all_of(cs, [](const SwitchCond& c) { return c.state == 0; });
            any[a].push_back(b), any[b].push_back(a);
            if (st) straight[a].push_back(b), straight[b].push_back(a);
        }
    std::vector<u32> order(ne);
    std::iota(order.begin(), order.end(), 0u);
    std::ranges::stable_sort(order, std::greater<>(), [&](u32 e) { return edges[e].x1 - edges[e].x0; });
    std::map<int, std::vector<std::pair<double, double>>> taken;
    std::vector<bool> placed(ne, false);
    const double eps = 1e-6 * std::max(1.0, std::abs(*std::ranges::max_element(x)));
    auto freeAt = [&](int lane, double a, double b) {
        for (const auto& [lo, hi] : taken[lane])
            if (a < hi - eps && b > lo + eps) return false;
        return true;
    };
    for (const u32 e : order) {
        std::optional<int> want;
        for (const u32 nb : straight[e])
            if (placed[nb] && freeAt(edges[nb].lane, edges[e].x0, edges[e].x1)) {
                want = edges[nb].lane;
                break;
            }
        int lane = 0;
        if (want) lane = *want;
        else {
            int base = 0;
            for (const u32 nb : any[e])
                if (placed[nb]) {
                    base = edges[nb].lane;
                    break;
                }
            for (int k = 0;; ++k) {
                const int cand = k == 0 ? base : (k % 2 ? base + (k + 1) / 2 : base - k / 2);
                if (freeAt(cand, edges[e].x0, edges[e].x1)) {
                    lane = cand;
                    break;
                }
            }
        }
        edges[e].lane = lane;
        placed[e] = true;
        taken[lane].emplace_back(edges[e].x0, edges[e].x1);
    }
    // a node's lane: that of its first placed edge (the longest)
    std::vector<std::optional<int>> nodeLane(t.nodeCount());
    for (const u32 e : order)
        for (const NodeHandle n : {t.edge(EdgeHandle(e)).from, t.edge(EdgeHandle(e)).to})
            if (!nodeLane[n.index()]) nodeLane[n.index()] = edges[e].lane;
    for (u32 e = 0; e < ne; ++e) {
        SchematicEdge& se = edges[e];
        const Topology::Edge& ed = t.edge(EdgeHandle(e));
        const glm::dvec2 a(x[ed.from.index()], *nodeLane[ed.from.index()]), b(x[ed.to.index()], *nodeLane[ed.to.index()]);
        const double d = std::abs(b.x - a.x) / 3.0, dir = b.x >= a.x ? 1.0 : -1.0;
        se.polyline.push_back(a);
        if (a.y != se.lane) se.polyline.emplace_back(a.x + dir * d, se.lane);
        if (b.y != se.lane) se.polyline.emplace_back(b.x - dir * d, se.lane);
        se.polyline.push_back(b);
        out.minLane = std::min(out.minLane, se.lane), out.maxLane = std::max(out.maxLane, se.lane);
    }
    out.edges = std::move(edges);
    if (!x.empty()) out.minX = *std::ranges::min_element(x), out.maxX = *std::ranges::max_element(x);
    return out;
}

std::string schematicSVG(const RailSnapshot& s, const Schematic& l) {
    constexpr double kWidth = 1600.0, kLane = 36.0, kMargin = 60.0;
    const double span = std::max(l.maxX - l.minX, 1e-9);
    const double height = (l.maxLane - l.minLane) * kLane + 2 * kMargin;
    auto px = [&](glm::dvec2 p) { return glm::dvec2(kMargin + (p.x - l.minX) / span * (kWidth - 2 * kMargin), kMargin + (l.maxLane - p.y) * kLane); };
    // the point a fraction along an edge's polyline (by board length)
    auto along = [&](const SchematicEdge& e, double f) {
        double total = 0.0;
        for (std::size_t i = 1; i < e.polyline.size(); ++i) total += glm::length(px(e.polyline[i]) - px(e.polyline[i - 1]));
        double want = std::clamp(f, 0.0, 1.0) * total;
        for (std::size_t i = 1; i < e.polyline.size(); ++i) {
            const glm::dvec2 a = px(e.polyline[i - 1]), b = px(e.polyline[i]);
            const double seg = glm::length(b - a);
            if (want <= seg || i + 1 == e.polyline.size()) return seg > 0 ? a + (b - a) * std::min(1.0, want / seg) : a;
            want -= seg;
        }
        return px(e.polyline.front());
    };
    std::string o = std::format("<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"{:.0f}\" height=\"{:.0f}\" font-family=\"sans-serif\" font-size=\"10\">\n"
                                "<rect width=\"100%\" height=\"100%\" fill=\"#111\"/>\n",
                                kWidth, height);
    for (const PlatformDef& p : s.platforms) {
        const SchematicEdge& e = l.edges[p.edge.index()];
        const double len = s.topology.edge(p.edge).length;
        const glm::dvec2 a = along(e, p.from / len), b = along(e, p.to / len);
        const double dy = p.side < 0 ? -9.0 : 9.0;
        o += std::format("<rect x=\"{:.1f}\" y=\"{:.1f}\" width=\"{:.1f}\" height=\"5\" fill=\"#557\"/>\n", std::min(a.x, b.x), a.y + dy - 2.5, std::abs(b.x - a.x));
    }
    for (const SchematicEdge& e : l.edges) {
        std::string pts;
        for (const glm::dvec2& p : e.polyline) pts += std::format("{:.1f},{:.1f} ", px(p).x, px(p).y);
        o += std::format("<polyline points=\"{}\" fill=\"none\" stroke=\"#ddd\" stroke-width=\"3\"/>\n", pts);
        const glm::dvec2 mid = along(e, 0.5);
        o += std::format("<text x=\"{:.1f}\" y=\"{:.1f}\" fill=\"#888\" text-anchor=\"middle\">{}</text>\n", mid.x, mid.y - 6, s.edges[e.edge.index()].subname);
    }
    for (const SignalDef& sg : s.signals) {
        const SchematicEdge& e = l.edges[sg.at.edge.index()];
        const glm::dvec2 p = along(e, sg.at.offset / s.topology.edge(sg.at.edge).length);
        const glm::dvec2 a = px(e.polyline.front()), b = px(e.polyline.back());
        const double dir = ((b.x >= a.x) == (sg.facing == Direction::Forward)) ? 1.0 : -1.0;
        o += std::format("<path d=\"M{:.1f},{:.1f} l{:.1f},-5 l0,10 z\" fill=\"#e44\"/>\n<text x=\"{:.1f}\" y=\"{:.1f}\" fill=\"#e88\" text-anchor=\"middle\">{}</text>\n", p.x,
                         p.y + 12 * dir, -8 * dir, p.x, p.y + 26 * dir + 3, sg.id.subname);
    }
    return o + "</svg>\n";
}

} // namespace ots::rail
