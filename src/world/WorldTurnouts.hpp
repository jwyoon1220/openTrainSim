#pragma once
// The turnouts (분기기) of the world runtime, per partition (docs/world-compile.md "세계 모드"):
// the two legs' track pieces are drawn by WorldScene as for any edge; this adds what makes a
// switch: at its toe the two switch blades (one closed against its stock rail, one open), the
// point machine (전철기) beside them with its throw rod; at the crossing the frog's nose (where
// the inner rails of the two legs cross: their centres one gauge apart) and the two check rails
// opposite it. Laid out from the compiled track alone (the legs sampled every 0.5 m in a frame at
// the toe), one mesh per switch.
#include "world/WorldScene.hpp"

#include <vector>

namespace ots::world {

struct TurnoutStats {
    std::size_t switches = 0, frogs = 0;
};

TurnoutStats addTurnouts(const WorldTrack& track, ObjectLibrary& lib, u32 part, std::vector<ScenePlacement>& out);

} // namespace ots::world
