#include "bve/LegacyRouteAdapter.hpp"

#include <algorithm>
#include <format>

namespace ots {

namespace {

using rail::Direction;
using rail::EdgeEnd;
using rail::EdgeHandle;
using rail::PortHandle;
using rail::SwitchCond;
using rail::SwitchHandle;
using Builder = rail::Topology::Builder;

// Where a section's signal stands: an edge of its signal line (or, failing that, of its offset)
// covering its position, the section reaching ahead of the signal in its direction of travel.
std::optional<rail::TrackPosition> placeSection(const Route& route, const Section& s) {
    const TrackNetwork& net = route.network;
    const double pos = s.trackPos;
    if (net.empty()) {
        if (pos < 0.0 || pos > route.endPosition()) return std::nullopt;
        return rail::TrackPosition{EdgeHandle(0), pos};
    }
    // exactly, then within the node snap of TrackNetwork::build (a signal at a track's end may
    // stand a few centimetres off the edge that begins at the node there)
    constexpr double kSnap = 0.5;
    auto covers = [&](const TrackEdge& e, double tol) { return s.dir >= 0 ? pos >= e.s0 - tol && pos < e.s1 : pos > e.s0 && pos <= e.s1 + tol; };
    if (route.edgeLine.size() == net.edges.size())
        for (const double tol : {0.0, kSnap})
            for (u32 i = 0; i < net.edges.size(); ++i) {
                const TrackEdge& e = net.edges[i];
                if (e.line == 0 && route.edgeLine[i] == int(s.line) && covers(e, tol)) return rail::TrackPosition{EdgeHandle(i), std::clamp(pos - e.s0, 0.0, e.s1 - e.s0)};
            }
    const double offset = s.line < route.signalLines.size() ? route.signalLines[s.line].offsetAt(pos) : 0.0;
    if (const auto e = net.edgeAt(pos, offset, 0)) return rail::TrackPosition{EdgeHandle(*e), pos - net.edges[*e].s0};
    return std::nullopt;
}

} // namespace

LegacyRail::Places placesAcross(const Route& route, double s) {
    const TrackNetwork& net = route.network;
    LegacyRail::Places out;
    if (net.empty()) {
        if (s >= 0.0 && s <= route.endPosition()) out.push_back({EdgeHandle(0), s});
        return out;
    }
    for (u32 i = 0; i < net.edges.size(); ++i) {
        const TrackEdge& e = net.edges[i];
        if (e.line == 0 && s >= e.s0 && s <= e.s1) out.push_back({EdgeHandle(i), s - e.s0});
    }
    return out;
}

LegacyAlignment legacyAlignment(const std::vector<RouteBlock>& blocks, double blockLength) {
    constexpr double kPi = 3.14159265358979323846;
    auto azimuthOf = [](const RouteBlock& b) { return rail::engineDirToAzimuth(b.startDir) * kPi / 180.0; };
    std::vector<rail::HorizontalElement> h;
    std::vector<rail::VerticalElement> v;
    std::size_t kinks = 0;
    const double a0 = blocks.empty() ? 0.0 : azimuthOf(blocks.front());
    double azimuth = a0;
    for (const RouteBlock& b : blocks) {
        const double recorded = azimuthOf(b);
        if (std::abs(std::remainder(recorded - azimuth, 2.0 * kPi)) > 1e-6) ++kinks, azimuth = recorded;
        const double plan = blockLength / std::sqrt(1.0 + b.pitch * b.pitch);
        const double k = b.curveRadius != 0.0 ? 1.0 / b.curveRadius : 0.0;
        h.push_back({k != 0.0 ? rail::HorizontalElement::Kind::Arc : rail::HorizontalElement::Kind::Straight, plan, k, k});
        v.push_back({plan, b.pitch, b.pitch});
        azimuth += k * plan;
    }
    const glm::dvec3 o = blocks.empty() ? glm::dvec3(0.0) : blocks.front().origin;
    return {rail::Alignment({o.x, o.z}, o.y, a0, std::move(h), std::move(v)), kinks};
}

std::vector<u8> LegacyRail::switchStates(const std::vector<u8>* positions) const {
    std::vector<u8> s(initial.size());
    for (std::size_t i = 0; i < s.size(); ++i) {
        const u8 p = positions && i < positions->size() ? (*positions)[i] : initial[i];
        s[i] = std::min<u8>(p, u8(options[i] - 1));
    }
    return s;
}

std::optional<TrackStep> LegacyRail::next(u32 edge, int dir, const std::vector<u8>* positions) const {
    const std::vector<u8> states = switchStates(positions);
    const auto n = topology.next(EdgeHandle(edge), dir > 0 ? Direction::Forward : Direction::Backward, states);
    if (n.status != rail::Topology::NextStatus::Ok) return std::nullopt;
    return TrackStep{n.step.edge.index(), n.step.dir == Direction::Forward ? 1 : -1};
}

Expected<LegacyRail> adaptLegacy(const Route& route) {
    const TrackNetwork& net = route.network;
    LegacyRail out;
    Builder b;
    if (net.empty()) { // openBVE: rail 0 alone, ending in buffer stops
        const rail::NodeHandle a = b.addNode(), z = b.addNode();
        b.addEdge(a, z, route.endPosition());
    } else {
        for (std::size_t i = 0; i < net.nodes.size(); ++i) b.addNode();
        for (u32 i = 0; i < net.edges.size(); ++i) {
            const TrackEdge& e = net.edges[i];
            b.addEdge(rail::NodeHandle(e.node0), rail::NodeHandle(e.node1), e.s1 - e.s0);
            if (e.node0 == e.node1) {
                out.loopEdges.push_back(i);
                out.diagnostics.push_back(std::format("edge {}: both ends on node {} ({:.3f} m, a loop{}): its ends are told apart here, not in the legacy graph", i,
                                                     e.node0, e.s1 - e.s0, e.s1 - e.s0 < 0.5 ? "; shorter than the 0.5 m node snap: TrackNetwork::build merged its ends" : ""));
            }
        }
        for (const TrackSwitch& sw : net.switches) {
            b.addSwitch(u8(std::min<std::size_t>(sw.options.size(), 255)));
            out.initial.push_back(sw.initial);
            out.options.push_back(u8(std::min<std::size_t>(sw.options.size(), 255)));
        }
        // the port of every entry of a node's minus / plus list: an edge starting at the node in
        // plus (ending in minus) is its start (end); a junction of a line running the other way
        // puts it on the other side, and a loop edge takes whichever of its ends is left
        std::vector<bool> taken(net.edges.size() * 2, false);
        auto portFor = [&](u32 node, u32 edge, bool plus) {
            const TrackEdge& e = net.edges[edge];
            const PortHandle s = Builder::port(EdgeHandle(edge), EdgeEnd::Start), t = Builder::port(EdgeHandle(edge), EdgeEnd::End);
            const PortHandle first = plus ? s : t, second = plus ? t : s;
            auto at = [&](PortHandle p) { return (p == s ? e.node0 : e.node1) == node && !taken[p.index()]; };
            const PortHandle p = at(first) ? first : at(second) ? second : PortHandle();
            if (p.valid()) taken[p.index()] = true;
            return p;
        };
        for (u32 n = 0; n < net.nodes.size(); ++n) {
            const TrackNode& node = net.nodes[n];
            std::vector<PortHandle> minus, plus;
            for (const u32 e : node.minus) minus.push_back(portFor(n, e, false));
            for (const u32 e : node.plus) plus.push_back(portFor(n, e, true));
            if (std::ranges::any_of(minus, [](PortHandle p) { return !p.valid(); }) || std::ranges::any_of(plus, [](PortHandle p) { return !p.valid(); }))
                return Unexpected(std::format("track graph: node {} lists an edge that does not end there", n));
            // entering from one side, the ways on are on the other; with two or more, the
            // switch of that direction picks one
            for (const bool fromMinus : {true, false}) {
                const std::vector<PortHandle>& in = fromMinus ? minus : plus;
                const std::vector<PortHandle>& ways = fromMinus ? plus : minus;
                const std::vector<u32>& wayEdges = fromMinus ? node.plus : node.minus;
                if (ways.empty()) continue;
                const auto sw = ways.size() > 1 ? net.switchAt(n, fromMinus ? 1 : -1) : std::nullopt;
                if (ways.size() > 1 && !sw)
                    out.diagnostics.push_back(std::format("node {}: {} ways on without a switch: the first is taken", n, ways.size()));
                for (const PortHandle p : in) {
                    if (!sw) {
                        b.addTransition(p, ways.front());
                        continue;
                    }
                    const TrackSwitch& s = net.switches[*sw];
                    for (std::size_t k = 0; k < s.options.size(); ++k) {
                        const auto it = std::ranges::find(wayEdges, s.options[k]);
                        if (it == wayEdges.end()) return Unexpected(std::format("track graph: switch {} option {} is not a way on from node {}", *sw, k, n));
                        const SwitchCond c{SwitchHandle(u32(*sw)), u8(k)};
                        b.addTransition(p, ways[std::size_t(it - wayEdges.begin())], std::span(&c, 1));
                    }
                }
            }
        }
    }
    auto topo = b.build();
    if (!topo) return Unexpected(topo.error());
    out.topology = std::move(*topo);

    out.sections.reserve(route.sections.size());
    for (std::size_t i = 0; i < route.sections.size(); ++i) {
        const Section& s = route.sections[i];
        LegacyRail::SectionPlace p{placeSection(route, s), s.dir >= 0 ? Direction::Forward : Direction::Backward};
        if (!p.at) out.diagnostics.push_back(std::format("section {} (line {}, {:.1f} m): no edge of its track there", i, s.line, s.trackPos));
        out.sections.push_back(p);
    }
    for (const Station& st : route.stations) {
        out.stations.push_back(placesAcross(route, st.trackPos));
        auto& sp = out.stopPoints.emplace_back();
        for (const StopPoint& p : st.stops) sp.push_back(placesAcross(route, p.trackPos));
    }
    for (const SpeedLimit& l : route.limits) out.limits.push_back(placesAcross(route, l.trackPos));
    for (const Beacon& b : route.beacons) out.beacons.push_back(placesAcross(route, b.trackPos));
    return out;
}

} // namespace ots
