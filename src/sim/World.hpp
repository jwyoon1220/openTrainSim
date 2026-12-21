#pragma once
// Simulation state shared by the game and the renderer: clock, player train, signal sections,
// station progress, and the variables that .animated function scripts read.
#include "bve/FunctionScript.hpp"
#include "safety/Safety.hpp"
#include "sim/Plugin.hpp"
#include "sim/Traffic.hpp"
#include "sim/Train.hpp"

#include <deque>
#include <optional>
#include <functional>
#include <memory>
#include <string>
#include <utility>

namespace ots {

// Who drives a train: this machine's physics, a network peer (state received, interpolated
// only), or the AI (TrafficTrain).
enum class TrainSource : u8 { Local, Remote, Ai };

// One received state of a remote train (multiplayer); the sender's tick orders them.
struct RemoteTrainState {
    u64 tick = 0;
    double front = 0.0, speed = 0.0, acceleration = 0.0; // front: rail 0's track position of the high end (older peers)
    int reverser = 0, power = 0, brake = 0;
    double leftDoors = 0.0, rightDoors = 0.0;
    bool hornPrimary = false, hornSecondary = false, headlights = false;
    // Where the train is on the track graph (docs/railway-world-architecture-spec.md A6): the
    // sender's own train coordinate of its front and the link under it (s = dir · x + k on edge).
    // None from older peers: they are placed by `front` on rail 0.
    struct Track {
        u32 edge = 0;
        int dir = 1;
        double k = 0.0, x = 0.0;
    };
    std::optional<Track> track;
    // … on a compiled world (the world runtime): the edge position of the front, which way the
    // sender's train coordinate x grows there, and x. None: not in world mode.
    struct World {
        u32 edge = 0;
        double offset = 0.0;
        bool backward = false;
        double x = 0.0;
    };
    std::optional<World> world;
};

// Another player's train. Its physics run on its owner's machine; here it is placed from the
// received states, interpolated kRemoteDelayTicks behind the newest one.
struct PlayerTrain {
    u32 id = 0;
    TrainSource source = TrainSource::Remote;
    std::string name;
    std::unique_ptr<TrainSim> train;
    std::vector<StationProgress> stations;
    std::deque<RemoteTrainState> states; // ascending tick
    bool present = false;                // first state received
    TrainOrder order;                    // the dispatcher's, as last given (shown on the CTC)
};

// Dispatcher order for one signal section (human or automatic dispatcher). None leaves the
// signalling to the interlocking (the departure-signal hold included).
enum class DispatchOrder : u8 {
    None,
    Hold,    // signal at danger: no departure / entry
    Proceed, // departure permitted: lifts the station departure hold
    Stop,    // stop at once: danger, and trains in the section are told to stop
};
struct SectionDispatch {
    DispatchOrder order = DispatchOrder::None;
    std::optional<double> speedLimit; // m/s, restricted speed in this section
};
// Everything that changes the shared state carries the tick it took effect on (replay, network).
struct SimEvent {
    enum class Kind : u8 { Dispatch, PlayerJoined, PlayerLeft, Switch } kind;
    u64 tick = 0;
    u32 subject = 0; // section index / player id / switch index
    DispatchOrder order = DispatchOrder::None;
    std::optional<double> speedLimit;
    bool remote = false; // came from the network (server / human dispatcher)
};

class Simulation {
public:
    Simulation(const Route& route, const TrainDef& train);
    // Puts the train at a station's stop point (first stopping station by default) and sets
    // the clock as openBVE does.
    void start(std::optional<std::size_t> station = std::nullopt);
    // Fixed simulation step (60 Hz). update() is the step; Game accumulates frame time and
    // calls step() as often as needed, then interpolate() for drawing.
    static constexpr double kStep = 1.0 / 60.0;
    static constexpr u64 kRemoteDelayTicks = 6; // 100 ms behind the newest remote state
    void step() { update(kStep); }
    void update(double dt);
    u64 tick = 0;
    // Positions for drawing `alpha` (0..1) of the way from the previous step to the current
    // one. Leaves the physics state untouched (car poses are derived from it again each step).
    void interpolate(double alpha);
    // Hash of the state that must be equal on every run with the same inputs (determinism test).
    [[nodiscard]] u64 stateHash() const;

