#pragma once
// Signalling of the world runtime: block occupancy and signal aspects on the compiled railway
// (docs/railway-world-architecture-spec.md §6.1: RailSnapshot signals, blocks, interlocking
// routes).
//
//  * A block is a BlockDef's edges; an edge in none is a block of its own. It is occupied while
//    any train stands on one of its edges.
//  * A signal looks along its way (as the switches are set) and counts the clear blocks before the
//    first occupied one, a buffer stop or a switch set against it: that count picks its aspect
//    (2 aspects R/G, 3 R/Y/G, else the Korean five R/YY/Y/YG/G).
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

    void update(const std::vector<TrainOnTrack>& trains);
    [[nodiscard]] int aspect(u32 signal) const { return signal < aspects_.size() ? aspects_[signal] : 0; }
    [[nodiscard]] bool blockOccupied(u32 block) const { return block < occupied_.size() && occupied_[block]; }

    // The next signal facing a train (its leading end at train coordinate `lead`, running `dir`
    // along x), within `range` m along its way as the switches are set.
    struct Ahead {
        u32 signal = 0;
        double distance = 0.0;
        int aspect = 0;
        std::string name;
    };
    [[nodiscard]] std::optional<Ahead> ahead(const WorldFollower& f, double lead, int dir, double range = 3000.0) const;

    // The next facing switch on a train's way (where its way splits), within `range` m.
    struct SwitchAhead {
        rail::SwitchHandle sw;
        double distance = 0.0;
    };
    [[nodiscard]] std::optional<SwitchAhead> switchAhead(const WorldFollower& f, double lead, int dir, double range = 2000.0) const;

private:
    // Walks along the track from an edge position in a direction, calling f(edge, from, to, dir)
    // for each stretch; f returns false to stop. Ends at a buffer stop, `range` or 64 edges.
    template <class F>
    void walk(rail::DirectedTrackPosition from, double range, F&& f) const;
    const WorldTrack& track_;
    std::vector<u32> blockOf_; // per edge
    std::vector<char> occupied_;
    std::vector<std::vector<std::pair<double, double>>> under_; // per edge: offsets under trains
    std::vector<int> aspects_;
    u32 blocks_ = 0;
};

} // namespace ots::world
