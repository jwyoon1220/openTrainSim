#include "world/WorldDriver.hpp"

#include "sim/World.hpp"
#include "phx/core/Log.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <limits>

namespace ots::world {

using rail::Direction;
using rail::EdgeHandle;

namespace {
constexpr double kInf = std::numeric_limits<double>::infinity();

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

Expected<void> WorldDriver::prepare(const rail::VehicleProfile& vehicle) {
    const rail::RailSnapshot& s = track_.snapshot;
    const auto from = positionOf(s, options_.from), to = positionOf(s, options_.to);
    if (!from) return Unexpected(std::format("{}: from '{}' is not a facility or edge position of the world", options_.name, options_.from));
    if (!to) return Unexpected(std::format("{}: to '{}' is not a facility or edge position of the world", options_.name, options_.to));
    vehicle_ = vehicle;
    vehicle_.reversible = false;
    to_ = to->at;
    if (auto ok = plan(*from, 0.0, {}); !ok) return ok;
    follower_.startAt(*from);
    return {};
}

void WorldDriver::releaseAll() {
    for (const auto& [e, back] : claimed_) --dispatch_.holders[e][back ? 1 : 0];
    claimed_.clear();
}

Expected<void> WorldDriver::resume(rail::DirectedTrackPosition at) {
    releaseAll();
    if (auto ok = plan(at, 0.0, {}); !ok) return ok;
    follower_.startAt(at);
    started_ = false, departAt_.reset(), replanned_ = false;
    return {};
}

Expected<void> WorldDriver::plan(rail::DirectedTrackPosition from, double base, const std::vector<char>& avoid) {
    const rail::RailSnapshot& s = track_.snapshot;
    rail::PathRequest rq{from, to_, vehicle_};
    rq.avoid = avoid;
    auto p = rail::findPath(s, rq);
    if (!p) return Unexpected(std::format("{}: {}", options_.name, p.error()));
    path_ = std::move(*p);
    stepStart_.clear(), junctions_.clear(), stops_.clear();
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
                    for (const rail::SwitchCond& c : s.topology.conditions(t)) j.states.push_back(c);
            if (!j.states.empty()) junctions_.push_back(std::move(j));
        }
    }
    length_ = d;
    // stops: each facility's platform on the path (the front 10 m before its far end), then `to`
    auto along = [&](std::size_t i, double offset) {
        const rail::Step& st = path_.steps[i];
        return st.dir == Direction::Forward ? stepStart_[i] + offset : stepStart_[i] + (s.topology.edge(st.edge).length - offset);
    };
    if (options_.stops)
        for (const rail::PlatformDef& pf : s.platforms) {
            if (s.parts[pf.part].section) continue;
            for (std::size_t i = 0; i < path_.steps.size(); ++i) {
                if (path_.steps[i].edge != pf.edge) continue;
                const double far = std::max(along(i, pf.from), along(i, pf.to)) - 10.0;
                if (far > base + 30.0 && far < length_ - 30.0 && std::ranges::none_of(stops_, [&](const Stop& x) { return x.name == s.parts[pf.part].id.str(); }))
                    stops_.push_back({far, s.parts[pf.part].id.str()});
            }
        }
    std::ranges::sort(stops_, {}, &Stop::at);
    stops_.push_back({length_, options_.to});
    return {};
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
    auto hold = [&] { tr.powerNotch = 0, tr.brakeNotch = tr.maxBrake(); };
    tr.reverser = 1, tr.emergency = false;
    // the dispatcher's 출발 허가: away now (not waiting for its time or the dwell)
    const bool permitted = t.order.kind == TrainOrder::Kind::Proceed;
    if (permitted) {
        t.order.kind = TrainOrder::Kind::None;
        if (departAt_) departAt_ = sim.time;
    }
    // waiting for its departure, or standing at a stop
    if (!started_) {
        if (options_.departure && sim.time < *options_.departure && !permitted) return hold();
        if (!claimToNextStop(at, sim, tr)) return hold(); // single track held the other way: wait
        started_ = true;
    }
    if (departAt_) {
        if (sim.time < *departAt_) return hold();
        if (!claimToNextStop(at, sim, tr)) return hold(); // wait for the way to the next stop
        departAt_.reset();
        replanned_ = false;
    }
    releaseBehind(tr.rear());
    // the main at the next stop taken by a standing train: another way there (a passing loop)
    if (!replanned_ && nextStop_ + 1 < stops_.size() && stops_[nextStop_].at - at < 700.0) {
        const double stop = stops_[nextStop_].at;
        std::vector<char> avoid(track_.snapshot.edges.size(), 0);
        bool taken = false;
        sim.forEachTrain([&](const TrainSim& o, auto&&, bool) {
            const auto* of = o.follower() ? dynamic_cast<const WorldFollower*>(o.follower()) : nullptr;
            if (!of || &o == &tr || std::abs(o.speed) > 0.5) return;
            for (const WorldFollower::Link& l : of->chain())
                for (std::size_t i = 0; i < path_.steps.size(); ++i)
                    if (path_.steps[i].edge == l.edge && stepStart_[i] < stop + 20.0 && stepStart_[i] + track_.snapshot.topology.edge(l.edge).length > stop - 300.0)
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
    if (nextStop_ < stops_.size() && v < 0.05 && std::abs(stops_[nextStop_].at - at) < 5.0) {
        if (nextStop_ + 1 == stops_.size()) return t.finish(); // its destination
        departAt_ = sim.time + options_.dwell.value_or(30.0);
        ++nextStop_; // the next one ahead
        return hold();
    }
    // switches its path needs, set 800 m ahead
    // (not those a route set from the CTC locks the other way: it waits before them)
    for (Junction& j : junctions_)
        if (!j.set && j.at - at < 800.0 && std::ranges::all_of(j.states, [&](const rail::SwitchCond& c) { return track_.mayThrow(c.sw, c.state); })) {
            for (const rail::SwitchCond& c : j.states) track_.switches[c.sw.index()] = c.state;
            j.set = true;
        }
    const double comfortable = std::max(0.25, 0.55 * tr.def().spec.deceleration);
    Curve curve{v, comfortable};
    const double horizon = v * v / (2.0 * comfortable) + 400.0;
    double target = std::min(options_.maxSpeed, tr.trackSpeedLimit());
    for (const Junction& j : junctions_)
        if (!j.set && j.at > at && j.at - at < horizon) target = std::min(target, curve(0.0, j.at - at - 30.0));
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
    if (const auto sg = signals_.ahead(follower_, at, 1, horizon + 50.0)) {
        static constexpr double kAspectSpeed[] = {0.0, 25.0 / 3.6, 45.0 / 3.6, 65.0 / 3.6, kInf};
        const double vs = kAspectSpeed[std::clamp(sg->aspect, 0, 4)];
        target = std::min(target, curve(vs, sg->distance - (sg->aspect == 0 ? 8.0 : 0.0)));
    }
    // trains on its way ahead (any track it will run)
    sim.forEachTrain([&](const TrainSim& o, auto&&, bool) {
        if (&o == &tr || !o.follower()) return;
        const auto* of = dynamic_cast<const WorldFollower*>(o.follower());
        if (!of) return;
        for (const WorldFollower::Link& l : of->chain()) {
            const double len = track_.snapshot.topology.edge(l.edge).length;
            const double t0 = std::max(o.rear(), l.x0) - l.x0, t1 = std::min(o.front, l.x0 + len) - l.x0;
            if (t1 <= t0) continue;
            for (std::size_t i = 0; i < path_.steps.size(); ++i) {
                if (path_.steps[i].edge != l.edge) continue;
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
    if (target < 0.3 && v < 0.5) return hold();
    if (brake > 0) {
        tr.powerNotch = 0, tr.brakeNotch = std::clamp(brake, 1, tr.maxBrake());
    } else if (err < -1.0) {
        tr.brakeNotch = 0, tr.powerNotch = std::clamp(int(std::ceil(std::min(1.0, (-err - 1.0) / 3.0) * tr.maxPower())), 1, tr.maxPower());
    } else {
        tr.powerNotch = tr.brakeNotch = 0;
    }
}

} // namespace ots::world
