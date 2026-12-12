#pragma once
// Track graph of a route with parallel tracks and turnouts (native routes, docs/route-format.md).
//
// Every track is described in the coordinates of its line: line 0 is rail 0's, other lines
// (Route::branches: 지선, 삼각선) have their own track positions. A track is a track position s
// of its line and a lateral offset (m, + right) that is either constant (a parallel track) or
// follows a path (a turnout lead + reverse curve between two parallel tracks). Edges are such
// pieces between nodes; a node where one direction offers two edges is a switch. Lines meet at
// junctions (TrackJoin), where one line's s may run the other way than the other's: an edge
// is entered either way, and `next` says which. A route without a network (openBVE routes)
// has only rail 0 and trains run on the plain track position.
#include "phx/core/Types.hpp"

#include <glm/glm.hpp>

#include <cmath>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace ots {
using namespace phx; // u8 / u32 / f32 ...

struct Route;
struct TrackPose;

// A connecting track between two parallel tracks: turnout lead curve, straight at the frog
// angle and a reverse curve of the same radius (or just two curves when the tracks are close).
struct TrackPath {
    double s0 = 0.0, length = 0.0; // covers track positions [s0, s0 + length]
    double from = 0.0, to = 0.0;   // lateral offsets (m, + right) at either end
    double radius = 0.0, angle = 0.0;
    double speed = std::numeric_limits<double>::infinity(); // m/s allowed on it
    double bladeStart = 0.0, bladeEnd = 0.0; // switch blade length at a toe at either end (0: none)
    // false: a track running alongside rail 0 at a varying distance (the offset `profile`:
    // track position, offset), not a turnout connection.
    bool connecting = true;
    std::vector<glm::dvec2> profile;
    [[nodiscard]] double offsetAt(double s) const;
    [[nodiscard]] double s1() const { return s0 + length; }
    // Track position where the lateral distance from the start reaches `dy` (lead part).
    [[nodiscard]] double reach(double dy) const;
    // Hash of everything above: names the path in cache keys the same from run to run (an address
    // did not, and every track block at a turnout was built again each start). Worked out on first
    // use; the path must not change after that.
    [[nodiscard]] u64 contentHash() const;

private:
    mutable u64 hash_ = 0;
};

// The S-shaped path between `from` and `to` starting at s0. Its speed is that of the lead
// curve without cant at an unbalanced lateral acceleration of 0.04 g: v = √(f·g·R).
std::shared_ptr<TrackPath> makeTrackPath(double s0, double from, double to, double radius, double angle);

struct TrackEdge {
    u32 line = 0;              // 0 rail 0's line, n Route::branches[n − 1]
    double s0 = 0.0, s1 = 0.0; // track positions of its line
    double offset = 0.0;       // parallel track: its centre line
    std::shared_ptr<const TrackPath> path; // or a connecting track
    u32 node0 = 0, node1 = 0;  // nodes at s0 and s1
    [[nodiscard]] double offsetAt(double s) const { return path ? path->offsetAt(s) : offset; }
    // Rail 0 or a path joining it: the signalled main track.
    [[nodiscard]] bool main() const {
        if (line != 0) return false;
        if (path) return path->connecting && (std::abs(path->from) < 1e-3 || std::abs(path->to) < 1e-3);
        return std::abs(offset) < 1e-3;
    }
    // A connecting track (turnout lead), as opposed to a parallel one.
    [[nodiscard]] bool connecting() const { return path && path->connecting; }
};

struct TrackNode {
    u32 line = 0;
    double s = 0.0, offset = 0.0;
    // The two ways on from here: `minus` towards smaller s of the node's line, `plus` towards
    // larger. At a junction an edge of a line running the other way lies on the opposite side
    // (an edge starting here can be in `minus`).
    std::vector<u32> minus, plus;
};

// Where two lines meet: track (lineA, sA, offA) is track (lineB, sB, offB). `same`: both lines'
// track positions grow the same way there.
struct TrackJoin {
    u32 lineA = 0;
    double sA = 0.0, offA = 0.0;
    u32 lineB = 0;
    double sB = 0.0, offB = 0.0;
    bool same = true;
};

// A move onto an edge: the edge and the way it is run (+1 towards larger s of its line).
struct TrackStep {
    u32 edge = 0;
    int dir = 1;
};

