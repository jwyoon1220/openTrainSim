#pragma once
// Linear referencing (docs/railway-world-architecture-spec.md §9.2): a line's chainage (이정) on
// the track. A line has references (`id`, unit m or km); each reference is a set of intervals
// mapping a stretch of one edge linearly to a chainage range, and equations (이정 방정식) where
// the chainage jumps. Intervals may overlap: both tracks of a double line carry the same
// chainage, an equation makes one chainage occur twice, a loop passes a point twice.
//
// So positionsAt() always answers a list; a `track` filter (up, down, a track number …) or a
// `near` hint (the previous position) picks one. Queries over the chainage use the intervals
// sorted by their low end and a running maximum of the high ends: O(log n + k); queries at a
// track position use the intervals sorted by edge.
#include "content/Address.hpp"
#include "rail/Topology.hpp"

#include <optional>
#include <string>
#include <vector>

namespace ots::rail {

struct LRSInterval {
    EdgeHandle edge;
    double lo = 0.0, hi = 0.0; // offsets on the edge, lo < hi
    double c0 = 0.0, c1 = 0.0; // chainage at lo and at hi (c1 < c0: chainage decreasing along the edge)
    std::string track;         // optional label: "up", "down", "1" …
};

struct LRSEquation {
    TrackPosition at;
    double before = 0.0, after = 0.0; // the chainage up to the point and from it on
};

struct LRSReference {
    content::Address line;
    std::string id, unit = "km";
    std::vector<LRSInterval> intervals;
    std::vector<LRSEquation> equations;
    // query index (seal())
    std::vector<u32> byLow;      // intervals by their low chainage
    std::vector<double> maxHigh; // running maximum of the high chainage, in that order
    std::vector<u32> byEdge;     // intervals by edge (then in their order)
};

struct ChainageAt {
    u32 interval = 0;
    double chainage = 0.0;
};

class LRS {
public:
    u32 addReference(content::Address line, std::string id, std::string unit);
    void addInterval(u32 ref, LRSInterval i) { refs_[ref].intervals.push_back(std::move(i)); }
    void addEquation(u32 ref, LRSEquation e) { refs_[ref].equations.push_back(e); }
    // Builds the query index; call after the last add.
    void seal();

    [[nodiscard]] std::size_t size() const { return refs_.size(); }
    [[nodiscard]] const LRSReference& reference(u32 ref) const { return refs_[ref]; }
    [[nodiscard]] std::optional<u32> find(const content::Address& line, std::string_view id) const;

    // The chainage of a track position in every interval of the reference that covers it.
    [[nodiscard]] std::vector<ChainageAt> chainagesAt(u32 ref, TrackPosition p) const;
    // Every track position with this chainage (in interval order), or only those on intervals
    // of `track`; with `near`, only the one closest to it (same edge first, then the list order).
    [[nodiscard]] std::vector<TrackPosition> positionsAt(u32 ref, double chainage, std::string_view track = {},
                                                         std::optional<TrackPosition> near = std::nullopt) const;

private:
    std::vector<LRSReference> refs_;
};

} // namespace ots::rail
