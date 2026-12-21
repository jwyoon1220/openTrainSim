#pragma once
// A parsed openBVE route, ready for simulation and streaming: per-block track geometry plus a
// compact list of object placements (44 bytes each; matrices are rebuilt only for what is
// visible). World coordinates are double precision; placements are relative to their block.
#include "bve/ObjectLibrary.hpp"
#include "bve/TrackNetwork.hpp"
#include "util/Expected.hpp"

#include <glm/gtc/quaternion.hpp>

#include <filesystem>
#include <limits>
#include <map>
#include <optional>
#include <string_view>
#include <string>
#include <vector>

namespace ots {

struct Placement {
    ObjectId object = kNoObject;
    glm::vec3 pos{0.0f};        // relative to the block origin
    glm::quat rot{1, 0, 0, 0};  // openBVE Transformation (columns X, Y, Z)
    f32 trackOffset = 0.0f;     // track position − block start
    std::optional<u32> section; // signal: the section whose aspect drives it
};
static_assert(sizeof(Placement) <= 48);

struct TrackPose {
    glm::dvec3 position{0.0};
    glm::dvec3 direction{0, 0, 1}, up{0, 1, 0}, side{1, 0, 0};
    double curveRadius = 0.0, pitch = 0.0, cant = 0.0;
};

struct RouteBlock {
    glm::dvec3 origin{0.0};       // rail 0 at the block start
    glm::dvec2 startDir{0.0, 1.0}; // horizontal direction at the start (x, z)
    double pitch = 0.0;           // rise per metre
    double curveRadius = 0.0;     // signed, 0 = straight
    double cant = 0.0;            // m
    u32 firstPlacement = 0, placementCount = 0;
    glm::vec3 bmin{0.0f}, bmax{0.0f}; // placement bounds (origin-relative, incl. object radius)
    // How far the tracks beside rail 0 reach to either side (m, positive; native routes): the terrain
    // keeps the formation flat that far out, whatever the placements' own positions are.
    f32 extentLeft = 0.0f, extentRight = 0.0f;
    f32 fogStart = 0, fogEnd = 0;
    u32 fogColor = 0;
    std::optional<u32> background;    // Background(n) in effect, none if never set
    i32 runSound = 0, flangeSound = 0; // train [Run] / [Flange] index for rail 0 (Train.Run / Train.Flange)
    bool pointSound = false;           // a rail crosses rail 0 here: switch sound at the block start
};

struct Fog {
    f32 start = 0.0f, end = 0.0f; // end == 0 → no fog
    u32 color = 0x808080;
};

struct StopPoint {
    double trackPos = 0.0;
    double backward = 5.0, forward = 5.0;
    int cars = 0;
};

enum class StopMode : u8 { AllStop, AllPass, PlayerStop, PlayerPass };

struct Station {
    std::string name;
    u32 line = 0;            // its line: 0 rail 0's, n Route::branches[n − 1] (Route::branchStations); positions are that line's
    std::string address;     // the facility's resource address (native routes)
    std::string catalogName; // its display name from the content packages' language files (empty: none)
    // What HUD, CTC and radio show: the catalog name, else the route's own name.
    [[nodiscard]] const std::string& shownName() const { return catalogName.empty() ? name : catalogName; }
    std::optional<double> arrival, departure; // seconds since midnight
    StopMode mode = StopMode::AllStop;
    bool terminal = false;
    int doors = 0;           // -1 left, 1 right, 0 both / none
    bool screenDoors = false; // platform screen doors (native routes: "screenDoors"); the platform's extent:
    double platformFrom = 0.0, platformTo = 0.0;
    bool forcedRedSignal = false;
    double stopDuration = 15.0;
    std::vector<StopPoint> stops;
    double trackPos = 0.0;   // position of the Sta command
    std::filesystem::path arrivalSound, departureSound; // resolved, empty = none
    [[nodiscard]] bool stopsHere() const { return mode == StopMode::AllStop || mode == StopMode::PlayerStop; }
    [[nodiscard]] const StopPoint* stopFor(int cars) const;
    // Where the front of a train of `cars` cars stops (the Sta position without stop points).
    [[nodiscard]] double stopPosition(int cars) const {
        const StopPoint* sp = stopFor(cars);
        return sp ? sp->trackPos : trackPos;
    }
};

enum class SectionType : u8 { IndexBased, ValueBased };

struct Section {
    double trackPos = 0.0;
    std::vector<int> aspects;  // aspect numbers (index-based: in order of free sections ahead)
    SectionType type = SectionType::IndexBased;
    std::optional<std::size_t> departureStation; // held at the first aspect until a train may leave it
    int currentAspect = 0;     // aspect number currently shown
    int pluginAspect = 0;      // aspect reported to the train plugin (own occupancy ignored)
    u32 line = 0;              // the signalled track it guards (Route::signalLines; 0 = rail 0)
    i8 dir = 1;                // the direction of travel it is for: +1 towards larger track positions
    bool reverse = false;      // 역방향: against the track's normal direction (right of the track)
    // KR S-02020 kind: 폐색 (block), 장내 (home), 출발 (starting); for the signal plate and the HUD
    enum class Kind : u8 { Block, Home, Starting } kind = Kind::Block;
    // (a 역방향 home / starting signal is Home / Starting with `reverse`)
    std::string name;          // e.g. "수원 출발 3", "12" (block signal number)
};

// A track with its own signals and blocks (native routes with surveyed tracks). It has a normal
// direction (상행 +1 / 하행 −1) with home, starting and block signals, and 역방향 home and starting
// signals for the other way (one block between stations). Sections of a direction are
// route.sections[first, first + count) in the order a train meets them; line 0 (rail 0, normal
// direction) comes first so that its sections keep the openBVE indices.
struct SignalLine {
    std::string name;
    std::size_t first = 0, count = 0;   // normal direction
    std::size_t rfirst = 0, rcount = 0; // 역방향
    int dir = 1;                        // normal direction
    std::shared_ptr<const TrackPath> path; // its surveyed offset profile (null: a constant offset)
    double offset = 0.0;
    double s0 = 0.0, s1 = 0.0;             // where the track exists
    [[nodiscard]] double offsetAt(double s) const;
};

struct SpeedLimit {
    double trackPos = 0.0;
    double speed = std::numeric_limits<double>::infinity(); // m/s
};

// Track.Beacon / Track.Transponder: passed to the train plugin when the front passes it.
struct Beacon {
    double trackPos = 0.0;
    int type = 0, optional = 0;
    std::optional<std::size_t> section; // none: the next red section ahead
};

// Train-protection equipment (native routes): `system` ("ats", "tvm430", "atp") from trackPos on.
struct SafetyZone {
    double trackPos = 0.0;
    std::string system;
};

// Track.Announce: a sound played in the player train when its front passes.
struct RouteSound {
    double trackPos = 0.0;
    std::filesystem::path file;
    double speed = 0.0; // m/s; > 0 → pitch follows the train speed (pitch = v / speed)
};

struct BrightnessPoint {
    double trackPos = 0.0;
    f32 value = 1.0f;
};

struct Background {
    std::filesystem::path texture;
    int repetitions = 6;
    bool keepAspect = false;
};

// Chainage (거리정): the kilometre a line counts from its origin (기점), e.g. 경부선 서울 기점.
// km = km0 + dir · s / 1000 for track position s; dir −1 when the kilometres grow against s.
struct Chainage {
    std::string origin;  // 기점 name, e.g. "서울"
    double km0 = 0.0;
    int dir = 1;
    [[nodiscard]] double km(double s) const { return km0 + double(dir) * s / 1000.0; }
};

// Which line rail 0 runs along from a position on, and its chainage there (a route made from a
// compiled world: the line changes where another line's references take over): the post at s is
// km0 + dir · (s − from) / 1000 on `line`.
struct ChainageSpan {
    double from = 0.0;
    std::string line;
    double km0 = 0.0;
    int dir = 1;
};

// A kilometre post as written on the line (거리표): "12k345" — km and metres, rounded to the
// metre; before the origin "-0k120".
[[nodiscard]] std::string kilometrePost(double km);
// For the HUD: the line and the post, "경부선 12k345" (the line changes with the post's line, so
// where several lines meet it names the one the train is on).
[[nodiscard]] std::string kilometrePostLabel(std::string_view line, double km);

// A line of its own beside rail 0's (native routes: 지선, 연결선, 삼각선): its own track
// positions s ∈ [0, length], chainage and alignment, laid as blocks like rail 0. Track graph
// edges on it carry its line number (Route::branches[line − 1]); trains run onto it through
// the junctions (TrackJoin).
struct RouteBranch {
    std::string name;
    double length = 0.0;
    double blockLength = 10.0;
    std::vector<RouteBlock> blocks; // geometry (origin, startDir, pitch, curveRadius, cant)
    Chainage chainage;
    double speedLimit = std::numeric_limits<double>::infinity(); // m/s on the whole line
    [[nodiscard]] TrackPose poseAt(double s) const;
};

// Pose along a run of blocks (openBVE TrackFollower: true arcs inside a block).
TrackPose poseInBlocks(const std::vector<RouteBlock>& blocks, double blockLength, double s);

struct Route {
    std::filesystem::path file, objectFolder, soundFolder, trainFolderHint;
    std::string comment, timetable, trainFolder;
    double blockLength = 25.0;
    double gauge = 1.435;
    std::vector<RouteBlock> blocks;
    std::vector<Placement> placements;
    // Parallel tracks and turnouts (native routes); empty = rail 0 only.
    TrackNetwork network;
    // Other lines (native routes): line n ≥ 1 of the track graph is branches[n − 1].
    std::vector<RouteBranch> branches;
    Chainage chainage; // rail 0's (기점 and km), default: km = s / 1000
    std::vector<ChainageSpan> chainageSpans; // rail 0 from a compiled world: its line and km along the way (else empty)
    std::vector<Station> stations;
    // Stations on other lines (native routes, a station's "line"), by line then position.
    // Kept apart: everything else (timetable, AI, radio, plugins) reads rail 0's stations.
    std::vector<Station> branchStations;
    std::vector<Section> sections;
    // Signalled tracks. Empty (openBVE routes): every section is on rail 0.
    std::vector<SignalLine> signalLines;
    std::vector<int> edgeLine; // per network edge: its signal line, −1 = a turnout lead (none)
    std::vector<SpeedLimit> limits;
    std::vector<BrightnessPoint> brightness;
    std::vector<Beacon> beacons;
    std::vector<SafetyZone> safetyZones;  // sorted by trackPos
    std::vector<RouteSound> announcements;
    std::vector<Background> backgrounds;  // index = Background(n), empty texture = undefined
    std::vector<int> runSounds, flangeSounds; // Train.Run(railtype) / Train.Flange(railtype)
    std::vector<double> signalSpeeds;     // Route.Signal(aspect) km/h → m/s (inf = none)
    Fog initialFog;
    glm::vec3 ambient{160 / 255.0f}, diffuse{160 / 255.0f};
    glm::vec3 lightDirection{0.0f};       // towards the light
    std::optional<double> startTime;      // Route.StartTime (clock, s)
    // Route.RunInterval / Train.Interval (s): > 0 a preceding train that left that much earlier,
    // < 0 a following train (extension; openBVE only uses positive values).
    std::vector<double> runIntervals;
    // Route.Change: how the safety system starts (plugin Initialize mode, openBVE values).
    enum class SafetyStart : i8 { ServiceBrake = -1, Emergency = 0, Off = 1 } safetyStart = SafetyStart::ServiceBrake;
    double firstUsedPosition = 0.0;
    // Where rail 0 lies on the map, when that is known (a compiled world's drive): track
    // position → WGS84, ellipsoidal height. Terrain uses them as its anchors.
    struct MapAnchor {
        double trackPos = 0.0, lat = 0.0, lon = 0.0, height = 0.0;
    };
    std::vector<MapAnchor> mapAnchors;
    // The geoid's height over the ellipsoid there (m, a constant for the route: spec D26); with
    // it the anchors' heights become rail altitudes (above sea level) for the terrain.
    double geoidHeight = std::numeric_limits<double>::quiet_NaN();
    double mapAzimuth = std::numeric_limits<double>::quiet_NaN(); // the route's +z (its start direction) on the map, degrees from north
    double utcOffset = std::numeric_limits<double>::quiet_NaN();  // hours: the time zone its clock keeps (none: the configured one)
    // Interlocking routes (진로, a compiled world's interlocking.json) on this route's tracks: set
    // from the CTC, they throw their switches and clear their entry signal.
    struct InterlockingRoute {
        std::string name;                                    // e.g. "알파 dep2"
        std::optional<std::size_t> entry;                    // the section its entry signal guards (none: not on rail 0's way)
        std::vector<std::pair<std::size_t, bool>> switches;  // network.switches index, reverse
        std::vector<std::size_t> conflicts;                  // indices into interlocking
        // the track it sets, from its entry signal on: (signal line, from, to) in that line's
        // track positions; a train there keeps it from being set
        std::vector<std::tuple<std::size_t, double, double>> path;
    };
    std::vector<InterlockingRoute> interlocking;

