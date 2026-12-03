#include "rail/LRS.hpp"

#include <algorithm>
#include <cmath>
#include <numeric>

namespace ots::rail {

namespace {
double low(const LRSInterval& i) { return std::min(i.c0, i.c1); }
double high(const LRSInterval& i) { return std::max(i.c0, i.c1); }
// Rounding in the authored values: chainage (in the reference's unit), and offsets on an edge (m).
constexpr double kChainageEps = 1e-9, kOffsetEps = 1e-6;
} // namespace

u32 LRS::addReference(content::Address line, std::string id, std::string unit) {
    refs_.push_back({std::move(line), std::move(id), std::move(unit), {}, {}, {}, {}, {}});
    return u32(refs_.size() - 1);
}

std::optional<u32> LRS::find(const content::Address& line, std::string_view id) const {
    for (u32 i = 0; i < refs_.size(); ++i)
        if (refs_[i].line == line && refs_[i].id == id) return i;
    return std::nullopt;
}

void LRS::seal() {
    for (LRSReference& r : refs_) {
        r.byLow.resize(r.intervals.size());
        std::iota(r.byLow.begin(), r.byLow.end(), 0u);
        std::ranges::stable_sort(r.byLow, {}, [&](u32 i) { return low(r.intervals[i]); });
        r.maxHigh.resize(r.byLow.size());
        double m = -INFINITY;
        for (std::size_t k = 0; k < r.byLow.size(); ++k) r.maxHigh[k] = m = std::max(m, high(r.intervals[r.byLow[k]]));
        r.byEdge.resize(r.intervals.size());
        std::iota(r.byEdge.begin(), r.byEdge.end(), 0u);
        std::ranges::stable_sort(r.byEdge, {}, [&](u32 i) { return r.intervals[i].edge.index(); });
    }
}

std::vector<ChainageAt> LRS::chainagesAt(u32 ref, TrackPosition p) const {
    std::vector<ChainageAt> out;
    const LRSReference& r = refs_[ref];
    const auto [first, last] = std::ranges::equal_range(r.byEdge, p.edge.index(), {}, [&](u32 i) { return r.intervals[i].edge.index(); });
    for (auto it = first; it != last; ++it) {
        const u32 i = *it;
        const LRSInterval& v = r.intervals[i];
        if (p.offset < v.lo - kOffsetEps || p.offset > v.hi + kOffsetEps) continue;
        const double t = v.hi > v.lo ? (p.offset - v.lo) / (v.hi - v.lo) : 0.0;
        out.push_back({i, v.c0 + (v.c1 - v.c0) * std::clamp(t, 0.0, 1.0)});
    }
    return out;
}

std::vector<TrackPosition> LRS::positionsAt(u32 ref, double c, std::string_view track, std::optional<TrackPosition> near) const {
    const LRSReference& r = refs_[ref];
    // candidates: low ≤ c (binary search), then back while the running maximum still reaches c
    const auto end = std::ranges::upper_bound(r.byLow, c + kChainageEps, {}, [&](u32 i) { return low(r.intervals[i]); });
    std::vector<u32> hits;
    for (auto k = std::size_t(end - r.byLow.begin()); k-- > 0;) {
        if (r.maxHigh[k] < c - kChainageEps) break;
        const LRSInterval& v = r.intervals[r.byLow[k]];
        if (high(v) >= c - kChainageEps && (track.empty() || v.track == track)) hits.push_back(r.byLow[k]);
    }
    std::ranges::sort(hits);
    std::vector<TrackPosition> out;
    for (const u32 i : hits) {
        const LRSInterval& v = r.intervals[i];
        const double t = v.c1 != v.c0 ? (c - v.c0) / (v.c1 - v.c0) : 0.0;
        out.push_back({v.edge, v.lo + (v.hi - v.lo) * std::clamp(t, 0.0, 1.0)});
    }
    if (near && out.size() > 1) {
        auto score = [&](const TrackPosition& p) { return p.edge == near->edge ? std::abs(p.offset - near->offset) : INFINITY; };
        const auto best = std::ranges::min_element(out, {}, score); // the first of equals: list order
        out = {*best};
    }
    return out;
}

} // namespace ots::rail
