#pragma once
// Player train dynamics with openBVE semantics: notched power / brake handles with delays
// and jerk limits, per-car motor acceleration averaged over the train mass, brake cylinder
// pressure → deceleration, rolling + aerodynamic resistance, gradient.
#include "bve/Controls.hpp"
#include "bve/Route.hpp"
#include "bve/Train.hpp"
#include "rail/Topology.hpp"
#include "sim/TrackFollower.hpp"

namespace ots {

struct CarPose {
    glm::dvec3 position{0.0};               // car centre, rail level
    glm::dvec3 X{1, 0, 0}, Y{0, 1, 0}, Z{0, 0, 1}; // side, up, forward
    double frontAxle = 0.0, rearAxle = 0.0;  // track positions
};

// One edge under a train: the train coordinate x (its `front`, rear()) maps to the edge's track
// position s = dir · x + k. The coordinate is the train's own and continuous: it starts as rail
// 0's track position (dir +1, k 0) and carries on along whatever track the train takes, so after
// a loop or a wye it no longer equals rail 0's (use mainPosition / routePosition for that).
struct TrainLink {
    u32 edge = 0;
    int dir = 1;
    double k = 0.0;
    [[nodiscard]] double s(double x) const { return double(dir) * x + k; }
    [[nodiscard]] double x(double s) const { return double(dir) * (s - k); }
};

class TrainSim {
public:
    TrainSim(const TrainDef& def, const Route& route);
    // `track`: centre line offset of the parallel track to start on (track graph routes).
    void placeAt(double frontTrackPosition, double track = 0.0);
    // Moves the train without touching its speed (collision clamp).
    void setFront(double frontTrackPosition);
    // The front moved, the cars not yet posed (a kinematic warm-up, nobody watching): setFront
    // once at its end poses them.
    void moveFront(double frontTrackPosition);
    // Puts the front at train coordinate x on the track graph, `link` mapping the coordinate to
    // the edge there (a remote train placed as its sender reports it); keeps the chain if it
    // already has that link.
    void placeOnLink(double x, const TrainLink& link);
    // Car poses for drawing the train at `frontTrackPosition`; the physics state stays.
    void showAt(double frontTrackPosition);
    void command(Command c);
    void update(double dt);

    // handles (requested)
    int reverser = 0;     // -1 back, 0 neutral, 1 forward
    bool lineDead = false; // in a neutral section (절연구간): no traction power
    // Which end is driven: +1 the end at `front` (larger track positions), −1 the one at rear()
    // after the driver changed ends (운전실 교대) to run towards smaller track positions.
    int heading = 1;
    // Changes ends: only at a standstill with the reverser in neutral. False if refused.
    bool changeEnds();
    // The end leading in the driving direction, and the driven car (index, pose facing the
    // driving direction).
    [[nodiscard]] double lead() const { return heading > 0 ? front : rear(); }
    [[nodiscard]] int driverCarIndex() const;
    [[nodiscard]] CarPose driverFrame() const;
    int powerNotch = 0, brakeNotch = 0;
    bool emergency = false;
    bool holdBrake = false, constSpeed = false;
    // safety system (train plugin) output: overrides the driver's handles while active.
    // Brake uses the plugin convention: max + 1 = emergency.
    bool safetyActive = false;
    int safetyReverser = 0, safetyPower = 0, safetyBrake = 0;
    bool safetyHoldBrake = false;
    [[nodiscard]] int effectiveReverser() const { return safetyActive ? safetyReverser : reverser; }
    [[nodiscard]] int effectivePower() const { return safetyActive ? safetyPower : powerNotch; }
    [[nodiscard]] int effectiveBrake() const { return safetyActive ? safetyBrake : (emergency ? maxBrake() + 1 : brakeNotch); }
    [[nodiscard]] bool effectiveEmergency() const { return effectiveBrake() > maxBrake(); }
    // actual (after delays)
    int powerActual = 0, brakeActual = 0;
    // physical state
    double speed = 0.0;        // m/s, along the track (negative = backwards)
    double acceleration = 0.0; // m/s²
    double front = 0.0;        // track position of the front of the train
    double odometer = 0.0;
    double brakeCylinder = 0.0, brakePipe = 0.0, mainReservoir = 0.0, straightAirPipe = 0.0; // kPa
    double motorAcceleration = 0.0;
    bool compressor = false;   // main reservoir compressor running
    // doors (0 closed … 1 open) and targets
    double leftDoors = 0.0, rightDoors = 0.0;
    bool leftDoorsTarget = false, rightDoorsTarget = false;
    bool hornPrimary = false, hornSecondary = false, headlights = false;
    std::vector<CarPose> cars;

    [[nodiscard]] const TrainDef& def() const { return def_; }
    [[nodiscard]] double rear() const { return front - length_; }
    [[nodiscard]] double length() const { return length_; }
    [[nodiscard]] int maxPower() const { return def_.spec.driverPowerNotches; }
    [[nodiscard]] int maxBrake() const { return def_.spec.driverBrakeNotches; }
    [[nodiscard]] bool doorsClosed() const { return leftDoors == 0.0 && rightDoors == 0.0 && !leftDoorsTarget && !rightDoorsTarget; }
    // Eye position / orientation of the driver (world).
    struct DriverView {
        glm::dvec3 position, X, Y, Z; // right, up, forward
    };
    [[nodiscard]] DriverView driverPose() const;

