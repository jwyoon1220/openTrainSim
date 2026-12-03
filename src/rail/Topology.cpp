#include "rail/Topology.hpp"

#include <algorithm>
#include <format>
#include <numeric>
#include <string>

namespace ots::rail {

namespace {
// Switch state combinations tried per port when checking that at most one transition is active.
constexpr std::size_t kMaxCombinations = 4096;
// Problems listed in a failed build (the rest are counted).
constexpr std::size_t kMaxReported = 20;
} // namespace

NodeHandle Topology::Builder::addNode() { return NodeHandle(nodes_++); }

EdgeHandle Topology::Builder::addEdge(NodeHandle from, NodeHandle to, double length) {
    edges_.push_back({from, to, length});
    return EdgeHandle(u32(edges_.size() - 1));
}

SwitchHandle Topology::Builder::addSwitch(u8 states) {
    switches_.push_back(states);
    return SwitchHandle(u32(switches_.size() - 1));
}

void Topology::Builder::addTransition(PortHandle from, PortHandle to, std::span<const SwitchCond> conditions) {
    transitions_.push_back({from, to, {conditions.begin(), conditions.end()}});
}

Expected<Topology> Topology::Builder::build() {
    std::vector<std::string> problems;
    std::size_t more = 0;
    auto problem = [&](std::string s) {
        if (problems.size() < kMaxReported) problems.push_back(std::move(s));
        else ++more;
    };
    auto fail = [&]() {
        std::string msg = std::format("track topology: {} problem(s)", problems.size() + more);
        for (const std::string& p : problems) msg += "\n  " + p;
        if (more) msg += std::format("\n  … and {} more", more);
        return Unexpected(std::move(msg));
    };
    // sizes: every table must fit its handle (ports are two per edge)
    if (edges_.size() > kMaxEntries / 2 || nodes_ > kMaxEntries || switches_.size() > kMaxEntries || transitions_.size() > kMaxEntries)
        return Unexpected(std::format("track topology: too large ({} nodes, {} edges, {} switches, {} transitions; at most {} each, {} edges)", nodes_,
                                      edges_.size(), switches_.size(), transitions_.size(), kMaxEntries, kMaxEntries / 2));

    Topology t;
    t.nodeCount_ = nodes_;
    t.edges_ = edges_;
    t.switchStates_ = switches_;
    t.ports_.reserve(edges_.size() * 2);
    for (u32 e = 0; e < edges_.size(); ++e) {
        const Edge& x = edges_[e];
        if (!x.from.valid() || x.from.index() >= nodes_ || !x.to.valid() || x.to.index() >= nodes_) problem(std::format("edge {}: node out of range", e));
        if (!(x.length >= 0.0)) problem(std::format("edge {}: length {} is not a non-negative number", e, x.length));
        t.ports_.push_back({EdgeHandle(e), EdgeEnd::Start, x.from});
        t.ports_.push_back({EdgeHandle(e), EdgeEnd::End, x.to});
    }
    for (u32 s = 0; s < switches_.size(); ++s)
        if (switches_[s] < 2) problem(std::format("switch {}: {} state(s), needs at least 2", s, switches_[s]));
    const std::size_t ports = t.ports_.size();

    // transitions: valid ports of one node, valid and consistent conditions
    for (std::size_t i = 0; i < transitions_.size(); ++i) {
        const Pending& p = transitions_[i];
        if (!p.from.valid() || p.from.index() >= ports || !p.to.valid() || p.to.index() >= ports) {
            problem(std::format("transition {}: port out of range", i));
            continue;
        }
        if (p.from == p.to) problem(std::format("transition {}: leaves through the port it enters", i));
        if (t.ports_[p.from.index()].node != t.ports_[p.to.index()].node) problem(std::format("transition {}: ports {} and {} are on different nodes", i, p.from.index(), p.to.index()));
        for (std::size_t a = 0; a < p.conditions.size(); ++a) {
            const SwitchCond& c = p.conditions[a];
            if (!c.sw.valid() || c.sw.index() >= switches_.size()) {
                problem(std::format("transition {}: switch out of range", i));
                continue;
            }
            if (c.state >= switches_[c.sw.index()]) problem(std::format("transition {}: switch {} has no state {}", i, c.sw.index(), c.state));
            for (std::size_t b = 0; b < a; ++b)
                if (p.conditions[b].sw == c.sw && p.conditions[b].state != c.state)
                    problem(std::format("transition {}: switch {} must be in two states at once", i, c.sw.index()));
        }
    }
    if (!problems.empty()) return fail();

    // tables: transitions sorted by entry port (stable: the given order within a port)
    std::vector<std::size_t> order(transitions_.size());
    std::iota(order.begin(), order.end(), std::size_t(0));
    std::ranges::stable_sort(order, {}, [&](std::size_t i) { return transitions_[i].from.index(); });
    t.firstTransition_.assign(ports + 1, 0);
    for (const std::size_t i : order) {
        const Pending& p = transitions_[i];
        if (t.conditions_.size() + p.conditions.size() > kMaxEntries) return Unexpected(std::string("track topology: too many switch conditions"));
        t.transitions_.push_back({p.from, p.to, u32(t.conditions_.size()), u32(p.conditions.size())});
        t.conditions_.insert(t.conditions_.end(), p.conditions.begin(), p.conditions.end());
        ++t.firstTransition_[p.from.index() + 1];
    }
    for (std::size_t p = 0; p < ports; ++p) t.firstTransition_[p + 1] += t.firstTransition_[p];

    // one active transition per port and combination of the switches its transitions name
    for (u32 p = 0; p < ports; ++p) {
        const auto out = t.transitionsFrom(PortHandle(p));
        if (out.size() < 2) continue;
        std::vector<SwitchHandle> sws;
        for (const Transition& x : out)
            for (const SwitchCond& c : t.conditions(x))
                if (std::ranges::find(sws, c.sw) == sws.end()) sws.push_back(c.sw);
        std::size_t combos = 1;
        for (const SwitchHandle s : sws) {
            combos *= switches_[s.index()];
            if (combos > kMaxCombinations) break;
        }
        if (combos > kMaxCombinations) {
            problem(std::format("port {}: its transitions depend on {} switches (more than {} state combinations)", p, sws.size(), kMaxCombinations));
            continue;
        }
        // states of just these switches (indexed as sws), not an array over every switch
        std::vector<u8> state(sws.size(), 0);
        auto stateOf = [&](SwitchHandle s) { return state[std::size_t(std::ranges::find(sws, s) - sws.begin())]; };
        for (std::size_t k = 0; k < combos; ++k) {
            std::size_t rest = k;
            for (std::size_t i = 0; i < sws.size(); ++i) state[i] = u8(rest % switches_[sws[i].index()]), rest /= switches_[sws[i].index()];
            u32 active = 0;
            for (const Transition& x : out)
                if (std::ranges::all_of(t.conditions(x), [&](const SwitchCond& c) { return stateOf(c.sw) == c.state; })) ++active;
            if (active > 1) {
                std::string combo;
                for (std::size_t i = 0; i < sws.size(); ++i) combo += std::format(" sw{}={}", sws[i].index(), state[i]);
                problem(std::format("port {} (edge {} {}): {} transitions active at once with{}", p, p / 2, p % 2 ? "end" : "start", active, combo));
                break;
            }
        }
    }
    if (!problems.empty()) return fail();
    return t;
}

std::span<const Topology::Transition> Topology::transitionsFrom(PortHandle p) const {
    if (!p.valid() || p.index() >= ports_.size()) return {};
    return std::span(transitions_).subspan(firstTransition_[p.index()], firstTransition_[p.index() + 1] - firstTransition_[p.index()]);
}

std::span<const SwitchCond> Topology::conditions(const Transition& t) const { return std::span(conditions_).subspan(t.firstCond, t.condCount); }

Topology::Next Topology::next(EdgeHandle e, Direction d, std::span<const u8> states) const {
    if (!e.valid() || e.index() >= edges_.size()) return {NextStatus::InvalidState, {}};
    // every switch the port's transitions name must have a valid state, whichever is active
    const Transition* pick = nullptr;
    for (const Transition& t : transitionsFrom(exitPort(e, d))) {
        bool active = true;
        for (const SwitchCond& c : conditions(t)) {
            if (c.sw.index() >= states.size() || states[c.sw.index()] >= switchStates_[c.sw.index()]) return {NextStatus::InvalidState, {}};
            active = active && states[c.sw.index()] == c.state;
        }
        if (active && !pick) pick = &t; // build() ensured there is no second one
    }
    if (!pick) return {NextStatus::End, {}};
    const Port& to = ports_[pick->to.index()];
    return {NextStatus::Ok, {to.edge, to.end == EdgeEnd::Start ? Direction::Forward : Direction::Backward}};
}

} // namespace ots::rail
