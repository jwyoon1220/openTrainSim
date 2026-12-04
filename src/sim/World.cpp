#include "sim/World.hpp"

#include "phx/core/Log.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <format>
#include <functional>
#include <limits>

namespace ots {

Simulation::Simulation(const Route& r, const TrainDef& def) : route(r) {
    train = std::make_unique<TrainSim>(def, r);
    for (const TrackSwitch& sw : r.network.switches) switchPositions.push_back(sw.initial), switchThrow.push_back(f32(sw.initial));
    train->useSwitches(&switchPositions);
    // debug / screenshots: OTS_SWITCH_THROW=<0..1> holds every switch's blades part-way
    if (const char* e = std::getenv("OTS_SWITCH_THROW")) std::ranges::fill(switchThrow, std::clamp(f32(std::atof(e)), 0.0f, 1.0f));
    sections = r.sections;
    dispatchState.resize(sections.size());
    leadLines_.assign(r.network.edges.size(), {});
    for (std::size_t e = 0; e < r.network.edges.size() && e < r.edgeLine.size(); ++e) {
        const TrackEdge& ed = r.network.edges[e];
        if (!ed.connecting()) continue;
        for (const u32 n : {ed.node0, ed.node1})
            for (const auto& list : {r.network.nodes[n].plus, r.network.nodes[n].minus})
                for (const u32 o : list)
                    if (o < r.edgeLine.size() && r.edgeLine[o] >= 0 && std::ranges::find(leadLines_[e], r.edgeLine[o]) == leadLines_[e].end()) leadLines_[e].push_back(r.edgeLine[o]);
    }
    stations.resize(r.stations.size());
    branchStations.resize(r.branchStations.size());
}

// ---- fixed step: interpolation and determinism -------------------------------------------

void Simulation::interpolate(double alpha) {
    alpha = std::clamp(alpha, 0.0, 1.0);
    if (playerPresent_) train->showAt(prevFront_ + (train->front - prevFront_) * alpha); // the train coordinate is continuous
    for (std::size_t i = 0; i < traffic.size() && i < prevTrafficFront_.size(); ++i) {
        TrafficTrain& t = traffic[i];
        if (t.active() && !std::isnan(prevTrafficFront_[i])) t.train().showAt(prevTrafficFront_[i] + (t.train().front - prevTrafficFront_[i]) * alpha);
    }
}

u64 Simulation::stateHash() const {
    u64 h = 1469598103934665603ull;
    auto mix = [&](const void* p, std::size_t n) {
        for (std::size_t i = 0; i < n; ++i) h = (h ^ static_cast<const unsigned char*>(p)[i]) * 1099511628211ull;
    };
    auto num = [&](double v) { mix(&v, sizeof v); };
    mix(&tick, sizeof tick);
    num(time);
    auto trainState = [&](const TrainSim& t) {
        num(t.front), num(t.speed), num(t.brakeCylinder), num(t.brakePipe), num(t.mainReservoir);
        const int ints[] = {t.reverser, t.powerNotch, t.brakeNotch, t.powerActual, t.brakeActual};
        mix(ints, sizeof ints);
    };
    trainState(*train);
    for (const TrafficTrain& t : traffic) {
        const int st = int(t.state());
        mix(&st, sizeof st);
        if (t.active()) trainState(t.train());
    }
    for (const Section& s : sections) mix(&s.currentAspect, sizeof s.currentAspect);
    mix(switchPositions.data(), switchPositions.size());
    return h;
}

// ---- multiplayer -------------------------------------------------------------------------

PlayerTrain& Simulation::addPlayer(u32 id, std::string name, const TrainDef& def, TrainSource source) {
    removePlayer(id);
    PlayerTrain& p = players.emplace_back();
    p.id = id;
    p.source = source;
    p.name = std::move(name);
    p.train = std::make_unique<TrainSim>(def, route);
    p.train->useSwitches(&switchPositions);
    p.stations.resize(route.stations.size());
    events.push_back({SimEvent::Kind::PlayerJoined, tick, id});
    return p;
}

void Simulation::removePlayer(u32 id) {
    if (std::erase_if(players, [&](const PlayerTrain& p) { return p.id == id; })) events.push_back({SimEvent::Kind::PlayerLeft, tick, id});
}

PlayerTrain* Simulation::player(u32 id) {
    const auto it = std::ranges::find(players, id, &PlayerTrain::id);
    return it == players.end() ? nullptr : &*it;
}

void Simulation::pushRemoteState(u32 id, const RemoteTrainState& s) {
    PlayerTrain* p = player(id);
    if (!p) return;
    if (!p->states.empty() && s.tick <= p->states.back().tick) return; // late or duplicate datagram
    p->states.push_back(s);
    while (p->states.size() > 64) p->states.pop_front();
}

RemoteTrainState Simulation::localState() const {
    const TrainSim& t = *train;
    // rail 0's track position of the high end and the speed along rail 0, for older peers (they
    // place the train on rail 0 running with it)
    RemoteTrainState s{tick, t.routeExtent().second, t.speed * t.routeDir(), t.acceleration, t.effectiveReverser(), t.powerActual, t.brakeActual,
                       t.leftDoors, t.rightDoors, t.hornPrimary, t.hornSecondary, t.headlights, std::nullopt};
    // exactly, for newer ones: the train coordinate of the front and the track graph link there
    if (const auto l = t.linkAt(t.front)) s.track = RemoteTrainState::Track{l->edge, l->dir, l->k, t.front};
    // on a compiled world (the world runtime): its edge position
    if (t.follower())
        if (const auto g = t.follower()->graphPosition(t.front)) s.world = RemoteTrainState::World{g->edge, g->offset, g->backward, t.front};
    return s;
}

// Remote trains: placed between the two received states around (now − delay); no physics.
void Simulation::updateRemotes() {
    const u64 target = tick > kRemoteDelayTicks ? tick - kRemoteDelayTicks : 0;
    for (PlayerTrain& p : players) {
        if (p.source != TrainSource::Remote || p.states.empty()) continue;
        while (p.states.size() > 2 && p.states[1].tick <= target) p.states.pop_front();
        const RemoteTrainState& a = p.states.front();
        const RemoteTrainState& b = p.states.size() > 1 ? p.states[1] : a;
        const double span = double(b.tick - a.tick);
        const double k = span > 0.0 ? std::clamp((double(target) - double(a.tick)) / span, 0.0, 1.0) : 0.0;
        TrainSim& t = *p.train;
        const RemoteTrainState& n = k < 0.5 ? a : b;
        t.speed = a.speed + (b.speed - a.speed) * k;
        t.acceleration = n.acceleration;
        t.reverser = n.reverser, t.powerNotch = t.powerActual = n.power, t.brakeNotch = t.brakeActual = n.brake;
        t.leftDoors = n.leftDoors, t.rightDoors = n.rightDoors;
        t.hornPrimary = n.hornPrimary, t.hornSecondary = n.hornSecondary, t.headlights = n.headlights;
        if (a.world && b.world && remoteWorldHook) { // on the compiled world
            remoteWorldHook(p, k < 0.5 ? a : b, a.world->x + (b.world->x - a.world->x) * k);
            p.present = true;
            continue;
        }
        if (a.track && b.track && !route.network.empty()) {
            // on the track graph in the sender's train coordinate: the chain anchored at the
            // link the nearer state names, the front between the two
            const RemoteTrainState::Track& at = (k < 0.5 ? a : b).track.value();
            if (at.edge < route.network.edges.size()) {
                t.placeOnLink(a.track->x + (b.track->x - a.track->x) * k, TrainLink{at.edge, at.dir, at.k});
                t.speed *= t.routeDir(); // received along rail 0: back into the train coordinate
                p.present = true;
                continue;
            }
        }
        t.setFront(a.front + (b.front - a.front) * k);
        p.present = true;
    }
}

// ---- dispatcher --------------------------------------------------------------------------

void Simulation::dispatch(std::size_t section, DispatchOrder order, std::optional<double> limit, bool remote) {
    if (section >= dispatchState.size()) return;
    dispatchState[section] = {order, limit};
    events.push_back({SimEvent::Kind::Dispatch, tick, u32(section), order, limit, remote});
}

bool Simulation::stopOrdered() const {
    const auto at = train->mainPosition(train->lead());
    if (!at) return false;
    const auto s = route.sectionAt(*at);
    return s && *s < dispatchState.size() && dispatchState[*s].order == DispatchOrder::Stop;
}

void Simulation::start(std::optional<std::size_t> station) {
    if (!station) {
        const auto first = std::ranges::find_if(route.stations, [](const Station& s) { return s.stopsHere() && !s.stops.empty(); });
        if (first != route.stations.end()) station = std::size_t(first - route.stations.begin());
    }
    const std::optional<std::size_t> startStation = station && *station < route.stations.size() ? station : std::nullopt;
    double frontPos = train->length() + 1.0;
    if (startStation) {
        const Station& s = route.stations[*startStation];
        frontPos = s.stopPosition(int(train->def().cars.size()));
        // openBVE: the clock starts at the arrival time (or departure − stop time).
        if (s.arrival) time = *s.arrival;
        else if (s.departure) time = *s.departure - s.stopDuration;
        for (std::size_t i = 0; i < *startStation; ++i) stations[i].passed = true;
        StationProgress& p = stations[*startStation];
        p.arrived = true;
        p.doorsOpened = true;
        p.arrivalTime = time;
    }
    if (route.startTime) time = *route.startTime;
    train->placeAt(std::max(frontPos, train->length() + 1.0));
    prevFront_ = train->front;

    // Preceding trains: run the traffic alone (the player is not there yet) from the earliest
    // departure up to the start time, so they are where they would be now.
    double earliest = time;
    for (TrafficTrain& t : traffic) earliest = std::min(earliest, t.schedule(time, startStation));
    if (earliest < time) {
        runTrafficUntil(earliest);
        // still standing where the player starts (interval shorter than the stop): it waits
        // and enters behind the player instead
        for (TrafficTrain& t : traffic)
            if (t.active() && !t.onWorld() && t.train().rear() < train->routeExtent().second + 1.0 && t.train().front > train->routeExtent().first) {
                t.postpone(time);
                phx::log::warn("Traffic {}: still at the start position, enters after the player", t.name());
            }
        separateTrains();
    }
    updateStations(0.0);
    updateSections();
    for (const TrafficTrain& t : traffic)
        if (t.active())
            phx::log::info("Traffic {}: {:.0f} m ({} m ahead), {:.0f} km/h", t.name(), t.train().front, int(t.train().front - train->routePosition(train->front)), t.train().speed * 3.6);
}

void Simulation::runTrafficUntil(double from) {
    const double now = time;
    playerPresent_ = false;
    for (time = from; time < now;) {
        const double h = std::min(0.1, now - time);
        updateTraffic(h);
        time += h;
        updateSections();
    }
    time = now;
    playerPresent_ = true;
}

namespace {
// A passing place's station area around its up stop: trains here are at the place, not in a stretch.
constexpr double kPlaceBefore = 450.0, kPlaceAfter = 60.0;
constexpr int kPlaceCapacity = 2; // trains a passing place holds: the main and its side track
} // namespace

namespace {
int directionBit(int d) { return d > 0 ? 1 : 2; }
} // namespace

bool Simulation::spawnAreaClear(const TrafficTrain& t) const {
    if (t.onWorld()) return true; // the world driver waits for its start itself
    const double front = t.spawnFront(), lo = front - t.train().length() - 30.0, hi = front + 30.0;
    bool clear = true;
    forEachTrain([&](const TrainSim& o, auto&&, bool) { clear = clear && !o.occupiesMain(lo, hi); });
    // single track: not into a stretch the other way holds (it appears inside it), nor towards a
    // passing place that has no room left
    if (clear && !passingPlaces().empty())
        if (const auto k = stretchAt(t.direction() > 0 ? front : lo + 30.0)) {
            clear = !(heldStretches()[*k] & directionBit(-t.direction()));
            const std::size_t places = passingPlaces().size();
            const std::optional<std::size_t> to = t.direction() > 0 ? (*k < places ? std::optional(*k) : std::nullopt) : (*k > 0 ? std::optional(*k - 1) : std::nullopt);
            if (clear && to) clear = placeLoad()[*to] + 1 <= kPlaceCapacity;
        }
    return clear;
}

void Simulation::updateTraffic(double dt) {
    for (TrafficTrain& t : traffic)
        if (t.due(time) && spawnAreaClear(t)) t.spawn(time); // waits until its platform is free
    routeSidings();
    for (TrafficTrain& t : traffic)
        if (t.active()) t.drive(*this);
    // fixed physics sub-steps (stable handles / brakes at any frame rate)
    const int steps = std::max(1, int(std::ceil(dt / (1.0 / 120.0))));
    const double h = dt / steps;
    // far from the player: meso (kinematic), see mesoDistance
    std::vector<char> meso(traffic.size(), 0);
    if (mesoDistance > 0.0)
        for (std::size_t i = 0; i < traffic.size(); ++i) {
            if (!traffic[i].active()) continue;
            const TrainSim& t = traffic[i].train();
            meso[i] = !playerPresent_ || std::abs(t.routePosition(t.lead()) - train->routePosition(train->lead())) > mesoDistance;
        }
    for (int i = 0; i < steps; ++i) {
        if (playerPresent_) train->update(h);
        for (std::size_t k = 0; k < traffic.size(); ++k)
            if (traffic[k].active() && !meso[k]) traffic[k].train().update(h);
    }
    for (std::size_t k = 0; k < traffic.size(); ++k) {
        if (!meso[k]) continue;
        TrainSim& t = traffic[k].train();
        const TrainSpec& spec = t.def().spec;
        const double v = std::abs(t.speed), vt = traffic[k].targetSpeed();
        const double accel = spec.power.empty() ? 0.6 : std::max(0.1, spec.power.back().at(v));
        const double nv = v < vt ? std::min(vt, v + accel * dt) : std::max(vt, v - std::max(0.2, spec.deceleration) * dt);
        t.speed = nv * t.heading;
        t.setFront(t.front + 0.5 * (v + nv) * dt * t.heading);
    }
    separateTrains();
}

// Trains cannot pass through each other: whoever is behind stops at the rear of the one ahead.
void Simulation::separateTrains() {
    order_.clear();
    // trains on the world's railway (a follower) keep apart by their drivers, not along rail 0
    if (playerPresent_ && !train->follower()) order_.push_back(train.get());
    for (TrafficTrain& t : traffic)
        if (t.active() && !t.train().follower()) order_.push_back(&t.train());
    for (PlayerTrain& p : players)
        if (p.present) order_.push_back(p.train.get());
    // by rail 0's track position of the high end (trains on other lines are skipped below)
    std::ranges::sort(order_, std::greater{}, [](const TrainSim* t) { return t->routeExtent().second; });
    for (std::size_t k = 1; k < order_.size(); ++k) {
        TrainSim& behind = *order_[k];
        // the nearest train ahead on a common track (trains on other tracks pass each other)
        std::size_t a = k;
        while (a-- > 0)
            if (behind.sharesTrack(*order_[a])) break;
        if (a >= k) continue;
        const TrainSim& ahead = *order_[a];
        // on another line the train coordinates are not comparable (no collision model there yet)
        if (behind.onBranch() || ahead.onBranch()) continue;
        const double limit = ahead.routeExtent().first - 0.3, behindHigh = behind.routeExtent().second;
        if (behindHigh <= limit) continue;
        // another player's train is placed by its owner only; a deep overlap is two players
        // spawned on one spot, not a collision (no teleporting the local train back)
        const bool remote = std::ranges::any_of(players, [&](const PlayerTrain& p) { return p.train.get() == &behind || p.train.get() == &ahead; });
        if (std::ranges::any_of(players, [&](const PlayerTrain& p) { return p.train.get() == &behind; })) continue;
        if (remote && behindHigh - limit > 50.0) continue;
        // speeds along rail 0's track positions
        const double vb = behind.speed * behind.routeDir(), va = ahead.speed * ahead.routeDir();
        if (vb - va > 1.0)
            phx::log::warn("Collision at {:.0f} m ({:.0f} km/h){}", limit, (vb - va) * 3.6, &behind == train.get() ? " by the player" : "");
        behind.placeRouteEnd(true, limit);
        behind.speed = std::min(vb, va) * behind.routeDir();
    }
    // off rail 0's line rail 0's track positions do not order the trains: the local train against
    // every other train on a common edge of another line, by the track positions of that edge
    // (other players' trains are placed by their owners, AI trains stay on rail 0's line)
    if (playerPresent_ && !train->follower() && train->onBranch())
        for (const TrainSim* other : order_) {
            if (other == train.get() || !train->sharesTrack(*other)) continue;
            for (const u32 e : train->trackChain()) {
                if (route.network.edges[e].line == 0) continue;
                const auto me = train->span(e), them = other->span(e);
                if (!me || !them) continue;
                const double overlap = std::min(me->second, them->second) - std::max(me->first, them->first);
                if (overlap <= -0.3) continue;
                const auto l = train->linkAt(0.5 * (train->front + train->rear()));
                const auto le = std::ranges::find(train->links(), e, &TrainLink::edge);
                const int dir = le != train->links().end() ? le->dir : (l ? l->dir : 1); // edge s per train coordinate
                const int away = me->first + me->second < them->first + them->second ? -1 : 1; // way along s out of the other train
                const double shift = (overlap + 0.3) * away * dir;                           // in the train coordinate
                if (train->speed * shift < 0.0) { // was moving into it
                    if (std::abs(train->speed) > 1.0)
                        phx::log::warn("Collision on {} ({:.0f} km/h) by the player", route.lineName(route.network.edges[e].line), std::abs(train->speed) * 3.6);
                    train->speed = 0.0;
                }
                train->setFront(train->front + shift);
                break;
            }
        }
    // fouling points: trains on two tracks too close to each other side-swipe; the one that has
    // gone in less far stops outside the zone
    for (const TrackFouling& f : route.network.foulings)
        for (TrainSim* x : order_)
            for (TrainSim* y : order_) {
                if (x == y || !x->occupiesEdge(f.a, f.lo, f.hi) || !y->occupiesEdge(f.b, f.lo, f.hi)) continue;
                if (x->onBranch() || y->onBranch()) continue;
                // how far in along rail 0's track positions, the way it moves
                auto depth = [&](const TrainSim& t) {
                    const auto [lo, hi] = t.routeExtent();
                    return t.speed * t.routeDir() >= 0.0 ? hi - f.lo : f.hi - lo;
                };
                TrainSim& out = depth(*x) <= depth(*y) ? *x : *y;
                if (std::ranges::any_of(players, [&](const PlayerTrain& p) { return p.train.get() == &out; })) continue; // placed by its owner
                if (std::abs(out.speed) > 1.0)
                    phx::log::warn("Side collision at the fouling point {:.0f}–{:.0f} m ({:.0f} km/h){}", f.lo, f.hi, std::abs(out.speed) * 3.6,
                                   &out == train.get() ? " by the player" : "");
                if (out.speed * out.routeDir() >= 0.0) out.placeRouteEnd(true, f.lo - 0.3);
                else out.placeRouteEnd(false, f.hi + 0.3);
                out.speed = 0.0;
            }
}

Expected<void> Simulation::startPlugin(const std::filesystem::path& hostExe) {
    const TrainDef& def = train->def();
    const std::filesystem::path dll = findTrainPlugin(def.folder);
    if (dll.empty()) {
        pluginStatus = "no plugin (ats.cfg)";
        return Unexpected(pluginStatus);
    }
    const TrainSpec& spec = def.spec;
    TrainPlugin::Setup setup{.powerNotches = spec.powerNotches,
                             .brakeType = int(spec.brakeType),
                             .brakeNotches = spec.brakeNotches,
                             .holdBrake = spec.holdBrake,
                             .cars = int(def.cars.size()),
                             .initMode = int(route.safetyStart),
                             .stations = {}};
    for (const Station& s : route.stations) {
        PluginStation p;
        p.name = s.name;
        p.arrival = s.arrival.value_or(-1.0), p.departure = s.departure.value_or(-1.0); // plugin protocol: -1 = none
        if (const StopPoint* sp = s.stopFor(int(def.cars.size()))) p.stop = sp->trackPos, p.forward = sp->forward, p.backward = sp->backward;
        p.left = s.doors <= 0, p.right = s.doors >= 0;
        p.mode = int(s.mode);
        setup.stations.push_back(std::move(p));
    }
    auto pl = std::make_unique<TrainPlugin>();
    if (const auto started = pl->start(hostExe, dll, def.folder, setup); !started) {
        pluginStatus = dll.filename().string() + ": " + started.error();
        return Unexpected(pluginStatus);
    }
    plugin = std::move(pl);
    pluginStatus = dll.filename().string() + " running";
    // openBVE places the train by moving it from the route start, so every beacon before the
    // start position (ATP level, route number, speed profile ...) reaches the plugin first.
    pluginPrevFront_ = -1.0e18;
    return {};
}

void Simulation::pluginKey(int key, bool down) {
    if (onboard && key == 0) onboard->acknowledge(down); // S: 확인 (acknowledge)
    if (!plugin || !plugin->running()) return;
    if (down) plugin->keyDown(key);
    else plugin->keyUp(key);
}

void Simulation::hornBlow(int type) {
    if (plugin && plugin->running()) plugin->horn(type);
}

void Simulation::updatePlugin(double dt) {
    TrainSim& t = *train;
    if (!plugin || !plugin->running()) {
        t.safetyActive = false;
        if (plugin && !plugin->lastError.empty() && pluginStatus.find("stopped") == std::string::npos)
            pluginStatus = plugin->name + " stopped: " + plugin->lastError;
        return;
    }
    // beacons passed since the last frame (forward or backward) by the front, on rail 0's line
    // (the first update sweeps from the route start: keep that until the front is on rail 0's line)
    const std::optional<double> frontAt = t.mainPosition(t.front), prevAt = pluginPrevFront_;
    if (frontAt || !prevAt || *prevAt > -1.0e17) pluginPrevFront_ = frontAt;
    const double lo = prevAt && frontAt ? std::min(*prevAt, *frontAt) : 0.0, hi = prevAt && frontAt ? std::max(*prevAt, *frontAt) : 0.0;
    if (hi > lo)
        for (const Beacon& b : route.beacons) {
            if (b.trackPos <= lo) continue;
            if (b.trackPos > hi) break;
            std::size_t idx = b.section.value_or(0);
            if (!b.section) { // next red section ahead
                const int rh = t.routeHeading();
                const auto cur = route.sectionAt(t.routePosition(t.front), lineOf(t), rh);
                idx = cur ? *cur + 1 : route.lineSections(lineOf(t), rh).first;
                while (idx < route.lineSections(lineOf(t), rh).second && sections[idx].pluginAspect != 0) ++idx;
            }
            int aspect = 0;
            double dist = 1.0e9;
            if (idx < route.lineSections(lineOf(t), t.routeHeading()).second) {
                aspect = sections[idx].pluginAspect;
                dist = t.routeHeading() * (sections[idx].trackPos - t.routePosition(t.front));
            }
            plugin->beacon(b.type, b.optional, aspect, dist);
            if (std::getenv("OTS_PLUGIN_TRACE")) phx::log::info("beacon {} {} at {:.0f} m (aspect {})", b.type, b.optional, b.trackPos, aspect);
        }
    // signals ahead along the path: from the current section up to the first red (max 16)
    if (tracksideHook) { // the world runtime: its signals along the train's way
        const safety::Trackside ts = tracksideHook();
        const double lead = ts.along(t.routePosition(t.lead()));
        const auto [behind, _] = ts.signalsBetween(lead, lead);
        const std::size_t k = behind > 0 ? behind - 1 : 0;
        // which block it is in: its signal's position (the list is rebuilt each time)
        const std::size_t cur = behind > 0 ? std::size_t(std::llround(ts.signalPosition(k) * 16.0)) : sections.size();
        std::vector<std::pair<int, double>> sig;
        for (std::size_t j = k; j < ts.sectionCount() && sig.size() < 16; ++j) {
            sig.push_back({ts.aspect(j), ts.signalPosition(j) - lead});
            if (ts.aspect(j) == 0) break;
        }
        bool changed = cur != lastSection_ || sig.size() != lastSignals_.size();
        for (std::size_t i = 0; !changed && i < sig.size(); ++i) changed = sig[i].first != lastSignals_[i].first;
        if (changed) plugin->signal(sig);
        lastSection_ = cur;
        lastSignals_ = std::move(sig);
    } else {
        const std::vector<safety::PathSection> order = pathSections(t).value_or(std::vector<safety::PathSection>{});
        const double lead = t.routePosition(t.lead());
        const int rh = t.routeHeading();
        std::size_t k = 0; // the current block: the last beginning behind the lead
        while (k + 1 < order.size() && rh * order[k + 1].trackPos <= rh * lead) ++k;
        const std::size_t cur = order.empty() ? sections.size() : order[k].index;
        std::vector<std::pair<int, double>> sig;
        for (std::size_t j = k; j < order.size() && sig.size() < 16; ++j) {
            const std::size_t i = order[j].index;
            sig.push_back({sections[i].pluginAspect, rh * (order[j].trackPos - lead)});
            if (sections[i].pluginAspect == 0) break;
        }
        bool changed = cur != lastSection_ || sig.size() != lastSignals_.size();
        for (std::size_t i = 0; !changed && i < sig.size(); ++i) changed = sig[i].first != lastSignals_[i].first;
        if (changed) plugin->signal(sig);
        lastSection_ = cur;
        lastSignals_ = std::move(sig);
    }
    // driver handle changes
    const int brk = t.emergency ? t.maxBrake() + 1 : t.brakeNotch;
    if (lastRev_ != t.reverser) plugin->setReverser(*(lastRev_ = t.reverser));
    if (lastPow_ != t.powerNotch) plugin->setPower(*(lastPow_ = t.powerNotch));
    if (lastBrk_ != brk) plugin->setBrake(*(lastBrk_ = brk));
    // doors (openBVE DoorStates: 1 left, 2 right)
    const int doors = (t.leftDoors > 0.0 ? 1 : 0) | (t.rightDoors > 0.0 ? 2 : 0);
    if (doors != lastDoors_) plugin->doorChange(lastDoors_, doors), lastDoors_ = doors;

    PluginVehicle v;
    const TrackPose pose = t.trackPose(t.front);
    v.location = t.routePosition(t.front);
    v.speedKmh = t.speed * 3.6;
    v.bc = t.brakeCylinder * 1000.0, v.mr = t.mainReservoir * 1000.0, v.er = t.brakePipe * 1000.0, v.bp = t.brakePipe * 1000.0,
    v.sap = t.straightAirPipe * 1000.0; // Pa
    v.radius = pose.curveRadius, v.cant = pose.cant, v.pitch = pose.pitch;
    v.totalMs = time * 1000.0;
    v.elapsedMs = dt * 1000.0;
    v.driver = {t.reverser, t.powerNotch, brk, t.constSpeed, t.holdBrake, 0, t.headlights ? 1 : 0};
    v.camera = cameraMode == 0 ? 2 : 8;
    // Pipelined (the host is another process): the answer to the previous step's state, which
    // the host worked out while that step's frame was drawn, then this step's state for the next.
    // The plugin acts one step (1/60 s) late, as on a real train's cycle; OTS_PLUGIN_SYNC=1 waits
    // for each answer instead.
    static const bool sync = std::getenv("OTS_PLUGIN_SYNC") != nullptr;
    std::optional<PluginHandles> handles;
    if (sync) {
        handles = plugin->elapse(v);
    } else {
        const bool answered = plugin->elapsePending();
        if (answered) handles = plugin->collectElapse();
        plugin->requestElapse(v);
        if (!answered) return; // the first step: nothing to apply yet
    }
    if (handles) {
        const PluginHandles& out = *handles;
        if (lastSafetyBrake_ != out.brake || lastSafetyPower_ != out.power)
            phx::log::info("plugin {:.0f} m {:.1f} km/h: driver P{} B{} -> safety P{} B{}{}", t.front, t.speed * 3.6, t.powerNotch, brk, out.power,
                           out.brake, out.brake > t.maxBrake() ? " (EB)" : "");
        lastSafetyBrake_ = out.brake, lastSafetyPower_ = out.power;
        static const bool trace = std::getenv("OTS_PLUGIN_TRACE") != nullptr;
        if (trace && plugin->panel != tracePanel_) {
            std::string d;
            for (std::size_t i = 0; i < plugin->panel.size(); ++i)
                if (i >= tracePanel_.size() || plugin->panel[i] != tracePanel_[i]) d += std::format(" [{}]={}", i, plugin->panel[i]);
            phx::log::info("plugin panel @{:.0f} m:{}", t.front, d);
            tracePanel_ = plugin->panel;
        }
        t.safetyActive = true;
        t.safetyReverser = std::clamp(out.reverser, -1, 1);
        t.safetyPower = std::clamp(out.power, 0, t.maxPower());
        t.safetyBrake = std::clamp(out.brake, 0, t.maxBrake() + 1);
        t.safetyHoldBrake = out.holdBrake;
        if (plugin->doorRequest) {
            const int r = plugin->doorRequest;
            if (r & 1) t.leftDoorsTarget = true;
            if (r & 2) t.rightDoorsTarget = true;
            if (r & 4) t.leftDoorsTarget = false;
            if (r & 8) t.rightDoorsTarget = false;
            plugin->doorRequest = 0;
        }
        for (PluginMessage& m : plugin->messages) {
            m.until = time + std::max(1.0, m.seconds);
            messages.push_back(std::move(m));
        }
        plugin->messages.clear();
        if (messages.size() > 8) messages.erase(messages.begin(), messages.end() - 8);
    } else {
        t.safetyActive = false;
    }
}

void Simulation::update(double dt) {
    if (paused) return;
    dt *= timeFactor;
    ++tick;
    prevFront_ = train->front;
    prevTrafficFront_.resize(traffic.size());
    for (std::size_t i = 0; i < traffic.size(); ++i) prevTrafficFront_[i] = traffic[i].active() ? traffic[i].train().front : NAN;
    updateRemotes();
    // messages on screen (plugin, radio, cab) leave when their time is up, plugin or not
    std::erase_if(messages, [&](const PluginMessage& m) { return m.until < time || m.until > time + 3600.0; });
    updatePlugin(dt);
    if (onboard && tracksideHook) {
        onboard->update(tracksideHook(), *train, dt);
    } else if (onboard) {
        if (const auto order = pathSections(*train)) { // the signals along its path
            onboard->update(safety::Trackside(route, sections, *order, train->routeHeading()), *train, dt);
        } else { // unsignalled track (siding, loop): no signal restricts it
            clearSections_ = sections;
            for (Section& c : clearSections_)
                if (!c.aspects.empty()) c.currentAspect = c.pluginAspect = c.aspects.back();
            onboard->update(safety::Trackside(route, clearSections_), *train, dt);
        }
    }
    updateTraffic(dt); // AI handles, then every train's physics
    time += dt;
    if (time >= 86400.0) time -= 86400.0;
    updateStations(dt);
    updateSections();
    for (std::size_t i = 0; i < switchThrow.size() && !std::getenv("OTS_SWITCH_THROW"); ++i) { // point machines move the blades
        const f32 target = f32(switchPositions[i]), step = f32(dt / kSwitchThrowSeconds);
        switchThrow[i] = switchThrow[i] < target ? std::min(target, switchThrow[i] + step) : std::max(target, switchThrow[i] - step);
    }
    overspeed = std::abs(train->speed) > speedLimit() + 1.0 / 3.6;
}

std::optional<std::size_t> Simulation::sidingSwitch(std::size_t station, int dir) const {
    const TrackNetwork& net = route.network;
    if (station >= route.stations.size() || net.empty()) return std::nullopt;
    const double stop = route.stations[station].stopPosition(int(train->cars.size()));
    std::optional<std::size_t> best;
    for (std::size_t i = 0; i < net.switches.size(); ++i) {
        const TrackSwitch& sw = net.switches[i];
        const TrackNode& n = net.nodes[sw.node];
        // facing for this direction, on rail 0, within 1.5 km before the stop (down: the stop of
        // a down train is a train length below the up one; the platform lies between)
        const double before = (stop - n.s) * dir;
        if (sw.dir != dir || n.line != 0 || std::abs(n.offset) > 1e-3 || before < (dir > 0 ? 0.0 : -400.0) || before > 1500.0 || sw.options.size() < 2) continue;
        if (best && (stop - net.nodes[net.switches[*best].node].s) * dir < before) continue; // the nearest before the stop
        // the reverse way: its lead, then the track it joins, ahead past the stop
        const TrackEdge& lead = net.edges[sw.options[1]];
        u32 node = lead.node0 == sw.node ? lead.node1 : lead.node0;
        bool covers = false;
        for (int k = 0; k < 32 && !covers; ++k) {
            const TrackNode& at = net.nodes[node];
            const auto& way = dir > 0 ? at.plus : at.minus;
            if (way.empty() || std::abs(at.offset) < 1e-3) break;
            const TrackEdge& e = net.edges[way.front()];
            if (e.connecting()) break;
            covers = e.s0 <= stop && stop <= e.s1;
            node = dir > 0 ? e.node1 : e.node0;
        }
        if (covers) best = i;
    }
    return best;
}

const std::vector<std::size_t>& Simulation::passingPlaces() const {
    if (!passing_) {
        passing_.emplace();
        for (std::size_t i = 0; i < route.stations.size(); ++i)
            if (sidingSwitch(i, 1) && sidingSwitch(i, -1)) passing_->push_back(i);
    }
    return *passing_;
}

double Simulation::placeStop(std::size_t place) const { return route.stations[passingPlaces()[place]].stopPosition(int(train->cars.size())); }


std::optional<Simulation::StretchNeed> Simulation::stretchNeed(const TrafficTrain& t) const {
    const auto& places = passingPlaces();
    if (places.empty() || t.line() != 0) return std::nullopt; // single track only (not a double track's down line)
    const TrainSim& tr = t.train();
    const int d = t.direction();
    const double lead = tr.lead();
    // the next passing place it has not left behind (its area's far end still ahead)
    for (std::size_t k = 0; k < places.size(); ++k) {
        const std::size_t p = d > 0 ? k : places.size() - 1 - k;
        const double b = placeStop(p);
        const double far = d > 0 ? b + kPlaceAfter : b - kPlaceBefore;
        if ((far - lead) * d <= 0.0) continue;
        const double hold = d > 0 ? b : b - tr.length();
        if ((hold - lead) * d > 2500.0) return std::nullopt; // not near yet
        return StretchNeed{d > 0 ? p + 1 : p, p, hold};
    }
    return std::nullopt;
}

std::optional<std::size_t> Simulation::stretchAt(double s) const {
    const auto& places = passingPlaces();
    std::size_t k = 0;
    for (std::size_t p = 0; p < places.size(); ++p) {
        const double b = placeStop(p);
        if (s >= b - kPlaceBefore && s <= b + kPlaceAfter) return std::nullopt; // at the place
        if (s > b) k = p + 1;
    }
    return k;
}

std::vector<int> Simulation::heldStretches() const {
    const auto& places = passingPlaces();
    std::vector<int> held(places.size() + 1, 0); // bit 1: up, bit 2: down
    if (places.empty()) return held;
    // trains inside a stretch (not at a passing place) by their direction, and AI trains granted one
    forEachTrain([&](const TrainSim& o, auto&&, bool) {
        if (lineOf(o) != 0 && stretchAt(o.routePosition(o.lead()))) return; // on a track of its own (a double track's other line)
        const auto [lo, hi] = o.routeExtent();
        for (const double s : {lo, hi, o.routePosition(o.lead())})
            if (const auto k = stretchAt(s)) held[*k] |= directionBit(o.routeHeading());
    });
    for (const TrafficTrain& t : traffic)
        if (t.active() && t.grant && *t.grant < held.size()) held[*t.grant] |= directionBit(t.direction());
    return held;
}

void Simulation::lockStretchSignals() {
    const auto& places = passingPlaces();
    if (places.empty()) return;
    const std::vector<int> held = heldStretches();
    for (const int dir : {1, -1}) {
        const auto [first, last] = route.lineSections(0, dir);
        for (std::size_t i = first; i < last; ++i) {
            // the block this signal guards, whichever way it is run
            const double far = i + 1 < last ? sections[i + 1].trackPos : dir * std::numeric_limits<double>::infinity();
            const double a = std::min(sections[i].trackPos, far), b = std::max(sections[i].trackPos, far);
            for (std::size_t k = 0; k < held.size(); ++k) {
                if (!(held[k] & directionBit(-dir))) continue;
                const double lo = k == 0 ? -std::numeric_limits<double>::infinity() : placeStop(k - 1) + kPlaceAfter;
                const double hi = k == places.size() ? std::numeric_limits<double>::infinity() : placeStop(k) - kPlaceBefore;
                if (a < hi && b > lo) sections[i].currentAspect = sections[i].pluginAspect = 0; // into a stretch the other way holds
            }
        }
    }
}

std::vector<int> Simulation::placeLoad() const {
    // per passing place: trains at it, and trains on their way to it (in the stretch before it,
    // or granted the stretch that leads there)
    const auto& places = passingPlaces();
    std::vector<int> load(places.size(), 0);
    auto target = [&](std::size_t stretch, int d) -> std::optional<std::size_t> {
        if (d > 0) return stretch < places.size() ? std::optional(stretch) : std::nullopt;
        return stretch > 0 ? std::optional(stretch - 1) : std::nullopt;
    };
    forEachTrain([&](const TrainSim& o, auto&&, bool) {
        const double lead = o.routePosition(o.lead());
        if (lineOf(o) != 0 && stretchAt(lead)) return; // on a track of its own between the places (a double track's other line)
        if (const auto k = stretchAt(lead)) {
            if (const auto p = target(*k, o.routeHeading())) ++load[*p];
        } else {
            for (std::size_t p = 0; p < places.size(); ++p)
                if (lead >= placeStop(p) - kPlaceBefore && lead <= placeStop(p) + kPlaceAfter) ++load[p];
        }
    });
    for (const TrafficTrain& t : traffic)
        if (t.active() && t.grant && !stretchAt(t.train().routePosition(t.train().lead())))
            if (const auto p = target(*t.grant, t.direction())) ++load[*p]; // at a place, bound for the next
    return load;
}

void Simulation::grantStretches() {
    const auto& places = passingPlaces();
    if (places.empty()) return;
    std::vector<int> held = heldStretches();
    std::vector<int> load = placeLoad();
    auto bit = directionBit;
    for (TrafficTrain& t : traffic) {
        if (!t.active()) continue;
        const auto need = stretchNeed(t);
        if (!need) {
            t.grant.reset();
            continue;
        }
        if (t.grant == need->stretch) continue;
        // the passing place at the stretch's far end must have room for it (the main and the
        // side track: two trains), or trains could meet there with nowhere to pass
        const std::optional<std::size_t> far = t.direction() > 0 ? (need->stretch < places.size() ? std::optional(need->stretch) : std::nullopt)
                                                                  : (need->stretch > 0 ? std::optional(need->stretch - 1) : std::nullopt);
        if ((held[need->stretch] & bit(-t.direction())) || (far && load[*far] + 1 > kPlaceCapacity)) {
            t.grant.reset(); // the other way holds it, or no room beyond: wait at the place
        } else {
            t.grant = need->stretch;
            held[need->stretch] |= bit(t.direction());
            if (far) ++load[*far];
        }
    }
}

std::optional<double> Simulation::stretchHold(const TrafficTrain& t) const {
    const auto need = stretchNeed(t);
    if (!need || t.grant == need->stretch) return std::nullopt;
    return need->hold;
}

void Simulation::routeSidings() {
    grantStretches();
    for (TrafficTrain& t : traffic) {
        if (!t.active() || t.line() != 0) continue; // side tracks off rail 0 only
        TrainSim& tr = t.train();
        const int d = t.direction();
        if (t.sidingSwitch) { // put it back once the whole train is past it (beyond its locking)
            const TrackSwitch& sw = route.network.switches[*t.sidingSwitch];
            const double toe = route.network.nodes[sw.node].s;
            const bool past = d > 0 ? tr.rear() > toe + sw.clearance : tr.front < toe - sw.clearance;
            if (past && setSwitch(*t.sidingSwitch, false)) t.sidingSwitch.reset();
            continue;
        }
        // the next station ahead with a side track for this direction, within reach
        const std::size_t ns = route.stations.size();
        for (std::size_t k = 0; k < ns; ++k) {
            const std::size_t i = d > 0 ? k : ns - 1 - k;
            const auto sw = sidingSwitch(i, d);
            if (!sw) continue;
            const double toe = route.network.nodes[route.network.switches[*sw].node].s;
            const double dist = (toe - tr.lead()) * d;
            if (dist < 0.0) continue; // passed
            if (dist > 800.0) break;  // not near yet
            const Station& st = route.stations[i];
            const bool asked = std::ranges::find_if(t.options().sidings, [&](const std::string& nm) { return nm == st.name || nm == st.shownName(); }) != t.options().sidings.end();
            // or it has to wait here anyway: the stretch beyond held by the other way, the main
            // platform taken; or a faster train of its way is close behind a train stopping here
            const auto need = stretchNeed(t);
            const bool waits = need && passingPlaces()[need->place] == i && t.grant != need->stretch;
            const double stop = st.stopPosition(int(train->cars.size()));
            bool taken = false, faster = false;
            forEachTrain([&](const TrainSim& o, auto&&, bool) {
                if (&o == &tr) return;
                taken = taken || o.occupiesMain(stop - 400.0, stop + 20.0);
            });
            if (t.options().stops && st.stopsHere())
                for (const TrafficTrain& o : traffic)
                    if (&o != &t && o.active() && o.direction() == d && o.options().maxSpeed > t.options().maxSpeed &&
                        (tr.lead() - o.train().lead()) * d > 0.0 && (tr.lead() - o.train().lead()) * d < 3000.0)
                        faster = true;
            // one train in the side track at a time: the first that comes for it (another bound for
            // it, or standing in it) leaves this one the main
            const auto up = sidingSwitch(i, 1), down = sidingSwitch(i, -1);
            bool loopTaken = false;
            for (const TrafficTrain& o : traffic)
                if (&o != &t && o.active() && o.sidingSwitch && (o.sidingSwitch == up || o.sidingSwitch == down)) loopTaken = true;
            forEachTrain([&](const TrainSim& o, auto&&, bool) {
                if (&o != &tr && lineOf(o) != 0 && std::abs(o.routePosition(o.lead()) - stop) < 500.0) loopTaken = true;
            });
            if ((asked || waits || taken || faster) && !loopTaken)
                if (switchPositions[*sw] || setSwitch(*sw, true)) t.sidingSwitch = sw;
            break;
        }
    }
}

bool Simulation::mayLeaveSiding(const TrainSim& t) const {
    if (lineOf(t) == 0 && t.frontOnMain()) return true;
    // nothing on rail 0's line at the junction just ahead, and nothing coming at it: a train of
    // its way within 2.5 km behind, or one of the other way within 2.5 km ahead (trains going
    // away from it do not matter)
    const int d = t.routeHeading();
    const double lead = t.lead();
    bool clear = true;
    forEachTrain([&](const TrainSim& o, auto&&, bool) {
        if (&o == &t || !clear) return;
        // the main from its leading end to past the junction it rejoins by (a train beside it at
        // the platform, behind the leading end, is not in the way)
        if (occupiesLine(o, 0, std::min(lead, lead + 350.0 * d), std::max(lead, lead + 350.0 * d))) {
            clear = false;
            return;
        }
        const auto [lo, hi] = o.routeExtent();
        if (!occupiesLine(o, 0, lo, hi)) return; // on a side track itself
        const double rel = ((d > 0 ? hi : lo) - lead) * d;   // its near end, ahead (> 0) or behind
        const double relFar = ((d > 0 ? lo : hi) - lead) * d;
        const bool coming = o.routeHeading() == d ? rel < 0.0 && rel > -2500.0 : relFar > 0.0 && relFar < 2500.0;
        if (coming && std::abs(o.speed) > 0.05) clear = false;
        if (o.routeHeading() != d && relFar > 0.0 && relFar < 2500.0) clear = false; // standing on its way out
    });
    return clear;
}

std::size_t Simulation::lineOf(const TrainSim& t) const {
    if (route.edgeLine.empty()) return 0;
    const auto& chain = t.trackChain();
    const auto at = t.edgeAt(t.lead());
    if (!at) return 0;
    // the edge under the leading end, else the nearest one behind it on a signalled track
    // (the chain runs rear → front: behind is towards the start when driving the front end)
    const auto pos = std::ranges::find(chain, *at);
    auto signalled = [&](u32 e) { return e < route.edgeLine.size() && route.edgeLine[e] >= 0; };
    if (t.heading > 0) {
        for (auto it = std::make_reverse_iterator(pos == chain.end() ? chain.end() : std::next(pos)); it != chain.rend(); ++it)
            if (signalled(*it)) return std::size_t(route.edgeLine[*it]);
    } else {
        for (auto it = pos; it != chain.end(); ++it)
            if (signalled(*it)) return std::size_t(route.edgeLine[*it]);
    }
    return 0;
}

bool Simulation::occupiesLine(const TrainSim& t, std::size_t line, double a, double b) const {
    if (line == 0) return t.occupiesMain(a, b) || t.foulsMain(a, b);
    for (const u32 e : t.trackChain()) {
        const bool on = (e < route.edgeLine.size() && route.edgeLine[e] == int(line)) ||
                        (e < leadLines_.size() && std::ranges::find(leadLines_[e], int(line)) != leadLines_[e].end());
        if (!on) continue;
        if (const auto sp = t.span(e); sp && std::max(a, sp->first) < std::min(b, sp->second)) return true;
    }
    return false;
}

double Simulation::speedLimit() const {
    // turnout paths and other lines under the train; rail 0's limits where it leads on rail 0's line
    double lim = train->trackSpeedLimit();
    if (const auto at = train->mainPosition(train->lead())) lim = std::min(lim, route.speedLimitAt(*at));
    // signal speed of the section the train is in (Route.Signal(aspect)), on its signalled track
    const std::size_t line = lineOf(*train);
    if (const auto s = route.sectionAt(train->routePosition(train->lead()), line, train->routeHeading()); s && (line != 0 || train->frontOnMain())) {
        const int aspect = sections[*s].currentAspect;
        if (aspect >= 0 && std::size_t(aspect) < route.signalSpeeds.size()) lim = std::min(lim, route.signalSpeeds[std::size_t(aspect)]);
        if (*s < dispatchState.size() && dispatchState[*s].speedLimit) lim = std::min(lim, *dispatchState[*s].speedLimit);
    }
    return lim;
}

void Simulation::updateSections() {
    for (std::size_t line = 0; line < route.lineCount(); ++line)
        for (const int dir : {1, -1}) updateSections(line, dir);
    lockStretchSignals();
}

// One direction of one line, from the last signal back (its aspect depends on the blocks ahead).
void Simulation::updateSections(std::size_t line, int dir) {
    const auto [first, last] = route.lineSections(line, dir);
    const int n = int(last), lo = int(first);
    int freeAhead = 1 << 20; // beyond the last section: clear
    int nextAspect = std::numeric_limits<int>::max();
    for (int i = n - 1; i >= lo; --i) {
        Section& s = sections[std::size_t(i)];
        // the block in track positions, whichever way it is run
        const double far = i + 1 < n ? sections[std::size_t(i) + 1].trackPos : dir * std::numeric_limits<double>::infinity();
        const double start = std::min(s.trackPos, far), end = std::max(s.trackPos, far);
        // occupancy by any train; the departure signal of a station is held at danger until
        // the train approaching it (the nearest one behind) may depart from that station
        bool occupied = false, otherTrain = false;
        const std::vector<StationProgress>* approaching = nullptr;
        double approachingFront = -std::numeric_limits<double>::infinity();
        forEachTrain([&](const TrainSim& t, const std::vector<StationProgress>& progress, bool player) {
            // only the signalled main track counts: a train in a siding leaves the line clear
            if (occupiesLine(t, line, start, end)) occupied = true, otherTrain = otherTrain || !player;
            const double tf = t.routePosition(t.lead());
            if (line == 0 && dir > 0 && t.routeHeading() > 0 && tf <= start + 1.0 && tf > approachingFront && t.frontOnMain())
                approachingFront = tf, approaching = &progress;
        });
        bool held = false;
        SectionDispatch& d = dispatchState[std::size_t(i)];
        // a departure permission is used up once a train has entered the section
        if (d.order == DispatchOrder::Proceed && occupied) dispatch(std::size_t(i), DispatchOrder::None, d.speedLimit);
        if (s.departureStation && *s.departureStation < stations.size() && approaching && d.order != DispatchOrder::Proceed) {
            const StationProgress& p = (*approaching)[*s.departureStation];
            if (!p.departed && !p.passed) occupied = held = true;
        }
        if (d.order == DispatchOrder::Hold || d.order == DispatchOrder::Stop) occupied = held = true;
        if (s.aspects.empty()) continue;
        // What the safety plugin sees (openBVE Section.GetPluginSignal): the player train's own
        // occupancy is ignored, so the section it is in shows the aspect it would have if free.
        if (held || otherTrain) {
            s.pluginAspect = s.aspects.front();
        } else if (s.type == SectionType::ValueBased) {
            int a = s.aspects.back();
            if (nextAspect != std::numeric_limits<int>::max())
                for (int x : s.aspects)
                    if (x > nextAspect) {
                        a = x;
                        break;
                    }
            s.pluginAspect = a;
        } else {
            s.pluginAspect = s.aspects[std::size_t(std::min<int>(std::min(freeAhead + 1, 1 << 20), int(s.aspects.size()) - 1))];
        }
        if (occupied) {
            freeAhead = 0;
            s.currentAspect = s.aspects.front();
        } else if (s.type == SectionType::ValueBased) {
            int a = s.aspects.back();
            for (int x : s.aspects)
                if (x > nextAspect) {
                    a = x;
                    break;
                }
            if (nextAspect == std::numeric_limits<int>::max()) a = s.aspects.back();
            s.currentAspect = a;
            freeAhead = std::min(freeAhead + 1, 1 << 20);
        } else {
            freeAhead = std::min(freeAhead + 1, 1 << 20);
            s.currentAspect = s.aspects[std::size_t(std::min<int>(freeAhead, int(s.aspects.size()) - 1))];
        }
        nextAspect = s.currentAspect;
    }
}

double Simulation::distanceToStop(std::size_t station) const {
    if (station >= route.stations.size()) return std::numeric_limits<double>::infinity();
    // rail 0's track position of the leading end (off rail 0's line: the train coordinate, which
    // continues from where the train left it)
    const double lead = train->mainPosition(train->lead()).value_or(train->lead());
    if (train->routeHeading() < 0) return lead - route.stations[std::size_t(station)].trackPos; // running the other way
    return route.stations[std::size_t(station)].stopPosition(int(train->def().cars.size())) - lead;
}

namespace {
// The leading end on another line than rail 0's: the line, its track position there and the
// way the train runs along it (+1 towards larger positions).
struct LineLead {
    u32 line = 0;
    double s = 0.0;
    int dir = 1;
};
std::optional<LineLead> leadOnBranch(const TrainSim& t, const Route& route) {
    const auto l = t.linkAt(t.lead());
    if (!l || l->edge >= route.network.edges.size()) return std::nullopt;
    const TrackEdge& e = route.network.edges[l->edge];
    if (e.line == 0) return std::nullopt;
    return LineLead{e.line, l->s(t.lead()), l->dir * t.heading};
}
} // namespace

double Simulation::distanceToBranchStop(std::size_t station) const {
    if (station >= route.branchStations.size()) return std::numeric_limits<double>::infinity();
    const Station& s = route.branchStations[station];
    const auto lead = leadOnBranch(*train, route);
    if (!lead || lead->line != s.line) return std::numeric_limits<double>::infinity();
    const double stop = s.stopPosition(int(train->def().cars.size()));
    return lead->dir > 0 ? stop - lead->s : lead->s - stop;
}

// One station's arrival and departure (`d`: distance from the leading end to its stop point).
void Simulation::progressStation(const Station& s, StationProgress& p, double d) {
    const StopPoint* sp = s.stopFor(int(train->def().cars.size()));
    const double fwd = sp ? sp->forward : 5.0, back = sp ? sp->backward : 5.0;
    const bool inWindow = d <= back && d >= -fwd;
    if (!p.arrived && inWindow && std::abs(train->speed) < 0.05) {
        p.arrived = true;
        p.arrivalTime = time;
        p.stopError = -d;
    }
    if (p.arrived) {
        if (train->leftDoors > 0.5 || train->rightDoors > 0.5) p.doorsOpened = true;
        const bool timeOk = !s.departure || time >= *s.departure - 1.0;
        const bool doorsOk = p.doorsOpened || s.doors == 0;
        if (timeOk && doorsOk && train->doorsClosed() && !s.terminal) p.departed = true;
        if (!inWindow && d < -fwd) p.departed = true; // left without the formalities
    }
}

void Simulation::updateStations(double) {
    // next station: first not yet passed/departed station ahead of the rear of the train
    nextStation.reset();
    nextBranchStation.reset();
    const auto lead = train->mainPosition(train->lead());
    if (!lead) { // on another line: that line's stations, in the way the train runs
        const auto b = leadOnBranch(*train, route);
        if (!b) return;
        const std::size_t n = route.branchStations.size();
        for (std::size_t k = 0; k < n; ++k) {
            const std::size_t i = b->dir > 0 ? k : n - 1 - k;
            const Station& s = route.branchStations[i];
            StationProgress& p = branchStations[i];
            if (s.line != b->line || p.passed || p.departed) continue;
            const double d = distanceToBranchStop(i);
            const StopPoint* sp = s.stopFor(int(train->def().cars.size()));
            const double fwd = sp ? sp->forward : 5.0;
            if (!s.stopsHere()) {
                if (d < -fwd) p.passed = true;
                else if (!nextBranchStation) nextBranchStation = i;
                continue;
            }
            if (d < -fwd - 50.0 && !p.arrived) {
                p.passed = true;
                continue;
            }
            if (!nextBranchStation) nextBranchStation = i;
            if (i == *nextBranchStation) progressStation(s, p, d);
        }
        return;
    }
    if (train->routeHeading() < 0) { // after changing ends: the nearest station ahead the other way (no stops: the timetable runs up)
        for (std::size_t i = route.stations.size(); i-- > 0;)
            if (route.stations[i].trackPos < *lead - 1.0) {
                nextStation = i;
                break;
            }
        return;
    }
    for (std::size_t i = 0; i < route.stations.size(); ++i) {
        StationProgress& p = stations[i];
        if (p.passed || p.departed) continue;
        const double d = distanceToStop(i);
        const Station& s = route.stations[i];
        const StopPoint* sp = s.stopFor(int(train->def().cars.size()));
        const double fwd = sp ? sp->forward : 5.0;
        if (!s.stopsHere()) {
            if (d < -fwd) p.passed = true;
            else if (!nextStation) nextStation = i;
            continue;
        }
        if (d < -fwd - 50.0 && !p.arrived) {
            p.passed = true; // overran / skipped
            continue;
        }
        if (!nextStation) nextStation = i;
        if (i != *nextStation) continue;
        progressStation(s, p, d);
    }
}

std::optional<std::vector<safety::PathSection>> Simulation::pathSections(const TrainSim& t, double range) const {
    const std::size_t line0 = lineOf(t);
    if (line0 == 0 && !t.frontOnMain()) return std::nullopt;
    const int rh = t.routeHeading();
    auto sectionsOf = [&](std::size_t line) { return route.lineSections(line, rh); };
    std::vector<safety::PathSection> out;
    const TrackNetwork& net = route.network;
    const auto l = net.empty() ? std::nullopt : t.linkAt(t.lead());
    if (!l || route.edgeLine.size() != net.edges.size()) { // rail 0 alone (or no graph data): the track's signals
        const auto [a, e] = sectionsOf(line0);
        for (std::size_t i = a; i < e; ++i) out.push_back({i, sections[i].trackPos});
        return out;
    }
    // the signalled tracks along the path in travel order: (line, u where the path joins it),
    // u = rh · rail 0's track position (it grows along a path on rail 0's line)
    struct Leg {
        std::size_t line;
        double from;
    };
    std::vector<Leg> legs{{line0, -std::numeric_limits<double>::infinity()}};
    bool leftLine0 = false;
    double leftAt = 0.0;
    u32 edge = l->edge;
    int dir = l->dir * t.heading; // along the edge's s
    double s = l->s(t.lead()), walked = 0.0;
    for (int guard = 0; guard < 256; ++guard) {
        const TrackEdge& e = net.edges[edge];
        if (e.line != 0) { // onto another line: no signals there
            leftLine0 = true, leftAt = rh * (dir > 0 ? e.s0 : e.s1);
            break;
        }
        if (const int sl = route.edgeLine[edge]; sl >= 0 && std::size_t(sl) != legs.back().line) legs.push_back({std::size_t(sl), rh * (dir > 0 ? e.s0 : e.s1)});
        walked += dir > 0 ? e.s1 - s : s - e.s0;
        if (walked > range) break;
        const auto n = net.next(edge, dir, &switchPositions);
        if (!n) break; // buffer stop
        edge = n->edge, dir = n->dir;
        s = dir > 0 ? net.edges[edge].s0 : net.edges[edge].s1;
    }
    for (std::size_t k = 0; k < legs.size(); ++k) {
        const double from = legs[k].from;
        const double to = k + 1 < legs.size() ? legs[k + 1].from : leftLine0 ? leftAt : std::numeric_limits<double>::infinity();
        const auto [a, e] = sectionsOf(legs[k].line);
        // joining a track in the middle of a block: that block, beginning where the path joins
        std::optional<std::size_t> joined;
        for (std::size_t i = a; i < e && rh * sections[i].trackPos < from; ++i) joined = i;
        if (k > 0 && joined && from < to) out.push_back({*joined, rh * from});
        for (std::size_t i = a; i < e; ++i) {
            const double u = rh * sections[i].trackPos;
            if (u >= from && u < to) out.push_back({i, sections[i].trackPos});
        }
    }
    return out;
}

bool applyTrainOrder(Simulation& sim, const std::string& key, const TrainOrder& order, u32 localId) {
    if (key == Simulation::trainKey(localId)) return sim.playerOrder = order, true;
    for (PlayerTrain& p : sim.players)
        if (key == Simulation::trainKey(p.id)) return p.order = order, true;
    for (TrafficTrain& t : sim.traffic)
        if (key == Simulation::trainKey(t)) return t.order = order, true;
    return false;
}

std::string Simulation::kilometrePostOf(const TrainSim& t) const {
    if (chainageHook) return chainageHook(t).value_or("이정 없음"); // the world runtime: its lines' references
    const auto lk = t.linkAt(t.lead());
    const u32 ln = lk ? route.network.edges[lk->edge].line : 0;
    const Chainage& ch = route.chainageOf(ln);
    return kilometrePostLabel(route.lineName(ln), ch.origin, ch.km(lk ? lk->s(t.lead()) : t.routePosition(t.lead())));
}

std::optional<Simulation::SignalAhead> Simulation::signalAhead() const {
    if (signalAheadHook) return signalAheadHook();
    const auto order = pathSections(*train);
    if (!order) return std::nullopt;
    const double lead = train->routePosition(train->lead());
    const int rh = train->routeHeading();
    for (const safety::PathSection& p : *order)
        if (rh * p.trackPos > rh * lead) return SignalAhead{p.index, std::abs(p.trackPos - lead), sections[p.index].currentAspect};
    return std::nullopt;
}

f32 Simulation::cabBrightness() const {
    // openBVE (BaseRenderer, no nighttime texture): darkness = 1 − Track.Brightness, blended with
    // how bright the route lighting already is, then factor = 1 − 0.7·blend: never below 30 %.
    const float b = std::clamp(route.brightnessAt(train->routePosition(train->front)), 0.0f, 1.0f);
    const glm::vec3 a = route.ambient * 255.0f, d = route.diffuse * 255.0f;
    const float lightSum = std::max(a.r + a.g + a.b, d.r + d.g + d.b);
    const float resulting = std::min(1.0f, 0.00208333333f * lightSum);
    const float blend = std::min(1.0f, (1.0f - b) + 1.0f - resulting);
    return 1.0f - 0.7f * blend;
}

double ScriptContext::variable(Var v, int index) const {
    const TrainSim& t = train ? *train : *sim_.train;
    const TrainSpec& s = t.def().spec;
    const int carIdx = index >= 0 ? index : car;
    auto pressure = [](double kpa) { return kpa * 1000.0; }; // openBVE scripts use Pa
    switch (v) {
    case Var::Time: return sim_.time;
    case Var::Hour: return std::floor(sim_.time / 3600.0);
    case Var::Minute: return std::floor(std::fmod(sim_.time, 3600.0) / 60.0);
    case Var::Second: return std::floor(std::fmod(sim_.time, 60.0));
    case Var::CameraDistance: return glm::length(position - sim_.cameraPosition);
    case Var::CameraXDistance: return sim_.cameraPosition.x - position.x;
    case Var::CameraYDistance: return sim_.cameraPosition.y - position.y;
    case Var::CameraZDistance: return sim_.cameraPosition.z - position.z;
    case Var::CameraMode: return sim_.cameraMode;
    case Var::Cars: return double(t.cars.size());
    case Var::CarNumber: return car;
    case Var::Speed: return t.speed;
    case Var::Speedometer: return std::abs(t.speed);
    case Var::Acceleration: return t.acceleration;
    case Var::AccelerationMotor: return t.motorAcceleration;
    case Var::TrackDistance: return trainObject ? 0.0 : trackPosition - t.routePosition(t.front);
    case Var::Distance: {
        if (trainObject) return 0.0;
        const double d = trackPosition - t.routePosition(t.front);
        if (d > 0) return d;
        const double r = trackPosition - t.routePosition(t.rear());
        return r < 0 ? -r : 0.0;
    }
    case Var::CurveRadius:
    case Var::FrontAxleCurveRadius:
    case Var::RearAxleCurveRadius: return t.trackPose(t.front).curveRadius;
    case Var::CurveCant: return t.trackPose(t.front).cant;
    case Var::Pitch: return t.trackPose(t.front).pitch;
    case Var::Doors: return std::max(t.leftDoors, t.rightDoors);
    case Var::LeftDoors: return t.leftDoors;
    case Var::RightDoors: return t.rightDoors;
    case Var::LeftDoorsTarget: return t.leftDoorsTarget ? 1.0 : 0.0;
    case Var::RightDoorsTarget: return t.rightDoorsTarget ? 1.0 : 0.0;
    case Var::ReverserNotch: return t.reverser;
    case Var::PowerNotch: return t.powerNotch;
    case Var::PowerNotches: return t.maxPower();
    case Var::BrakeNotch: return t.emergency ? t.maxBrake() + 1 : t.brakeNotch;
    case Var::BrakeNotches: return t.maxBrake();
    case Var::BrakeNotchLinear: return t.emergency ? t.maxBrake() + 1 : t.brakeNotch;
    case Var::BrakeNotchesLinear: return t.maxBrake() + 1;
    case Var::EmergencyBrake: return t.emergency ? 1.0 : 0.0;
    case Var::HasAirBrake: return s.brakeType == BrakeType::AutomaticAir ? 1.0 : 0.0;
    case Var::HoldBrake: return t.holdBrake ? 1.0 : 0.0;
    case Var::HasHoldBrake: return s.holdBrake ? 1.0 : 0.0;
    case Var::ConstSpeed: return t.constSpeed ? 1.0 : 0.0;
    case Var::HasConstSpeed: return s.constSpeed ? 1.0 : 0.0;
    case Var::HasPlugin: return sim_.plugin && sim_.plugin->running() ? 1.0 : 0.0;
    case Var::PluginState:
        if (sim_.plugin && index >= 0 && std::size_t(index) < sim_.plugin->panel.size()) return sim_.plugin->panel[std::size_t(index)];
        return 0.0;
    case Var::Safety: { // built-in train protection, docs/safety.md
        if (!sim_.onboard) return index == 0 ? 0.0 : -1.0;
        const safety::Display& d = sim_.onboard->display();
        const auto kmh = [](const std::optional<double>& v) { return v ? *v * 3.6 : -1.0; };
        switch (index) {
        case 0: return sim_.onboard->active() ? double(int(*sim_.onboard->active()) + 1) : 0.0; // 1 ATS, 2 TVM430, 3 ATP
        case 1: return kmh(d.permitted);
        case 2: return kmh(d.target);
        case 3: return d.targetDistance.value_or(-1.0);
        case 4: return d.warning ? 1.0 : 0.0;
        case 5: return d.braking ? 1.0 : 0.0;
        case 6: return d.emergency ? 1.0 : 0.0;
        case 7: return d.ackRequired ? 1.0 : 0.0;
        case 8: return kmh(d.intervention);
        case 9: { // code: ATS code index, TVM step km/h (RRR −1), ATP mode (0 FS, 1 SR, 2 TR)
            switch (sim_.onboard->active().value_or(safety::System::ATS)) {
            case safety::System::ATS: return double(sim_.onboard->atsCode());
            case safety::System::TVM430: return d.code == "RRR" ? -1.0 : d.code == "000" ? 0.0 : std::atof(d.code.c_str());
            case safety::System::ATP: return d.code == "FS" ? 0.0 : d.code == "SR" ? 1.0 : 2.0;
            }
            return 0.0;
        }
        default: return 0.0;
        }
    }
    case Var::MainReservoir: return pressure(t.mainReservoir);
    case Var::EmergencyReservoir: return pressure(t.mainReservoir);
    case Var::BrakePipe: return pressure(t.brakePipe);
    case Var::BrakeCylinder: return pressure(t.brakeCylinder);
    case Var::StraightAirPipe: return pressure(t.straightAirPipe);
    case Var::EqualizingReservoir: return pressure(t.brakePipe);
    case Var::SwitchPosition: // switch objects carry the switch index in `section`
        return section && *section < sim_.switchThrow.size() ? sim_.switchThrow[*section] : 0.0;
    case Var::Section:
        if (section && *section < sim_.sections.size()) return sim_.sections[*section].currentAspect;
        return 0.0;
    case Var::Klaxon:
    case Var::PrimaryKlaxon: return t.hornPrimary ? 1.0 : 0.0;
    case Var::SecondaryKlaxon: return t.hornSecondary ? 1.0 : 0.0;
    case Var::MusicKlaxon: return 0.0;
    case Var::PassAlarm: return 0.0;
    case Var::PilotLamp: return t.doorsClosed() ? 1.0 : 0.0;
    case Var::StationAdjustAlarm: return 0.0;
    case Var::Headlights: return t.headlights ? 1.0 : 0.0;
    case Var::WiperPosition: return 0.0;
    case Var::RouteLimit: {
        const auto at = t.mainPosition(t.lead());
        return at ? sim_.route.speedLimitAt(*at) : t.trackSpeedLimit();
    }
    case Var::NextStation:
    case Var::NextStationStop: return sim_.nextStation ? double(*sim_.nextStation) : -1.0;
    case Var::TerminalStation: return double(sim_.route.stations.size()) - 1;
    case Var::DistanceNextStation: return sim_.nextStation ? sim_.distanceToStop(*sim_.nextStation) : 0.0;
    case Var::StopsNextStation: return sim_.nextStation && sim_.route.stations[*sim_.nextStation].stopsHere() ? 1.0 : 0.0;
    case Var::DistanceStation: return index >= 0 && std::size_t(index) < sim_.route.stations.size() ? sim_.distanceToStop(std::size_t(index)) : 0.0;
    case Var::TimetableVisible: return 0.0;
    case Var::Brightness: return sim_.cabBrightness();
    case Var::PantographState: return 1.0;
    case Var::MainBreaker: return 1.0;
    case Var::LocoBrakeNotch:
    case Var::LocoBrakeNotches:
    case Var::LeftDoorButton:
    case Var::RightDoorButton:
    default: (void)carIdx; return 0.0;
    }
}

} // namespace ots

