#pragma once
// Route finding on the compiled track (docs/railway-world-architecture-spec.md §7.4). The search
// state is (edge, direction); the vehicle's compatibility is a filter applied while searching:
//   gauge            the vehicle's gauge is one of the edge's (an edge without a gauge: allowed)
//   electrification  an electric vehicle needs an edge electrified with a system it takes; a
//                    dual-mode vehicle may also run unelectrified edges
//   direction        the edge's allowed direction
//   limits           axle load, height, width: the edge's limit ≥ the vehicle's; an unknown
//                    limit is allowed with a warning, or refused in strict mode
//   signalling       an edge with a signalling system the vehicle does not carry is refused; an
//                    unsignalled edge is allowed (spec D18)
// Reversing (a switchback) is a move of its own with a cost, only for a vehicle driven from
// both ends: past the end of an edge the train comes back along it.
#include "rail/RailSnapshot.hpp"

#include <optional>
#include <string>
#include <functional>
#include <vector>

namespace ots::rail {

struct VehicleProfile {
    u16 gauge = 1435;                          // mm
    bool electric = false, dualMode = false;   // dual: may also run where there is no wire
    std::vector<std::string> electrification;  // systems it takes ("ac25k" …)
    std::vector<std::string> signalling;       // systems it carries; empty: none
    double axleLoad = 0.0, height = 0.0, width = 0.0; // t, m (0: not given, not checked)
    bool reversible = true;                    // a cab at both ends
    bool strict = false;                       // unknown limits refuse instead of warn
};

struct PathRequest {
    DirectedTrackPosition from; // where the train is and the way it faces
    TrackPosition to;
    VehicleProfile vehicle;
    double reversalCost = 600.0; // metres a reversal counts as
    std::vector<char> avoid;     // per edge, non-zero: not run (but for the goal's edge), e.g. a track a train stands on
    // Extra metres a move through a node counts as (none: 0), e.g. taking a turnout's diverging
    // track, so that a drive keeps to its line instead of crossing over wherever the other line
    // is a few metres shorter. Not part of `Path::length`.
    std::function<double(const Topology::Transition&)> transitionCost;
};

struct Path {
    std::vector<Step> steps;          // from the start edge to the goal edge (a reversal repeats an edge the other way)
    std::vector<SwitchCond> switches; // states to set, in path order
    double length = 0.0;              // metres run (reversals add their edge twice)
    u32 reversals = 0;
    u32 costlyTransitions = 0;        // moves `transitionCost` charged for
    double cost = 0.0;                // what the search minimised: length + reversal and transition costs
    std::vector<std::string> warnings;
};

// Why an edge refuses the vehicle running it in direction d (none: it may), and warnings for
// unknown limits.
[[nodiscard]] std::optional<std::string> refuses(const EdgeAttributes& a, Direction d, const VehicleProfile& v, std::vector<std::string>* warnings = nullptr);

[[nodiscard]] Expected<Path> findPath(const RailSnapshot& s, const PathRequest& request);

} // namespace ots::rail
