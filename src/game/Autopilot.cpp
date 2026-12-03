#include "game/Autopilot.hpp"

#include "util/Text.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>

namespace ots {

Autopilot::Autopilot() {
    const char* over = std::getenv("OTS_AUTOPILOT_OVER");
    overGiven_ = over != nullptr;
    over_ = over ? parseDouble(over).value_or(-5.0) : -5.0;
}

void Autopilot::drive(Simulation& sim) {
    TrainSim& t = *sim.train;
    if (t.reverser != 1) t.command(Command::ReverserForward);
    if (const auto next = sim.nextStation) {
        const StationProgress& sp = sim.stations[*next];
        if (sp.arrived && !sp.departed) sim.time = std::max(sim.time, sim.route.stations[*next].departure.value_or(sim.time));
    }
    // the safety system knows limits we don't (ATP/TVM): when it overrides the handles, drive
    // 15 km/h under the speed it intervened at, relaxing 5 km/h every 500 m
    if (t.safetyActive && t.safetyBrake > 0 && t.safetyBrake > t.brakeNotch) {
        cap_ = std::min(cap_, std::max(10.0 / 3.6, std::abs(t.speed) - 15.0 / 3.6));
        capAt_ = t.odometer;
    }
    if (cap_ < 1e9) {
        const double relaxed = cap_ + (t.odometer - capAt_) / 500.0 * 5.0 / 3.6;
        if (relaxed > 330.0 / 3.6) cap_ = 1e9;
        else cap_ = relaxed, capAt_ = t.odometer;
    }
    double target = std::min({sim.speedLimit(), 300.0 / 3.6, overGiven_ ? 1e9 : cap_}) + over_ / 3.6;
    for (const auto& [d, v] : sim.trackLimitsAhead(t, 3000.0)) // brake for diverging turnouts ahead (0.5 m/s²)
        target = std::min(target, std::sqrt(v * v + 2.0 * 0.5 * std::max(0.0, d - 20.0)));
    const bool fast = std::abs(t.speed) > target;
    t.emergency = false;
    t.brakeNotch = fast ? 3 : 0;
    t.powerNotch = fast ? 0 : t.maxPower();
}

} // namespace ots