namespace ots {

// ---- switches -----------------------------------------------------------------------------

bool Simulation::switchLocked(std::size_t index) const {
    const TrackNetwork& net = route.network;
    const TrackSwitch& sw = net.switches[index];
    // locked while a train stands on the switch: on a way through it within the turnout length
    // beyond the toe, or just behind the toe
    bool locked = false;
    forEachTrain([&](const TrainSim& t, auto&&, bool) {
        for (const u32 e : t.trackChain()) {
            const TrackEdge& x = net.edges[e];
            if (x.node0 != sw.node && x.node1 != sw.node) continue;
            const auto sp = t.span(e);
            if (!sp) continue;
            const double toe = x.node0 == sw.node ? x.s0 : x.s1; // the node on this edge
            const double d = toe < sp->first ? sp->first - toe : toe > sp->second ? toe - sp->second : 0.0;
            const bool beyond = std::ranges::find(sw.options, e) != sw.options.end();
            if (d < (beyond ? sw.clearance : 5.0)) locked = true;
        }
    });
    return locked;
}

bool Simulation::setSwitch(std::size_t index, bool reverse, bool remote) {
    if (index >= route.network.switches.size()) return false;
    const u8 want = reverse ? 1 : 0;
    if (switchPositions[index] == want) return true;
    if (switchLocked(index)) return false;
    switchPositions[index] = want;
    events.push_back({SimEvent::Kind::Switch, tick, u32(index), DispatchOrder::None, std::nullopt, remote});
    return true;
}

std::vector<std::pair<double, double>> Simulation::trackLimitsAhead(const TrainSim& t, double range) const {
    std::vector<std::pair<double, double>> out;
    const TrackNetwork& net = route.network;
    if (net.empty() || t.trackChain().empty()) return out;
    const auto l = t.linkAt(t.front);
    if (!l) return out;
    // walk ahead of the front (towards larger train coordinate) as the switches are set
    TrackStep at{l->edge, l->dir};
    const double s0 = l->s(t.front);
    double d = at.dir > 0 ? net.edges[at.edge].s1 - s0 : s0 - net.edges[at.edge].s0; // to the end of the edge
    for (int guard = 0; guard < 64 && d <= range; ++guard) {
        const auto n = net.next(at.edge, at.dir, &switchPositions);
        if (!n) {
            out.emplace_back(d, 0.0); // buffer stop
            break;
        }
        const TrackEdge& ne = net.edges[n->edge];
        if (const auto& p = ne.path; p && std::isfinite(p->speed)) out.emplace_back(std::max(0.0, d), p->speed);
        if (ne.line != 0 && ne.line <= route.branches.size() && std::isfinite(route.branches[ne.line - 1].speedLimit))
            out.emplace_back(std::max(0.0, d), route.branches[ne.line - 1].speedLimit);
        // a fouling zone on its way that a train on the other track stands in: stop before it
        for (const TrackFouling& f : net.foulings) {
            if (f.a != n->edge && f.b != n->edge) continue;
            const u32 other = f.a == n->edge ? f.b : f.a;
            const double into = n->dir > 0 ? f.lo - ne.s0 : ne.s1 - f.hi; // from where it enters the edge
            if (d + into <= 0.0) continue;
            bool blocked = false;
            forEachTrain([&](const TrainSim& o, auto&&, bool) { blocked = blocked || (&o != &t && o.occupiesEdge(other, f.lo, f.hi)); });
            if (blocked) out.emplace_back(std::max(0.0, d + into - 10.0), 0.0);
        }
        d += ne.s1 - ne.s0;
        at = *n;
    }
    return out;
}

std::optional<Simulation::SwitchAhead> Simulation::switchAhead(double range) const {
    const TrackNetwork& net = route.network;
    if (net.empty() || train->trackChain().empty()) return std::nullopt;
    const int way = train->reverser < 0 ? -1 : 1; // along the train coordinate
    const double from = way > 0 ? train->front : train->rear();
    const auto l = train->linkAt(from);
    if (!l) return std::nullopt;
    TrackStep at{l->edge, l->dir * way};
    const double s0 = l->s(from);
    double d = at.dir > 0 ? net.edges[at.edge].s1 - s0 : s0 - net.edges[at.edge].s0;
    for (int guard = 0; guard < 64 && d <= range; ++guard) {
        if (const auto sw = net.switchAhead(at.edge, at.dir); sw && d >= 0.0) return SwitchAhead{*sw, d};
        const auto n = net.next(at.edge, at.dir, &switchPositions);
        if (!n) break;
        at = *n;
        d += net.edges[at.edge].s1 - net.edges[at.edge].s0;
    }
    return std::nullopt;
}

} // namespace ots
