#include "rail/RailSnapshot.hpp"

#include <algorithm>
#include <utility>

namespace ots::rail {

namespace {
template <class T>
std::optional<T> lookup(const content::AddressTable& t, const Address& a) {
    if (const auto i = t.find(a)) return T(*i);
    return std::nullopt;
}
} // namespace

std::optional<EdgeHandle> RailSnapshot::findEdge(const Address& a) const { return lookup<EdgeHandle>(edgeIdx_, a); }
std::optional<u32> RailSnapshot::findPart(const Address& a) const { return partIdx_.find(a); }
std::optional<SwitchHandle> RailSnapshot::findSwitch(const Address& a) const { return lookup<SwitchHandle>(switchIdx_, a); }
std::optional<u32> RailSnapshot::findRoute(const Address& a) const { return routeIdx_.find(a); }
std::optional<u32> RailSnapshot::findSignal(const Address& a) const { return signalIdx_.find(a); }
std::optional<u32> RailSnapshot::findPort(const Address& a) const { return portIdx_.find(a); }

Geodetic RailSnapshot::geodetic(TrackPosition p) const {
    const AlignmentPoint q = alignment(p.edge).at(p.offset);
    Geodetic g = maps_[geometry[p.edge.index()].frame].inverse(q.en);
    g.height = q.height;
    return g;
}

glm::dvec3 RailSnapshot::ecef(TrackPosition p) const { return toECEF(geodetic(p)); }

glm::dvec3 RailSnapshot::tangent(TrackPosition p) const {
    const double len = alignment(p.edge).length();
    const double a = std::clamp(p.offset - 0.25, 0.0, len), b = std::clamp(p.offset + 0.25, 0.0, len);
    if (b <= a) return {0.0, 0.0, 0.0};
    return glm::normalize(ecef({p.edge, b}) - ecef({p.edge, a}));
}

void RailSnapshot::finish() {
    alignments_.clear();
    alignments_.reserve(geometry.size());
    for (const EdgeGeometry& g : geometry) alignments_.push_back(g.alignment());
    maps_.clear();
    maps_.reserve(frames.size());
    for (const PartFrame& f : frames) maps_.push_back(f.map());

    // address lookups (the compiler and the cache reader have checked the keys are unique)
    auto table = [](content::AddressTable& t, std::size_t n, auto key) {
        t = {};
        for (u32 i = 0; i < n; ++i) t.add(key(i), i);
        (void)t.seal();
    };
    table(edgeIdx_, edges.size(), [&](u32 i) { return edges[i]; });
    table(partIdx_, parts.size(), [&](u32 i) { return parts[i].id; });
    table(switchIdx_, switches.size(), [&](u32 i) { return switches[i]; });
    table(routeIdx_, routes.size(), [&](u32 i) { return routes[i].id; });
    table(signalIdx_, signals.size(), [&](u32 i) { return signals[i].id; });
    table(portIdx_, ports.size(), [&](u32 i) { return ports[i].id; });

    // route conflicts through per-edge and per-switch lists (not every pair of routes)
    std::vector<std::vector<u32>> onEdge(edges.size());
    std::vector<std::vector<std::pair<u8, u32>>> onSwitch(switches.size());
    for (u32 r = 0; r < routes.size(); ++r) {
        for (const Step& st : routes[r].path)
            if (st.edge.index() < onEdge.size() && (onEdge[st.edge.index()].empty() || onEdge[st.edge.index()].back() != r)) onEdge[st.edge.index()].push_back(r);
        for (const SwitchCond& c : routes[r].switches)
            if (c.sw.index() < onSwitch.size()) onSwitch[c.sw.index()].emplace_back(c.state, r);
    }
    std::vector<std::pair<u32, u32>> pairs;
    for (const std::vector<u32>& rs : onEdge)
        for (std::size_t i = 0; i < rs.size(); ++i)
            for (std::size_t j = i + 1; j < rs.size(); ++j)
                if (rs[i] != rs[j]) pairs.emplace_back(std::min(rs[i], rs[j]), std::max(rs[i], rs[j]));
    for (const auto& rs : onSwitch)
        for (std::size_t i = 0; i < rs.size(); ++i)
            for (std::size_t j = i + 1; j < rs.size(); ++j)
                if (rs[i].first != rs[j].first) pairs.emplace_back(std::min(rs[i].second, rs[j].second), std::max(rs[i].second, rs[j].second));
    std::ranges::sort(pairs);
    pairs.erase(std::unique(pairs.begin(), pairs.end()), pairs.end());
    for (RouteDef& r : routes) r.conflicts.clear();
    for (const auto& [a, b] : pairs) routes[a].conflicts.push_back(b), routes[b].conflicts.push_back(a);
    for (RouteDef& r : routes) std::ranges::sort(r.conflicts);
}

} // namespace ots::rail
