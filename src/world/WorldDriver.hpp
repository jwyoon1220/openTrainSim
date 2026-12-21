#pragma once
// An AI train's driver on the world's railway (the world runtime; docs/traffic.md "세계 모드").
// Its way is the path finder's from `from` to `to` (rail::findPath). It drives by what the signals
// show: it keeps to the speed limits, stops at a red signal, keeps clear of the trains on its way,
// stops at the platforms of the stations it passes (a facility with a platform on its path) and
// ends at `to`. The routes of its way, the switches and the permission to pass a signal at danger
// are the traffic control's (WorldDispatcher), which reads what it needs of its way here.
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

class WorldControl;
class WorldDispatcher;

// Single-track working between the world's AI trains: a train leaving a stop claims the edges of
// its way to the next stop for the direction it runs them; a train of the other way cannot claim
// them until they are released (as the trains pass them). One step decides in train order, so
// two cannot claim one stretch at once.
//
// The traffic control the drivers answer to (docs/traffic.md "진로와 신호"): it sets the routes of
// their way and the switches (WorldDispatcher), a driver tells it when it replans or is done.
struct WorldDispatch {
    std::vector<std::array<int, 2>> holders; // per edge: claims running it forward, backward
    WorldDispatcher* dispatcher = nullptr;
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
    // `base`: the train coordinate at the start (path distances count from it; a driven train's
    // way for the player's timetabled service starts where the player's train is put down).
    Expected<void> prepare(const rail::VehicleProfile& vehicle, double base = 0.0);
    // Where its way starts (the front, facing the way it runs).
    [[nodiscard]] rail::DirectedTrackPosition start() const { return start_; }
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
    // Lets go of every stretch it holds, and of the routes set for it it has not run into.
    void releaseAll();
    // What a platform's train information board shows of it (route objects: boarddest …): none
    // when it does not stop at that platform ahead. `front`, `speed`: where the train is now.
    struct BoardView {
        std::string destination; // facility address of its last stop, or (named) the display name
        bool named = false;
        bool express = false;    // it runs through stations of its way
        int away = 0;            // stations between it and the platform (0: this one)
        enum State { Arrived = 1, Departed = 2, Approaching = 3 } state = Departed;
        double distance = 0.0;   // along its way to the platform (m)
        std::string place;       // facility address of the station `away` names (it alternates with it)
        std::string next;        // facility address of its next stop after the platform (none at its last)
    };
    // The next station of its way when it runs through it: that platform, how far, which way
    // the train runs (1 상행, -1 하행; the passing announcement)
    struct PassView {
        u32 platform;
        double distance;
        int direction;
    };
    [[nodiscard]] std::optional<PassView> nextPass(double front) const;
    // Its destination for the boards: the timetable's name ("광운대"), else its last stop's address.
    [[nodiscard]] std::string displayDestination() const {
        if (const std::string& n = options_.boardName; !n.empty()) return n.substr(0, n.find("행"));
        return stops_.empty() ? std::string() : stops_.back().name;
    }
    [[nodiscard]] bool namedDestination() const { return !options_.boardName.empty(); }
    [[nodiscard]] std::optional<BoardView> boardFor(u32 platform, double front, double speed) const;
    // It stopped at that platform and its front is now 30 to `within` m past it (방금 출발).
    [[nodiscard]] bool justLeft(u32 platform, double front, double within = 300.0) const;

