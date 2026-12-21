#include "phx/profile/Profiler.hpp"
#include "world/WorldSession.hpp"

#include "phx/core/Log.hpp"
#include "sim/World.hpp"

#include <algorithm>
#include <format>
#include <limits>
#include <ranges>

namespace ots::world {

std::optional<std::string> kilometrePostAt(const WorldRun& run, rail::TrackPosition at, u32& lastRef) {
    // the first line reference covering it (the one used last, while it still does), in km,
    // with its line's and origin's display names
    const rail::RailSnapshot& s = *run.snapshot;
    auto tryRef = [&](u32 r) -> std::optional<std::string> {
        const auto c = s.lrs.chainagesAt(r, at);
        if (c.empty()) return std::nullopt;
        const rail::LRSReference& ref = s.lrs.reference(r);
        const double km = ref.unit == "m" ? c.front().chainage / 1000.0 : c.front().chainage;
        lastRef = r;
        return kilometrePostLabel(run.catalog.name(ref.line), km);
    };
    if (lastRef < s.lrs.size())
        if (auto x = tryRef(lastRef)) return x;
    for (u32 r = 0; r < s.lrs.size(); ++r)
        if (auto x = tryRef(r)) return x;
    return std::nullopt;
}

Route emptyRoute(const WorldRun& run, const std::filesystem::path& file) {
    Route r;
    r.file = file;
    r.comment = file.stem().stem().string();
    r.blocks.resize(1);
    r.mapAnchors.push_back({0.0, run.startPlace.lat, run.startPlace.lon, run.startPlace.height});
    r.mapAzimuth = 0.0; // engine z is the anchor's north
    return r;
}

void WorldSession::attach(Simulation& sim) {
    sim.train->useFollower(run_.player.get());
    // the traffic control sets the AI trains' routes and switches (the drivers only follow the signals)
    dispatcher_ = std::make_unique<WorldDispatcher>(*run_.track, *run_.signals, *run_.control);
    dispatch_.dispatcher = dispatcher_.get();
    // a vehicle that carries whatever signalling the world's lines need
    rail::VehicleProfile vehicle;
    for (const rail::EdgeAttributes& a : run_.snapshot->attributes)
        if (!a.signalling.empty() && std::ranges::find(vehicle.signalling, a.signalling) == vehicle.signalling.end()) vehicle.signalling.push_back(a.signalling);
    attachService(sim, vehicle);
    for (std::size_t ti = 0; ti < sim.traffic.size(); ++ti) {
        TrafficTrain& t = sim.traffic[ti];
        if (t.state() == TrafficTrain::State::Done) continue; // (the player's service)
        TrafficOptions options = t.options();
        if (!options.timetable.empty()) {
            if (!resolveStations(options)) {
                t.finish();
                continue;
            }
            options.from = options.timetable.front().station, options.to = options.timetable.back().station;
        }
        if (options.from.empty() || options.to.empty()) {
            phx::log::warn("Traffic {}: a world's AI train needs \"from\" and \"to\" (left out)", t.name());
            t.finish();
            continue;
        }
        auto d = std::make_unique<WorldDriver>(*run_.track, *run_.signals, dispatch_, options);
        if (const auto ok = d->prepare(vehicle); !ok) {
            phx::log::warn("Traffic {}", ok.error());
            t.finish();
            continue;
        }
        WorldDriver* driver = d.get();
        t.useWorld(&driver->follower(), [driver](TrafficTrain& tt, const Simulation& s) { driver->drive(tt, s); });
        t.worldStartClear = [this, driver](const Simulation& s) { return driver->startClear(startOccupancy_.of(s, run_.snapshot->edges.size())); };
        phx::log::info("Traffic {}: {} → {}, {:.1f} km", t.name(), t.options().from, t.options().to, driver->pathLength() / 1000.0);
        drivers_.push_back(std::move(d));
        driverTraffic_.push_back(ti);
    }
    sim.warmUpStep = [this](const Simulation& s) { afterStep(s); };
    sim.signalAheadHook = [this, &sim]() -> std::optional<Simulation::SignalAhead> {
        const TrainSim& t = *sim.train;
        const auto a = run_.signals->ahead(*run_.player, t.lead(), t.heading);
        if (!a) return std::nullopt;
        return Simulation::SignalAhead{~std::size_t(0), a->distance, a->aspect, a->name};
    };
    sim.switchInfoHook = [this, &sim]() -> std::optional<Simulation::SwitchInfo> {
        const TrainSim& t = *sim.train;
        const auto sw = run_.signals->switchAhead(*run_.player, t.lead(), t.heading);
        if (!sw) return std::nullopt;
        const WorldTrack& tr = *run_.track;
        const rail::Address& id = run_.snapshot->switches[sw->sw.index()];
        return Simulation::SwitchInfo{sw->distance, tr.switches[sw->sw.index()] != 0, id.subname.empty() ? id.str() : id.subname, !tr.mayThrow(sw->sw, tr.switches[sw->sw.index()] ? 0 : 1)};
    };
    // the kilometre post: the first line reference covering the leading end (the one used last,
    // while it still does), in km, with its line's and origin's display names
    sim.chainageHook = [this](const TrainSim& t) -> std::optional<std::string> {
        const auto* f = dynamic_cast<const WorldFollower*>(t.follower());
        if (!f || f->chain().empty()) return std::nullopt;
        const rail::TrackPosition at = f->at(t.lead()).at;
        if (auto k = kilometrePostAt(run_, at, lastRef_[&t])) return k;
        // no line reference here: at least the facility or section it is in
        return std::format("{} (이정 없음)", run_.catalog.name(run_.snapshot->parts[run_.snapshot->edgePart[at.edge.index()]].id));
    };
    sim.remoteWorldHook = [this](PlayerTrain& p, const RemoteTrainState& at, double x) {
        const rail::RailSnapshot& s = *run_.snapshot;
        if (!at.world || at.world->edge >= s.edges.size()) return;
        Remote& r = remotes_[p.id];
        if (!r.follower) r.follower = std::make_unique<WorldFollower>(*run_.track);
        if (p.train->follower() != r.follower.get()) p.train->useFollower(r.follower.get()), r.tick = ~u64(0); // joined (again)
        if (r.tick != at.tick) { // anchored at the nearer received state: its edge position is its x
            const rail::EdgeHandle e(at.world->edge);
            r.follower->startAt({{e, std::clamp(at.world->offset, 0.0, s.topology.edge(e).length)}, at.world->backward ? rail::Direction::Backward : rail::Direction::Forward});
            p.train->placeAt(at.world->x);
            r.tick = at.tick;
        }
        p.train->setFront(x);
    };
    sim.tracksideHook = [this, &sim]() {
        buildTrackside(sim);
        return safety::Trackside(sim.route, sections_, path_, sim.train->heading, travel_);
    };
}

bool WorldSession::resolveStations(TrafficOptions& options) const {
    // a timetable's station: a facility by its address, its short name ("jochiwon") or its shown name ("조치원")
    const rail::RailSnapshot& snap = *run_.snapshot;
    auto facility = [&](const std::string& name) -> std::optional<std::string> {
        for (const auto& part : snap.parts) {
            if (part.section) continue;
            if (part.id.str() == name || part.id.name == name || run_.catalog.name(part.id) == name) return part.id.str();
        }
        return std::nullopt;
    };
    bool ok = true;
    for (std::size_t k = 0; k < options.timetable.size(); ++k) {
        TimedStop& st = options.timetable[k];
        if (const auto f = facility(st.station)) st.station = *f;
        else phx::log::warn("Traffic {}: no facility '{}' in the world ({})", options.name, st.station, k == 0 ? "left out" : "runs through"), ok = ok && k != 0;
    }
    return ok;
}

void WorldSession::attachService(Simulation& sim, const rail::VehicleProfile& vehicle) {
    if (serviceName_.empty()) return;
    // the service by its whole name, else by its number (the name's last word)
    std::optional<std::size_t> found;
    for (const bool whole : {true, false}) {
        for (std::size_t i = 0; i < sim.traffic.size() && !found; ++i) {
            const std::string& n = sim.traffic[i].name();
            if (whole ? n == serviceName_ : n.ends_with(" " + serviceName_)) found = i;
        }
        if (found) break;
    }
    if (!found) {
        serviceError_ = std::format("--service {}: the traffic has no such service (its number, or \"<kind> <number>\")", serviceName_);
        return;
    }
    TrafficTrain& t = sim.traffic[*found];
    TrafficOptions options = t.options();
    t.finish(); // not an AI train: the player drives it
    if (options.timetable.empty()) {
        serviceError_ = std::format("--service {}: {} has no timetable (a service of \"services\")", serviceName_, options.name);
        return;
    }
    if (!resolveStations(options)) {
        serviceError_ = std::format("--service {}: its first station is not in the world", serviceName_);
        return;
    }
    options.from = options.timetable.front().station, options.to = options.timetable.back().station;
    // its way from the player's train coordinate at the start (Simulation::start puts the front of
    // a world's train there: the empty route has no station)
    const double base = sim.train->length() + 1.0;
    auto way = std::make_unique<WorldDriver>(*run_.track, *run_.signals, dispatch_, options);
    if (const auto ok = way->prepare(vehicle, base); !ok) {
        serviceError_ = std::format("--service {}: {}", serviceName_, ok.error());
        return;
    }
    run_.player->startAt(way->start());
    service_ = std::make_unique<WorldService>(*way, base, options, run_.catalog);
    serviceWay_ = std::move(way);
    phx::log::info("Service {}: driven by the player, {} → {}, {:.1f} km, {} stops", options.name, options.from, options.to,
                   (serviceWay_->pathLength() - base) / 1000.0, service_->stops().size());
}

void WorldSession::buildTrackside(const Simulation& sim) {
    // from a little behind the leading end (a signal just passed must still be there to be
    // passed), along the train's way as the switches are set
    const TrainSim& t = *sim.train;
    const int dir = t.heading >= 0 ? 1 : -1;
    const double lead = t.lead();
    const double from = dir > 0 ? std::max(t.rear(), lead - 30.0) : std::min(t.front, lead + 30.0);
    const WorldSignals::Along a = run_.signals->along(*run_.player, from, dir, 10000.0);
    // positions: the Trackside coordinate is dir · train coordinate, growing ahead
    const double base = dir * from;
    sections_.clear(), path_.clear(), travel_.limits.clear(), travel_.zones.clear();
    for (const auto& [d, i] : a.signals) {
        Section c;
        c.trackPos = dir * (base + d); // Trackside::signalPosition multiplies by dir again
        c.aspects = run_.signals->aspectsOf(i);
        c.currentAspect = run_.signals->aspect(i);
        c.pluginAspect = run_.signals->ownAspect(i);
        c.name = run_.snapshot->signals[i].id.str();
        path_.push_back({sections_.size(), c.trackPos});
        sections_.push_back(std::move(c));
    }
    const auto& attrs = run_.snapshot->attributes;
    for (const auto& [d, e] : a.edges) {
        const rail::EdgeAttributes& at = attrs[e.index()];
        const double speed = at.maxSpeed > 0.0 ? at.maxSpeed : std::numeric_limits<double>::infinity();
        // a change point where the limit (or the equipment) differs from the edge before; the
        // first edge holds from far behind
        const double pos = travel_.limits.empty() ? -std::numeric_limits<double>::infinity() : base + d;
        if (travel_.limits.empty() || travel_.limits.back().second != speed) travel_.limits.emplace_back(pos, speed);
        if (const auto sys = safety::parseSystem(at.signalling))
            if (travel_.zones.empty() || travel_.zones.back().second != *sys) travel_.zones.emplace_back(travel_.zones.empty() ? -std::numeric_limits<double>::infinity() : base + d, *sys);
    }
}

void WorldSession::afterStep(const Simulation& sim) {
    PHX_PROFILE_SCOPE("WorldSession::afterStep");
    std::vector<TrainOnTrack> on;
    std::optional<std::size_t> own;
    if (sim.playerOnTrack()) own = on.size(), on.push_back({run_.player.get(), sim.train->rear(), sim.train->front});
    for (const PlayerTrain& p : sim.players) // other players' trains on the world
        if (p.present && p.train->follower())
            if (const auto* f = dynamic_cast<const WorldFollower*>(p.train->follower())) on.push_back({f, p.train->rear(), p.train->front});
    for (const TrafficTrain& t : sim.traffic)
        if (t.active() && t.onWorld()) on.push_back({static_cast<const WorldFollower*>(t.train().follower()), t.train().rear(), t.train().front});
    run_.signals->update(on, own);
    run_.control->update(); // routes run through release
    // the traffic control: the routes and switches of the AI trains' ways (after the signalling,
    // which it asks about: a route is refused while its track is taken)
    std::vector<WorldDispatcher::Train> ai;
    for (std::size_t k = 0; k < drivers_.size(); ++k)
        if (driverTraffic_[k] < sim.traffic.size() && sim.traffic[driverTraffic_[k]].active()) ai.push_back({drivers_[k].get(), &sim.traffic[driverTraffic_[k]].train()});
    // the player's service: the traffic control sets the routes along its way as for an AI train
    if (own && serviceWay_ && service_ && !service_->finished()) {
        // standing at an entry signal no route of its way leads from: the dispatcher's 운전 허가, as for an AI train
        serviceWay_->observeDriven(*run_.player, sim.train->front, sim.train->speed);
        ai.push_back({serviceWay_.get(), sim.train.get()});
    }
    dispatcher_->update(sim.time, ai);
    if (own && service_) {
        service_->update(sim);
        // what the HUD says of the signal ahead: passing it on the dispatcher's word, or why its route waits
        std::string note;
        if (const auto p = serviceWay_->permittedSignalAhead(*run_.player, sim.train->front))
            note = std::format("운전 허가: {} 정지 신호 통과, {:.0f} km/h 이하로 앞을 보며", run_.snapshot->signals[*p].id.subname.empty() ? run_.snapshot->signals[*p].id.str() : run_.snapshot->signals[*p].id.subname, run_.track->rules.permitSpeed * 3.6);
        else if (!serviceWay_->noteText().empty()) note = "진로 대기: " + serviceWay_->noteText();
        service_->setSignalNote(std::move(note));
    }
    else if (own) routeForPlayer(sim);
}

void WorldSession::routeForPlayer(const Simulation& sim) {
    // the dispatcher sets the player's routes: at an entry signal within 1.2 km ahead, the route
    // from it that lies as the switches are (the player chose the way with them, `K`), when none
    // of its routes is set — again every 2 s while the interlocking refuses it
    if (sim.time < nextPlayerRoute_) return;
    const TrainSim& t = *sim.train;
    const auto a = run_.signals->ahead(*run_.player, t.lead(), t.heading, 1200.0);
    if (!a) return;
    const rail::RailSnapshot& s = *run_.snapshot;
    const std::vector<u32> from = run_.control->routesFrom(a->signal);
    if (from.empty() || std::ranges::any_of(from, [&](u32 r) { return run_.interlocking->isSet(r); })) return;
    for (const u32 r : from)
        if (std::ranges::all_of(s.routes[r].switches, [&](const rail::SwitchCond& c) { return run_.track->switches[c.sw.index()] == c.state; })) {
            run_.control->setRoute(r);
            if (!run_.interlocking->isSet(r)) nextPlayerRoute_ = sim.time + 2.0;
            return;
        }
}

} // namespace ots::world