    // Multiplayer: other players' trains.
    PlayerTrain& addPlayer(u32 id, std::string name, const TrainDef& def, TrainSource source = TrainSource::Remote);
    void removePlayer(u32 id);
    void pushRemoteState(u32 id, const RemoteTrainState& s);
    // The local train's state as other players receive it (tick: this simulation's).
    [[nodiscard]] RemoteTrainState localState() const;
    [[nodiscard]] PlayerTrain* player(u32 id);
    std::vector<PlayerTrain> players;

    // Dispatcher: per-section orders (index = section).
    void dispatch(std::size_t section, DispatchOrder order, std::optional<double> speedLimit = std::nullopt, bool remote = false);
    std::vector<SectionDispatch> dispatchState;
    std::vector<SimEvent> events; // newest last; the consumer clears it
    [[nodiscard]] bool stopOrdered() const; // a Stop order covers the local train
    // The local train on the track (default) or not there at all (checks of AI traffic alone):
    // absent, it neither moves nor counts for signals, separation or the stretches.
    void setPlayerPresent(bool present) { playerPresent_ = present; }
    [[nodiscard]] bool playerOnTrack() const { return playerPresent_; }

    // Switches (route.network.switches): thrown by the driver (next one ahead), the dispatcher
    // or the network. Refused (false) while a train stands on the switch.
    std::vector<u8> switchPositions; // per route.network.switches: 0 normal, 1 reverse
    std::vector<f32> switchThrow;    // the blades on their way: 0 normal … 1 reverse (drawing)
    static constexpr double kSwitchThrowSeconds = 4.0;
    bool setSwitch(std::size_t index, bool reverse, bool remote = false);
    [[nodiscard]] bool switchLocked(std::size_t index) const;
    struct SwitchAhead {
        std::size_t index;
        double distance; // m from the front (or the rear when reversing)
    };
    // The next facing switch on the player's way (direction of the reverser), within range.
    [[nodiscard]] std::optional<SwitchAhead> switchAhead(double range = 2000.0) const;
    // Track speed restrictions on a train's way ahead as the switches are set (turnout paths,
    // buffer stops: speed 0): (distance from the front, speed m/s).
    [[nodiscard]] std::vector<std::pair<double, double>> trackLimitsAhead(const TrainSim& t, double range) const;
    // AI trains. Add before start(): start() places them (preceding trains are simulated
    // forward to where they would be at the start time).
    void addTraffic(const TrainDef& def, TrafficOptions options) {
        traffic.emplace_back(def, route, std::move(options)).train().useSwitches(&switchPositions);
    }
    std::vector<TrafficTrain> traffic;
    // Meso simulation (spec D19): AI trains farther than this from the player's train (rail 0's
    // track positions; every one while the player is not on the track) move by their driver's
    // target speed with the train's top acceleration and service deceleration, without the
    // traction and brake model. 0: off (every train in full).
    double mesoDistance = 0.0;
    // Meso trains nearer the camera than this (the view distance) have their cars posed from where
    // their front is each frame (no physics), so the far view (to 32 km) still shows them.
    double poseDistance = 0.0;
    // Changes whenever the trains may have moved or one appeared (each traffic update, each spawn):
    // what is worked out from where all the trains are can be kept while it stays the same.
    u64 trafficEpoch = 0;
    // Every train on the route now: f(const TrainSim&, const std::vector<StationProgress>&, bool player).
    template <class F>
    void forEachTrain(F&& f) const {
        if (playerPresent_) f(std::as_const(*train), stations, true);
        for (const PlayerTrain& p : players)
            if (p.present) f(std::as_const(*p.train), p.stations, true);
        for (const TrafficTrain& t : traffic)
            if (t.active()) f(t.train(), t.progress(), false);
    }
    // Safety-system plugin from the train's ats.cfg (managed openBVE plugin via Mono).
    // Sets pluginStatus either way.
    Expected<void> startPlugin(const std::filesystem::path& hostExe);
    // openBVE VirtualKeys (S = 0, A1 = 1 … L = 15) and horn types (1 primary, 2 secondary).
    void pluginKey(int virtualKey, bool down);
    void hornBlow(int type);
    std::unique_ptr<TrainPlugin> plugin;
    // Built-in train protection (safety.json): supervises the player train; used instead of a
    // plugin. The acknowledge button is the S key (pluginKey(0)).
    std::unique_ptr<safety::Onboard> onboard;
    std::string pluginStatus;
    std::vector<PluginMessage> messages; // plugin interface messages, newest last (HUD)

