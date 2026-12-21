#pragma once
// Interlocking (연동, docs/railway-world-architecture-spec.md §15 C5): the compiled routes
// (RailSnapshot::routes, from interlocking.json) set and released at run time.
//
// Setting a route checks that no conflicting route is set (one sharing an edge or needing a
// switch the other way), that its edges are clear, and that no switch it needs is locked the
// other way; then it sets and locks its switches and clears its entry signal. Releasing unlocks
// them. A switch locked by a route cannot be thrown by hand.
#include "rail/RailSnapshot.hpp"

#include <span>
#include <vector>

namespace ots::rail {

class Interlocking {
public:
    explicit Interlocking(const RailSnapshot& s);

    enum class Result : u8 { Set, AlreadySet, Conflict, Occupied, Locked, NoRoute };
    // `states`: the switch positions (one per switch), changed when the route is set;
    // `occupied`: per edge, non-zero while a train is on it (missing entries: clear).
    Result request(u32 route, std::vector<u8>& states, std::span<const u8> occupied);
    void release(u32 route);
    // Throws a switch by hand: refused while a set route locks it.
    bool throwSwitch(SwitchHandle sw, u8 state, std::vector<u8>& states) const;

    [[nodiscard]] bool isSet(u32 route) const { return route < set_.size() && set_[route]; }
    [[nodiscard]] bool locked(SwitchHandle sw) const { return lockCount_[sw.index()] > 0; }
    // An entry signal shows proceed while a route it starts is set.
    [[nodiscard]] bool proceed(u32 signal) const { return signal < setFrom_.size() && setFrom_[signal] > 0; }
    [[nodiscard]] static const char* name(Result r);
    // Counts every route set or released (the signals work out their aspects again on a change).
    [[nodiscard]] u64 version() const { return version_; }

private:
    const RailSnapshot& s_;
    std::vector<bool> set_;
    std::vector<u32> lockCount_; // per switch: set routes locking it
    std::vector<u32> setFrom_;   // per signal: set routes it is the entry of
    u64 version_ = 0;
};

} // namespace ots::rail
