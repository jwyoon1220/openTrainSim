#pragma once
// Schematic layout of the compiled track for a CTC board (docs/railway-world-architecture-spec.md
// §15 C5): straight horizontal track lanes, turnouts as diagonals, nothing to scale across.
//
// x: a line reference's chainage where the edge has one (so the board reads like the line's
// kilometre posts), else the distance along the main direction of the track (the principal
// axis of every edge's points). Lanes: edges are taken longest first; each keeps the lane of a
// neighbour it continues straight from (a transition without a switch condition, or a switch's
// state 0), unless that lane is taken there; then the nearest free lane above or below. An
// edge is drawn on its lane, with diagonals at its ends to where its neighbours' lanes are.
#include "rail/RailSnapshot.hpp"

#include <optional>
#include <string>
#include <vector>

namespace ots::rail {

struct SchematicEdge {
    EdgeHandle edge;
    double x0 = 0.0, x1 = 0.0; // along the board (m or the reference unit), x0 ≤ x1
    int lane = 0;              // 0 the first edge's lane; positive up
    std::vector<glm::dvec2> polyline; // (x, lane) from the edge's start to its end
};

struct Schematic {
    std::vector<SchematicEdge> edges;
    int minLane = 0, maxLane = 0;
    double minX = 0.0, maxX = 0.0;
};

// `reference`: an LRS reference to place by (none: the principal axis).
[[nodiscard]] Schematic layoutSchematic(const RailSnapshot& s, std::optional<u32> reference = std::nullopt);

// The layout as SVG (edges, switch nodes, signals, platforms), for a look and for documents.
[[nodiscard]] std::string schematicSVG(const RailSnapshot& s, const Schematic& layout);

} // namespace ots::rail
