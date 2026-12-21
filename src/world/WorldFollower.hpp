#pragma once
// A train on the compiled railway (docs/railway-world-architecture-spec.md §6.1, §8; the world
// runtime). The train's own coordinate x maps onto a chain of links on rail::Topology edges, each
// run one way; the chain grows and shrinks as the train moves, through the switches as set
// (Topology::next), and ends at a buffer stop where the track ends.
//
// Poses come from the edges' alignments, through the world's anchor (an ENU frame near the
// camera and the trains: double precision, the Earth's curvature exact) into engine axes
// (x east, y up, z north of the anchor).
#include "content/PackageSet.hpp"
#include "rail/Frame.hpp"
#include "rail/RailSnapshot.hpp"
#include "rail/Interlocking.hpp"
#include "sim/TrackFollower.hpp"

#include <deque>
#include <mutex>
#include <unordered_map>
#include <vector>
#include <optional>

namespace ots::world {

// What the followers of one world share: the compiled railway, its switch positions and the
// anchor frame for engine coordinates.
struct WorldTrack {
    const rail::RailSnapshot& snapshot;
    std::vector<u8> switches;  // per switch: its state
    rail::ENUFrame anchor;
    const rail::Interlocking* interlocking = nullptr; // routes set from the CTC lock their switches
    content::OperatorRules rules;                      // the world's operator (world.json "operator")
    // A switch may go to `state`: it is there already, or no set route locks it.
    [[nodiscard]] bool mayThrow(rail::SwitchHandle sw, u8 state) const {
        return switches[sw.index()] == state || !interlocking || !interlocking->locked(sw);
    }
    // Some route of the interlocking sets the switch (it is thrown by setting the route)
    [[nodiscard]] bool routeSets(rail::SwitchHandle sw) const { return sw.index() < routed_.size() && routed_[sw.index()]; }
    std::vector<std::vector<u32>> neutralsOn; // per edge: its neutral sections (절연구간)
    WorldTrack(const rail::RailSnapshot& s, const rail::Geodetic& anchorAt) : snapshot(s), switches(s.switches.size(), 0), anchor(anchorAt) {
        routed_.assign(s.switches.size(), 0);
        for (const rail::RouteDef& r : s.routes)
            for (const rail::SwitchCond& c : r.switches) routed_[c.sw.index()] = 1;
        neutralsOn.resize(s.topology.edgeCount());
        for (u32 i = 0; i < s.neutralSections.size(); ++i) neutralsOn[s.neutralSections[i].edge.index()].push_back(i);
    }
    // A point on the track in engine coordinates.
    [[nodiscard]] glm::dvec3 engineAt(rail::TrackPosition p) const { return rail::enuToEngine(anchor.fromECEF(snapshot.ecef(p))); }
private:
    std::vector<char> routed_; // per switch: some route sets it
};

class WorldFollower final : public TrackFollower {
public:
    explicit WorldFollower(const WorldTrack& track) : track_(track) {}

    // Where the front is put down by the next place(): an edge position, facing the way the
    // train's x grows.
    void startAt(rail::DirectedTrackPosition front) { start_ = front; }

    void place(double front, double length) override;
    Moved follow(double front, double length) override;
    [[nodiscard]] TrackPose pose(double x) const override;
    [[nodiscard]] double speedLimit(double rear, double front) const override;
    [[nodiscard]] double gauge() const override;
    [[nodiscard]] bool powered(double rear, double front) const override;
    [[nodiscard]] std::optional<GraphPosition> graphPosition(double x) const override {
        if (chain_.empty()) return std::nullopt;
        const rail::DirectedTrackPosition p = at(x);
        return GraphPosition{p.at.edge.index(), p.at.offset, p.dir == rail::Direction::Backward};
    }

    // One link: edge e run `dir` (Forward: its offsets grow with x), entered at train coordinate x0.
    struct Link {
        rail::EdgeHandle edge;
        rail::Direction dir = rail::Direction::Forward;
        double x0 = 0.0;
    };
    [[nodiscard]] const std::deque<Link>& chain() const { return chain_; }
    // The edge position under x, facing the way x grows (clamped to the chain's ends).
    [[nodiscard]] rail::DirectedTrackPosition at(double x) const;

private:
    [[nodiscard]] double length(rail::EdgeHandle e) const { return track_.snapshot.topology.edge(e).length; }
    [[nodiscard]] const Link& linkAt(double x) const;
    const WorldTrack& track_;
    std::optional<rail::DirectedTrackPosition> start_;
    std::deque<Link> chain_; // rear to front (growing x)
};

} // namespace ots::world
