#pragma once
// AI trains (docs/traffic.md): other trains on rail 0, same direction, driven by a simple
// driver that obeys signals, speed limits and its (shifted) timetable, stops at stations and
// leaves the route at its terminal. Defined by the route's Route.RunInterval and by
// <route>.traffic.json.
#include "sim/Train.hpp"

#include <glm/glm.hpp>
#include "util/Expected.hpp"

#include <filesystem>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ots {

// The dispatcher's order to one train (the CTC, docs/ctc.md "열차 지시"): every train, AI or driven.
// AI drivers obey it; a driven train sees it on its HUD.
struct TrainOrder {
    enum class Kind : u8 {
        None,
        Stop,    // 정지: stop now and stay
        Hold,    // 출발 보류: once standing, stay
        Proceed, // 출발 허가: leave the stop now (dwell cut short); one-shot, then None
    } kind = Kind::None;
    std::optional<double> speedLimit; // 서행: m/s
    [[nodiscard]] bool any() const { return kind != Kind::None || speedLimit.has_value(); }
};
[[nodiscard]] std::string orderText(const TrainOrder& o); // "정지", "서행 30", … ("" none)

class Simulation;

struct StationProgress {
    bool arrived = false, doorsOpened = false, departed = false, passed = false;
    double arrivalTime = -1.0;
    double stopError = 0.0; // metres from the stop point when stopped
};

// One stop of a timetabled train (traffic.json "stations" for a kind of service, or a service's
// own "stops"): a station by its name, facility address or shown name, its clock times there
// (seconds since midnight; either may be absent) and, in a world, the platform it stops at.
struct TimedStop {
    std::string station;
    std::optional<double> arrival, departure;
    // World mode: the platform it stops at, by its number in the station (platforms.json
    // "number") or its id ("p3"); empty: the one its way reaches soonest. Its way (and so the
    // switches set for it) runs along that platform.
    std::string platform;
    // A station it runs through on a given track ("stations" "pass": its track number in the
    // station, attributes "track"; world mode): not a stop, a point its way passes. Without one a
    // train runs through on the main line (본선).
    bool pass = false;
    std::string track;
};

struct TrafficOptions {
    std::string name;
    // A timetabled train (docs/traffic.md "운행시간표"): it starts at the first stop (leaving at its
    // departure), stops only at these stations, never leaves one before its departure time, and
    // leaves the railway after the last. Empty: the route's timetable, shifted (interval/departure).
    std::vector<TimedStop> timetable;
    // Platform announcement of this train at the stations it stops at, 600 m out (its
    // destination; traffic.json "announcements"; empty: none).
    std::filesystem::path approachSound;
    // What the platforms' train information boards call it (its announcement key: "광운대행",
    // "천안행 급행"; empty: its last stop's name, express by the stations it runs through).
    std::string boardName;
    bool doors = true; // opens its doors at its stops (false: a freight train)
    // A commuter train (전철; traffic.json vehicle "commuter"): closing its doors plays the
    // operator's door-closing announcement in its cars (world.json "operator.doorChime").
    bool commuter = false;
    // Timetable shift in seconds: > 0 runs that much earlier (preceding train), < 0 later
    // (following). Route.RunInterval semantics.
    double interval = 0.0;
    std::optional<double> departure;          // instead of an interval: clock time (s) it leaves `station`
    std::optional<std::size_t> station;       // start station (default: the player's)
    double maxSpeed = std::numeric_limits<double>::infinity(); // m/s
    bool stops = true;                        // false: runs through every station
    std::optional<double> dwell;              // minimum stop (s), default: the station's
    // Stations (names) where it takes the side track (대피; traffic.json "stations" "siding"):
    // the facing switch before the station is thrown for it, and it leaves the side track only when the main line behind and
    // ahead of the junction is clear (Simulation::routeSidings).
    std::vector<std::string> sidings;
    // +1 up (towards larger track positions, the route's own way), −1 down: driven from the
    // other end, stations in reverse order from the last one, the down signals.
    int direction = 1;
    // World runtime (traffic.json of a compiled world): where it runs from and to, a facility
    // address or an edge position (world/WorldDriver).
    std::string from, to;
    // A flying start (traffic.json "at", "speed"): it appears with its front at this track
    // position already running at this speed (m/s), not at a station — a train passing by.
    std::optional<double> startAt;
    double startSpeed = 0.0;
};

class TrafficTrain {
public:
    enum class State : u8 { Waiting, Running, Done };

    TrafficTrain(const TrainDef& def, const Route& route, TrafficOptions options);

