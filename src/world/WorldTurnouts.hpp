#pragma once
// The turnouts (분기기) of the world runtime, per partition (docs/world-compile.md "세계 모드"):
// the two legs' track pieces are drawn by WorldScene as for any edge; this adds what makes a
// switch: at its toe the two switch blades and the point machine (전철기) beside them; at the
// crossing (where the inner rails of the two legs cross: their centres one gauge apart) a
// movable-nose crossing (노스가동 크로싱): the crossing block, the nose and its own point machine.
// Laid out from the compiled track alone (the legs sampled every 0.5 m in a frame at the toe):
// per switch one mesh of the fixed parts and one animated object of the moving ones (the blades
// swinging about their heels, the nose about its heel), read with `switchposition`, the switch's
// throw (ScenePlacement::Animated::sw).
#include "world/WorldScene.hpp"

#include <map>
#include <vector>

namespace ots::world {

struct TurnoutStats {
    std::size_t switches = 0, frogs = 0;
};

// Every turnout's rail cuts, by edge index (the legs may lie in other partitions than the toe).
std::map<u32, std::vector<RailCut>> turnoutRailCuts(const WorldTrack& track);

TurnoutStats addTurnouts(const WorldTrack& track, ObjectLibrary& lib, u32 part, std::vector<ScenePlacement>& out);

} // namespace ots::world
