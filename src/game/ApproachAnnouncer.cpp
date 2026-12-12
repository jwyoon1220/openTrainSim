#include "game/ApproachAnnouncer.hpp"

#include "audio/SoundManager.hpp"
#include "phx/core/Log.hpp"
#include "sim/World.hpp"
#include "util/Paths.hpp"

namespace ots {

void ApproachAnnouncer::update(const Simulation& sim, SoundManager& sound, const glm::dvec3& listener) {
    state_.resize(sim.traffic.size());
    for (std::size_t i = 0; i < sim.traffic.size(); ++i) {
        const TrafficTrain& t = sim.traffic[i];
        State& st = state_[i];
        if (!t.active() || !t.approach || t.options().approachSound.empty()) continue;
        const TrafficTrain::Approach& a = *t.approach;
        if (a.stop != st.stop) st = State{a.stop}; // a new stop ahead: announce it afresh
        if (st.announced || a.distance > kApproach) continue;
        // once, as it comes within kApproach of the stop; heard only on (near) that platform (a
        // train already nearer when the listener arrives is not announced late)
        st.announced = true;
        if (glm::length(a.at - listener) < kHeard && a.distance > 0.5 * kApproach) {
            sound.playAt(t.options().approachSound, a.at + glm::dvec3(0.0, 4.0, 0.0), 1.0, 60.0);
            phx::log::info("Announce {} approaching {}: {}", t.name(), a.stop, pathString(t.options().approachSound.filename()));
        }
    }
}

} // namespace ots
