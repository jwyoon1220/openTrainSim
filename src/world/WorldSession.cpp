#include "phx/profile/Profiler.hpp"
#include "world/WorldSession.hpp"

#include "phx/core/Log.hpp"
#include "sim/World.hpp"

#include <algorithm>
#include <format>
#include <limits>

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
        const auto o = run.referenceOrigins.find({ref.line, ref.id});
        lastRef = r;
        return kilometrePostLabel(run.catalog.name(ref.line), o == run.referenceOrigins.end() ? std::string() : run.catalog.name(o->second), km);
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
    // a vehicle that carries whatever signalling the world's lines need
    rail::VehicleProfile vehicle;
    for (const rail::EdgeAttributes& a : run_.snapshot->attributes)
        if (!a.signalling.empty() && std::ranges::find(vehicle.signalling, a.signalling) == vehicle.signalling.end()) vehicle.signalling.push_back(a.signalling);
    // a timetable's station: a facility by its address, its short name ("jochiwon") or its shown name ("조치원")
    const rail::RailSnapshot& snap = *run_.snapshot;
    auto facility = [&](const std::string& name) -> std::optional<std::string> {
        for (const auto& part : snap.parts) {
            if (part.section) continue;
            if (part.id.str() == name || part.id.name == name || run_.catalog.name(part.id) == name) return part.id.str();
        }
        return std::nullopt;
    };
    for (std::size_t ti = 0; ti < sim.traffic.size(); ++ti) {
        TrafficTrain& t = sim.traffic[ti];
        TrafficOptions options = t.options();
        if (!options.timetable.empty()) {
            bool ok = true;
            for (std::size_t k = 0; k < options.timetable.size(); ++k) {
                TimedStop& st = options.timetable[k];
                if (const auto f = facility(st.station)) st.station = *f;
                else phx::log::warn("Traffic {}: no facility '{}' in the world ({})", t.name(), st.station, k == 0 ? "left out" : "runs through"), ok = ok && k != 0;
            }
            if (!ok) {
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
}

} // namespace ots::world
