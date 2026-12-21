#include "world/WorldDispatcher.hpp"

#include "phx/core/Log.hpp"
#include "phx/profile/Profiler.hpp"
#include "sim/Train.hpp"
#include "world/WorldControl.hpp"

#include <algorithm>
#include <cstdlib>
#include <format>

namespace ots::world {

namespace {
constexpr double kRouteAhead = 1500.0;  // m: the routes of a train's way are set this far ahead of it
constexpr double kSwitchAhead = 800.0;  // m: its switches this far
constexpr double kRetry = 2.0;          // s: a refused route is asked for again after this
constexpr double kPermitCheck = 150.0;  // m: how far beyond the signal a permission needs the way free
} // namespace

WorldDispatcher::WorldDispatcher(WorldTrack& track, WorldSignals& signals, WorldControl& control)
    : track_(track), signals_(signals), control_(control), holder_(track.snapshot.switches.size(), nullptr) {}

void WorldDispatcher::update(double time, std::span<const Train> trains) {
    PHX_PROFILE_SCOPE("WorldDispatcher::update");
    for (const Train& tr : trains) {
        Case& c = cases_[tr.driver];
        // another plan: what was set for the old one and not run into goes
        if (c.epoch != tr.driver->planEpoch()) {
            release(*tr.driver);
            c.epoch = tr.driver->planEpoch();
        }
        routes(c, *tr.driver, *tr.train, time);
        switches(c, *tr.driver, *tr.train);
        permission(c, *tr.driver, *tr.train, time);
    }
}

void WorldDispatcher::release(const WorldDriver& driver) {
    const auto it = cases_.find(&driver);
    if (it == cases_.end()) return;
    Case& c = it->second;
    // the routes set for it it has not run into (another way now, or off the railway); those it
    // ran into release themselves as it leaves them (WorldControl::update)
    if (track_.interlocking)
        for (const u32 r : c.asked)
            if (track_.interlocking->isSet(r) && !signals_.routeOccupied(r)) control_.releaseRoute(r);
    c.asked.clear();
    letGo(c, driver);
}

void WorldDispatcher::letGo(Case& c, const WorldDriver& d) {
    for (const u32 sw : c.held)
        if (holder_[sw] == &d) holder_[sw] = nullptr;
    c.held.clear();
}

// The routes of the train's way within 1.5 km of it, asked of the interlocking (again every 2 s
// while it refuses: a conflicting route set, the route's track taken, a switch locked the other way).
void WorldDispatcher::routes(Case& c, WorldDriver& d, const TrainSim& t, double time) {
    if (!track_.interlocking || time < c.nextAsk) return;
    const double at = t.front;
    for (const WorldDriver::RouteNeed& rn : d.routeNeeds()) {
        if (rn.atSignal < at - 1.0 || rn.atSignal - at > kRouteAhead || track_.interlocking->isSet(rn.route)) continue;
        if (std::ranges::find(c.asked, rn.route) != c.asked.end() && signals_.routeOccupied(rn.route)) continue; // run into and left: done
        const std::string said = control_.setRoute(rn.route);
        if (track_.interlocking->isSet(rn.route)) {
            c.asked.push_back(rn.route);
            d.note({});
            static const bool trace = std::getenv("OTS_TRAFFIC_TRACE") != nullptr;
            if (trace) phx::log::info("traffic {} at {:.0f} m: {} ({:.0f} m ahead)", d.name(), at, said, rn.atSignal - at);
        } else {
            c.nextAsk = time + kRetry;
            d.note(said);
        }
    }
}

// The switches of its way 800 m ahead that lie another way: those no route sets (sidings,
// unsignalled lines) thrown for it, the others only within the stretch it was let run (운전 허가),
// where no route sets them. Never one a set route locks the other way, or another train holds.
void WorldDispatcher::switches(Case& c, WorldDriver& d, const TrainSim& t) {
    const double at = t.front, rear = t.front - t.length();
    for (const WorldDriver::Junction& j : d.junctions()) {
        if (j.at < rear - 1.0) { // its rear is past: the switches are free again
            for (const rail::SwitchCond& s : j.states)
                if (holder_[s.sw.index()] == &d) holder_[s.sw.index()] = nullptr;
            continue;
        }
        if (j.at - at > kSwitchAhead) break; // (in path order)
        if (j.interlocked && !d.permittedAt(j.at)) continue; // a route sets it
        const bool lies = std::ranges::all_of(j.states, [&](const rail::SwitchCond& s) { return track_.switches[s.sw.index()] == s.state; });
        auto holds = [&](bool on) {
            for (const rail::SwitchCond& s : j.states) {
                const u32 sw = s.sw.index();
                if (on && !holder_[sw]) holder_[sw] = &d, c.held.push_back(sw);
            }
        };
        if (lies) {
            holds(true);
            continue;
        }
        const bool free = std::ranges::all_of(j.states, [&](const rail::SwitchCond& s) {
            return (!holder_[s.sw.index()] || holder_[s.sw.index()] == &d) && track_.mayThrow(s.sw, s.state);
        });
        if (!free) continue;
        for (const rail::SwitchCond& s : j.states) track_.switches[s.sw.index()] = s.state;
        holds(true);
    }
}

// 운전 허가: a train standing at an entry signal none of whose routes leads its way, for the
// operator's wait, passes it and runs slowly on for the operator's stretch.
void WorldDispatcher::permission(Case& c, WorldDriver& d, const TrainSim& t, double time) {
    const auto st = d.standing();
    if (!st) {
        c.waitingAt.reset();
        return;
    }
    const content::OperatorRules& rules = track_.rules;
    if (c.waitingAt != st->signal) {
        c.waitingAt = st->signal, c.waitingSince = time;
        return;
    }
    if (time - c.waitingSince < rules.permitWait) return;
    // only into a free stretch: right beyond the signal (150 m: the switches it comes to first)
    // no train and no route set over it, else it waits on
    const double from = t.front + st->distance, until = from + rules.permitDistance;
    if (!d.stretchFree(from, from + std::min(rules.permitDistance, kPermitCheck))) return;
    d.permit(st->signal, until);
    c.waitingAt.reset();
    phx::log::info("Traffic {}: 운전 허가 at {} (no route of its way from it)", d.name(), track_.snapshot.signals[st->signal].id.str());
}

} // namespace ots::world
