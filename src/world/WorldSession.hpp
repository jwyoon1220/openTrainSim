#pragma once
// A Simulation running on a compiled world (the world runtime): the player's train on its
// follower, the AI trains of the world's traffic.json ("from", "to") on world drivers, the
// signalling fed with every train after each step, the next signal for the HUD and the train
// protection. Used by the game and by ots_check.
#include "world/WorldDriver.hpp"
#include "world/WorldRun.hpp"

#include "safety/Safety.hpp"

#include <map>
#include <memory>
#include <vector>

namespace ots {
class Simulation;
}

namespace ots::world {

// The route a Simulation needs beside the world: empty (one block, so per-block lookups stay in
// range), on the map where the world starts.
[[nodiscard]] Route emptyRoute(const WorldRun& run, const std::filesystem::path& file);
// The kilometre post at a track position ("<line> <origin> 기점 12k345"): the first line reference
// covering it, preferring `lastRef` (updated) while it still does. None: no reference covers it.
[[nodiscard]] std::optional<std::string> kilometrePostAt(const WorldRun& run, rail::TrackPosition at, u32& lastRef);

class WorldSession {
public:
    explicit WorldSession(WorldRun& run) : run_(run), dispatch_(run.snapshot->edges.size()) {}
    // Before Simulation::start(): the player's follower, a driver for each AI train (those
    // without a way are left out, with a warning), the signal hook.
    void attach(Simulation& sim);
    // (Also places the other players' trains from their world positions: Simulation::remoteWorldHook.)
    // After each simulation step: the signalling sees every train where it is.
    void afterStep(const Simulation& sim);
    [[nodiscard]] const std::vector<std::unique_ptr<WorldDriver>>& drivers() const { return drivers_; }
    // The driver of Simulation::traffic[i] (null: it has none, left out).
    [[nodiscard]] WorldDriver* driverOf(std::size_t traffic) const {
        for (std::size_t k = 0; k < drivers_.size(); ++k)
            if (driverTraffic_[k] == traffic) return drivers_[k].get();
        return nullptr;
    }

private:
    // The player's receivers' view, rebuilt each step (tracksideHook).
    void buildTrackside(const Simulation& sim);
    WorldRun& run_;
    WorldDispatch dispatch_;
    std::vector<Section> sections_;
    std::vector<safety::PathSection> path_;
    safety::TravelProfile travel_;
    // other players' trains (multiplayer): a follower each, anchored at a received state
    struct Remote {
        std::unique_ptr<WorldFollower> follower;
        u64 tick = ~u64(0);
    };
    std::map<u32, Remote> remotes_;
    mutable std::map<const TrainSim*, u32> lastRef_; // per train: the line reference its km post came from
    std::vector<std::unique_ptr<WorldDriver>> drivers_;
    EdgeOccupancy startOccupancy_; // the edges under the trains, for the trains waiting to start
    std::vector<std::size_t> driverTraffic_; // per driver: its index in Simulation::traffic
};

} // namespace ots::world
