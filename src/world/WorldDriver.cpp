#include "world/WorldDriver.hpp"
#include "world/WorldDispatcher.hpp"

#include "sim/World.hpp"
#include "phx/core/Log.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <format>
#include <limits>
#include <map>
#include <set>

namespace ots::world {

using rail::Direction;
using rail::EdgeHandle;

namespace {

// "<facility>" (its first platform's far end, 10 m short) or "<facility>:edge.<name>@<m>[:backward]"
std::optional<rail::DirectedTrackPosition> positionOf(const rail::RailSnapshot& s, std::string text) {
    Direction dir = Direction::Forward;
    if (text.ends_with(":backward")) dir = Direction::Backward, text.resize(text.size() - 9);
    const auto a = content::parseAddress(text);
    if (!a) return std::nullopt;
    if (a->subtype == "edge") {
        const auto e = s.findEdge(*a);
        if (!e) return std::nullopt;
        return rail::DirectedTrackPosition{{*e, std::clamp(a->offsetMm ? double(*a->offsetMm) / 1000.0 : 0.0, 0.0, s.topology.edge(*e).length)}, dir};
    }
    const auto part = s.findPart(a->primary());
    if (!part) return std::nullopt;
    const auto pf = std::ranges::find(s.platforms, *part, &rail::PlatformDef::part);
    if (pf != s.platforms.end()) return rail::DirectedTrackPosition{{pf->edge, std::clamp(pf->to - 10.0, 0.0, s.topology.edge(pf->edge).length)}, Direction::Forward};
    if (s.parts[*part].edgeCount == 0) return std::nullopt;
    return rail::DirectedTrackPosition{{EdgeHandle(s.parts[*part].firstEdge), 10.0}, Direction::Forward};
}

// braking curves: the highest speed now from which the train still slows to vEnd within dist
struct Curve {
    double v, b, needed = 0.0;
    double operator()(double vEnd, double dist) {
        if (v > vEnd) needed = std::max(needed, (v * v - vEnd * vEnd) / (2.0 * std::max(0.5, dist)));
        return std::sqrt(vEnd * vEnd + 2.0 * b * std::max(0.0, dist));
    }
};
} // namespace

WorldDriver::WorldDriver(WorldTrack& track, const WorldSignals& signals, WorldDispatch& dispatch, const TrafficOptions& options)
    : track_(track), signals_(signals), dispatch_(dispatch), options_(options), follower_(track) {}

rail::PathRequest WorldDriver::request(rail::DirectedTrackPosition from, rail::TrackPosition to, const std::vector<char>& avoid) const {
    rail::PathRequest rq{from, to, vehicle_};
    rq.avoid = avoid;
    // keep to the line: a turnout set other than normal counts 500 m more (route/WorldRoute.cpp),
    // and where the world marks its main line (attributes "main"), onto a track off it 300 m more:
    // a train runs through a station on the main line (본선) unless its timetable names a track
    const rail::RailSnapshot& s = track_.snapshot;
    static const rail::RailSnapshot* markedFor = nullptr;
    static bool marked = false;
    if (markedFor != &s) markedFor = &s, marked = std::ranges::any_of(s.attributes, &rail::EdgeAttributes::main);
    const bool keepMain = marked;
    rq.transitionCost = [&s, keepMain](const rail::Topology::Transition& x) {
        double extra = 0.0;
        for (const rail::SwitchCond& c : s.topology.conditions(x))
            if (c.state != 0) {
                extra += 500.0;
                break;
            }
        if (keepMain && !s.attributes[x.to.index() / 2].main) extra += 300.0;
        return extra;
    };
    return rq;
}

namespace {
// Whether a way turns back on itself: it comes through a facility or section it has already left
// (a loop round, e.g. through Seoul station's loop and back down the other line).
bool turnsBack(const rail::RailSnapshot& s, const std::vector<rail::Step>& steps) {
    std::vector<u32> seen;
    for (const rail::Step& st : steps) {
        const u32 p = s.edgePart[st.edge.index()];
        if (!seen.empty() && seen.back() == p) continue;
        if (std::ranges::find(seen, p) != seen.end()) return true;
        seen.push_back(p);
    }
    return false;
}
} // namespace

namespace {
// The side of a train running `dir` along a platform's edge that the platform is on (0: both)
int doorSide(const rail::PlatformDef& pf, Direction dir) { return pf.side == 0 ? 0 : pf.side * (dir == Direction::Forward ? 1 : -1); }
// Whether a platform is the one a timetable asks it to stop at ("stations" "platform"): its
// number in its station (platforms.json "number"), or its id name ("p3"); empty: any.
bool platformAsked(const rail::PlatformDef& pf, const std::string& asked) {
    if (asked.empty()) return true;
    if (pf.id.name == asked || pf.id.str() == asked) return true;
    u32 n = 0;
    return std::from_chars(asked.data(), asked.data() + asked.size(), n).ec == std::errc() && n >= 1 && pf.number == n;
}

} // namespace

Expected<rail::Path> WorldDriver::timetablePath(rail::DirectedTrackPosition from, const std::vector<char>& avoid, rail::TrackPosition& end,
                                                std::vector<std::string>* passed) const {
    const rail::RailSnapshot& s = track_.snapshot;
    // the same stops from the same place (every run of a kind of service): found once (a
    // timetable's hundreds of trains each tried every start and platform: seconds of start-up)
    struct Found {
        Expected<rail::Path> path = Unexpected(std::string());
        rail::TrackPosition end{};
        std::vector<std::string> passed;
    };
    static std::map<std::string, Found> cache;
    static const rail::RailSnapshot* cachedFor = nullptr;
    if (cachedFor != &s) cache.clear(), cachedFor = &s;
    const bool cacheable = served_.empty() && std::ranges::none_of(avoid, [](char c) { return c != 0; });
    std::string key;
    if (cacheable) {
        key = std::format("{}:{:.3f}:{}", from.at.edge.index(), from.at.offset, from.dir == Direction::Forward ? 1 : 0);
        for (std::size_t k = 1; k < options_.timetable.size(); ++k)
            key += "|" + options_.timetable[k].station + "#" + options_.timetable[k].platform + (options_.timetable[k].pass ? "@" + options_.timetable[k].track : "");
        if (const auto it = cache.find(key); it != cache.end()) {
            end = it->second.end;
            if (passed) *passed = it->second.passed;
            if (!it->second.path) return Unexpected(std::format("{}: no stop of its timetable can be reached", options_.name));
            return *it->second.path;
        }
    }
    std::vector<std::string> passedHere;
    auto result = timetablePathUncached(from, avoid, end, passedHere);
    if (passed) *passed = passedHere;
    if (cacheable) cache[key] = Found{result, end, passedHere};
    return result;
}

Expected<rail::Path> WorldDriver::timetablePathUncached(rail::DirectedTrackPosition from, const std::vector<char>& avoid, rail::TrackPosition& end,
                                                        std::vector<std::string>& passedOut) const {
    std::vector<std::string>* passed = &passedOut;
    const rail::RailSnapshot& s = track_.snapshot;
    rail::Path whole;
    rail::DirectedTrackPosition at = from;
    std::size_t legs = 0;
    for (std::size_t k = 1; k < options_.timetable.size(); ++k) {
        const std::string& fac = options_.timetable[k].station;
        if (std::ranges::find(served_, fac) != served_.end()) continue;
        const auto part = content::parseAddress(fac) ? s.findPart(content::parseAddress(fac)->primary()) : std::nullopt;
        if (!part) continue;
        if (options_.timetable[k].pass) { // through the station on the track it names (none: the main line, by the costs)
            u32 n = 0;
            const std::string& tk = options_.timetable[k].track;
            if (tk.empty() || std::from_chars(tk.data(), tk.data() + tk.size(), n).ec != std::errc()) continue;
            std::optional<rail::Path> best;
            rail::EdgeHandle bestEdge;
            for (u32 e = 0; e < s.edges.size(); ++e) {
                if (s.edgePart[e] != *part || s.attributes[e].track != n) continue;
                const rail::EdgeHandle eh(e);
                auto p = rail::findPath(s, request(at, {eh, 0.5 * s.topology.edge(eh).length}, avoid));
                if (!p || p->steps.empty() || (best && p->cost >= best->cost)) continue;
                std::vector<rail::Step> so = whole.steps;
                so.insert(so.end(), p->steps.begin(), p->steps.end());
                if (turnsBack(s, so)) continue;
                best = std::move(*p), bestEdge = eh;
            }
            if (!best) { // (told as the way is chosen: plan)
                if (passed) passed->push_back(std::format("track {} of {}", tk, fac));
                continue;
            }
            const rail::Step last = best->steps.back();
            const std::size_t skip = !whole.steps.empty() && whole.steps.back() == best->steps.front() ? 1 : 0;
            whole.steps.insert(whole.steps.end(), best->steps.begin() + std::ptrdiff_t(skip), best->steps.end());
            whole.switches.insert(whole.switches.end(), best->switches.begin(), best->switches.end());
            whole.length += best->length;
            at = {{bestEdge, last.dir == Direction::Forward ? s.topology.edge(bestEdge).length : 0.0}, last.dir}; // on from the track's far end
            end = at.at;
            continue;
        }
        // the platform track (its middle) the way there is shortest to, keeping to the line
        std::optional<rail::Path> best;
        const rail::PlatformDef* bestPf = nullptr;
        for (const rail::PlatformDef& pf : s.platforms) {
            if (pf.part != *part || !platformAsked(pf, options_.timetable[k].platform)) continue;
            auto p = rail::findPath(s, request(at, {pf.edge, 0.5 * (pf.from + pf.to)}, avoid));
            if (!p || p->steps.empty() || (best && p->cost >= best->cost)) continue;
            // not a platform it reaches only by turning back (round a loop, onto the other line)
            std::vector<rail::Step> so = whole.steps;
            so.insert(so.end(), p->steps.begin(), p->steps.end());
            if (turnsBack(s, so)) continue;
            best = std::move(*p), bestPf = &pf;
        }
        if (!best) { // none reachable this way: runs on to the next stop
            if (passed) passed->push_back(fac);
            continue;
        }
        const rail::Step last = best->steps.back();
        std::size_t skip = 0;
        if (!whole.steps.empty() && whole.steps.back() == best->steps.front()) skip = 1; // the shared edge once
        whole.steps.insert(whole.steps.end(), best->steps.begin() + std::ptrdiff_t(skip), best->steps.end());
        whole.switches.insert(whole.switches.end(), best->switches.begin(), best->switches.end());
        whole.length += best->length;
        // on from the platform's far end (10 m short), as it runs
        const double far = last.dir == Direction::Forward ? std::max(bestPf->from, bestPf->to - 10.0) : std::min(bestPf->to, bestPf->from + 10.0);
        at = {{bestPf->edge, far}, last.dir};
        end = at.at;
        ++legs;
    }
    if (!legs) return Unexpected(std::format("{}: no stop of its timetable can be reached", options_.name));
    return whole;
}

Expected<void> WorldDriver::prepare(const rail::VehicleProfile& vehicle, double base) {
    const rail::RailSnapshot& s = track_.snapshot;
    vehicle_ = vehicle;
    vehicle_.reversible = false;
    if (!options_.timetable.empty()) { // from the first stop's platform, whichever way leads on
        const auto part = content::parseAddress(options_.timetable.front().station) ? s.findPart(content::parseAddress(options_.timetable.front().station)->primary()) : std::nullopt;
        if (!part) return Unexpected(std::format("{}: no facility '{}'", options_.name, options_.timetable.front().station));
        std::optional<std::pair<double, rail::DirectedTrackPosition>> best;
        for (const rail::PlatformDef& pf : s.platforms) {
            if (pf.part != *part || !platformAsked(pf, options_.timetable.front().platform)) continue;
            for (const Direction d : {Direction::Forward, Direction::Backward}) {
                const rail::DirectedTrackPosition at{{pf.edge, d == Direction::Forward ? std::max(pf.from, pf.to - 10.0) : std::min(pf.to, pf.from + 10.0)}, d};
                rail::TrackPosition end{};
                std::vector<std::string> passed;
                // the way that serves the most stops, then the shortest
                if (auto p = timetablePath(at, {}, end, &passed); p && (!best || p->cost + 1e6 * double(passed.size()) < best->first))
                    best = {p->cost + 1e6 * double(passed.size()), at};
            }
        }
        if (!best) return Unexpected(std::format("{}: no way from {} along its timetable", options_.name, options_.timetable.front().station));
        if (auto ok = plan(best->second, base, {}); !ok) return ok;
        follower_.startAt(best->second), start_ = best->second;
        return {};
    }
    const auto from = positionOf(s, options_.from), to = positionOf(s, options_.to);
    if (!from) return Unexpected(std::format("{}: from '{}' is not a facility or edge position of the world", options_.name, options_.from));
    if (!to) return Unexpected(std::format("{}: to '{}' is not a facility or edge position of the world", options_.name, options_.to));
    vehicle_ = vehicle;
    vehicle_.reversible = false;
    to_ = to->at;
    if (auto ok = plan(*from, base, {}); !ok) return ok;
    follower_.startAt(*from), start_ = *from;
    return {};
}

const EdgeOccupancy& EdgeOccupancy::of(const Simulation& sim, std::size_t edges) {
    if (epoch_ == sim.trafficEpoch && stamp_.size() == edges) return *this;
    epoch_ = sim.trafficEpoch;
    if (stamp_.size() != edges || ++current_ == 0) stamp_.assign(edges, 0), current_ = 1; // (a wrap: cleared once in 4 billion)
    sim.forEachTrain([&](const TrainSim& o, auto&&, bool) {
        const auto* of = o.follower() ? dynamic_cast<const WorldFollower*>(o.follower()) : nullptr;
        if (!of) return;
        for (const WorldFollower::Link& l : of->chain())
            if (l.edge.index() < edges) stamp_[l.edge.index()] = current_;
    });
    return *this;
}

bool WorldDriver::stretchFree(double a, double b) const {
    const rail::RailSnapshot& snap = track_.snapshot;
    std::vector<rail::EdgeHandle> edges;
    for (std::size_t i = 0; i < path_.steps.size(); ++i) {
        const double len = snap.topology.edge(path_.steps[i].edge).length;
        const double from = stepStart_[i], to = stepStart_[i] + len;
        if (to <= a || from >= b) continue;
        const bool fwd = path_.steps[i].dir == Direction::Forward;
        const double lo = std::max(a, from) - from, hi = std::min(b, to) - from; // along the step
        if (signals_.occupiedBetween(path_.steps[i].edge, fwd ? lo : len - hi, fwd ? hi : len - lo)) return false;
        edges.push_back(path_.steps[i].edge);
    }
    if (track_.interlocking)
        for (u32 r = 0; r < snap.routes.size(); ++r)
            if (track_.interlocking->isSet(r))
                for (const rail::Step& st : snap.routes[r].path)
                    if (std::ranges::find(edges, st.edge) != edges.end()) return false;
    return true;
}

// Every switch of the junction lies as its path needs it.
bool WorldDriver::lies(const Junction& j) const {
    return std::ranges::all_of(j.states, [&](const rail::SwitchCond& c) { return track_.switches[c.sw.index()] == c.state; });
}

bool WorldDriver::startClear(const EdgeOccupancy& occupied) const {
    // the edges from its start on 80 m (it appears with its front at the start), and those behind
    // it that it is laid over; the train waiting is not on the railway yet (not in `occupied`)
    auto taken = [&](rail::EdgeHandle e) { return occupied.taken(e.index()); };
    double run = 0.0;
    for (std::size_t i = 0; i < path_.steps.size() && run < 80.0; ++i) {
        if (taken(path_.steps[i].edge)) return false;
        run += track_.snapshot.topology.edge(path_.steps[i].edge).length;
    }
    for (const WorldFollower::Link& l : follower_.chain())
        if (taken(l.edge)) return false;
    return true;
}

void WorldDriver::releaseAll() {
    for (const auto& [e, back] : claimed_) --dispatch_.holders[e][back ? 1 : 0];
    claimed_.clear();
    releaseUnused();
}

void WorldDriver::releaseUnused() {
    // the routes set for it it has not run into (another way now, or off the railway): the
    // dispatcher lets them go
    if (dispatch_.dispatcher) dispatch_.dispatcher->release(*this);
}

Expected<void> WorldDriver::resume(rail::DirectedTrackPosition at) {
    releaseAll();
    if (auto ok = plan(at, 0.0, {}); !ok) return ok;
    follower_.startAt(at);
    started_ = false, departAt_.reset(), replanned_ = false, terminal_ = false;
    return {};
}

Expected<void> WorldDriver::plan(rail::DirectedTrackPosition from, double base, const std::vector<char>& avoid) {
    const rail::RailSnapshot& s = track_.snapshot;
    const bool timed = !options_.timetable.empty();
    Expected<rail::Path> p = Unexpected(std::string());
    if (timed) {
        std::vector<std::string> passed;
        rail::TrackPosition end{};
        p = timetablePath(from, avoid, end, &passed);
        // another way round a taken track (`avoid`) must not lose a stop the way it had served:
        // then it keeps that way (and waits)
        if (p && std::ranges::any_of(avoid, [](char c) { return c != 0; }) &&
            std::ranges::any_of(passed, [&](const std::string& f) { return std::ranges::find(warned_, f) == warned_.end(); }))
            return Unexpected(std::format("{}: no other way that keeps its stops", options_.name));
        if (!p) return Unexpected(p.error()); // (its way so far stays)
        to_ = end;
        // once per kind of service (its name without the train number) and station
        static std::set<std::string> told;
        const std::string kind = options_.name.substr(0, options_.name.find_last_of(' '));
        for (const std::string& f : passed)
            if (std::ranges::find(warned_, f) == warned_.end()) {
                warned_.push_back(f);
                if (told.insert(kind + "|" + f + (options_.direction < 0 ? "|down" : "|up")).second)
                    phx::log::warn("{} ({}): no {} on its way (runs through{})", kind, options_.direction < 0 ? "down" : "up",
                                   f.starts_with("track ") ? f : "platform of " + f, f.starts_with("track ") ? " on another track" : "");
            }
    } else {
        rail::PathRequest rq{from, to_, vehicle_};
        rq.avoid = avoid;
        p = rail::findPath(s, rq);
    }
    if (!p) return Unexpected(timed ? p.error() : std::format("{}: {}", options_.name, p.error()));
    path_ = std::move(*p);
    releaseUnused();
    ++planEpoch_;
    stepStart_.clear(), junctions_.clear(), stops_.clear(), stepsOn_.clear(), routes_.clear();
    for (std::size_t i = 0; i < path_.steps.size(); ++i) stepsOn_[path_.steps[i].edge.index()].push_back(i);
    nextStop_ = 0;
    // where each step begins along the path, and the switches at each node
    double d = base;
    for (std::size_t i = 0; i < path_.steps.size(); ++i) {
        const rail::Step& st = path_.steps[i];
        const double len = s.topology.edge(st.edge).length;
        const double a = i == 0 ? from.at.offset : (st.dir == Direction::Forward ? 0.0 : len);
        stepStart_.push_back(d - (st.dir == Direction::Forward ? a : len - a)); // where offset 0 (or len) would be
        const double b = i + 1 == path_.steps.size() ? to_.offset : (st.dir == Direction::Forward ? len : 0.0);
        d += std::abs(b - a);
        if (i + 1 < path_.steps.size()) {
            Junction j{d, {}};
            const rail::Step& nx = path_.steps[i + 1];
            const rail::PortHandle in = rail::Topology::Builder::port(nx.edge, nx.dir == Direction::Forward ? rail::EdgeEnd::Start : rail::EdgeEnd::End);
            for (const auto& t : s.topology.transitionsFrom(rail::Topology::exitPort(st.edge, st.dir)))
                if (t.to == in)
                    for (const rail::SwitchCond& c : s.topology.conditions(t)) {
                        j.states.push_back(c);
                        if (track_.routeSets(c.sw)) j.interlocked = true;
                    }
            if (!j.states.empty()) junctions_.push_back(std::move(j));
        }
    }
    length_ = d;
    // interlocking routes it runs (a route whose path its own follows from its entry signal on):
    // asked for ahead of it (drive); the entry signal clears once the interlocking has set it —
    // its switches (flank protection too) thrown and locked, no conflicting route set
    unrouted_.clear();
    std::vector<u32> routed;
    for (u32 ri = 0; ri < s.routes.size(); ++ri) {
        const rail::RouteDef& r = s.routes[ri];
        if (r.entry >= s.signals.size() || r.path.empty()) continue;
        const rail::SignalDef& sg = s.signals[r.entry];
        if (sg.kind == "calling_on") continue; // (유도: the dispatcher's word for a train when its home signal fails, not a route the AI asks for)
        for (std::size_t i = 0; i < path_.steps.size(); ++i) {
            if (path_.steps[i].edge != sg.at.edge || path_.steps[i].dir != sg.facing || !(r.path.front() == path_.steps[i])) continue;
            bool follows = true;
            for (std::size_t k = 1; k < r.path.size() && follows; ++k) follows = i + k < path_.steps.size() && r.path[k] == path_.steps[i + k];
            if (!follows) continue;
            const double len = s.topology.edge(sg.at.edge).length;
            const double atSignal = path_.steps[i].dir == Direction::Forward ? stepStart_[i] + sg.at.offset : stepStart_[i] + (len - sg.at.offset);
            if (atSignal >= base - 1.0) routes_.push_back({ri, atSignal});
            routed.push_back(r.entry);
            break;
        }
    }
    for (const rail::RouteDef& r : s.routes) // entries on its path with no route of its way
        if (r.entry < s.signals.size() && s.signals[r.entry].kind != "calling_on" && std::ranges::find(routed, r.entry) == routed.end() && std::ranges::find(unrouted_, r.entry) == unrouted_.end())
            for (const rail::Step& st : path_.steps)
                if (st.edge == s.signals[r.entry].at.edge && st.dir == s.signals[r.entry].facing) {
                    unrouted_.push_back(r.entry);
                    break;
                }
    // stops: each facility's platform on the path (the front 10 m before its far end), then `to`
    auto along = [&](std::size_t i, double offset) {
        const rail::Step& st = path_.steps[i];
        return st.dir == Direction::Forward ? stepStart_[i] + offset : stepStart_[i] + (s.topology.edge(st.edge).length - offset);
    };
    // (a timetabled train: only its timetable's stops not yet served, each with its departure)
    auto timedStop = [&](const std::string& facility) -> const TimedStop* {
        for (std::size_t k = 1; k < options_.timetable.size(); ++k)
            if (options_.timetable[k].station == facility && !options_.timetable[k].pass && std::ranges::find(served_, facility) == served_.end()) return &options_.timetable[k];
        return nullptr;
    };
    if (options_.stops || timed)
        for (const rail::PlatformDef& pf : s.platforms) {
            if (s.parts[pf.part].section) continue;
            if (timed && !timedStop(s.parts[pf.part].id.str())) continue;
            for (std::size_t i = 0; i < path_.steps.size(); ++i) {
                if (path_.steps[i].edge != pf.edge) continue;
                const double far = std::max(along(i, pf.from), along(i, pf.to)) - stopShort(pf);
                if (far > base + 30.0 && far < length_ - 30.0 && std::ranges::none_of(stops_, [&](const Stop& x) { return x.name == s.parts[pf.part].id.str(); }))
                    stops_.push_back({far, s.parts[pf.part].id.str(), timed ? timedStop(s.parts[pf.part].id.str())->departure : std::nullopt,
                                      doorSide(pf, path_.steps[i].dir), true, timed ? timedStop(s.parts[pf.part].id.str())->arrival : std::nullopt});
            }
        }
    std::ranges::sort(stops_, {}, &Stop::at);
    // the stations it runs through on a named track: served once it is past that track (a way
    // planned again from there on does not come back for it)
    passes_.clear();
    for (const TimedStop& ts : options_.timetable) {
        if (!ts.pass || ts.track.empty() || std::ranges::find(served_, ts.station) != served_.end()) continue;
        const auto pa = content::parseAddress(ts.station) ? s.findPart(content::parseAddress(ts.station)->primary()) : std::nullopt;
        if (!pa) continue;
        for (std::size_t i = 0; i < path_.steps.size(); ++i) {
            const u32 e = path_.steps[i].edge.index();
            if (s.edgePart[e] == *pa && std::to_string(s.attributes[e].track) == ts.track)
                passes_.emplace_back(stepStart_[i] + s.topology.edge(path_.steps[i].edge).length, ts.station);
        }
    }
    // its destination: the platform under its end, if there is one, gets the doors too
    Stop last{length_, timed ? options_.timetable.back().station : options_.to, std::nullopt};
    if (timed) last.arrival = options_.timetable.back().arrival;
    if (!path_.steps.empty())
        for (const rail::PlatformDef& pf : s.platforms)
            if (pf.edge == to_.edge && to_.offset >= pf.from - 15.0 && to_.offset <= pf.to + 15.0) {
                last.doors = doorSide(pf, path_.steps.back().dir), last.platform = true;
                break;
            }
    stops_.push_back(last);
    // every station along its way (stopping or not): the boards count stations by them
    stations_.clear();
    for (u32 pi = 0; pi < s.platforms.size(); ++pi) {
        const rail::PlatformDef& pf = s.platforms[pi];
        if (s.parts[pf.part].section) continue;
        for (std::size_t i = 0; i < path_.steps.size(); ++i) {
            if (path_.steps[i].edge != pf.edge) continue;
            const double far = std::max(along(i, pf.from), along(i, pf.to)) - stopShort(pf);
            const std::string f = s.parts[pf.part].id.str();
            const bool stops = std::ranges::any_of(stops_, [&](const Stop& x) { return x.name == f; });
            if (std::ranges::none_of(stations_, [&](const StationOnWay& x) { return x.facility == f && x.platform == pi; })) stations_.push_back({far, f, pi, stops});
        }
    }
    std::ranges::sort(stations_, {}, &StationOnWay::at);
    return {};
}

std::optional<WorldDriver::PassView> WorldDriver::nextPass(double front) const {
    for (const StationOnWay& x : stations_)
        if (x.at > front) {
            if (x.stops) return std::nullopt; // its next station is a stop
            return PassView{x.platform, x.at - front, options_.direction};
        }
    return std::nullopt;
}

std::optional<WorldDriver::BoardView> WorldDriver::boardFor(u32 platform, double front, double speed) const {
    const auto here = std::ranges::find_if(stations_, [&](const StationOnWay& x) { return x.platform == platform && x.stops; });
    if (here == stations_.end() || here->at < front - 30.0) return std::nullopt; // not stopping there, or gone by
    // the facilities in order (a station once, whichever of its platforms the way runs along)
    std::vector<const StationOnWay*> line;
    for (const StationOnWay& x : stations_)
        if (line.empty() || line.back()->facility != x.facility) line.push_back(&x);
    std::size_t target = 0;
    for (std::size_t k = 0; k < line.size(); ++k)
        if (line[k]->facility == here->facility) target = k;
    // the last station it has reached (its front at or past its stopping point, less a margin)
    int last = -1;
    for (std::size_t k = 0; k < line.size(); ++k)
        if (line[k]->at <= front + 30.0) last = int(k);
    BoardView v;
    // where it is: the station it has reached (this one when it is next and close)
    v.place = last >= 0 && !(last + 1 == int(target) && here->at - front < 600.0) ? line[std::size_t(last)]->facility : here->facility;
    v.destination = stops_.empty() ? std::string() : stops_.back().name;
    v.express = std::ranges::any_of(stations_, [](const StationOnWay& x) { return !x.stops; });
    // the timetable's own name of it ("광운대행", "천안행 급행"): its real destination beyond the world
    if (const std::string& n = options_.boardName; !n.empty()) {
        const std::size_t h = n.find("행");
        v.destination = n.substr(0, h), v.express = n.find("급행") != std::string::npos;
        v.named = true;
    }
    for (auto n = here + 1; n != stations_.end(); ++n)
        if (n->stops && n->facility != here->facility) {
            v.next = n->facility;
            break;
        }
    v.distance = here->at - front;
    const bool standing = speed < 0.3;
    if (last == int(target)) v.away = 0, v.state = standing ? BoardView::Arrived : BoardView::Approaching;
    else if (last + 1 == int(target) && v.distance < 600.0) v.away = 0, v.state = BoardView::Approaching;
    else {
        v.away = int(target) - std::max(last, 0);
        if (last < 0) v.away = int(target) + 1;
        v.state = last >= 0 && standing && std::abs(front - line[std::size_t(last)]->at) < 40.0 ? BoardView::Arrived : BoardView::Departed;
    }
    return v;
}

bool WorldDriver::justLeft(u32 platform, double front, double within) const {
    return std::ranges::any_of(stations_, [&](const StationOnWay& x) { return x.platform == platform && x.stops && x.at < front - 30.0 && x.at >= front - within; });
}

bool WorldDriver::claimToNextStop(double at, const Simulation& sim, const TrainSim& self) {
    // the steps between here and the next stop (or the end), each with the way it is run
    auto stretch = [&] {
        const double until = nextStop_ < stops_.size() ? stops_[nextStop_].at : length_;
        std::vector<std::pair<std::size_t, bool>> want;
        for (std::size_t i = 0; i < path_.steps.size(); ++i) {
            const double len = track_.snapshot.topology.edge(path_.steps[i].edge).length;
            const double lo = stepStart_[i], hi = lo + len;
            if (hi <= at || lo >= until) continue;
            want.emplace_back(path_.steps[i].edge.index(), path_.steps[i].dir == Direction::Backward);
        }
        return want;
    };
    auto want = stretch();
    // a train standing on it facing the other way (waiting to come this way): not into its face —
    // unless there is another way past it (a passing loop), which this train then takes
    std::vector<char> avoid(track_.snapshot.edges.size(), 0);
    bool facing = false;
    sim.forEachTrain([&](const TrainSim& o, auto&&, bool) {
        const auto* of = o.follower() ? dynamic_cast<const WorldFollower*>(o.follower()) : nullptr;
        if (!of || &o == &self) return;
        for (const WorldFollower::Link& l : of->chain()) {
            const double len = track_.snapshot.topology.edge(l.edge).length;
            if (l.x0 >= o.front || l.x0 + len <= o.rear()) continue; // not under the train
            const bool runsBack = (l.dir == Direction::Backward) == (o.heading > 0); // the way it drives along this edge
            for (const auto& [e, back] : want)
                if (e == l.edge.index() && runsBack != back) facing = true, avoid[e] = 1;
        }
    });
    if (facing) {
        if (avoid[to_.edge.index()]) return false; // it stands where this train is to end: no way past
        if (!plan(follower_.at(at), at, avoid)) return false;
        replanned_ = true;
        want = stretch();
        phx::log::info("Traffic {}: past a train waiting the other way, by another track", options_.name);
    }
    for (const auto& [e, back] : want)
        if (dispatch_.holders[e][back ? 0 : 1] > 0) return false; // held the other way
    for (const auto& w : want)
        if (std::ranges::find(claimed_, w) == claimed_.end()) claimed_.push_back(w), ++dispatch_.holders[w.first][w.second ? 1 : 0];
    return true;
}

void WorldDriver::releaseBehind(double rear) {
    for (auto it = claimed_.begin(); it != claimed_.end();) {
        bool behind = true;
        for (std::size_t i = 0; i < path_.steps.size(); ++i)
            if (path_.steps[i].edge.index() == it->first && stepStart_[i] + track_.snapshot.topology.edge(path_.steps[i].edge).length > rear) behind = false;
        if (behind) --dispatch_.holders[it->first][it->second ? 1 : 0], it = claimed_.erase(it);
        else ++it;
    }
}

void WorldDriver::drive(TrafficTrain& t, const Simulation& sim) {
    TrainSim& tr = t.train();
    const double at = tr.front, v = std::abs(tr.speed);
    auto hold = [&] { tr.powerNotch = 0, tr.brakeNotch = tr.maxBrake(), t.setTargetSpeed(0.0); };
    tr.reverser = 1, tr.emergency = false;
    standing_.reset();
    // off its way: the rails took its front onto an edge its path does not run (a switch thrown
    // under its approach, a join the railway's data has no switch at): it stops there (told once)
    if (const auto here = follower_.at(at); !path_.steps.empty() && stepsOn(here.at.edge).empty()) {
        if (!offWay_) {
            offWay_ = true;
            std::string near;
            for (std::size_t i = 0; i < path_.steps.size(); ++i)
                if (std::abs(stepStart_[i] - at) < 300.0) near += " " + track_.snapshot.edges[path_.steps[i].edge.index()].str();
            phx::log::warn("Traffic {}: off its way at {} {:.0f} m (its path here:{})", options_.name, track_.snapshot.edges[here.at.edge.index()].str(), here.at.offset, near);
        }
        // a way on from where it is, else it stays
        if (sim.time >= nextReplan_) {
            nextReplan_ = sim.time + 10.0;
            if (plan(here, at, {})) {
                offWay_ = false;
                claimToNextStop(at, sim, tr);
                phx::log::info("Traffic {}: on by another way from {}", options_.name, track_.snapshot.edges[here.at.edge.index()].str());
            }
        }
        if (offWay_) return tr.powerNotch = 0, tr.brakeNotch = tr.maxBrake(), t.setTargetSpeed(0.0), void();
    }
    // OTS_TRAFFIC_TRACE: why a standing train stands, every 2 minutes (docs/traffic.md "시험")
    static const bool trace = std::getenv("OTS_TRAFFIC_TRACE") != nullptr;
    const bool tell = trace && v < 0.1 && std::fmod(sim.time, 120.0) < 1.0 / 30.0;
    auto why = [&](std::string_view reason) {
        if (tell) phx::log::info("traffic {} waits at {:.0f}/{:.0f} m: {}", options_.name, at, length_, reason);
    };
    // the dispatcher's 출발 허가: away now (not waiting for its time or the dwell)
    const bool permitted = t.order.kind == TrainOrder::Kind::Proceed;
    if (permitted) {
        t.order.kind = TrainOrder::Kind::None;
        if (departAt_) departAt_ = sim.time;
    }
    // waiting for its departure, or standing at a stop
    if (!started_) {
        if (options_.departure && sim.time < *options_.departure && !permitted) return why("its departure time"), hold();
        if (!claimToNextStop(at, sim, tr)) return why("its way out is held the other way"), hold(); // single track held the other way: wait
        started_ = true;
    }
    if (departAt_) {
        constexpr double kDoorTime = 5.0; // the doors close this long before it leaves
        if (sim.time >= *departAt_ - kDoorTime) tr.leftDoorsTarget = tr.rightDoorsTarget = false;
        if (sim.time < *departAt_ || !tr.doorsClosed()) return why("its time at the stop"), hold();
        if (terminal_) return releaseAll(), t.finish(); // done at its destination: off the railway
        if (!claimToNextStop(at, sim, tr)) return why("the way to its next stop is held the other way"), hold(); // wait for the way to the next stop
        departAt_.reset();
        replanned_ = false;
    }
    releaseBehind(tr.rear());
    for (const auto& [past, f] : passes_)
        if (at > past && std::ranges::find(served_, f) == served_.end()) served_.push_back(f);
    // the next stop ahead (its destination counts): for the platform announcements
    if (nextStop_ < stops_.size()) {
        const double dist = stops_[nextStop_].at - at;
        glm::dvec3 where(0.0);
        if (dist < 1500.0) // the stopping point on its path, in engine coordinates
            for (std::size_t i = 0; i < path_.steps.size(); ++i) {
                const double len = track_.snapshot.topology.edge(path_.steps[i].edge).length;
                const double x = stops_[nextStop_].at - stepStart_[i];
                if (x < 0.0 || x > len) continue;
                where = track_.engineAt({path_.steps[i].edge, path_.steps[i].dir == Direction::Forward ? x : len - x});
                break;
            }
        t.approach = TrafficTrain::Approach{stops_[nextStop_].name, dist, where};
    } else {
        t.approach.reset();
    }
    // the main at the next stop taken by a standing train: another way there (a passing loop)
    if (!replanned_ && nextStop_ + 1 < stops_.size() && stops_[nextStop_].at - at < 700.0) {
        const double stop = stops_[nextStop_].at;
        std::vector<char> avoid(track_.snapshot.edges.size(), 0);
        bool taken = false;
        sim.forEachTrain([&](const TrainSim& o, auto&&, bool) {
            const auto* of = o.follower() ? dynamic_cast<const WorldFollower*>(o.follower()) : nullptr;
            if (!of || &o == &tr || std::abs(o.speed) > 0.5) return;
            for (const WorldFollower::Link& l : of->chain())
                for (const std::size_t i : stepsOn(l.edge))
                    if (stepStart_[i] < stop + 20.0 && stepStart_[i] + track_.snapshot.topology.edge(l.edge).length > stop - 300.0)
                        avoid[l.edge.index()] = 1, taken = true;
        });
        replanned_ = true;
        if (taken) {
            const std::string station = stops_[nextStop_].name;
            if (plan(follower_.at(at), at, avoid)) {
                claimToNextStop(at, sim, tr);
                phx::log::info("Traffic {}: {} is taken, by another track", options_.name, station);
            }
        }
    }
    // stopped at its stop: within 5 m short of it, or a little past (an overrun of up to 50 m still
    // counts: it would otherwise stand there for good, its target the stop behind it)
    if (nextStop_ < stops_.size() && v < 0.05 && stops_[nextStop_].at - at < 5.0 && at - stops_[nextStop_].at < 50.0) {
        const Stop& st = stops_[nextStop_];
        // the doors on the platform's side (the screen doors open with them: game/PlatformDoors)
        if (st.platform && options_.doors) tr.leftDoorsTarget = st.doors <= 0, tr.rightDoorsTarget = st.doors >= 0;
        if (nextStop_ + 1 == stops_.size()) { // its destination: the doors open a while, then off the railway
            if (!st.platform) return releaseAll(), t.finish();
            terminal_ = true;
            departAt_ = sim.time + options_.dwell.value_or(30.0);
            ++nextStop_;
            return hold();
        }
        departAt_ = sim.time + options_.dwell.value_or(options_.timetable.empty() ? 30.0 : 20.0);
        if (const auto dep = stops_[nextStop_].departure) departAt_ = std::max(*departAt_, *dep); // not before the timetable's time
        if (!options_.timetable.empty()) served_.push_back(stops_[nextStop_].name);
        ++nextStop_; // the next one ahead
        return hold();
    }
    const double comfortable = std::max(0.25, 0.55 * tr.def().spec.deceleration);
    Curve curve{v, comfortable};
    const double horizon = v * v / (2.0 * comfortable) + 400.0;
    double target = std::min(options_.maxSpeed, tr.trackSpeedLimit());
    // a safeguard, not the way trains are kept apart (the signals do that): never run onto a switch
    // that does not lie its way — the dispatcher throws them, or a route does
    for (const Junction& j : junctions_)
        if (j.at > at && j.at - at < horizon && !lies(j)) target = std::min(target, curve(0.0, j.at - at - 30.0));
    if (t.order.speedLimit) target = std::min(target, *t.order.speedLimit); // 서행
    // speed limits of the edges ahead on its path
    for (std::size_t i = 0; i < path_.steps.size(); ++i) {
        const rail::Step& st = path_.steps[i];
        const double begin = st.dir == Direction::Forward ? stepStart_[i] : stepStart_[i];
        const double entry = std::max(begin, i == 0 ? 0.0 : begin);
        if (entry <= at || entry - at > horizon) continue;
        if (const double m = track_.snapshot.attributes[st.edge.index()].maxSpeed; m > 0.0) target = std::min(target, curve(m, entry - at - 5.0));
    }
    // the signal ahead: stop at danger, the aspect's speed otherwise
    const content::OperatorRules& rules = track_.rules; // (the world's operator: route content)
    const double kPermitSpeed = rules.permitSpeed;
    if (const auto sg = signals_.ahead(follower_, at, 1, horizon + 50.0, true)) { // (the main signal: a distant or passing signal before it does not hide it)
        const int aspect = sg->aspect;
        const bool unrouted = aspect == 0 && std::ranges::find(unrouted_, sg->signal) != unrouted_.end();
        if (unrouted && std::ranges::find(permitted_, sg->signal) != permitted_.end()) {
            target = std::min(target, curve(kPermitSpeed, sg->distance)); // passing it on the dispatcher's word
        } else {
            target = std::min(target, curve(rules.speedFor(track_.snapshot.signals[sg->signal].aspects, std::clamp(aspect, 0, 4)), sg->distance - (aspect == 0 ? 8.0 : 0.0)));
            // standing at an entry signal no route of its way leads from: the dispatcher lets it
            // pass after a while (운전 허가, WorldDispatcher)
            if (unrouted && v < 0.1 && sg->distance < 40.0) standing_ = Standing{sg->signal, sg->distance};
        }
    }
    if (at < permitUntil_) target = std::min(target, kPermitSpeed); // the permitted stretch: at sight
    // trains on its way ahead (any track it will run)
    sim.forEachTrain([&](const TrainSim& o, auto&&, bool) {
        if (&o == &tr || !o.follower()) return;
        const auto* of = dynamic_cast<const WorldFollower*>(o.follower());
        if (!of) return;
        for (const WorldFollower::Link& l : of->chain()) {
            const double len = track_.snapshot.topology.edge(l.edge).length;
            const double t0 = std::max(o.rear(), l.x0) - l.x0, t1 = std::min(o.front, l.x0 + len) - l.x0;
            if (t1 <= t0) continue;
            for (const std::size_t i : stepsOn(l.edge)) {
                const bool fwd = path_.steps[i].dir == Direction::Forward, lfwd = l.dir == Direction::Forward;
                const double o0 = lfwd ? t0 : len - t1, o1 = lfwd ? t1 : len - t0; // its offsets on the edge
                const double near = fwd ? stepStart_[i] + o0 : stepStart_[i] + (len - o1);
                if (near > at + 0.5 && near - at < horizon) target = std::min(target, curve(0.0, near - at - 30.0));
            }
        }
    });
    if (nextStop_ < stops_.size()) target = std::min(target, curve(0.0, stops_[nextStop_].at - at - 0.5));
    // handles
    const double err = v - target;
    int brake = err > 0.3 ? int(std::ceil(std::min(1.0, (err - 0.3) / 2.0) * tr.maxBrake())) : 0;
    if (curve.needed > 0.8 * comfortable)
        brake = std::max(brake, int(std::ceil(std::min(1.0, 1.25 * curve.needed / std::max(0.1, tr.def().spec.deceleration)) * tr.maxBrake())));
    t.setTargetSpeed(target < 0.3 && v < 0.5 ? 0.0 : target);
    if (target < 0.3 && v < 0.5) {
        if (tell) { // which of them holds it
            std::string r = std::format("target 0 (track {:.0f} km/h", tr.trackSpeedLimit() * 3.6);
            for (const Junction& j : junctions_)
                if (j.at > at && j.at - at < 60.0 && !lies(j)) r += std::format(", a switch not lying its way {:.0f} m ahead", j.at - at);
            if (const auto sg = signals_.ahead(follower_, at, 1, 500.0)) r += std::format(", signal {} at {:.0f} m aspect {}", sg->name, sg->distance, sg->aspect);
            if (nextStop_ < stops_.size()) r += std::format(", next stop {} at {:.0f} m", stops_[nextStop_].name, stops_[nextStop_].at - at);
            if (!note_.empty()) r += ", " + note_;
            why(r + ")");
        }
        return hold();
    }
    if (brake > 0) {
        tr.powerNotch = 0, tr.brakeNotch = std::clamp(brake, 1, tr.maxBrake());
    } else if (err < -1.0) {
        tr.brakeNotch = 0, tr.powerNotch = std::clamp(int(std::ceil(std::min(1.0, (-err - 1.0) / 3.0) * tr.maxPower())), 1, tr.maxPower());
    } else {
        tr.powerNotch = tr.brakeNotch = 0;
    }
}

} // namespace ots::world

namespace ots::world {

void WorldDriver::observeDriven(const WorldFollower& driven, double front, double speed) {
    standing_.reset();
    const auto sg = signals_.ahead(driven, front, 1, 200.0, true);
    if (!sg || sg->aspect != 0 || std::ranges::find(unrouted_, sg->signal) == unrouted_.end()) return;
    if (std::ranges::find(permitted_, sg->signal) != permitted_.end()) return;
    if (std::abs(speed) < 0.1 && sg->distance < 40.0) standing_ = Standing{sg->signal, sg->distance};
}

std::optional<u32> WorldDriver::permittedSignalAhead(const WorldFollower& driven, double front) const {
    const auto sg = signals_.ahead(driven, front, 1, 200.0, true);
    if (sg && sg->aspect == 0 && std::ranges::find(permitted_, sg->signal) != permitted_.end()) return sg->signal;
    return std::nullopt;
}

} // namespace ots::world
