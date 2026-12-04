#pragma once
// The overhead contact line (전차선로) of the world runtime, per partition (docs/world-compile.md
// "세계 모드"): simple catenary over every electrified edge, as native routes draw it
// (route/TrackBuilder Catenary, buildMast), laid out from the compiled track alone.
//
//  * Mast stations are shared by parallel tracks. The edges are taken longest first; where a
//    station's cross plane (through its point, across its track) cuts an edge within 25 m to its
//    side, running the same way within 30°, that edge is supported there. Between supports
//    further apart than the curve allows, new stations are spaced evenly along the edge.
//  * Span: the chord between two supports may stand off the curved track by L²/8R; with the
//    contact wire's stagger that stays within 0.3 m: L ≤ √(2.4 R), 25–60 m (50 m on straights).
//  * Each station is a mast (one track: a mast beside it with a swivel cantilever; three or more
//    within 12 m: a portal), shared by its offsets; each span a contact wire zigzagging ±0.2 m
//    between alternate supports, a messenger sagging between the mast heads and droppers every
//    5 m, shared by its length (0.05 m steps) and stagger.
//  * Edge ends are supports without a mast (the wire runs through a node at the track centre).
//  * A mast keeps 2.6 m clear of every track crossing its line (also those it does not carry:
//    unelectrified sidings, crossovers at an angle): it moves outward past them.
#include "world/WorldScene.hpp"

#include <vector>

namespace ots::world {

struct CatenaryStats {
    std::size_t masts = 0, spans = 0, moved = 0, intrudingBefore = 0, intrudingAfter = 0; // moved: masts with other tracks near them to keep clear of
};

CatenaryStats addCatenary(const WorldTrack& track, ObjectLibrary& lib, u32 part, std::vector<ScenePlacement>& out);

} // namespace ots::world
