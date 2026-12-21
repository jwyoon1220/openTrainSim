#pragma once
// Procedural track for native routes (and the openBVE "builtinTrack" option): rails, sleepers,
// fastenings, ballast and ground swept along the true block geometry, with cant, gauge
// widening (slack), curve track-spacing widening and turnouts (편개 / 양개 / 건넘선 / 시저스).
// Also the Korean design rules that fill in values a route does not give (docs/route-format.md).
#include "bve/Object.hpp"
#include "bve/ObjectLibrary.hpp"
#include "bve/TrackNetwork.hpp"

#include <limits>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace ots {
struct MeshMaker;
}

namespace ots::track {

// ---------------------------------------------------------------- layout

using Path = TrackPath;
inline std::shared_ptr<Path> makePath(double s0, double from, double to, double radius, double angle) { return makeTrackPath(s0, from, to, radius, angle); }

// One track (a pair of rails) over a range of track positions: either parallel to rail 0 at a
// fixed offset or following a path.
struct Strand {
    double s0 = -std::numeric_limits<double>::infinity(), s1 = std::numeric_limits<double>::infinity();
    double offset = 0.0;
    std::shared_ptr<const Path> path;
    [[nodiscard]] bool covers(double s) const { return s >= s0 && s <= s1; }
    // A turnout lead (as opposed to a parallel track, at a constant or a surveyed varying offset).
    [[nodiscard]] bool connecting() const { return path && path->connecting; }
    [[nodiscard]] double offsetAt(double s) const { return path ? path->offsetAt(s) : offset; }
};

// Turnout hardware.
struct Fitting {
    enum class Kind : u8 { Switch, Frog } kind = Kind::Switch;
    double s = 0.0;      // track position (switch toe / frog point)
    double main = 0.0;   // offset of the through track
    double x = 0.0;      // lateral position of the frog point
    double side = 1.0;   // +1 the turnout diverges to the right, −1 to the left
    double dir = 1.0;    // +1 diverges with increasing track position, −1 against it
    std::shared_ptr<const Path> path; // the diverging track
    bool movable = false; // movable-nose crossing (노스가동): the nose is an animated part, not drawn here
};
// Switch blade length: where the diverging rail is 0.16 m clear of the stock rail (√(2·R·0.16)).
inline double bladeLength(double radius) { return std::sqrt(2.0 * radius * 0.16); }

// Overhead contact line (전차선로): simple catenary, masts every `span` m from track position 0.
struct Catenary {
    bool on = false;
    double height = 5.2;  // contact wire above the rail (일반철도 5.2 m, 고속 5.08 m)
    double system = 1.2;  // messenger above the contact wire at a mast
    double span = 50.0;   // mast spacing
    double stagger = 0.2; // zigzag of the contact wire, ± at alternate masts
    // Lateral zigzag at a track position (0 mid-span).
    [[nodiscard]] double zig(double s) const;
};

// Everything one block's track mesh depends on.
// Part of every block's key: block meshes are kept in the disk cache by key across runs, so bump
// this whenever buildBlock() makes something different from the same spec.
constexpr int kBlockMeshVersion = 1;

struct BlockSpec {
    double start = 0.0, length = 25.0; // track positions
    double k = 0.0, pitch = 0.0;       // block geometry (as the route block: one arc, one grade)
    double k0 = 0.0, k1 = 0.0;         // design curvature at either end (ramps)
    double cant0 = 0.0, cant1 = 0.0;   // signed m, + = left rail high (right curve)
    double slack0 = 0.0, slack1 = 0.0; // m
    double gauge = 1.435;
    bool ground = true;                // ground strip to ±3 km (native routes)
    std::vector<Strand> strands;       // only those touching the block
    std::vector<Fitting> fittings;     // only those inside the block
    // Rails of parallel tracks left out (the straight switch blade there is a moving part):
    // track offset, rail side (−1 left, +1 right), track positions.
    struct RailGap {
        double offset;
        int side;
        double s0, s1;
    };
    std::vector<RailGap> gaps;
    // Stretches (block positions) without the block's own sleepers and fastenings: the world
    // turnouts lay long bearers shared by both legs there (world/WorldTurnouts).
    std::vector<std::pair<double, double>> noSleepers;
    Catenary catenary;
    // Identical keys give identical meshes, so plain blocks share one mesh.
    // withCatenary false: the key of the parts without overhead wires (stones, mid LOD).
    [[nodiscard]] std::string key(bool withCatenary = true) const;
};

enum class Detail : u8 { Full, Stones, Simple };
// The block mesh in the block frame: origin at rail 0 at the block start, x = right of the
// horizontal start direction, y up, z = horizontal start direction.
StaticMesh buildBlock(const BlockSpec& spec, Detail detail);

// Registers a block's track (full + stones detail + simple LOD), shared by key.
class Registry {
public:
    explicit Registry(ObjectLibrary& lib) : lib_(lib) {}
    ObjectId get(const BlockSpec& spec);
    [[nodiscard]] std::size_t unique() const { return ids_.size(); }

private:
    ObjectLibrary& lib_;
    std::map<std::string, ObjectId> ids_;
    std::map<std::string, std::pair<ObjectId, ObjectId>> shared_; // stones + mid LOD by the wire-less key
};

// Far LOD chunk: rail 0 through `points` (block starts, chunk-relative) with horizontal right
// vectors `sides`; `rails[i]` = (offset at segment start, offset at end) of every track on
// segment i.
// Both switch blades of a switch at throw t (0 normal … 1 reverse), in the frame of rail 0 at
// the toe offset to the through track: x right, z along the track (×dir), rail top at y 0.
// The curved blade follows the diverging rail, the straight one the through rail; the closed
// blade lies against its stock rail, the open one stands `throwGap` m clear at the toe.
StaticMesh buildSwitchBlades(const Fitting& f, double gauge, double t, double throwGap = 0.10);

// One blade as an animated part: the mesh in its closed pose with the origin at the heel, and the
// angle (radians, about y) it turns through to open. Throw the part with
// `openAngle · (1 − switchposition)` (curved blade, closed at reverse) or `openAngle · switchposition`
// (straight blade, closed at normal), a continuous swing instead of discrete poses.
struct SwitchBlade {
    StaticMesh mesh;
    glm::vec3 pivot{0.0f}; // heel, in the frame of the toe (the part's position)
    double openAngle = 0.0;
};
SwitchBlade buildSwitchBlade(const Fitting& f, double gauge, bool curvedBlade, double throwGap = 0.10);

// The plain track's rail (the KS 60 kg profile, its head, worn sides and rusted web and foot in
// the track's colours) swept along `centre`: per point the rail's centre line (x, the rail top's
// height y, z), x right and z forward, z increasing. `scale` (optional, per point): the profile's
// width and height factors (a switch blade planed down towards its toe). For parts drawn outside
// the track blocks (world turnouts) that must look like the track around them.
void sweepRail(MeshMaker& m, const std::vector<glm::dvec3>& centre, const std::vector<glm::dvec2>& scale = {});
// The plain track's fastening of one rail on a sleeper: a pad, two shoulders and two Pandrol
// e-clips, the rail's centre at (x, z), the rail top at height y (the sleeper below it as the
// track's).
void railFastening(MeshMaker& m, double x, double y, double z);
// The rail's foot below its top, the sleeper's top below the rail top, a sleeper's height (m).
inline constexpr double kRailFootY = -0.174, kSleeperTopY = -0.182, kSleeperHeight = 0.20;

// A mast (or portal) at a track position s carrying the contact line over parallel tracks at
// `offsets` (rail 0 at the origin, frame of rail 0 there).
// `obstacles`: other tracks across the mast's line (offsets, m) that its masts must keep clear of
// (2.6 m from their centre): a mast that would stand closer moves outward past them.
StaticMesh buildMast(const std::vector<double>& offsets, const Catenary& c, double s, const std::vector<double>& obstacles = {});
// Where buildMast's masts stand (offsets, m), for the same tracks and obstacles.
std::vector<double> mastPositions(const std::vector<double>& offsets, const std::vector<double>& obstacles = {});

} // namespace ots::track
