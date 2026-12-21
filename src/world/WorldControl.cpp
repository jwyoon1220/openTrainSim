#include "phx/profile/Profiler.hpp"
#include "world/WorldControl.hpp"

#include <algorithm>
#include <cmath>
#include <format>

namespace ots::world {

using rail::EdgeHandle;
using rail::PortHandle;
using rail::SwitchHandle;

namespace {
EdgeHandle edgeOf(PortHandle p) { return EdgeHandle(p.index() / 2); }
} // namespace

WorldControl::WorldControl(WorldTrack& track, const WorldSignals& signals, rail::Interlocking& interlocking)
    : track_(track), signals_(signals), interlocking_(interlocking), layout_(rail::layoutSchematic(track.snapshot)) {
    const rail::RailSnapshot& s = track.snapshot;
    switchPort_.assign(s.switches.size(), PortHandle());
    switchEdges_.resize(s.switches.size());
    for (u32 e = 0; e < s.edges.size(); ++e)
        for (const auto end : {rail::EdgeEnd::Start, rail::EdgeEnd::End}) {
            const PortHandle p = rail::Topology::Builder::port(EdgeHandle(e), end);
            for (const auto& t : s.topology.transitionsFrom(p))
                for (const rail::SwitchCond& c : s.topology.conditions(t)) {
                    auto& edges = switchEdges_[c.sw.index()];
                    // the switch sits where the ways part: the port with more than one way on
                    if (!switchPort_[c.sw.index()].valid() && s.topology.transitionsFrom(p).size() > 1) switchPort_[c.sw.index()] = p;
                    for (const PortHandle x : {p, t.to})
                        if (std::ranges::find(edges, x) == edges.end()) edges.push_back(x);
                }
        }
    for (std::size_t i = 0; i < switchPort_.size(); ++i) // trailing only: any end it conditions
        if (!switchPort_[i].valid() && !switchEdges_[i].empty()) switchPort_[i] = switchEdges_[i].front();
    entered_.assign(s.routes.size(), 0);
    routed_.assign(s.edges.size(), 0);
}

std::optional<glm::dvec2> WorldControl::boardPoint(EdgeHandle e, double offset) const {
    const auto it = std::ranges::find(layout_.edges, e, &rail::SchematicEdge::edge);
    if (it == layout_.edges.end() || it->polyline.empty()) return std::nullopt;
    const double lane = 0.02 * std::max(1.0, layout_.maxX - layout_.minX);
    auto dist = [&](glm::dvec2 a, glm::dvec2 b) { return std::hypot(b.x - a.x, (b.y - a.y) * lane); };
    const auto& P = it->polyline;
    double total = 0.0;
    for (std::size_t i = 1; i < P.size(); ++i) total += dist(P[i - 1], P[i]);
    const double len = std::max(1e-9, track_.snapshot.topology.edge(e).length);
    double want = std::clamp(offset / len, 0.0, 1.0) * total;
    for (std::size_t i = 1; i < P.size(); ++i) {
        const double d = dist(P[i - 1], P[i]);
        if (want <= d || i + 1 == P.size()) return P[i - 1] + (P[i] - P[i - 1]) * (d > 0.0 ? std::min(1.0, want / d) : 0.0);
        want -= d;
    }
    return P.front();
}

void WorldControl::markRoutes() {
    std::ranges::fill(routed_, 0);
    const rail::RailSnapshot& s = track_.snapshot;
    for (u32 r = 0; r < s.routes.size(); ++r)
        if (interlocking_.isSet(r))
            for (const rail::Step& st : s.routes[r].path) ++routed_[st.edge.index()];
}

std::string WorldControl::setRoute(u32 route) {
    const rail::RailSnapshot& s = track_.snapshot;
    if (route >= s.routes.size()) return "진로 없음";
    // the route's own track from its entry signal on (a train waiting at the signal is not on it)
    if (signals_.routeOccupied(route)) return std::format("진로 {}: 진로 위 선로 점유", s.routes[route].id.str());
    const std::vector<u8> occupied;
    const std::string name = s.routes[route].id.str();
    const rail::Interlocking::Result r = interlocking_.request(route, track_.switches, occupied);
    switch (r) {
    case rail::Interlocking::Result::Set:
        entered_[route] = 0;
        markRoutes();
        return std::format("진로 {} 설정", name);
    case rail::Interlocking::Result::AlreadySet: return std::format("진로 {} 이미 설정", name);
    case rail::Interlocking::Result::Conflict: {
        std::string which;
        for (const u32 c : s.routes[route].conflicts)
            if (interlocking_.isSet(c)) which += (which.empty() ? "" : ", ") + s.routes[c].id.str();
        return std::format("진로 {}: 경합 진로 설정 중 ({})", name, which);
    }
    case rail::Interlocking::Result::Occupied: return std::format("진로 {}: 진로 위 선로 점유", name);
    case rail::Interlocking::Result::Locked: return std::format("진로 {}: 전철기 쇄정", name);
    case rail::Interlocking::Result::NoRoute: break;
    }
    return "진로 없음";
}

std::string WorldControl::releaseRoute(u32 route) {
    const rail::RailSnapshot& s = track_.snapshot;
    if (route >= s.routes.size() || !interlocking_.isSet(route)) return {};
    interlocking_.release(route);
    markRoutes();
    return std::format("진로 {} 해정", s.routes[route].id.str());
}

std::string WorldControl::throwSwitch(SwitchHandle sw) {
    const rail::RailSnapshot& s = track_.snapshot;
    if (sw.index() >= s.switches.size()) return "전철기 없음";
    const std::string name = s.switches[sw.index()].str();
    if (interlocking_.locked(sw)) return std::format("전철기 {} 쇄정 중 (진로)", name);
    constexpr double kOver = 50.0; // the points and the fouling distance either side
    if (std::ranges::any_of(switchEdges_[sw.index()], [&](PortHandle p) {
            const EdgeHandle e = edgeOf(p);
            const double len = s.topology.edge(e).length;
            return p.index() % 2 ? signals_.occupiedBetween(e, len - kOver, len) : signals_.occupiedBetween(e, 0.0, kOver);
        }))
        return std::format("전철기 {} 쇄정 중 (열차 점유)", name);
    const u8 states = std::max<u8>(2, s.topology.switchStates(sw));
    const u8 next = u8((track_.switches[sw.index()] + 1) % states);
    if (!interlocking_.throwSwitch(sw, next, track_.switches)) return std::format("전철기 {} 전환 실패", name);
    return std::format("전철기 {} {}", name, next == 0 ? "정위" : next == 1 ? "반위" : std::format("{}", next));
}

std::vector<u32> WorldControl::routesFrom(u32 signal) const {
    std::vector<u32> out;
    const rail::RailSnapshot& s = track_.snapshot;
    for (u32 r = 0; r < s.routes.size(); ++r)
        if (s.routes[r].entry == signal) out.push_back(r);
    return out;
}

std::string WorldControl::pressSignal(u32 signal) {
    const std::vector<u32> routes = routesFrom(signal);
    if (routes.empty()) return std::format("신호 {}: 진로 없음 (자동 신호)", track_.snapshot.signals[signal].id.str());
    // the first not set after the last set one (cycling through the routes from it)
    std::size_t last = routes.size();
    for (std::size_t i = 0; i < routes.size(); ++i)
        if (interlocking_.isSet(routes[i])) last = i;
    if (last == routes.size()) return setRoute(routes.front());
    std::string message = releaseRoute(routes[last]);
    if (last + 1 < routes.size()) {
        const std::string set = setRoute(routes[last + 1]);
        message += ", " + set;
    }
    return message;
}

void WorldControl::update() {
    PHX_PROFILE_SCOPE("WorldControl::update");
    const rail::RailSnapshot& s = track_.snapshot;
    bool changed = false;
    for (u32 r = 0; r < s.routes.size(); ++r) {
        if (!interlocking_.isSet(r)) continue;
        const bool on = signals_.routeOccupied(r);
        if (on) entered_[r] = 1;
        // released once the train that ran into it has cleared all of it but its last track
        // (구분 해정: a train standing on the arrival track at the platform does not hold its
        // arrival route, so its departure route from there can be set), or has left it
        if (entered_[r] && (!on || signals_.routeClearBehindLast(r))) interlocking_.release(r), entered_[r] = 0, changed = true;
    }
    if (changed) markRoutes();
}

} // namespace ots::world
