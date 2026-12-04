#pragma once
// Procedural railway structures (docs/route-format.md "구조물"): built from a few numbers, so a
// route gets them without modelling. Every mesh is in track space: x right, y up (0 = rail top),
// z forward along the track. Pieces (kPiece long, z 0 → kPiece) are repeated along a curve by
// the caller; single objects stand at their origin.
#include "bve/Object.hpp"

#include <string>

namespace ots {
class ObjectLibrary;
}

namespace ots::assets {

inline constexpr double kPiece = 10.0;

// A station building beside the track: `side` −1 left, 1 right; its front wall `offset` m from
// the track centre, `length` along the track (centred on z 0), `depth` away from it, `floors`.
[[nodiscard]] StaticMesh stationBuilding(int side, double offset, double length, double depth, int floors);
// A 10 m piece of a noise barrier `offset` m to `side`, `height` m tall (concrete foot, panels,
// a clear band on top, a post at z 0).
[[nodiscard]] StaticMesh noiseBarrierPiece(int side, double offset, double height);
// A 10 m piece of a concrete box-girder bridge deck `width` m wide with parapets; `pierHeight`
// > 0: a pier in the middle of the piece down to that depth below the rail.
[[nodiscard]] StaticMesh bridgePiece(double width, double pierHeight);
// A tunnel portal: the face (with a semicircular arch `width` wide, springing `wall` m above the
// rail) at z 0 facing −z, and the first metres of the lining behind it.
[[nodiscard]] StaticMesh tunnelPortal(double width, double wall);
// A `length` m piece of tunnel lining (the same arch as tunnelPortal), seen from inside, with
// its walkways.
[[nodiscard]] StaticMesh tunnelLiningPiece(double width, double wall, double length);
// A level crossing: a road `roadWidth` m wide across the track at z 0 (deck between and beside
// the rails), the crossing signs with their lamps and the raised barriers on both sides.
[[nodiscard]] StaticMesh levelCrossing(double roadWidth);

// The library's objects, interned once per parameter set ("<procedural>asset/…").
ObjectId stationBuildingObject(ObjectLibrary& lib, int side, double offset, double length, double depth, int floors);
ObjectId noiseBarrierObject(ObjectLibrary& lib, int side, double offset, double height);
ObjectId bridgeObject(ObjectLibrary& lib, double width, double pierHeight);
ObjectId tunnelPortalObject(ObjectLibrary& lib, double width, double wall);
ObjectId levelCrossingObject(ObjectLibrary& lib, double roadWidth);
ObjectId tunnelLiningObject(ObjectLibrary& lib, double width, double wall, double length);

} // namespace ots::assets
