#pragma once
// The player's timetabled service (운행 모드, docs/traffic.md "운행 모드"): one service of the
// world's traffic.json driven by the player instead of an AI driver. Its way is planned as the AI
// train's would be (WorldDriver: a platform track of every stop, the switches and routes along it
// set by the traffic control), the player's train is put down at its first stop, and this keeps
// the score: when the train left each stop, when and where it stopped at the next, how late.
#include "world/WorldDriver.hpp"

#include "i18n/Catalog.hpp"

#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace ots {
class Simulation;
}

namespace ots::world {

class WorldService {
public:
    // `way`: the service's way, planned from the player's train coordinate `start` (the front at
    // its first stop); `catalog`: the stations' display names.
    WorldService(const WorldDriver& way, double start, const TrafficOptions& options, const i18n::Catalog& catalog);

    // After each simulation step: arrivals, departures, stations run through.
    void update(const Simulation& sim);
    // The HUD's lines (text, colour): the service, the next stop with its times, how late.
    [[nodiscard]] std::vector<std::pair<std::string, u32>> hudLines(const Simulation& sim) const;
    // What happened since the last call (an arrival, a departure, the end), for the HUD message.
    [[nodiscard]] std::vector<std::string> takeEvents() { return std::exchange(events_, {}); }
    [[nodiscard]] const std::string& name() const { return name_; }
    // A commuter train (전철, its vehicle's "commuter"): its door-closing announcement
    [[nodiscard]] bool commuter() const { return commuter_; }
    // Clock time it leaves its first stop.
    [[nodiscard]] std::optional<double> departure() const { return stops_.empty() ? std::nullopt : stops_.front().departure; }
    // The line under the timetable about the signal ahead (운전 허가, why its route waits; empty: none)
    void setSignalNote(std::string note) { signalNote_ = std::move(note); }
    [[nodiscard]] bool finished() const { return next_ >= stops_.size(); }


    struct Stop {
        std::string name; // display name
        double at = 0.0;  // the front's stopping point (train coordinate)
        std::optional<double> arrival, departure; // timetable (clock)
        std::optional<double> arrived, departed;  // as run
        double stopError = 0.0;                   // front past the stopping point (m) when stopped
        bool missed = false;                      // run through without stopping
    };
    [[nodiscard]] const std::vector<Stop>& stops() const { return stops_; }

    // How far a stop may lie from the stopping point and still count (m)
    static constexpr double kStopWindow = 15.0;

private:
    void event(std::string text);
    std::string name_;
    bool commuter_ = false;
    std::vector<Stop> stops_;
    std::size_t next_ = 0; // the stop it is at or heading for
    std::vector<std::string> events_;
    std::string signalNote_;
};

// "+1:23" (late), "-0:40" (early), "정시" (within 30 s)
[[nodiscard]] std::string delayText(double seconds);

} // namespace ots::world
