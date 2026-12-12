#pragma once
// Platform announcements of AI trains (docs/traffic.md "진입 방송"): where the listener stands on
// a platform, a train that will stop there is announced once, 600 m out: its destination's
// announcement (the chime and the voice in one file, traffic.json "announcements").
#include <glm/glm.hpp>

#include <string>
#include <vector>

namespace ots {

class Simulation;
class SoundManager;

class ApproachAnnouncer {
public:
    // After the simulation step, before the sound's update. `listener`: the camera (engine
    // coordinates).
    void update(const Simulation& sim, SoundManager& sound, const glm::dvec3& listener);

    static constexpr double kApproach = 600.0; // m before the stop: the announcement
    static constexpr double kHeard = 300.0;    // the listener within this of the stopping point

private:
    struct State {
        std::string stop;           // the stop the flags are for
        bool announced = false;
    };
    std::vector<State> state_; // per traffic train
};

} // namespace ots