namespace ots::world {

std::vector<WorldSession::BoardRow> WorldSession::board(u32 platform, const Simulation& sim, std::size_t rows) const {
    std::vector<std::pair<WorldDriver::BoardView, std::size_t>> views;
    for (std::size_t k = 0; k < drivers_.size(); ++k) {
        const std::size_t ti = driverTraffic_[k];
        if (ti >= sim.traffic.size() || !sim.traffic[ti].active()) continue;
        const TrainSim& tr = sim.traffic[ti].train();
        if (const auto v = drivers_[k]->boardFor(platform, tr.front, std::abs(tr.speed))) views.emplace_back(*v, k);
    }
    std::ranges::sort(views, [](const auto& a, const auto& b) { return std::pair(a.first.away, a.first.distance) < std::pair(b.first.away, b.first.distance); });
    std::vector<BoardRow> out;
    for (const auto& [v, k] : views) {
        if (out.size() == rows) break;
        BoardRow r;
        const auto a = content::parseAddress(v.destination);
        r.dest = v.named || !a ? v.destination : run_.catalog.name(a->primary());
        r.kind = v.express ? 2 : 1, r.where = v.away + 1, r.state = int(v.state);
        if (const auto pa = content::parseAddress(v.place)) r.place = run_.catalog.name(pa->primary());
        if (const auto na = content::parseAddress(v.next)) r.next = run_.catalog.name(na->primary());
        out.push_back(std::move(r));
    }
    return out;
}

std::vector<WorldSession::Passing> WorldSession::passings(const Simulation& sim) {
    std::vector<Passing> out;
    for (std::size_t k = 0; k < drivers_.size(); ++k) {
        const std::size_t ti = driverTraffic_[k];
        if (ti >= sim.traffic.size() || !sim.traffic[ti].active()) continue;
        const auto p = drivers_[k]->nextPass(sim.traffic[ti].train().front);
        if (p && p->distance < 600.0 && announced_.emplace(k, p->platform).second) out.push_back({p->platform, p->direction});
    }
    return out;
}

WorldSession::BoardMessage WorldSession::boardMessage(u32 platform, const Simulation& sim, const std::vector<BoardRow>& rows) const {
    BoardMessage m;
    double best = 700.0;
    for (std::size_t k = 0; k < drivers_.size(); ++k) {
        const std::size_t ti = driverTraffic_[k];
        if (ti >= sim.traffic.size() || !sim.traffic[ti].active()) continue;
        const auto p = drivers_[k]->nextPass(sim.traffic[ti].train().front);
        if (!p || p->platform != platform || p->distance >= best) continue;
        best = p->distance, m.mode = 3;
        const auto v = drivers_[k]->boardFor(platform, sim.traffic[ti].train().front, 0.0); // (none: it does not stop here)
        m.dest = drivers_[k]->displayDestination();
        if (const auto a = content::parseAddress(m.dest); a && !drivers_[k]->namedDestination()) m.dest = run_.catalog.name(a->primary());
        (void)v;
    }
    if (m.mode != 0) return m;
    auto from = [&](int mode) { m.mode = mode, m.dest = rows[0].dest, m.kind = rows[0].kind, m.next = rows[0].next; };
    if (!rows.empty() && rows[0].where == 1 && rows[0].state == 1) from(4);      // 질서있게 승차하여 주시기 바랍니다
    else if (!rows.empty() && rows[0].where == 1 && rows[0].state == 3) from(2); // 열차가 들어오고 있습니다
    else if (std::ranges::any_of(std::views::iota(std::size_t{0}, drivers_.size()), [&](std::size_t k) {
                 const std::size_t ti = driverTraffic_[k];
                 return ti < sim.traffic.size() && sim.traffic[ti].active() && drivers_[k]->justLeft(platform, sim.traffic[ti].train().front);
             }))
        m.mode = 5;                                                                // 열차가 방금 출발하였으니 …
    else if (!rows.empty() && rows[0].where == 2 && rows[0].state == 2) from(1); // 열차가 잠시후 도착합니다 / 다음에 정차하는 역은
    return m;
}

} // namespace ots::world
