#pragma once
// Traffic control of the world runtime (CTC, docs/world-compile.md "세계 모드"): the compiled
// railway's interlocking routes (interlocking.json → rail::Interlocking) set and released, the
// switches thrown by hand, and the board's layout (rail::Schematic).
//
//  * Setting a route: no conflicting route set, its edges clear, no switch it needs locked the
//    other way; its switches are thrown and locked. A set route releases itself once a train has
//    run into it and left it again (all its edges clear after one was occupied), or stands on its
//    last track only (sectional release: an arrival route at the platform).
//  * Throwing a switch: refused while a set route locks it or a train stands on it (within
//    50 m of it on the edges meeting there).
//  * The AI trains and the player's `K` throw only switches that are not locked (WorldTrack).
#include "rail/Interlocking.hpp"
#include "rail/Schematic.hpp"
#include "world/WorldSignals.hpp"

#include <string>
#include <vector>

namespace ots::world {

class WorldControl {
public:
    WorldControl(WorldTrack& track, const WorldSignals& signals, rail::Interlocking& interlocking);

    // Each return a message for the HUD ("진로 … 설정", or why not).
    std::string setRoute(u32 route);
    std::string releaseRoute(u32 route);
    // To its next state (normal → reverse → … → normal).
    std::string throwSwitch(rail::SwitchHandle sw);
    // The routes starting at a signal; a click on it sets the next one not set (all set: releases them).
    [[nodiscard]] std::vector<u32> routesFrom(u32 signal) const;
    std::string pressSignal(u32 signal);

    // After the signalling saw the trains: routes run through release.
    void update();

    [[nodiscard]] const rail::Schematic& layout() const { return layout_; }
    [[nodiscard]] const rail::RailSnapshot& snapshot() const { return track_.snapshot; }
    [[nodiscard]] const WorldTrack& track() const { return track_; }
    [[nodiscard]] const rail::Interlocking& interlocking() const { return interlocking_; }
    [[nodiscard]] bool edgeOccupied(rail::EdgeHandle e) const { return signals_.edgeOccupied(e); }
    [[nodiscard]] bool edgeInSetRoute(rail::EdgeHandle e) const { return e.index() < routed_.size() && routed_[e.index()] > 0; }
    [[nodiscard]] int aspect(u32 signal) const { return signals_.aspect(signal); }
    // The edge end where a switch is (the end of an edge whose way on it decides), for the board.
    [[nodiscard]] rail::PortHandle switchPort(rail::SwitchHandle sw) const { return switchPort_[sw.index()]; }
    // A track position on the board (schematic x, lane): along the edge's polyline by its share
    // of the edge's length (a lane counts as 2 % of the board's width).
    [[nodiscard]] std::optional<glm::dvec2> boardPoint(rail::EdgeHandle e, double offset) const;

private:
    void markRoutes();
    WorldTrack& track_;
    const WorldSignals& signals_;
    rail::Interlocking& interlocking_;
    rail::Schematic layout_;
    std::vector<rail::PortHandle> switchPort_;       // per switch
    std::vector<std::vector<rail::PortHandle>> switchEdges_; // per switch: the edge ends meeting at it
    std::vector<char> entered_;                      // per route: a train has run into it
    std::vector<u32> routed_;                        // per edge: set routes over it
};

} // namespace ots::world