    [[nodiscard]] const std::string& name() const { return options_.name; }
    [[nodiscard]] const TrafficOptions& options() const { return options_; }
    [[nodiscard]] int direction() const { return dir_; }
    [[nodiscard]] std::size_t line() const { return line_; }
    // The speed its driver wants now (m/s; 0 while it holds): a train run without its traction
    // and brake model (Simulation::mesoDistance) goes by this.
    [[nodiscard]] double targetSpeed() const { return target_; }
    // A world driver's wanted speed (its handles are set apart), for the kinematic run above.
    void setTargetSpeed(double v) { target_ = v; }
    // The next station it stops at ahead, as its driver sees it (none: no stop ahead): what the
    // platform announcements go by (game/ApproachAnnouncer).
    struct Approach {
        std::string stop;           // the station (route station name, or facility address)
        double distance = 0.0;      // metres to its stopping point
        glm::dvec3 at{0.0};         // the stopping point, engine coordinates (set within 1.5 km)
    };
    std::optional<Approach> approach;
    // The switch thrown for it to enter a side track (released once it has passed it).
    std::optional<std::size_t> sidingSwitch;
    // The single-track stretch it may run into next (Simulation::grantStretches).
    std::optional<std::size_t> grant;
    [[nodiscard]] State state() const { return state_; }
    [[nodiscard]] bool active() const { return state_ == State::Running; }
    [[nodiscard]] const TrainSim& train() const { return *train_; }
    [[nodiscard]] TrainSim& train() { return *train_; }
    [[nodiscard]] const std::vector<StationProgress>& progress() const { return progress_; }
    [[nodiscard]] std::optional<std::size_t> stoppedAt() const { return stop_ ? std::optional(stop_->station) : std::nullopt; }

    // Timetable and start station, given the player's start (clock, station). Returns when
    // the train appears.
    double schedule(double clock, std::optional<std::size_t> playerStation);
    [[nodiscard]] double spawnTime() const { return spawnTime_; }
    [[nodiscard]] bool due(double clock) const { return state_ == State::Waiting && clock >= spawnTime_; }
    [[nodiscard]] double spawnFront() const; // where its front stands when it appears
    // Appears at its start station, doors open, waiting for its departure time.
    void spawn(double clock);
    // Not yet running after all (it would stand inside the player): enter later.
    void postpone(double clock);
    // One driver decision (handles, doors); physics runs separately.
    void drive(const Simulation& sim);
    // World runtime: it runs on `follower` (put down where the driver says), driven by `driver`
    // instead of the route's driver.
    void useWorld(TrackFollower* follower, std::function<void(TrafficTrain&, const Simulation&)> driver) {
        worldFollower_ = follower, worldDriver_ = std::move(driver);
    }
    [[nodiscard]] bool onWorld() const { return worldFollower_ != nullptr; }
    // World runtime: whether its start is free to appear on (none: always)
    std::function<bool(const Simulation&)> worldStartClear;
    void finish() { state_ = State::Done; } // left the railway (world driver)
    TrainOrder order; // the dispatcher's (drive() obeys it)
    // Puts a world train on its follower now, running at `speed` (a loaded save; its driver has
    // put the follower's start).
    void resumeWorld(double speed);

private:
    struct Stop {
        std::size_t station;
        double departAt; // clock time the doors close and it may leave
    };
    void trackSignalSpeed(const Simulation& sim, std::optional<std::size_t> section);
    void serveStop(const Simulation& sim);
    [[nodiscard]] std::optional<std::size_t> nextStop(const Simulation& sim);
    [[nodiscard]] bool tryArrive(const Simulation& sim, std::size_t station);
    [[nodiscard]] double departureAt(std::size_t station, double arrival) const;
    [[nodiscard]] bool stopsAt(std::size_t station) const;
    // a timetabled train: per route station, its stop there (none: it runs through)
    std::vector<std::optional<TimedStop>> timed_;
    std::optional<std::size_t> lastStop_;
    [[nodiscard]] double stopPosition(std::size_t station) const;
    void setHandles(double target, double neededDeceleration, double brakeRate);
    void hold();

    TrafficOptions options_;
    const Route& route_;
    std::unique_ptr<TrainSim> train_;
    std::vector<StationProgress> progress_;
    int dir_ = 1; // options_.direction
    TrackFollower* worldFollower_ = nullptr;
    std::function<void(TrafficTrain&, const Simulation&)> worldDriver_;
    double target_ = 0.0;
    std::size_t line_ = 0; // the signalled track it runs on (a down train on a double track's down line)
    State state_ = State::Waiting;
    double timeOffset_ = 0.0; // its station times = timetable − timeOffset
    double spawnTime_ = 0.0;
    std::optional<std::size_t> startStation_;
    std::optional<Stop> stop_;
    // Route.Signal speed: the aspect seen when passing a signal applies until the next one.
    std::optional<std::size_t> section_;
    double signalSpeed_ = std::numeric_limits<double>::infinity(), aheadSignalSpeed_ = std::numeric_limits<double>::infinity();
};

// ------------------------------------------------------------------ traffic.json
// "services" (운행시간표) expand into one entry per train run; "vehicles" name the train folders.
struct TrafficEntry {
    std::filesystem::path trainFolder; // empty = the player's train
    TrafficOptions options;
};

struct TrafficConfig {
    bool routeIntervals = true; // also use Route.RunInterval
    std::vector<TrafficEntry> trains;
};

// "<route stem>.traffic.json" beside the route, or empty.
std::filesystem::path findTrafficFile(const std::filesystem::path& routeFile);
Expected<TrafficConfig> loadTrafficConfig(const std::filesystem::path& file);

// "HH:MM:SS", "HH:MM" or openBVE "HH.MMSS" → seconds since midnight.
std::optional<double> parseClock(std::string_view s);

} // namespace ots