struct TrackSwitch {
    std::string name;
    u32 node = 0;
    int dir = 1;               // +1: the choice is made travelling towards larger s
    std::vector<u32> options;  // [0] normal (the through track), [1] reverse
    // dir is in the frame of the node's line (TrackNode::line); `s` its track position there
    double clearance = 60.0;   // m from the toe a train locks it (to the fouling points)
    u8 initial = 0;            // position at the start (the route's `position`); the runtime state is Simulation::switchPositions
    [[nodiscard]] double s(const std::vector<TrackNode>& nodes) const { return nodes[node].s; }
};

// Two tracks closer than the fouling spacing (차량접촉한계): trains on both collide.
struct TrackFouling {
    u32 a = 0, b = 0;           // the two edges
    double lo = 0.0, hi = 0.0;  // track positions where they are too close
    std::vector<double> marks;  // fouling points (clearance reached): a marker post stands there
};

// Track centre widening of a parallel track on a curve (KR C-14020 3.11 (4)): the clearance
// widening 50000/R mm plus the lean from cant and slack (towards the inside of the curve
// 2.4·C + S, the outside 0.8·C); none from R 2500 m. Returns m, to add away from rail 0.
inline double curveSpacingWidening(double radius, double cantM, double slackM, bool innerSide) {
    if (radius == 0.0 || std::abs(radius) >= 2500.0) return 0.0;
    const double c = std::abs(cantM) * 1000.0, s = std::abs(slackM) * 1000.0;
    return (50000.0 / std::abs(radius) + (innerSide ? 2.4 * c + s : 0.8 * c)) / 1000.0;
}

class TrackNetwork {
public:
    struct Piece {
        double s0, s1, offset;
        std::shared_ptr<const TrackPath> path;
        u32 line = 0;
    };
    // Builds the graph from track pieces (parallel tracks may be infinite: clamped to their
    // line, lineEnds[line] long). Parallel tracks are split where a path or a junction joins them.
    // foulingSpacing: track centre distance below which vehicles on both tracks touch.
    void build(const std::vector<Piece>& pieces, const std::vector<double>& lineEnds, double foulingSpacing = 4.0,
               const std::vector<TrackJoin>& joins = {});
    void build(const std::vector<Piece>& pieces, double routeEnd, double spacing = 4.0) { build(pieces, std::vector<double>{routeEnd}, spacing); }

    [[nodiscard]] bool empty() const { return edges.empty(); }
    // The edge a train on `edge` runs onto past its end in direction dir (+1 / −1 in the edge's
    // line), and the way it then runs it, as the switches are set (`positions` per switch; empty:
    // their initial positions); none at a buffer stop.
    [[nodiscard]] std::optional<TrackStep> next(u32 edge, int dir, const std::vector<u8>* positions = nullptr) const;
    // The node a train running `edge` in dir reaches, and the switch it meets there (if any).
    [[nodiscard]] u32 nodeAhead(u32 edge, int dir) const { return dir > 0 ? edges[edge].node1 : edges[edge].node0; }
    [[nodiscard]] std::optional<std::size_t> switchAhead(u32 edge, int dir) const;
    // The parallel (or surveyed) track at `offset` covering s of a line (none: no such track there).
    [[nodiscard]] std::optional<u32> edgeAt(double s, double offset, u32 line = 0) const;
    [[nodiscard]] std::optional<std::size_t> switchAt(u32 node, int dir) const;
    // Pose on an edge: its line's pose moved sideways and turned along the edge (direction
    // towards larger s).
    [[nodiscard]] TrackPose pose(const Route& route, u32 edge, double s) const;
    // Switches no fouling zone begins at (junctions of two lines: build() compares tracks of one
    // line only) are locked until their ways are `foulingSpacing` apart in the world (at most
    // 500 m), plus 5 m. Needs the lines' geometry, so it runs after build().
    void lockJunctions(const Route& route);

    std::vector<TrackEdge> edges;
    std::vector<TrackNode> nodes;
    std::vector<TrackSwitch> switches;
    std::vector<TrackFouling> foulings;
    // Per edge: the foulings whose side (not main-track) edge it is (TrainSim::foulsMain looks only
    // at the edges under a train). Made by build().
    std::vector<std::vector<u32>> sideFoulings;
    // Turnout ends that meet no track (s, offset): the route's turnouts don't match its tracks there.
    std::vector<glm::dvec2> looseEnds;
    // Junctions whose tracks were not found on both lines.
    std::vector<TrackJoin> looseJoins;
    double foulingSpacing = 4.0;
};

} // namespace ots
