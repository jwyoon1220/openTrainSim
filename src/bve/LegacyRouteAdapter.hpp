#pragma once
// The track graph of a loaded route (TrackNetwork, openBVE or native) as a rail::Topology, read
// only (docs/railway-world-architecture-spec.md, A1). Edge i and switch i of route.network are
// EdgeHandle(i) and SwitchHandle(i); a route without a network (openBVE) has one edge, rail 0.
//
// The legacy graph picks an exit by which side of a node an edge lies on; here every edge end
// is a port and every way through a node a transition, a facing switch's ways conditioned on its
// position. The legacy fallbacks for switch positions (missing: the initial position, out of
// range: the last option) are not part of the topology: LegacyRail::switchStates() applies
// them on every call, so that new railway data never inherits them.
#include "bve/Route.hpp"
#include "rail/Alignment.hpp"
#include "rail/Frame.hpp"
#include "rail/Topology.hpp"
#include "util/Expected.hpp"

#include <optional>
#include <string>
#include <vector>

namespace ots {

struct LegacyRail {
    rail::Topology topology;
    // Where each route.sections entry (its signal) stands, facing its direction of travel; none
    // if no edge of its track covers its position. Offsets are in the edge line's track positions.
    struct SectionPlace {
        std::optional<rail::TrackPosition> at;
        rail::Direction dir = rail::Direction::Forward;
    };
    std::vector<SectionPlace> sections;
    // Lineside objects that apply across the tracks (stations, speed limits, beacons: the
    // simulation judges them by rail 0's track position whatever track the train is on): every
    // edge of rail 0's line covering their track position, parallel tracks and turnout leads
    // included. Index as route.stations / route.limits / route.beacons; stopPoints[i][k] is
    // route.stations[i].stops[k]. Empty: beyond the track.
    using Places = std::vector<rail::TrackPosition>;
    std::vector<Places> stations, limits, beacons;
    std::vector<std::vector<Places>> stopPoints;
    // Places where the two graphs may differ (loop edges, several exits without a switch) and
    // sections that found no edge.
    std::vector<std::string> diagnostics;
    std::vector<u32> loopEdges; // edges with both ends on one node

    // Switch states for the topology from Simulation::switchPositions (null: the initial ones),
    // with the legacy fallbacks applied.
    [[nodiscard]] std::vector<u8> switchStates(const std::vector<u8>* positions) const;
    // TrackNetwork::next() through the topology: same arguments, same result (loop edges excepted).
    [[nodiscard]] std::optional<TrackStep> next(u32 edge, int dir, const std::vector<u8>* positions) const;

    std::vector<u8> initial;  // per switch: TrackSwitch::initial
    std::vector<u8> options;  // per switch: its number of options
};

Expected<LegacyRail> adaptLegacy(const Route& route);
// A line's blocks (rail 0's: route.blocks) as an alignment in the engine's horizontal plane taken
// as east-north (x = east, z = north): each block an arc or straight of its plan length
// blockLength / √(1 + pitch²) at its pitch, chained from the first block's origin and direction.
// Kinks between blocks (openBVE Track.Turn) are not represented: see kinks.
struct LegacyAlignment {
    rail::Alignment alignment;
    std::size_t kinks = 0; // blocks whose recorded start direction differs from the chained one by over 1e-6 rad
};
LegacyAlignment legacyAlignment(const std::vector<RouteBlock>& blocks, double blockLength);
// Every edge of rail 0's line covering track position s (see LegacyRail::stations).
LegacyRail::Places placesAcross(const Route& route, double s);

} // namespace ots
