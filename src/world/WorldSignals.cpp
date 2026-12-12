#include "phx/profile/Profiler.hpp"
#include "world/WorldSignals.hpp"

#include <algorithm>
#include <array>

namespace ots::world {

using rail::Direction;
using rail::EdgeHandle;

namespace {
// aspect numbers by clear blocks ahead (0 R, 1 YY, 2 Y, 3 YG, 4 G); the block right beyond the
// signal counts: one clear block is the most restrictive proceed
int aspectFor(u8 kinds, int clear) {
    if (kinds <= 2) return clear > 0 ? 4 : 0;
    if (kinds == 3) {
        static constexpr std::array<int, 3> a{0, 2, 4};
        return a[std::size_t(std::min(clear, 2))];
    }
    static constexpr std::array<int, 5> a{0, 1, 2, 3, 4};
    return a[std::size_t(std::min(clear, 4))];
}
Direction reversed(Direction d) { return d == Direction::Forward ? Direction::Backward : Direction::Forward; }
} // namespace

WorldSignals::WorldSignals(const WorldTrack& track) : track_(track) {
    const rail::RailSnapshot& s = track.snapshot;
    blockOf_.assign(s.edges.size(), ~0u);
    for (u32 b = 0; b < s.blocks.size(); ++b)
        for (const EdgeHandle e : s.blocks[b].edges) blockOf_[e.index()] = b;
    blocks_ = u32(s.blocks.size());
    for (u32& b : blockOf_)
        if (b == ~0u) b = blocks_++; // an edge in no block: a block of its own
    occupied_.assign(blocks_, 0);
    aspects_.assign(s.signals.size(), 0);
    routesFrom_.resize(s.signals.size());
    for (u32 r = 0; r < s.routes.size(); ++r)
        if (s.routes[r].entry < routesFrom_.size()) routesFrom_[s.routes[r].entry].push_back(r);
}

template <class F>
void WorldSignals::walk(rail::DirectedTrackPosition at, double range, F&& f) const {
    const rail::RailSnapshot& s = track_.snapshot;
    double done = 0.0;
    for (int i = 0; i < 64 && done < range; ++i) {
        const double len = s.topology.edge(at.at.edge).length;
        const double to = at.dir == Direction::Forward ? len : 0.0;
        if (!f(at.at.edge, at.at.offset, to, at.dir, done)) return;
        done += std::abs(to - at.at.offset);
        const auto n = s.topology.next(at.at.edge, at.dir, track_.switches);
        if (n.status != rail::Topology::NextStatus::Ok) {
            f(EdgeHandle(), 0.0, 0.0, at.dir, -1.0); // the end: a buffer stop or a switch set against it
            return;
        }
        at = {{n.step.edge, n.step.dir == Direction::Forward ? 0.0 : s.topology.edge(n.step.edge).length}, n.step.dir};
    }
}

void WorldSignals::update(const std::vector<TrainOnTrack>& trains, std::optional<std::size_t> own) {
    PHX_PROFILE_SCOPE("WorldSignals::update");
    const rail::RailSnapshot& s = track_.snapshot;
    // the stretches of edge under the trains (edge offsets)
    for (auto& v : next_) v.clear();
    next_.resize(s.edges.size());
    for (std::size_t k = 0; k < trains.size(); ++k) {
        const TrainOnTrack& t = trains[k];
        for (const WorldFollower::Link& l : t.follower->chain()) {
            const double len = s.topology.edge(l.edge).length;
            const double t0 = std::max(t.rear, l.x0) - l.x0, t1 = std::min(t.front, l.x0 + len) - l.x0;
            if (t1 <= t0) continue;
            const bool fwd = l.dir == Direction::Forward;
            next_[l.edge.index()].push_back({fwd ? t0 : len - t1, fwd ? t1 : len - t0, k});
        }
    }
    // the same trains on the same stretches, the switches as they were: every aspect stands
    auto sameUnder = [](const std::vector<Under>& x, const std::vector<Under>& y) {
        return std::ranges::equal(x, y, [](const Under& p, const Under& q) { return p.lo == q.lo && p.hi == q.hi && p.train == q.train; });
    };
    if (updated_ && own == seenOwn_ && track_.switches == seenSwitches_ && std::ranges::equal(next_, under_, sameUnder)) return;
    std::swap(under_, next_);
    seenSwitches_ = track_.switches, seenOwn_ = own, updated_ = true;
    std::ranges::fill(occupied_, 0);
    for (u32 e = 0; e < under_.size(); ++e)
        if (!under_[e].empty()) occupied_[blockOf_[e]] = 1;
    ownAspects_.resize(s.signals.size());
    ownTouched_.assign(s.signals.size(), 0);
    // aspects with every train, then (for the receivers) without `own` — only for the signals
    // whose evaluation met the own train (for the others nothing would differ)
    for (int pass = 0; pass < (own ? 2 : 1); ++pass) {
        const std::size_t skip = pass == 0 ? ~std::size_t(0) : *own;
        const std::size_t mark = own ? *own : ~std::size_t(0);
        std::vector<int>& out = pass == 0 ? aspects_ : ownAspects_;
        char* touched = nullptr;
        auto busy = [&](EdgeHandle e, double a, double b) {
            const double lo = std::min(a, b), hi = std::max(a, b);
            bool hit = false;
            for (const Under& r : under_[e.index()]) {
                if (!(r.lo < hi && r.hi > lo)) continue;
                if (r.train == mark && touched) *touched = 1;
                if (r.train != skip) hit = true;
            }
            return hit;
        };
        for (u32 i = 0; i < s.signals.size(); ++i) {
            if (pass == 1 && !ownTouched_[i]) {
                out[i] = aspects_[i];
                continue;
            }
            touched = pass == 0 ? &ownTouched_[i] : nullptr;
            const rail::SignalDef& sg = s.signals[i];
            // an interlocking route's entry: proceed only along a route that lies as the switches
            // are set, clear from the signal on
            const std::vector<u32>& from = routesFrom_[i];
            bool set = false;
            for (const u32 ri : from) {
                const rail::RouteDef& r = s.routes[ri];
                bool ok = std::ranges::all_of(r.switches, [&](const rail::SwitchCond& c) { return track_.switches[c.sw.index()] == c.state; });
                for (std::size_t k = 0; k < r.path.size() && ok; ++k) {
                    const rail::Step& st = r.path[k];
                    const double len = s.topology.edge(st.edge).length;
                    double a = st.dir == Direction::Forward ? 0.0 : len, b = st.dir == Direction::Forward ? len : 0.0;
                    if (k == 0 && st.edge == sg.at.edge) a = sg.at.offset;
                    ok = !busy(st.edge, a, b);
                }
                set = set || ok;
            }
            if (!from.empty() && !set) {
                out[i] = 0;
                continue;
            }
            // clear blocks along its way from the signal on
            int clear = 0;
            u32 last = ~0u;
            walk({sg.at, sg.facing}, 6000.0, [&](EdgeHandle e, double from, double to, Direction, double done) {
                if (done < 0.0) return false; // the track ends
                if (busy(e, from, to)) return false;
                const u32 b = blockOf_[e.index()];
                if (b != last) last = b, ++clear;
                return clear < 5;
            });
            out[i] = aspectFor(sg.aspects, clear);
        }
    }
    if (!own) ownAspects_ = aspects_;
}

bool WorldSignals::occupiedBetween(EdgeHandle e, double a, double b) const {
    if (e.index() >= under_.size()) return false;
    const double lo = std::min(a, b), hi = std::max(a, b);
    return std::ranges::any_of(under_[e.index()], [&](const Under& r) { return r.lo < hi && r.hi > lo; });
}

bool WorldSignals::routeOccupied(u32 route) const {
    const rail::RailSnapshot& s = track_.snapshot;
    if (route >= s.routes.size()) return false;
    const rail::RouteDef& r = s.routes[route];
    const rail::SignalDef& sg = s.signals[r.entry];
    for (std::size_t k = 0; k < r.path.size(); ++k) {
        const rail::Step& st = r.path[k];
        const double len = s.topology.edge(st.edge).length;
        double a = st.dir == Direction::Forward ? 0.0 : len;
        const double b = st.dir == Direction::Forward ? len : 0.0;
        if (k == 0 && st.edge == sg.at.edge) a = sg.at.offset;
        if (occupiedBetween(st.edge, a, b)) return true;
    }
    return false;
}

std::vector<int> WorldSignals::aspectsOf(u32 signal) const {
    const u8 kinds = signal < track_.snapshot.signals.size() ? track_.snapshot.signals[signal].aspects : 2;
    if (kinds <= 2) return {0, 4};
    if (kinds == 3) return {0, 2, 4};
    return {0, 1, 2, 3, 4};
}

WorldSignals::Along WorldSignals::along(const WorldFollower& f, double from, int dir, double range) const {
    const rail::RailSnapshot& s = track_.snapshot;
    Along out;
    if (f.chain().empty()) return out;
    rail::DirectedTrackPosition at = f.at(from);
    if (dir < 0) at.dir = reversed(at.dir);
    walk(at, range, [&](EdgeHandle e, double a, double b, Direction d, double done) {
        if (done < 0.0) return false;
        out.edges.emplace_back(done, e);
        std::vector<std::pair<double, u32>> here;
        for (u32 i = 0; i < s.signals.size(); ++i) {
            const rail::SignalDef& sg = s.signals[i];
            if (sg.at.edge != e || sg.facing != d) continue;
            const double ds = d == Direction::Forward ? sg.at.offset - a : a - sg.at.offset;
            if (ds >= 0.0 && ds <= std::abs(b - a)) here.emplace_back(done + ds, i);
        }
        std::ranges::sort(here);
        out.signals.insert(out.signals.end(), here.begin(), here.end());
        return true;
    });
    return out;
}

std::optional<WorldSignals::Ahead> WorldSignals::ahead(const WorldFollower& f, double lead, int dir, double range) const {
    const rail::RailSnapshot& s = track_.snapshot;
    if (f.chain().empty()) return std::nullopt;
    rail::DirectedTrackPosition at = f.at(lead);
    if (dir < 0) at.dir = reversed(at.dir);
    std::optional<Ahead> out;
    walk(at, range, [&](EdgeHandle e, double from, double to, Direction d, double done) {
        if (done < 0.0) return false;
        double best = std::numeric_limits<double>::infinity();
        u32 which = 0;
        for (u32 i = 0; i < s.signals.size(); ++i) {
            const rail::SignalDef& sg = s.signals[i];
            if (sg.at.edge != e || sg.facing != d) continue;
            const double ds = d == Direction::Forward ? sg.at.offset - from : from - sg.at.offset;
            if (ds > 0.5 && ds < best) best = ds, which = i;
        }
        if (best < std::numeric_limits<double>::infinity()) {
            out = Ahead{which, done + best, aspects_[which], s.signals[which].id.str()};
            return false;
        }
        (void)to;
        return true;
    });
    return out;
}

std::optional<WorldSignals::SwitchAhead> WorldSignals::switchAhead(const WorldFollower& f, double lead, int dir, double range) const {
    const rail::RailSnapshot& s = track_.snapshot;
    if (f.chain().empty()) return std::nullopt;
    rail::DirectedTrackPosition at = f.at(lead);
    if (dir < 0) at.dir = reversed(at.dir);
    std::optional<SwitchAhead> out;
    walk(at, range, [&](EdgeHandle e, double from, double to, Direction d, double done) {
        if (done < 0.0) return false;
        // where this edge ends: more than one way on = a facing switch
        const auto ways = s.topology.transitionsFrom(rail::Topology::exitPort(e, d));
        if (ways.size() > 1)
            for (const auto& t : ways)
                for (const rail::SwitchCond& c : s.topology.conditions(t)) {
                    out = SwitchAhead{c.sw, done + std::abs(to - from)};
                    return false;
                }
        return true;
    });
    return out;
}

} // namespace ots::world
