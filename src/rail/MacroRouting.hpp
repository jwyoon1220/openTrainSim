#pragma once
// The macroscopic network checked against the compiled track (docs/railway-world-architecture-
// spec.md §7.1, §9.1), and the routing graph derived from it.
//
// Every facility with compiled detail gets an anchor: the point of its own track nearest its
// macro position. A link between two such facilities is
//   confirmed  the track joins the anchors without entering another facility, and that run is
//              as long as the link's lengthM (within 1 m + both accuracies + 2 %);
//   mismatch   no such run, or a different length;
//   unverified one end (or both) has no detail.
// MacroRoutingGraph holds the facilities and links; only confirmed links carry a train (their
// length is the track's). A route over unverified links is an estimate: shown, never used to
// place or move a train.
//
// Lines (§9.1): traversal edges exist and follow each other through the topology; a
// connection's port lies on the traversal's first or last edge; a facility of a connection that
// the other line's traversal does not pass is a warning.
#include "content/Macro.hpp"
#include "rail/RailSnapshot.hpp"

#include <optional>
#include <vector>

namespace ots::rail {

enum class LinkValidation : u8 { Unverified, Confirmed, Mismatch };
[[nodiscard]] const char* name(LinkValidation v);

struct FacilityAnchor {
    std::size_t facility = 0; // index into MacroNetwork::facilities
    u32 part = 0;
    TrackPosition at;
    double distanceM = 0.0; // from the macro position, horizontally
    // every track of the facility beside its position (a station has several): the nearest point
    // of each edge not more than 25 m farther than `at`. A link is confirmed when some track of
    // one reaches some track of the other.
    std::vector<TrackPosition> tracks;
};

struct MacroRoutingGraph {
    struct Arc {
        u32 a = 0, b = 0;      // facility indices
        std::size_t link = 0;  // index into MacroNetwork::links
        double length = 0.0;   // the track's (confirmed) or lengthM / the geodesic distance (estimate)
        bool micro = false;    // confirmed by the track
    };
    std::vector<Arc> arcs;
    std::size_t facilities = 0;
    struct Route {
        std::vector<u32> facilities;
        double length = 0.0;
        bool estimated = false; // uses a link the track does not confirm
    };
    // Shortest route; `microOnly`: confirmed links only (what a train may use).
    [[nodiscard]] std::optional<Route> route(u32 from, u32 to, bool microOnly) const;
};

struct MacroVerification {
    std::vector<LinkValidation> links;     // per MacroNetwork::links
    std::vector<double> microLength;       // per link: the track's run (NaN: none)
    std::vector<FacilityAnchor> anchors;
    MacroRoutingGraph graph;
};

[[nodiscard]] MacroVerification verifyMacro(const RailSnapshot& s, const content::MacroNetwork& net, content::Report& report);

} // namespace ots::rail