    const Route& route;
    std::unique_ptr<TrainSim> train;
    std::vector<Section> sections;            // runtime copy (aspects change)
    std::vector<StationProgress> stations;
    double time = 0.0;                        // seconds since midnight
    double timeFactor = 1.0;
    bool paused = false;
    std::optional<std::size_t> nextStation;   // next stopping (or passing) station ahead
    std::vector<StationProgress> branchStations;     // per Route::branchStations
    std::optional<std::size_t> nextBranchStation;    // on another line: its next station ahead
    bool overspeed = false;
    int cameraMode = 0;                       // 0 interior, 1 exterior (for scripts)
    glm::dvec3 cameraPosition{0.0};
    bool cameraKnown = false; // the game sets cameraPosition every frame (mesoDistance goes by it)

    // The signalled track a train is on (Route::signalLines; 0 without surveyed tracks). On a
    // turnout lead: the track it came from.
    [[nodiscard]] std::size_t lineOf(const TrainSim& t) const;
    // Part of [a, b] of a signal line under the train (its turnout leads onto it included).
    [[nodiscard]] bool occupiesLine(const TrainSim& t, std::size_t line, double a, double b) const;
    // The lines a train can occupy (occupiesLine false for every other one): rail 0 always, and the
    // lines of the edges under it. One per train, then per-section checks skip the trains elsewhere.
    void linesOf(const TrainSim& t, std::vector<char>& out) const;
    [[nodiscard]] double speedLimit() const;  // route + signal limit at the front, m/s
    // An AI train standing on a side track may leave it: nothing on rail 0's line from 2.5 km
    // behind its leading end to 300 m ahead (the junction it rejoins by is just ahead), in its
    // direction. On the main line: always.
    [[nodiscard]] bool mayLeaveSiding(const TrainSim& t) const;
    // For the station and a direction of travel: the facing switch on rail 0 before its stop
    // whose reverse way leads onto a side track running past the stop (none: no side track).
    [[nodiscard]] std::optional<std::size_t> sidingSwitch(std::size_t station, int dir = 1) const;
    // Single track (docs/traffic.md "교행"): the stations with a side track (passing places)
    // cut rail 0 into stretches; trains of one direction at a time may be in a stretch. An AI
    // train needs a grant for the stretch beyond the next passing place before it passes that
    // place; without one, where its leading end has to stop (the place's stop), else none.
    [[nodiscard]] std::optional<double> stretchHold(const TrafficTrain& t) const;
    [[nodiscard]] const std::vector<std::size_t>& passingPlaces() const;
    struct SignalAhead {
        std::size_t section;
        double distance; // m from the front of the train
        int aspect;
        std::string name = {}; // the world runtime's signal (its section is then past sections.size())
    };
    [[nodiscard]] std::optional<SignalAhead> signalAhead() const; // next section start
    // The world runtime's signalling instead of the route's sections (world/WorldSignals).
    std::function<std::optional<SignalAhead>()> signalAheadHook;
    // The world runtime's next facing switch (the HUD's "switch ahead": route.network is empty there).
    struct SwitchInfo {
        double distance = 0.0;
        bool reverse = false;
        std::string name;
        bool locked = false;
    };
    std::function<std::optional<SwitchInfo>()> switchInfoHook;
    // … and the kilometre post under a train's leading end (kilometrePostLabel; none: no line
    // reference covers it).
    std::function<std::optional<std::string>(const TrainSim&)> chainageHook;
    // The kilometre post under a train's leading end, as the HUD and the CTC show it.
    [[nodiscard]] std::string kilometrePostOf(const TrainSim& t) const;
    // The dispatcher's order to the local driven train (shown on its HUD).
    TrainOrder playerOrder;
    // A train's key for orders: "p<id>" for a driven one (the local train: `localId`, 0 offline),
    // "ai:<name>" for an AI train.
    [[nodiscard]] static std::string trainKey(const TrafficTrain& t) { return "ai:" + t.name(); }
    [[nodiscard]] static std::string trainKey(u32 player) { return "p" + std::to_string(player); }
    // What the CTC calls the local driven train (its train number when the game knows one).
    std::string playerName = "운전 열차";
    // … and what the player's train protection receivers see (signals, line speeds and equipment
    // zones along its way), called each step before the devices update and for a plugin's signal
    // list. The Trackside refers to the hook's own lists: use it before calling the hook again.
    std::function<safety::Trackside()> tracksideHook;
    // … and where another player's train goes on it (updateRemotes): `at` the received state
    // to anchor at (its tick changes when a newer one is nearer), `x` the front between the two.
    std::function<void(PlayerTrain&, const RemoteTrainState& at, double x)> remoteWorldHook;
    // The blocks along a train's path (docs/railway-world-architecture-spec.md A4), in travel
    // order: its signalled track's from the start up to where the path, as the switches are set,
    // leaves it for another signalled track (a crossover set reverse); then the block of that
    // track the path joins in (beginning where it joins) and its following ones; and so on. Past
    // the last junction within `range`, the track's remaining blocks. Ends where the path leaves
    // rail 0's line (no signals on other lines yet). None: the train is on an unsignalled track.
    [[nodiscard]] std::optional<std::vector<safety::PathSection>> pathSections(const TrainSim& t, double range = 10000.0) const;
    // The same into out (its capacity reused: the per-step and per-frame callers allocate nothing);
    // false where pathSections gives nullopt.
    bool pathSectionsInto(const TrainSim& t, std::vector<safety::PathSection>& out, double range = 10000.0) const;
    std::vector<safety::PathSection> pathScratch_; // (the simulation thread's)
    [[nodiscard]] double distanceToStop(std::size_t station) const;
    // The same for Route::branchStations (infinite while the train is not on that line).
    [[nodiscard]] double distanceToBranchStop(std::size_t station) const;
    [[nodiscard]] f32 cabBrightness() const;

private:
    void updatePlugin(double dt);
    void updateSections();
    void updateSections(std::size_t line, int dir);
    // AI handles, then physics for every train present (the player only once it is there)
    void updateTraffic(double dt);
    void runTrafficUntil(double clock); // warm-up before the player appears
    // AI trains at passing places: grant the stretches ahead (one direction at a time, in
    // train order within a step), then throw the facing switch for a side track where one waits
    // (its "sidings", a stretch ahead held by the other way, the main platform taken, a faster
    // train close behind) and put it back once it has passed.
    void grantStretches();
    void heldStretches(std::vector<int>& held) const; // per stretch: bit 1 up, bit 2 down
    [[nodiscard]] std::optional<std::size_t> stretchAt(double s) const; // none: at a passing place
    void placeLoad(std::vector<int>& load) const; // per passing place: trains at it or bound for it
    void lockStretchSignals(); // rail 0's signals into a stretch the other way holds show danger
    void routeSidings();
    struct StretchNeed {
        std::size_t stretch; // 0: before the first passing place … n: after the last
        std::size_t place;   // the passing place (index into passingPlaces()) it passes into it
        double hold;         // where its leading end stops without the grant
    };
    [[nodiscard]] std::optional<StretchNeed> stretchNeed(const TrafficTrain& t) const;
    [[nodiscard]] double placeStop(std::size_t place) const; // the up stop at a passing place
    mutable std::optional<std::vector<std::size_t>> passing_;
    mutable std::vector<std::optional<std::size_t>> sidingCache_; // sidingSwitch per station: up, down
    [[nodiscard]] std::optional<std::size_t> findSidingSwitch(std::size_t station, int dir) const;
    void separateTrains();
    // What the spawn checks of one step share (computed when first needed, dropped after a spawn):
    // with many trains waiting their turn the per-train checks were O(trains²) and allocated twice each.
    struct SpawnCache {
        std::vector<int> held, load;
        bool valid = false;
        // every train's main-track intervals, by start, with the running maximum of their ends:
        // "is (a, b) occupied" in O(log trains) — the waiting trains were each checked against
        // every train on every step
        std::vector<std::pair<double, double>> spans;
        std::vector<double> maxEnd;
        bool spansValid = false;
        bool occupied(double a, double b) const;
    };
    [[nodiscard]] bool spawnAreaClear(const TrafficTrain& t, SpawnCache& cache) const;
    SpawnCache spawnCache_;
    bool playerPresent_ = true;
    bool warmingUp_ = false; // runTrafficUntil: the traffic run forward to the start, every train kinematic
    long warmUpSteps_ = 0;
    u64 trafficStep_ = 0; // updateTraffic's count (meso drivers' turns)
public:
    // Each step of the warm-up (runTrafficUntil): what the game does after a step besides the
    // route's sections — the world runtime's signals (else they stayed at danger and no world
    // train moved before the start).
    std::function<void(const Simulation&)> warmUpStep;
private:
    std::vector<TrainSim*> order_; // separateTrains() scratch
    std::vector<std::pair<u32, u32>> onEdge_; // separateTrains(): (edge, index in order_) for the fouling points
    std::vector<std::vector<u32>> foulingsOnA_; // per edge: the fouling points whose `a` it is (built once)
    std::vector<u32> foulingsHere_;            // separateTrains(): those under a train this step
    std::vector<char> meso_; // per traffic entry: moved kinematically this step (posed only within poseDistance)
    u64 poseFrame_ = 0;      // interpolate() calls (far meso trains are posed every 4th)
    // updateSections() scratch: the trains once per update, the lines each can be on (row per train)
    struct SectionTrain {
        const TrainSim* t;
        const std::vector<StationProgress>* progress;
        bool player, forwardOnMain;
        double front;
        double mainLo, mainHi; // rail 0's line: where it may occupy or foul the main
    };
    std::vector<SectionTrain> sectionTrains_;
    std::vector<std::vector<u32>> lineTrains_; // per line: indices into sectionTrains_ (this update)
    std::vector<u32> lineStamp_;               // per line: the last train added (no repeats)
    std::vector<const SectionTrain*> here_, approaching_;
    // rail 0's line: the trains of here_ by 1 km of track position (their mainLo…mainHi), so a
    // block looks only at the trains that reach it (blocks × trains before); unbounded ones apart
    struct SectionGrid {
        double origin = 0.0;
        std::vector<std::vector<u32>> buckets; // indices into here_
        std::vector<u32> everywhere;
        std::vector<u32> seen; // per here_ entry: the block it was last looked at for
    } grid_;
    // per line and direction: worked out last with no train on it, at this dispatch version
    std::vector<char> sectionsIdle_;
    std::vector<u64> sectionsVersion_;
    u64 dispatchVersion_ = 0; // dispatch() count
    std::vector<int> grantHeld_, grantLoad_;
    std::vector<int> heldNow_, heldBefore_; // heldStretches() this update and the last
    bool heldSame_ = false;
    std::optional<int> lastRev_, lastPow_, lastBrk_; // handles last sent to the plugin
    int lastDoors_ = 0;
    std::optional<std::size_t> lastSection_; // plugin signal list sent for this section
    std::vector<std::pair<int, double>> lastSignals_, signalScratch_;
    std::optional<double> pluginPrevFront_; // rail 0's track position of the front a step ago (none: on another line)
    std::optional<int> lastSafetyBrake_, lastSafetyPower_; // plugin output last logged
    std::vector<int> tracePanel_;
    std::vector<Section> clearSections_; // safety input off the signalled track
    std::vector<std::vector<int>> leadLines_; // per turnout-lead edge: the lines at its ends
    void updateStations(double dt);
    void progressStation(const Station& s, StationProgress& p, double distance);
    void updateRemotes();
    double prevFront_ = 0.0;
    std::vector<double> prevTrafficFront_;
};

// Variables for one evaluation of an animated object's functions.
class ScriptContext final : public FunctionContext {
public:
    explicit ScriptContext(const Simulation& sim) : sim_(sim) {}
    int car = 0;                 // car index (train objects), 0 otherwise
    double trackPosition = 0.0;  // object's track position (route objects)
    glm::dvec3 position{0.0};    // object's world position
    std::optional<u32> section;  // section driving a signal
    std::optional<double> aspect;        // world route objects: the bound signal's aspect (read as `section`)
    std::optional<double> platformDoors; // world route objects: the bound platform's screen door opening
    std::optional<double> switchThrow;   // world turnouts: the bound switch's throw (read as `switchposition`)
    int signalRoute = 0;                 // world route objects: the route set from the bound signal (1 …), 0 none
    int boardMode = 0, boardModeDest = 0; // world boards: the whole-board message and its destination
    int boardModeKind = 0, boardModeNext = 0; // and its train's kind (1 행, 2 급행) and next stop (stations + 1)
    const std::array<std::array<int, 5>, 3>* board = nullptr; // world boards: per row dest, kind, where, state, place (0: blank)
    bool trainObject = false;
    const TrainSim* train = nullptr; // the train whose objects are evaluated (null = player)
    double variable(Var v, int index) const override;

private:
    const Simulation& sim_;
};

// Applies the dispatcher's order to the train `key` names (Simulation::trainKey); `localId` is
// the local driven train's player id (0 offline). False: no such train here.
bool applyTrainOrder(Simulation& sim, const std::string& key, const TrainOrder& order, u32 localId);

} // namespace ots
