#pragma once
// The compiled railway (docs/railway-world-architecture-spec.md §6.1): one track topology for the
// whole world, with every edge's alignment and attributes, the named boundary ports, signals,
// platforms, blocks, interlocking routes and linear referencing, plus where each part came
// from. Made by rail::compile() from content packages, or loaded from a .otscache; read only.
//
// Handles index the tables here; persistent keys (saves, scenarios, other packages) are the
// addresses (`edges[i]` is the address of edge i: <facility>:edge.<local name>).
#include "content/Address.hpp"
#include "rail/Alignment.hpp"
#include "rail/Frame.hpp"
#include "rail/LRS.hpp"
#include "rail/Topology.hpp"
#include "util/Expected.hpp"

#include <array>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace ots::rail {

using content::Address;
using phx::i8;
using phx::i32;
using phx::i64;
using phx::u16;
using phx::u64;

// Component files of a facility or section detail (spec §5.2), in this order everywhere.
inline constexpr std::array<const char*, 11> kComponents{"ports", "topology", "geometry", "signals", "blocks", "interlocking", "platforms", "attributes", "references", "signs", "objects"};
enum class Completeness : u8 { None, Schematic, Approximate, Detailed };

// Plan coordinates of a part: a transverse Mercator map centred on `origin` (k0 = 1), heights
// ellipsoidal. A rigid tangent plane would rise 2 m above the ellipsoid 5 km out, too much for
// the 5 cm boundary-port check (§7.3); the map follows the Earth, with a scale error of 1.2e-6
// at 10 km from the centre.
struct PartFrame {
    Geodetic origin;
    [[nodiscard]] TransverseMercator map() const { return TransverseMercator(origin.lat, origin.lon); }
};

// How an edge's alignment was written (kept to rebuild it, e.g. from a cache).
struct EdgeGeometry {
    u32 frame = 0;           // index into RailSnapshot::frames
    glm::dvec3 start{0.0};   // east, north (map), ellipsoidal height
    double azimuth = 0.0;    // rad, clockwise from map north
    std::vector<HorizontalElement> horizontal;
    std::vector<VerticalElement> vertical;
    std::vector<glm::dvec2> cant; // (plan length x, m)
    [[nodiscard]] Alignment alignment() const { return Alignment({start.x, start.y}, start.z, azimuth, horizontal, vertical, cant); }
};

enum class AllowedDirection : u8 { Both, Forward, Backward };

// What a vehicle needs to know to run on an edge (spec §7.4). Empty strings and zero limits are
// unknown or none, as noted.
struct EdgeAttributes {
    std::array<u16, 2> gauges{0, 0};   // mm; a second for dual gauge; 0: none (both 0: unknown)
    std::string electrification;        // e.g. "ac25k", "dc1500"; "" = not electrified
    std::string signalling;             // e.g. "ats", "atp"; "" = none (spec D18)
    AllowedDirection allowed = AllowedDirection::Both;
    double maxSpeed = 0.0;              // m/s, 0 = none given
    double axleLoad = 0.0;              // t, 0 = unknown
    double maxHeight = 0.0, maxWidth = 0.0; // loading gauge, m, 0 = unknown
    // In a station: its track number (선 번호, 1 …; 0 none), what a timetable names a way through
    // the station by (a train running through on track 3); the edges of one track share it.
    u32 track = 0;
    bool main = false; // the main line (본선): trains run through on it unless told another track
    friend bool operator==(const EdgeAttributes&, const EdgeAttributes&) = default;
};

struct NamedPort {
    Address id;         // <part>:port.<name>
    PortHandle port;    // the edge end
    PortHandle joined;  // the port of another part it is connected to (invalid: open)
};

struct SignalDef {
    Address id;
    TrackPosition at;
    Direction facing = Direction::Forward; // trains running this way see it
    std::string kind;                      // home, starting, block, shunt …
    u8 aspects = 2;
    std::string track;                     // 선번호: the track number shown under a starting signal ("": none)
};

// A trackside sign (표지, signs.json): seen by trains running `facing`. Kinds the world runtime
// draws: neutral_warning (절연구간 예고), neutral_off (타행), neutral_start (절연구간), neutral_on (역행),
// stop (정지위치), speed (속도제한, text: km/h), buffer (차막이).
struct SignDef {
    Address id;
    TrackPosition at;
    Direction facing = Direction::Forward;
    std::string kind;
    std::string text;
};

// A trackside object (objects.json): a model from the package's assets/ (openBVE CSV, B3D, X or
// animated object) placed beside an edge, as the route draws it (screen doors, their panels,
// signal plates, clocks, displays …). It stands at `at` turned to `facing`, `x` m to the right
// of that way, `y` m above the rail, turned `yaw` degrees more (clockwise from above); with
// `every` > 0 it repeats every that many m up to `to` along the edge. An animated object reads
// the signal it is bound to as `section` (its aspect) and the platform it is bound to as
// `platformdoors` (its screen doors' opening, 0 … 1).
struct ObjectDef {
    Address id;
    TrackPosition at;
    Direction facing = Direction::Forward;
    double x = 0.0, y = 0.0, yaw = 0.0;
    double to = 0.0, every = 0.0;
    std::string file; // package path (assets/…) in the part's package
    u32 part = 0;
    u32 signal = 0xFFFFFFFFu;   // signal index, or none
    u32 platform = 0xFFFFFFFFu; // platform index, or none
};

