#include "rail/PathFinder.hpp"

#include <algorithm>
#include <format>
#include <limits>
#include <queue>

namespace ots::rail {

std::optional<std::string> refuses(const EdgeAttributes& a, Direction d, const VehicleProfile& v, std::vector<std::string>* warnings) {
    if ((a.gauges[0] || a.gauges[1]) && a.gauges[0] != v.gauge && a.gauges[1] != v.gauge)
        return a.gauges[1] ? std::format("gauge {}/{} mm, the vehicle's is {} mm", a.gauges[0], a.gauges[1], v.gauge)
                           : std::format("gauge {} mm, the vehicle's is {} mm", a.gauges[0], v.gauge);
    if (v.electric) {
        if (a.electrification.empty() && !v.dualMode) return std::string("not electrified");
        if (!a.electrification.empty() && std::ranges::find(v.electrification, a.electrification) == v.electrification.end() && !v.dualMode)
            return std::format("electrified {}, which the vehicle does not take", a.electrification);
    }
    if (a.allowed == AllowedDirection::Forward && d == Direction::Backward) return std::string("one way (forward only)");
    if (a.allowed == AllowedDirection::Backward && d == Direction::Forward) return std::string("one way (backward only)");
    auto limit = [&](double edge, double vehicle, const char* what) -> std::optional<std::string> {
        if (vehicle <= 0.0) return std::nullopt;
        if (edge <= 0.0) {
            if (v.strict) return std::format("{} limit unknown (strict)", what);
            if (warnings) warnings->push_back(std::format("{} limit unknown", what));
            return std::nullopt;
        }
        if (edge < vehicle) return std::format("{} limit {:g}, the vehicle needs {:g}", what, edge, vehicle);
        return std::nullopt;
    };
    if (auto r = limit(a.axleLoad, v.axleLoad, "axle load")) return r;
    if (auto r = limit(a.maxHeight, v.height, "height")) return r;
    if (auto r = limit(a.maxWidth, v.width, "width")) return r;
    if (!a.signalling.empty() && std::ranges::find(v.signalling, a.signalling) == v.signalling.end())
        return std::format("signalling {}, which the vehicle does not carry", a.signalling);
    return std::nullopt;
}

Expected<Path> findPath(const RailSnapshot& s, const PathRequest& rq) {
    const Topology& t = s.topology;
    constexpr double kInf = std::numeric_limits<double>::infinity();
    const std::size_t n = t.edgeCount() * 2;
    if (!rq.from.at.edge.valid() || rq.from.at.edge.index() >= t.edgeCount() || !rq.to.edge.valid() || rq.to.edge.index() >= t.edgeCount())
        return Unexpected(std::string("path: no such edge"));
    // state 2e + dir: running edge e that way, from its entry (the start state: from the train)
    auto state = [](EdgeHandle e, Direction d) { return e.index() * 2 + (d == Direction::Backward ? 1u : 0u); };
    std::vector<double> dist(n, kInf);
    struct Via {
        u32 prev = std::numeric_limits<u32>::max();
        const Topology::Transition* through = nullptr; // none: a reversal (or the start)
    };
    std::vector<Via> via(n);
    std::vector<std::string> warnings; // of the edges the path runs (added at the end)
    std::string firstRefusal;
    std::vector<i8> allowedState(n, -1); // per state: unknown, refused (0), allowed (1)
    auto allowed = [&](EdgeHandle e, Direction d) {
        i8& known = allowedState[state(e, d)];
        if (known < 0) {
            const auto why = refuses(s.attributes[e.index()], d, rq.vehicle);
            if (why && firstRefusal.empty()) firstRefusal = std::format("{}: {}", s.edges[e.index()].str(), *why);
            known = why ? 0 : 1;
        }
        return known == 1;
    };
    auto addWarnings = [&](const Step& st) {
        std::vector<std::string> w;
        (void)refuses(s.attributes[st.edge.index()], st.dir, rq.vehicle, &w);
        for (std::string& x : w)
            if (std::ranges::find(warnings, x) == warnings.end()) warnings.push_back(std::move(x));
    };
    const EdgeHandle e0 = rq.from.at.edge;
    if (!allowed(e0, rq.from.dir)) return Unexpected(std::format("path: the start edge refuses the vehicle ({})", firstRefusal));
    using Item = std::pair<double, u32>;
    std::priority_queue<Item, std::vector<Item>, std::greater<>> q;
    // the start: what is left of the start edge, run the way the train faces
    const double len0 = t.edge(e0).length;
    const double left0 = rq.from.dir == Direction::Forward ? len0 - rq.from.at.offset : rq.from.at.offset;
    const u32 s0 = state(e0, rq.from.dir);
    // the goal ahead on the start edge
    const bool aheadOnStart = rq.to.edge == e0 && (rq.from.dir == Direction::Forward ? rq.to.offset >= rq.from.at.offset : rq.to.offset <= rq.from.at.offset);
    if (aheadOnStart) {
        Path p;
        p.steps.push_back({e0, rq.from.dir});
        addWarnings(p.steps.back());
        p.length = p.cost = std::abs(rq.to.offset - rq.from.at.offset);
        p.warnings = std::move(warnings);
        return p;
    }
    // dist[st]: cost at the entry of the state's edge; the start state is entered "before" the train
    dist[s0] = -(len0 - left0);
    q.push({dist[s0], s0});
    double best = kInf;
    u32 bestState = std::numeric_limits<u32>::max();
    while (!q.empty()) {
        const auto [c, st] = q.top();
        q.pop();
        if (c > dist[st] || c >= best) continue;
        const EdgeHandle e(st / 2);
        const Direction d = st % 2 ? Direction::Backward : Direction::Forward;
        const double l = t.edge(e).length;
        if (e == rq.to.edge && st != s0) {
            const double total = c + (d == Direction::Forward ? rq.to.offset : l - rq.to.offset);
            if (total < best) best = total, bestState = st;
        }
        // on: through each transition the switches can make
        for (const Topology::Transition& x : t.transitionsFrom(Topology::exitPort(e, d))) {
            const Topology::Port& p = t.port(x.to);
            const Direction nd = p.end == EdgeEnd::Start ? Direction::Forward : Direction::Backward;
            const u32 ns = state(p.edge, nd);
            if (p.edge.index() < rq.avoid.size() && rq.avoid[p.edge.index()] && p.edge != rq.to.edge) continue;
            const double extra = rq.transitionCost ? rq.transitionCost(x) : 0.0;
            if (c + l + extra < dist[ns] && allowed(p.edge, nd)) dist[ns] = c + l + extra, via[ns] = {st, &x}, q.push({dist[ns], ns});
        }
        // back: a reversal past the end of this edge
        if (rq.vehicle.reversible) {
            const Direction od = d == Direction::Forward ? Direction::Backward : Direction::Forward;
            const u32 ns = state(e, od);
            const double cost = c + l + rq.reversalCost;
            if (cost < dist[ns] && allowed(e, od)) dist[ns] = cost, via[ns] = {st, nullptr}, q.push({cost, ns});
        }
    }
    if (bestState == std::numeric_limits<u32>::max())
        return Unexpected(firstRefusal.empty() ? std::string("path: the goal cannot be reached") : std::format("path: the goal cannot be reached (refused: {})", firstRefusal));
    Path p;
    std::vector<u32> chain;
    for (u32 st = bestState;; st = via[st].prev) {
        chain.push_back(st);
        if (st == s0 && via[st].prev == std::numeric_limits<u32>::max()) break;
        if (chain.size() > n + 1) return Unexpected(std::string("path: internal loop"));
    }
    std::ranges::reverse(chain);
    double penalties = 0.0;
    for (std::size_t k = 0; k < chain.size(); ++k) {
        const u32 st = chain[k];
        p.steps.push_back({EdgeHandle(st / 2), st % 2 ? Direction::Backward : Direction::Forward});
        addWarnings(p.steps.back());
        if (k == 0) continue;
        if (!via[st].through) {
            ++p.reversals;
            continue;
        }
        if (rq.transitionCost)
            if (const double extra = rq.transitionCost(*via[st].through); extra > 0.0) penalties += extra, ++p.costlyTransitions;
        for (const SwitchCond& c : t.conditions(*via[st].through)) {
            const auto it = std::ranges::find_if(p.switches, [&](const SwitchCond& x) { return x.sw == c.sw; });
            if (it == p.switches.end()) p.switches.push_back(c);
            else if (it->state != c.state)
                warnings.push_back(std::format("switch {} is run in two states (set it again between)", s.switches[c.sw.index()].str()));
        }
    }
    // metres run: the cost without the reversal and transition penalties
    p.cost = best;
    p.length = best - double(p.reversals) * rq.reversalCost - penalties;
    p.warnings = std::move(warnings);
    return p;
}

} // namespace ots::rail
