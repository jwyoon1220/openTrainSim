#pragma once
// Test drive (--autopilot): departs, then holds the speed a little under the limit, braking for
// diverging turnouts and backing off where the safety system intervened.
#include "sim/World.hpp"

namespace ots {

class Autopilot {
public:
    Autopilot();
    void drive(Simulation& sim);

private:
    double cap_ = 1e9, capAt_ = 0.0; // the speed the safety system tolerated, and where
    double over_;                    // OTS_AUTOPILOT_OVER: run this much over the limit (km/h)
    bool overGiven_;
};

} // namespace ots
