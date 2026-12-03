#pragma once
// Coordinate frames (docs/railway-world-architecture-spec.md §8): WGS84 geodetic positions, the
// Earth-centred ECEF frame (double, the authoritative world position), local ENU frames tangent
// at an origin (east, north, up: metres), and the engine's axes.
//
// Engine axes (src/render/Renderer.cpp: the camera looks down +Z, +X is screen right, +Y up):
// x = east, y = up, z = north. The mapping swaps two axes (determinant −1) and keeps physical
// directions: facing north, east is on the right in both. So it is a matrix, not a rotation
// (no quaternion), and normals / tangents are taken after converting, in engine space.
#include <glm/glm.hpp>

namespace ots::rail {

struct Geodetic {
    double lat = 0.0, lon = 0.0; // degrees
    double height = 0.0;         // metres above the WGS84 ellipsoid (not above sea level)
};

// WGS84 ellipsoid
inline constexpr double kWgs84A = 6378137.0;
inline constexpr double kWgs84F = 1.0 / 298.257223563;

[[nodiscard]] glm::dvec3 toECEF(const Geodetic& g);
// Exact to well below a millimetre anywhere on and near the Earth (Bowring's start, iterated).
[[nodiscard]] Geodetic toGeodetic(const glm::dvec3& ecef);

// A local east-north-up frame tangent to the ellipsoid at its origin. A rigid transform of ECEF:
// exact at any distance; only its "up" is the local vertical at the origin alone (about 0.09°
// off 10 km away), so slopes, cant and gravity are taken from each place's own up.
class ENUFrame {
public:
    explicit ENUFrame(const Geodetic& origin);
    [[nodiscard]] const Geodetic& origin() const { return origin_; }
    [[nodiscard]] glm::dvec3 fromECEF(const glm::dvec3& ecef) const; // → (east, north, up)
    [[nodiscard]] glm::dvec3 toECEF(const glm::dvec3& enu) const;
    // The local vertical (ellipsoid normal) at an ENU point, in this frame.
    [[nodiscard]] glm::dvec3 upAt(const glm::dvec3& enu) const;

private:
    Geodetic origin_;
    glm::dvec3 originECEF_;
    glm::dmat3 enuToEcef_; // columns: east, north, up in ECEF
};

// Transverse Mercator on the WGS84 ellipsoid (Krüger's series to n⁴, Karney 2011): a conformal
// map, so a small piece of it is a similarity of the ground (rotation + one scale), which is
// what anchor fitting assumes. Better than a nanometre-level series within ~1000 km of the
// central meridian. Origin (0, 0) at (lat0, lon0); x east, y north (m); scale k0 on the
// central meridian. The plan frame of a compiled part (D28, centred on its origin, k0 = 1) and the
// approximate frames of legacy routes and importers (spec §8.3); world positions are ECEF.
class TransverseMercator {
public:
    TransverseMercator(double lat0, double lon0, double k0 = 1.0);
    [[nodiscard]] glm::dvec2 forward(double lat, double lon) const;
    [[nodiscard]] Geodetic inverse(glm::dvec2 xy) const; // height 0
    [[nodiscard]] double lon0() const { return lon0_; }

private:
    [[nodiscard]] glm::dvec2 raw(double lat, double lon) const;
    double lon0_, k0_, y0_ = 0.0;
};

// ENU (east, north, up) ↔ engine (x = east, y = up, z = north).
[[nodiscard]] constexpr glm::dvec3 enuToEngine(const glm::dvec3& enu) { return {enu.x, enu.z, enu.y}; }
[[nodiscard]] constexpr glm::dvec3 engineToEnu(const glm::dvec3& e) { return {e.x, e.z, e.y}; }

// A survey azimuth (degrees clockwise from north, seen from above) ↔ the engine's horizontal
// direction (x, z) and its angle there. The one place these conversions are made.
[[nodiscard]] glm::dvec2 azimuthToEngineDir(double azimuthDeg);
[[nodiscard]] double engineDirToAzimuth(const glm::dvec2& dirXZ);

} // namespace ots::rail