    // ---- track graph (routes with turnouts; empty network: rail 0 only)
    // Edges under the train, rear to front (ascending train coordinate).
    [[nodiscard]] const std::vector<u32>& trackChain() const { return chainEdges_; }
    [[nodiscard]] const std::vector<TrainLink>& links() const { return chain_; }
    [[nodiscard]] std::optional<u32> edgeAt(double trackPos) const;
    [[nodiscard]] std::optional<TrainLink> linkAt(double x) const;
    // Where train coordinate x lies on the track graph (edge i of route.network is EdgeHandle(i);
    // without a network, edge 0 is rail 0), facing `facing` in train coordinates (+1 towards the
    // front). Offsets are track positions of the edge's line from its start, clamped to the edge.
    // Read only: the physics still run on the train coordinate (docs/railway-world-architecture-spec.md, A2).
    [[nodiscard]] rail::DirectedTrackPosition positionAt(double x, int facing = 1) const;
    // The leading end, facing the driving direction.
    [[nodiscard]] rail::DirectedTrackPosition leadPosition() const { return positionAt(lead(), heading); }
    // Rail 0's track position under train coordinate x, from the edge there (none: x lies on
    // another line). Stations, speed limits and beacons are judged by it on every track of rail
    // 0's line. Unlike the train coordinate, it does not depend on how the train got there.
    [[nodiscard]] std::optional<double> mainPosition(double x) const;
    // mainPosition(x), or off rail 0's line the train coordinate (which carries on from where
    // the train left rail 0's line): the position stations, signals and the dispatcher see.
    [[nodiscard]] double routePosition(double x) const { return mainPosition(x).value_or(x); }
    // +1 if the train coordinate grows with rail 0's track position at the leading end, −1 if
    // against it (off rail 0's line: +1).
    [[nodiscard]] int routeDir() const;
    // The driving direction along rail 0's track positions (+1 towards larger): what signals,
    // stations and the train protection go by. `heading` is the train's own (which cab drives).
    [[nodiscard]] int routeHeading() const { return heading * routeDir(); }
    // Rail 0's track positions (routePosition) of the two ends, low to high.
    [[nodiscard]] std::pair<double, double> routeExtent() const;
    // Moves the train (speed untouched) so that its high (or low) end is at rail 0's track position s.
    void placeRouteEnd(bool high, double s);
    // Track positions (of the edge's line) of the part of the train on `edge`, low to high.
    [[nodiscard]] std::optional<std::pair<double, double>> span(u32 edge) const;
    // Some of the train stands on another line than rail 0's.
    [[nodiscard]] bool onBranch() const;
    // The line under the leading end (0: rail 0's).
    [[nodiscard]] u32 leadLine() const;
    // Pose of the track under the train at a track position (rail 0 without a network).
    [[nodiscard]] TrackPose trackPose(double trackPos) const;
    // Part of [a, b] under the train lies on the signalled main track (rail 0 and paths onto it).
    [[nodiscard]] bool occupiesMain(double a, double b) const;
    // The intervals of rail 0's main track it is on (what occupiesMain tests against): f(lo, hi).
    template <class F> void forEachMainSpan(F&& f) const;
    [[nodiscard]] bool frontOnMain() const;
    // Part of the train on `edge` within [lo, hi].
    [[nodiscard]] bool occupiesEdge(u32 edge, double lo, double hi) const;
    // It stands off the main track but inside a fouling zone of the main track within [a, b].
    [[nodiscard]] bool foulsMain(double a, double b) const;
    // Both trains stand on a common edge (they can meet).
    [[nodiscard]] bool sharesTrack(const TrainSim& other) const;
    // Lowest speed allowed by the turnout paths under the train (m/s).
    [[nodiscard]] double trackSpeedLimit() const;
    bool atBufferStop = false; // the last move ended at the end of a track
    // The switch positions it follows (Simulation::switchPositions); none: their initial positions.
    void useSwitches(const std::vector<u8>* positions) { switches_ = positions; }
    // Runs on another track than its Route's (world runtime): the follower maps the train
    // coordinate onto it. The Route-based queries above (chain, rail 0 positions) are then empty.
    void useFollower(TrackFollower* follower) { follower_ = follower; }
    [[nodiscard]] TrackFollower* follower() const { return follower_; }

private:
    void updateCars();
    void followTrack(); // extends / trims the chain after the front moved
    std::vector<TrainLink> chain_;
    std::vector<u32> chainEdges_;
    const std::vector<u8>* switches_ = nullptr;
    TrackFollower* follower_ = nullptr;
    double startTrack_ = 0.0;
    void stepHandles(double dt);
    const TrainDef& def_;
    const Route& route_;
    double length_ = 0.0;
    double powerTimer_ = 0.0, brakeTimer_ = 0.0;
    double motorTarget_ = 0.0;
    std::vector<double> carOffsets_; // car centre distance behind the train front
};

template <class F> void TrainSim::forEachMainSpan(F&& f) const {
    if (chain_.empty()) return f(rear(), front);
    for (const TrainLink& l : chain_)
        if (route_.network.edges[l.edge].main())
            if (const auto sp = span(l.edge)) f(sp->first, sp->second);
}

} // namespace ots
