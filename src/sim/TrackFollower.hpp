#pragma once
// The track a TrainSim runs on, when it is not a Route's (docs/railway-world-architecture-spec.md
// §6.1, the world runtime: world/WorldFollower runs a train on a compiled RailSnapshot). The train
// keeps its own continuous coordinate x (TrainSim::front, rear()); the follower maps it onto the
// track as the switches are set, and gives the track's pose under any x.
//
// Without a follower a TrainSim runs on its Route as before (rail 0, the TrackNetwork).
#include "bve/Route.hpp"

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
    // Gauge under the train (m): the cant's roll.
    [[nodiscard]] virtual double gauge() const = 0;
};

} // namespace ots