    // Geometry along rail 0 (openBVE TrackFollower: true arcs inside a block).
    [[nodiscard]] TrackPose poseAt(double trackPos) const;
    // Pose on a line of the track graph (0 = rail 0, n = branches[n − 1]).
    [[nodiscard]] TrackPose poseOn(u32 line, double s) const { return line == 0 || line > branches.size() ? poseAt(s) : branches[line - 1].poseAt(s); }
    [[nodiscard]] double lineLength(u32 line) const { return line == 0 || line > branches.size() ? endPosition() : branches[line - 1].length; }
    [[nodiscard]] const Chainage& chainageOf(u32 line) const { return line == 0 || line > branches.size() ? chainage : branches[line - 1].chainage; }
    [[nodiscard]] std::string lineName(u32 line) const;
    [[nodiscard]] int blockAt(double trackPos) const;
    [[nodiscard]] double endPosition() const { return double(blocks.size()) * blockLength; }
    [[nodiscard]] double speedLimitAt(double trackPos) const;
    [[nodiscard]] f32 brightnessAt(double trackPos) const;
    [[nodiscard]] Fog fogAt(double trackPos) const;
    [[nodiscard]] std::optional<std::size_t> backgroundAt(double trackPos) const;
    // Section a train running in `dir` is in at a track position on a line (none before the first).
    [[nodiscard]] std::optional<std::size_t> sectionAt(double trackPos, std::size_t line = 0, int dir = 1) const;
    // The sections of a line for a direction of travel: [first, end), in travel order.
    [[nodiscard]] std::pair<std::size_t, std::size_t> lineSections(std::size_t line, int dir = 1) const;
    // The next signal ahead of a train at `trackPos` running in `dir` (none: no more).
    [[nodiscard]] std::optional<std::size_t> signalAhead(double trackPos, std::size_t line, int dir) const;
    [[nodiscard]] std::size_t lineCount() const { return signalLines.empty() ? 1 : signalLines.size(); }
    // Where a section's block ends: the next signal on its line (infinity after the last).
    [[nodiscard]] double sectionEnd(std::size_t section) const;
};

struct RouteLoadStats {
    std::size_t expressions = 0, files = 0, placements = 0, unknownCommands = 0, missingObjects = 0;
    double parseSeconds = 0.0;
    std::map<std::string, int> unknown; // command → count
};

struct LoadedRoute {
    Route route;
    RouteLoadStats stats;
};

struct RouteLoadOptions {
    // Replace every Track.RailType object with the built-in procedural track (KS 60 kg rails,
    // concrete sleepers, ballast). Other objects (ground, walls, bridges, ...) are kept.
    bool builtinTrack = false;
    // Display language for names taken from content packages (native routes: "packages" and a
    // station's "address"); empty: the route's "locale", else ko_kr.
    std::string locale;
};

// Parses a CSV route (openBVE CsvRwRouteParser semantics). Objects are only interned.
Expected<LoadedRoute> loadRoute(const std::filesystem::path& file, ObjectLibrary& lib, const RouteLoadOptions& opt = {});

// Built-in track for one block (defined in route/NativeRoute.cpp). The loose ballast stones are
// a separate detail object (ObjectRecord::detail) drawn only within kBallastDetailDistance.
inline constexpr f32 kBallastDetailDistance = 90.0f;
inline constexpr f32 kTrackLODDistance = 300.0f; // beyond: no sleepers, box rails
ObjectId registerBuiltinTrack(ObjectLibrary& lib, const std::string& key, double length, double gauge, bool withGround,
                              const std::vector<f32>& offsets = {0.0f}); // track centre lines (m, + right)

} // namespace ots