// A neutral section (절연구간, signs.json): no traction power from..to on the edge.
struct NeutralSectionDef {
    Address id;
    EdgeHandle edge;
    double from = 0.0, to = 0.0;
};

struct PlatformDef {
    Address id;
    EdgeHandle edge;
    double from = 0.0, to = 0.0; // offsets along the edge
    i8 side = 0;                 // -1 left, 1 right (of the edge's forward direction), 0 both
    u32 part = 0;
    bool screenDoors = false;    // platform screen doors along its edge: they open with the trains' doors (their look: objects.json)
    // Its number in its station (platforms.json "number", 1..; 0 none): one face of a platform
    // along one track, the same number for its pieces on the track's edges. Timetables stop at it.
    u32 number = 0;
};

struct BlockDef {
    Address id;
    std::vector<EdgeHandle> edges;
};

// An interlocking route (진로): from an entry signal along a fixed path with the switches it needs.
struct RouteDef {
    Address id;
    u32 entry = 0;                         // signal index
    std::optional<u32> exit;               // signal index; none: to the end of the path
    std::vector<Step> path;
    std::vector<SwitchCond> switches;      // every switch the path runs through facing or trailing, set
    std::vector<u32> conflicts;            // routes that cannot be set at the same time (derived)
};

struct Part {
    Address id;
    std::string uuid;
    Address package;       // the implementation chosen
    bool section = false;  // a section (between facilities), else a facility
    u32 frame = 0;
    u32 firstEdge = 0, edgeCount = 0;
    std::array<Completeness, kComponents.size()> completeness{};
};

struct RailSnapshot {
    Topology topology;
    std::vector<Address> nodes, edges, switches; // addresses by handle
    std::vector<PartFrame> frames;
    std::vector<EdgeGeometry> geometry;          // per edge
    std::vector<EdgeAttributes> attributes;      // per edge
    std::vector<u32> edgePart;                   // per edge: index into parts
    std::vector<NamedPort> ports;
    std::vector<SignalDef> signals;
    std::vector<PlatformDef> platforms;
    std::vector<SignDef> signs;
    std::vector<ObjectDef> objects;
    std::vector<NeutralSectionDef> neutralSections;
    std::vector<BlockDef> blocks;
    std::vector<RouteDef> routes;
    std::vector<Part> parts;
    LRS lrs;
    u64 infraHash = 0;

    // Lookups by address (an offset in the key is ignored), through tables built by finish().
    [[nodiscard]] std::optional<EdgeHandle> findEdge(const Address& a) const;
    [[nodiscard]] std::optional<u32> findPart(const Address& a) const;
    [[nodiscard]] std::optional<SwitchHandle> findSwitch(const Address& a) const;
    [[nodiscard]] std::optional<u32> findRoute(const Address& a) const;
    [[nodiscard]] std::optional<u32> findSignal(const Address& a) const;
    [[nodiscard]] std::optional<u32> findPort(const Address& a) const;
    // The alignment of an edge (built by finish(); a snapshot opened lazily reads its part's
    // geometry first, see GeometryLoader).
    [[nodiscard]] const Alignment& alignment(EdgeHandle e) const;

    // Geometry read by part when first needed (rail/Cache openCacheLazy: the skeleton resident,
    // spec §6.1). load() fills `geometry[e]`'s elements for the part's edges. At most `budget`
    // parts are kept (at least 2); the least recently used goes. A reference from alignment()
    // stays valid until `budget` other parts have been loaded after it.
    class GeometryLoader {
    public:
        virtual ~GeometryLoader() = default;
        virtual Expected<void> load(u32 part, std::vector<EdgeGeometry>& geometry, const std::vector<Part>& parts) = 0;
    };
    void setGeometryLoader(std::shared_ptr<GeometryLoader> loader, std::size_t budget);
    struct GeometryStats {
        std::size_t resident = 0, loads = 0, evictions = 0; // parts
        bool lazy = false;
    };
    [[nodiscard]] GeometryStats geometryStats() const;
    // A point on the track: geodetic, and ECEF.
    [[nodiscard]] Geodetic geodetic(TrackPosition p) const;
    [[nodiscard]] glm::dvec3 ecef(TrackPosition p) const;
    // Unit tangent in ECEF in the edge's forward direction.
    [[nodiscard]] glm::dvec3 tangent(TrackPosition p) const;
    // After the tables are filled: builds the alignments, the frames' maps and the address
    // lookups, and derives every route's conflicts (shared edges, or one switch in two states).
    void finish();

private:
    std::vector<Alignment> alignments_;
    struct Lazy; // the loader, which parts are in, their last use
    std::shared_ptr<Lazy> lazy_;
    void ensurePart(u32 part) const;
    std::vector<TransverseMercator> maps_; // per frame
    content::AddressTable edgeIdx_, partIdx_, switchIdx_, routeIdx_, signalIdx_, portIdx_;
};

} // namespace ots::rail
