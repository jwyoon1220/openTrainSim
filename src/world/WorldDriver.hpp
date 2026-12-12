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
#include <unordered_map>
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

// The world's edges under the trains on it, worked out again only when the trains may have moved
// (Simulation::trafficEpoch: every step). An edge is taken when its stamp is the current one, so a
// new step costs the trains' chains, not a pass over every edge of the network.
class EdgeOccupancy {
public:
    const EdgeOccupancy& of(const Simulation& sim, std::size_t edges);
    [[nodiscard]] bool taken(std::size_t edge) const { return edge < stamp_.size() && stamp_[edge] == current_; }

private:
    u64 epoch_ = ~u64(0);
    u32 current_ = 0;
    std::vector<u32> stamp_;
};

class WorldDriver {
public:
    WorldDriver(WorldTrack& track, const WorldSignals& signals, WorldDispatch& dispatch, const TrafficOptions& options);
    // The path and the stops; puts the follower's start. Fails without a way from `from` to `to`.
    Expected<void> prepare(const rail::VehicleProfile& vehicle);
    [[nodiscard]] WorldFollower& follower() { return follower_; }
    [[nodiscard]] double pathLength() const { return length_; }
    void drive(TrafficTrain& t, const Simulation& sim);
    // Its start is free: no other world train on the edges of its first `length` m.
    // `occupied`: the world's edges under a train now (EdgeOccupancy, made once for every train
    // waiting to start, not each looking through all the trains).
    [[nodiscard]] bool startClear(const EdgeOccupancy& occupied) const;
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
        std::optional<double> departure; // a timetabled stop: not away before this clock time
        int doors = 0;                   // the platform's side of the train: −1 left, +1 right, 0 both (or none: `platform`)
        bool platform = false;           // a platform to open the doors to
    };
    bool terminal_ = false; // standing at its destination, doors open, until departAt_: then it leaves the railway
    // A timetabled train (options_.timetable, stations as facility addresses): its way runs over
    // a platform track of every stop, chosen leg by leg (the shortest, keeping to the line).
    // `passed`: the stops it can reach no platform of (it runs through them), or none to leave out
    Expected<rail::Path> timetablePath(rail::DirectedTrackPosition from, const std::vector<char>& avoid, rail::TrackPosition& end,
                                       std::vector<std::string>* passed = nullptr) const;
    Expected<rail::Path> timetablePathUncached(rail::DirectedTrackPosition from, const std::vector<char>& avoid, rail::TrackPosition& end,
                                               std::vector<std::string>& passed) const;
    [[nodiscard]] rail::PathRequest request(rail::DirectedTrackPosition from, rail::TrackPosition to, const std::vector<char>& avoid) const;
    std::vector<std::string> served_; // timetabled stops already served
    std::vector<std::string> warned_; // … and those it was told it cannot serve
    // entry signals on its path none of whose interlocking routes its path follows (the world's
    // routes are cut at 16 a signal, or lead to another platform track): nothing would ever clear
    // them, so the driver takes the way itself — its switches set, the trains on its way watched —
    // and passes them at caution
    std::vector<u32> unrouted_;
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
    // per edge (index): the path's steps on it (looked up for every other train every step: a
    // scan of the whole path was most of the start-up's warm-up)
    std::unordered_map<u32, std::vector<std::size_t>> stepsOn_;
    [[nodiscard]] const std::vector<std::size_t>& stepsOn(rail::EdgeHandle e) const {
        static const std::vector<std::size_t> none;
        const auto it = stepsOn_.find(e.index());
        return it == stepsOn_.end() ? none : it->second;
    }
    std::vector<Junction> junctions_;
    std::vector<Stop> stops_;
    double length_ = 0.0;
    std::size_t nextStop_ = 0;
    std::optional<double> departAt_; // standing at a stop until then
    bool started_ = false;
};

} // namespace ots::world