    // ---- what the traffic control reads of its way (WorldDispatcher)
    // An interlocking route of its way, to be set before it comes to its entry signal
    struct RouteNeed {
        u32 route;
        double atSignal; // path distance of the entry signal
    };
    [[nodiscard]] const std::vector<RouteNeed>& routeNeeds() const { return routes_; }
    // A node of its way where a switch has to lie its way
    struct Junction {
        double at;                            // path distance of the node
        std::vector<rail::SwitchCond> states; // what the path needs there
        bool interlocked = false;             // some route sets a switch of it
    };
    [[nodiscard]] const std::vector<Junction>& junctions() const { return junctions_; }
    // The plan it follows (counts up as it replans: what was set for the old one is let go)
    [[nodiscard]] u64 planEpoch() const { return planEpoch_; }
    // Standing at an entry signal none of whose routes leads its way (the world's routes are cut at
    // 16 a signal, or lead to another platform track): the signal and how far it is
    struct Standing {
        u32 signal;
        double distance;
    };
    [[nodiscard]] std::optional<Standing> standing() const { return standing_; }
    // Its path from path distance `a` to `b` is free: no train on those edges and no set route over
    // them (the dispatcher lets it pass a signal at danger only over a free stretch)
    [[nodiscard]] bool stretchFree(double a, double b) const;
    // The dispatcher's permission to pass `signal` at danger and run on slowly up to path distance `until`
    void permit(u32 signal, double until) { permitted_.push_back(signal), permitUntil_ = until; }
    // Path distance `s` lies within the stretch it was let run (no route sets the switches there)
    [[nodiscard]] bool permittedAt(double s) const { return s <= permitUntil_; }
    // Why the dispatcher has not set a route it asked for (OTS_TRAFFIC_TRACE)
    void note(std::string text) { note_ = std::move(text); }
    [[nodiscard]] const std::string& name() const { return options_.name; }
    [[nodiscard]] const std::string& noteText() const { return note_; }
    // 운행 모드: the player drives this way on `driven` (front at path distance `front`). Whether it
    // stands at an entry signal none of whose routes is its way (as drive() finds for an AI train),
    // so the dispatcher lets it pass after a while; true: it may pass `signal` now (운전 허가).
    void observeDriven(const WorldFollower& driven, double front, double speed);
    [[nodiscard]] std::optional<u32> permittedSignalAhead(const WorldFollower& driven, double front) const;

    // A stop of its way (after the start), the last its destination
    struct Stop {
        double at; // path distance where the front stops
        std::string name;
        std::optional<double> departure; // a timetabled stop: not away before this clock time
        int doors = 0;                   // the platform's side of the train: −1 left, +1 right, 0 both (or none: `platform`)
        bool platform = false;           // a platform to open the doors to
        std::optional<double> arrival;   // a timetabled stop: its arrival time (clock)
    };
    [[nodiscard]] const std::vector<Stop>& stops() const { return stops_; }

private:
    rail::DirectedTrackPosition start_{};
    // How far short of a platform's far end a train's front stops: 2 m at screen doors (the doors
    // end there and their doorways, every 5 m from it, line up with a 20 m car's four doors),
    // else 10 m (정지위치표지)
    [[nodiscard]] static double stopShort(const rail::PlatformDef& pf) { return pf.screenDoors ? 2.0 : 10.0; }
    // The path from `from` (train coordinate `base` there) and everything along it.
    Expected<void> plan(rail::DirectedTrackPosition from, double base, const std::vector<char>& avoid);
    bool claimToNextStop(double at, const Simulation& sim, const TrainSim& self);
    void releaseBehind(double rear);
    [[nodiscard]] bool lies(const Junction& j) const;
    bool offWay_ = false;                           // its front left its path: it stops, and finds a way on from there
    double nextReplan_ = 0.0;
    std::vector<RouteNeed> routes_;
    u64 planEpoch_ = 0;
    std::string note_;
    std::optional<Standing> standing_;
    void releaseUnused();
    // The dispatcher's permission (운전 허가) at an entry signal none of whose routes is its way:
    // the signals it may pass at danger, and up to where it runs slowly beyond the last
    std::vector<u32> permitted_;
    double permitUntil_ = -1.0;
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
    // entry signals on its path none of whose interlocking routes its path follows: nothing will
    // clear them for it, so it stands at them for the dispatcher's permission (permitted_)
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
    std::vector<std::pair<double, std::string>> passes_; // (path distance past the named track, station) of the stations it runs through on one
    struct StationOnWay {
        double at;          // path distance where a train's front stops at its platform
        std::string facility;
        u32 platform;
        bool stops;         // it stops there
    };
    std::vector<StationOnWay> stations_; // every station whose platform the path runs along, in order
    double length_ = 0.0;
    std::size_t nextStop_ = 0;
    std::optional<double> departAt_; // standing at a stop until then
    bool started_ = false;
};

} // namespace ots::world
