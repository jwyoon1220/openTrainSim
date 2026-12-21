#pragma once
// Signalling of the world runtime: block occupancy and signal aspects on the compiled railway
// (docs/railway-world-architecture-spec.md §6.1: RailSnapshot signals, blocks, interlocking
// routes).
//
//  * A block is a BlockDef's edges; an edge in none is a block of its own. It is occupied while
//    any train stands on one of its edges.
//  * A signal looks along its way (as the switches are set) and counts the clear blocks before the
//    first occupied one, a buffer stop or a switch set against it: that count picks its aspect
//    (2 R/G, 3 R/Y/G, 4 R/Y/YG/G, else 5 R/YY/Y/YG/G).
//  * The entry signal of interlocking routes shows proceed only when one of its routes lies as
//    the switches are set (its switches so) and is free.
#include "world/WorldFollower.hpp"

#include <optional>
#include <string>
#include <vector>

namespace ots::world {

struct TrainOnTrack {
    const WorldFollower* follower = nullptr;
    double rear = 0.0, front = 0.0; // its train coordinates
};

class WorldSignals {
public:
    explicit WorldSignals(const WorldTrack& track);

    // `own`: the index in `trains` of the train whose receivers ask (the player's), whose own
    // occupancy the transmitted aspects (ownAspect) ignore, as the lineside does for a train
    // passing its signal.
    void update(const std::vector<TrainOnTrack>& trains, std::optional<std::size_t> own = std::nullopt);
    void setExtinguished(u32 signal, bool value) { if (signal < extinguished_.size()) extinguished_[signal] = value; }
    [[nodiscard]] bool extinguished(u32 signal) const { return signal < extinguished_.size() && extinguished_[signal]; }
    [[nodiscard]] int aspect(u32 signal) const;
    [[nodiscard]] int ownAspect(u32 signal) const;
    // The aspect numbers a signal can show (2 aspects {0, 4}, 3 {0, 2, 4}, 4 {0, 2, 3, 4}, else 0–4).
    [[nodiscard]] std::vector<int> aspectsOf(u32 signal) const;
    [[nodiscard]] bool blockOccupied(u32 block) const { return block < occupied_.size() && occupied_[block]; }
    [[nodiscard]] bool edgeOccupied(rail::EdgeHandle e) const { return e.index() < under_.size() && !under_[e.index()].empty(); }
    // A train on the edge between offsets a and b (either order).
    [[nodiscard]] bool occupiedBetween(rail::EdgeHandle e, double a, double b) const;
    // A train on a route's edges (its first from the entry signal on).
    [[nodiscard]] bool routeOccupied(u32 route) const;
    // A train stands on a route's last track only, clear of the rest and of the last track's
    // first 50 m (its switches behind it): the route's sectional release (WorldControl::update).
    [[nodiscard]] bool routeClearBehindLast(u32 route) const;

    // The next signal facing a train (its leading end at train coordinate `lead`, running `dir`
    // along x), within `range` m along its way as the switches are set.
    struct Ahead {
        u32 signal = 0;
        double distance = 0.0;
        int aspect = 0;
        std::string name;
    };
    // `mainOnly`: only a main signal (home, starting, protecting, block, shunt): what a driver obeys. A
    // subsidiary signal (distant, passing) nearer than the main signal behind it must not hide it.
    [[nodiscard]] std::optional<Ahead> ahead(const WorldFollower& f, double lead, int dir, double range = 3000.0, bool mainOnly = false) const;

    // The next facing switch on a train's way (where its way splits), within `range` m.
    struct SwitchAhead {
        rail::SwitchHandle sw;
        double distance = 0.0;
    };
    [[nodiscard]] std::optional<SwitchAhead> switchAhead(const WorldFollower& f, double lead, int dir, double range = 2000.0) const;

    // What lies along a train's way from train coordinate `from` (running `dir` along x), as the
    // switches are set, within `range` m: the signals facing it and where each edge begins (the
    // first at 0), at distances from `from`.
    struct Along {
        std::vector<std::pair<double, u32>> signals;
        std::vector<std::pair<double, rail::EdgeHandle>> edges;
    };
    [[nodiscard]] Along along(const WorldFollower& f, double from, int dir, double range) const;

private:
    // Walks along the track from an edge position in a direction, calling f(edge, from, to, dir)
    // for each stretch; f returns false to stop. Ends at a buffer stop, `range` or 64 edges.
    template <class F>
    void walk(rail::DirectedTrackPosition from, double range, F&& f) const;
    const WorldTrack& track_;
    std::vector<u32> blockOf_; // per edge
    std::vector<std::vector<u32>> signalsOn_; // per edge: the signals standing on it
    std::vector<char> occupied_;
    struct Under {
        double lo, hi;    // edge offsets
        std::size_t train; // index in update's list
    };
    std::vector<std::vector<Under>> under_; // per edge: the stretches under trains
    // what the last update saw (nothing changed: the aspects stand)
    std::vector<std::vector<Under>> next_;
    std::vector<u8> seenSwitches_;
    std::optional<std::size_t> seenOwn_;
    u64 seenRoutes_ = 0; // the interlocking's version when the aspects were worked out
    bool updated_ = false;
    std::vector<std::vector<u32>> routesFrom_; // per signal: the interlocking routes it is the entry of
    std::vector<char> ownTouched_;             // per signal (last update): its evaluation met the own train
    std::vector<int> aspects_, ownAspects_;
    std::vector<u32> followed_;
    [[nodiscard]] int displayedAspect(u32 signal, const std::vector<int>& values) const;
    std::vector<char> extinguished_;
    u32 blocks_ = 0;
};

} // namespace ots::world
