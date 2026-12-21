#include "rail/RailSnapshot.hpp"

#include <algorithm>
#include <mutex>
#include <stdexcept>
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

struct RailSnapshot::Lazy {
    std::shared_ptr<GeometryLoader> loader;
    std::size_t budget = 64;
    std::mutex mutex;
    std::vector<u64> lastUse; // per part, 0 = not in
    u64 clock = 0;
    GeometryStats stats;
};

void RailSnapshot::setGeometryLoader(std::shared_ptr<GeometryLoader> loader, std::size_t budget) {
    lazy_ = std::make_shared<Lazy>();
    lazy_->loader = std::move(loader);
    lazy_->budget = std::max<std::size_t>(budget, 2); // an edge and its neighbour's at once stay safe
    lazy_->lastUse.assign(parts.size(), 0);
    lazy_->stats.lazy = true;
}

RailSnapshot::GeometryStats RailSnapshot::geometryStats() const {
    if (!lazy_) return {parts.size(), 0, 0, false};
    std::scoped_lock lock(lazy_->mutex);
    return lazy_->stats;
}

void RailSnapshot::ensurePart(u32 part) const {
    Lazy& z = *lazy_;
    std::scoped_lock lock(z.mutex);
    if (z.lastUse[part]) {
        z.lastUse[part] = ++z.clock;
        return;
    }
    // the geometry and alignments of a lazily opened snapshot are filled here, under the lock
    auto& geo = const_cast<std::vector<EdgeGeometry>&>(geometry);
    auto& al = const_cast<std::vector<Alignment>&>(alignments_);
    if (z.stats.resident >= z.budget) { // the least recently used part goes
        u32 lru = ~0u;
        for (u32 p = 0; p < z.lastUse.size(); ++p)
            if (z.lastUse[p] && (lru == ~0u || z.lastUse[p] < z.lastUse[lru])) lru = p;
        if (lru != ~0u) {
            for (u32 e = parts[lru].firstEdge; e < parts[lru].firstEdge + parts[lru].edgeCount; ++e) {
                EdgeGeometry& g = geo[e];
                g.horizontal = {}, g.vertical = {}, g.cant = {};
                al[e] = Alignment({0.0, 0.0}, 0.0, 0.0, {});
            }
            z.lastUse[lru] = 0, --z.stats.resident, ++z.stats.evictions;
        }
    }
    if (auto ok = z.loader->load(part, geo, parts); !ok) throw std::runtime_error(ok.error()); // the file changed under a running world
    for (u32 e = parts[part].firstEdge; e < parts[part].firstEdge + parts[part].edgeCount; ++e) al[e] = geo[e].alignment();
    z.lastUse[part] = ++z.clock, ++z.stats.resident, ++z.stats.loads;
}

const Alignment& RailSnapshot::alignment(EdgeHandle e) const {
    if (lazy_) ensurePart(edgePart[e.index()]);
    return alignments_[e.index()];
}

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
    for (const EdgeGeometry& g : geometry)
        alignments_.push_back(g.horizontal.empty() ? Alignment({0.0, 0.0}, 0.0, 0.0, {}) : g.alignment()); // lazily opened: filled per part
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
    // two routes one after the other (the first ends at the signal the second starts from, on the
    // signal's edge, the same way) share that edge in two parts, before and beyond the signal:
    // not a conflict (an arrival route and the departure route on from its platform)
    auto oneAfter = [&](u32 a, u32 b, u32 e) {
        const RouteDef &x = routes[a], &y = routes[b];
        return x.exit && *x.exit == y.entry && !x.path.empty() && !y.path.empty() && x.path.back().edge.index() == e && y.path.front().edge.index() == e &&
               x.path.back().dir == y.path.front().dir && std::ranges::count(x.path, x.path.back()) == 1 && std::ranges::count(y.path, y.path.front()) == 1;
    };
    std::vector<std::pair<u32, u32>> pairs;
    for (u32 e = 0; e < onEdge.size(); ++e) {
        const std::vector<u32>& rs = onEdge[e];
        for (std::size_t i = 0; i < rs.size(); ++i)
            for (std::size_t j = i + 1; j < rs.size(); ++j)
                if (rs[i] != rs[j] && !oneAfter(rs[i], rs[j], e) && !oneAfter(rs[j], rs[i], e)) pairs.emplace_back(std::min(rs[i], rs[j]), std::max(rs[i], rs[j]));
    }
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
