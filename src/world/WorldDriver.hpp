#pragma once
// An AI train's driver on the world's railway (the world runtime; docs/traffic.md "세계 모드").
// Its way is the path finder's from `from` to `to` (rail::findPath); ahead of it the driver sets
// the switches its path needs, keeps to the speed limits, the signals (world/WorldSignals) and
// clear of trains on its way, stops at the platforms of the stations it passes (a facility with a
// platform on its path) and ends at `to`.
//
// The train's coordinate starts at 0 at `from` and, as it runs along its path with the switches
// set so, is its distance along the path.
#include "rail/PathFinder.hpp"
#include "sim/Traffic.hpp"
#include "world/WorldSignals.hpp"

#include <array>
#include <string>
#include <vector>

namespace ots {
class Simulation;
class TrainSim;
}

namespace ots::world {

// Single-track working between the world's AI trains: a train leaving a stop claims the edges of
// its way to the next stop for the direction it runs them; a train of the other way cannot claim
// them until they are released (as the trains pass them). One step decides in train order, so
// two cannot claim one stretch at once.
struct WorldDispatch {
    std::vector<std::array<int, 2>> holders; // per edge: claims running it forward, backward
    explicit WorldDispatch(std::size_t edges) : holders(edges, {0, 0}) {}
};

class WorldDriver {
public:
    WorldDriver(WorldTrack& track, const WorldSignals& signals, WorldDispatch& dispatch, const TrafficOptions& options);
    // The path and the stops; puts the follower's start. Fails without a way from `from` to `to`.
    Expected<void> prepare(const rail::VehicleProfile& vehicle);
    [[nodiscard]] WorldFollower& follower() { return follower_; }
    [[nodiscard]] double pathLength() const { return length_; }
    void drive(TrafficTrain& t, const Simulation& sim);
    // A loaded save: on from `at` (its front) to `to` again, claims dropped (the dispatch is
    // rebuilt as it runs on). Fails without a way on.
    Expected<void> resume(rail::DirectedTrackPosition at);
    // Lets go of every stretch it holds.
    void releaseAll();

private:
    // The path from `from` (train coordinate `base` there) and everything along it.
    Expected<void> plan(rail::DirectedTrackPosition from, double base, const std::vector<char>& avoid);
    bool claimToNextStop(double at, const Simulation& sim, const TrainSim& self);
    void releaseBehind(double rear);
    struct Junction {
        double at;                            // path distance of the node
        std::vector<rail::SwitchCond> states; // what the path needs there
        bool set = false;
    };
    struct Stop {
        double at; // path distance where the front stops
        std::string name;
    };
    WorldTrack& track_;
    const WorldSignals& signals_;
    WorldDispatch& dispatch_;
    rail::VehicleProfile vehicle_;
    rail::TrackPosition to_;
    std::vector<std::pair<std::size_t, bool>> claimed_; // (edge, backward) held
    bool replanned_ = false;  // took another way to the next stop (its main was taken)
    TrafficOptions options_;
    WorldFollower follower_;
    rail::Path path_;
    std::vector<double> stepStart_; // path distance where each step begins
    std::vector<Junction> junctions_;
    std::vector<Stop> stops_;
    double length_ = 0.0;
    std::size_t nextStop_ = 0;
    std::optional<double> departAt_; // standing at a stop until then
    bool started_ = false;
};

} // namespace ots::world
