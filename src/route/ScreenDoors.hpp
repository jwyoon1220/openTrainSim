#pragma once
// Platform screen doors (스크린도어, 승강장안전문; docs/route-format.md "스크린도어"): the full
// height glass doors Korail fits to its above-ground stations (수원, 병점, …) — light grey posts
// and header box with a blue band, glass fixed panels, a pair of sliding glass leaves in front of
// every car door. Built in 10 m pieces along the platform edge; each piece has two doorways (at
// 2.5 m and 7.5 m: the door pitch of a 20 m car with four doors, about 5 m).
//
// Track space of a platform piece (as the platform's): x from the platform edge towards `side`
// (−1 left, 1 right), y up from the rail top, z 0 → 10 along the track. The doors stand on the
// platform (`height` above the rail), kSetBack m behind its edge.
//
// The leaves slide `kTravel` m apart, behind the fixed panels, as an opening 0 (shut) … 1 (open)
// moves them: native routes animate them with a function of the train's doors (openBVE function
// scripts), the world runtime moves them itself (world/WorldScene ScenePlacement::door).
#include "bve/Object.hpp"
#include "bve/ObjectLibrary.hpp"

#include <array>
#include <string>

namespace ots::psd {

inline constexpr double kPiece = 10.0;
inline constexpr double kSetBack = 0.30;   // platform edge → door face
inline constexpr double kLeafWidth = 1.0;  // a leaf (a doorway is two: 2.0 m clear)
inline constexpr double kTravel = 0.95;    // how far a leaf slides open
inline constexpr std::array<double, 2> kDoorways{2.5, 7.5}; // doorway centres along a piece

// The fixed parts of a piece: sill, posts, fixed glass panels, the header box.
[[nodiscard]] StaticMesh framePiece(int side, double height);
// One leaf, shut: `dir` −1 the leaf on the −z half of a doorway (it opens towards −z), +1 the
// other. Its origin is the doorway centre at the platform edge, rail level (as a piece's).
[[nodiscard]] StaticMesh leaf(int side, double height, int dir);

ObjectId frameObject(ObjectLibrary& lib, int side, double height);
ObjectId leafObject(ObjectLibrary& lib, int side, double height, int dir);
// The four leaves of a piece as one animated object (native routes): each slides by
// kTravel · `opening` (a function script, 0 … 1) along z.
ObjectId pieceLeavesObject(ObjectLibrary& lib, int side, double height, const std::string& opening);

} // namespace ots::psd
