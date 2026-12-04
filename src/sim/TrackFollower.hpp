#pragma once
// The track a TrainSim runs on, when it is not a Route's (docs/railway-world-architecture-spec.md
// §6.1, the world runtime: world/WorldFollower runs a train on a compiled RailSnapshot). The train
// keeps its own continuous coordinate x (TrainSim::front, rear()); the follower maps it onto the
// track as the switches are set, and gives the track's pose under any x.
//
// Without a follower a TrainSim runs on its Route as before (rail 0, the TrackNetwork).
#include "bve/Route.hpp"
#include "rail/Handle.hpp"

#include <optional>

namespace ots {

class TrackFollower {
public:
    virtual ~TrackFollower() = default;
    // The train was put down with its front at x (TrainSim::placeAt): begin anew.
    virtual void place(double front, double length) = 0;
    // After the front moved to x: run onto the next tracks ahead and behind as the switches are
    // set, drop those the train has left. At the end of a track (a buffer stop) the front is
    // held back to it: the front it may have, and whether it stopped there.
    struct Moved {
        double front = 0.0;
        bool buffer = false;
    };
    virtual Moved follow(double front, double length) = 0;
    // The track under x: position and axes in engine coordinates (x right, y up, z forward),
    // forward along growing x; curvature, pitch and cant signed for that direction.
    [[nodiscard]] virtual TrackPose pose(double x) const = 0;
    // The lowest speed limit of the track under [rear, front] (m/s; infinity: none).
    [[nodiscard]] virtual double speedLimit(double rear, double front) const = 0;
    // Whether the overhead line feeds the train over [rear, front]: false while any of it is in a
    // neutral section (절연구간), where the traction power is cut.
    [[nodiscard]] virtual bool powered(double rear, double front) const { (void)rear, (void)front; return true; }
    // Gauge under the train (m): the cant's roll.
    [[nodiscard]] virtual double gauge() const = 0;
    // Where x is on a compiled railway (edge index, offset along it, whether growing x runs
    // against the edge): what other players receive (multiplayer, world runtime). None: no graph.
    struct GraphPosition {
        u32 edge = 0;
        double offset = 0.0;
        bool backward = false;
    };
    [[nodiscard]] virtual std::optional<GraphPosition> graphPosition(double x) const { (void)x; return std::nullopt; }
};

} // namespace ots
