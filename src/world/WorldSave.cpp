#include "world/WorldSave.hpp"

#include "phx/core/Log.hpp"
#include "sim/World.hpp"
#include "world/WorldRun.hpp"
#include "world/WorldSession.hpp"

#include <format>

namespace ots::world {

using rail::Direction;

rail::SaveData captureSave(const WorldRun& run, const Simulation& sim) {
    const rail::RailSnapshot& s = *run.snapshot;
    rail::SaveData d;
    d.packages = run.packages;
    d.select = run.config.select;
    d.scenarios = run.config.scenarios;
    d.infraHash = s.infraHash;
    d.time = sim.time;
    // a train: its front's edge position, facing the way its x grows; speed along that way
    auto train = [&](std::string name, const TrainSim& t) {
        const auto* f = dynamic_cast<const WorldFollower*>(t.follower());
        if (!f || f->chain().empty()) return;
        const rail::DirectedTrackPosition p = f->at(t.front);
        d.trains.push_back({std::move(name), s.edges[p.at.edge.index()], p.at.offset, p.dir, t.speed, t.heading >= 0 ? 1 : -1});
    };
    if (sim.playerOnTrack()) train(std::string(kPlayerName), *sim.train);
    for (const TrafficTrain& t : sim.traffic) {
        if (t.state() == TrafficTrain::State::Done) d.finished.push_back(t.name());
        else if (t.active() && t.onWorld()) train(t.name(), t.train());
    }
    for (u32 i = 0; i < s.switches.size(); ++i) d.switches[s.switches[i]] = run.track->switches[i];
    for (u32 r = 0; r < s.routes.size(); ++r)
        if (run.interlocking->isSet(r)) d.routes.push_back(s.routes[r].id);
    return d;
}

Expected<std::string> applySave(WorldRun& run, WorldSession& session, Simulation& sim, const rail::SaveData& save) {
    const rail::RailSnapshot& s = *run.snapshot;
    auto resolved = rail::resolveSave(save, s, run.migrations);
    if (!resolved) return Unexpected(resolved.error());
    // which trains it names: the player's, then the AI trains by name
    for (std::size_t i = 0; i < save.trains.size(); ++i) {
        const std::string& n = save.trains[i].name;
        if (n == kPlayerName) continue;
        if (std::ranges::none_of(sim.traffic, [&](const TrafficTrain& t) { return t.name() == n; }))
            return Unexpected(std::format("저장의 AI 열차 '{}'가 이 운행(traffic.json)에 없습니다", n));
    }
    // the interlocking: every route released, the saved switches, the saved routes set again
    for (u32 r = 0; r < s.routes.size(); ++r) run.interlocking->release(r);
    for (const auto& [sw, state] : resolved->switches)
        if (state < std::max<u8>(2, s.topology.switchStates(sw))) run.track->switches[sw.index()] = state;
    if (save.time) sim.time = *save.time;
    // the trains
    std::size_t placed = 0;
    for (std::size_t i = 0; i < resolved->trains.size(); ++i) {
        const rail::SavedTrain& saved = save.trains[i];
        const rail::DirectedTrackPosition at = resolved->trains[i].at;
        if (saved.name == kPlayerName) {
            TrainSim& t = *sim.train;
            run.player->startAt(at);
            t.placeAt(t.front);
            t.heading = saved.heading;
            t.speed = saved.speed;
            ++placed;
            continue;
        }
        for (std::size_t k = 0; k < sim.traffic.size(); ++k) {
            TrafficTrain& t = sim.traffic[k];
            if (t.name() != saved.name) continue;
            WorldDriver* d = session.driverOf(k);
            if (!d) break;
            if (auto ok = d->resume(at); !ok) return Unexpected(ok.error());
            t.resumeWorld(saved.speed);
            ++placed;
        }
    }
    for (std::size_t k = 0; k < sim.traffic.size(); ++k)
        if (std::ranges::find(save.finished, sim.traffic[k].name()) != save.finished.end()) {
            if (WorldDriver* d = session.driverOf(k)) d->releaseAll();
            sim.traffic[k].finish();
        }
    session.afterStep(sim); // the signalling sees them where they are now
    int routes = 0;
    for (const u32 r : resolved->routes) {
        std::vector<u8> occupied(s.edges.size(), 0); // its edges are checked by the signalling's view (a train waiting at its signal is fine)
        if (!run.signals->routeOccupied(r) && run.interlocking->request(r, run.track->switches, occupied) == rail::Interlocking::Result::Set) ++routes;
    }
    run.control->update();
    return std::format("저장 불러옴: 열차 {}대, 전철기 {}개, 진로 {}개{}", placed, resolved->switches.size(), routes, resolved->migrated ? " (선로가 바뀌어 옮김)" : "");
}

} // namespace ots::world
