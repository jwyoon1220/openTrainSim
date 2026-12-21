#include "rail/Interlocking.hpp"

#include <algorithm>

namespace ots::rail {

Interlocking::Interlocking(const RailSnapshot& s)
    : s_(s), set_(s.routes.size(), false), lockCount_(s.switches.size(), 0), setFrom_(s.signals.size(), 0) {}

const char* Interlocking::name(Result r) {
    switch (r) {
    case Result::Set: return "set";
    case Result::AlreadySet: return "already set";
    case Result::Conflict: return "conflicting route set";
    case Result::Occupied: return "occupied";
    case Result::Locked: return "switch locked";
    default: return "no such route";
    }
}

Interlocking::Result Interlocking::request(u32 route, std::vector<u8>& states, std::span<const u8> occupied) {
    if (route >= s_.routes.size()) return Result::NoRoute;
    if (states.size() < lockCount_.size()) states.resize(lockCount_.size(), 0);
    if (set_[route]) return Result::AlreadySet;
    const RouteDef& r = s_.routes[route];
    for (const u32 c : r.conflicts)
        if (set_[c]) return Result::Conflict;
    for (const Step& st : r.path)
        if (st.edge.index() < occupied.size() && occupied[st.edge.index()]) return Result::Occupied;
    for (const SwitchCond& c : r.switches)
        if (lockCount_[c.sw.index()] > 0 && states[c.sw.index()] != c.state) return Result::Locked;
    for (const SwitchCond& c : r.switches) states[c.sw.index()] = c.state, ++lockCount_[c.sw.index()];
    set_[route] = true;
    ++setFrom_[r.entry], ++version_;
    return Result::Set;
}

void Interlocking::release(u32 route) {
    if (route >= set_.size() || !set_[route]) return;
    for (const SwitchCond& c : s_.routes[route].switches) --lockCount_[c.sw.index()];
    set_[route] = false;
    --setFrom_[s_.routes[route].entry], ++version_;
}

bool Interlocking::throwSwitch(SwitchHandle sw, u8 state, std::vector<u8>& states) const {
    if (sw.index() >= lockCount_.size() || sw.index() >= states.size() || state >= s_.topology.switchStates(sw)) return false;
    if (lockCount_[sw.index()] > 0 && states[sw.index()] != state) return false;
    states[sw.index()] = state;
    return true;
}

} // namespace ots::rail
