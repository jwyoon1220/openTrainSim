#pragma once
// Track alignment of one edge (docs/railway-world-architecture-spec.md D-geometry, A7), independent
// of rail 0: horizontal elements (straight, circular arc, clothoid), a vertical profile (grades
// with parabolic vertical curves) and cant (by plan length), evaluated at a distance s along the rail.
//
// Horizontal geometry is in a local east-north plane (an ENUFrame): the heading is an azimuth in
// radians (clockwise from north, seen from above), curvature positive to the right (as the route
// format's "radius > 0 = right"). Elements are exact: straights and arcs in closed form,
// clothoids by Gauss–Legendre quadrature in pieces of at most 10 m (well below a micrometre).
//
// Two lengths: s, the distance along the rail (what a wheel rolls, a TrackPosition's offset, an
// edge's length; also the legacy RouteBlock track position), and x, the plan (horizontal) length
// that the design elements are given in (radii, clothoid lengths; grades are rise per plan
// metre). ds = √(1 + g²) dx; on 10 ‰ they differ by 5e-5 (2.5 cm in 500 m). Element lengths here
// are plan lengths; at() takes s.
#include <glm/glm.hpp>

#include <vector>

namespace ots::rail {

struct HorizontalElement {
    enum class Kind : unsigned char { Straight, Arc, Clothoid } kind = Kind::Straight;
    double length = 0.0;
    double k0 = 0.0, k1 = 0.0; // curvature (1/m) at the start and end (equal on an arc, 0 on a straight)
};

struct VerticalElement {
    double length = 0.0;
    double grade0 = 0.0, grade1 = 0.0; // rise per metre; different: a parabolic vertical curve
};

struct AlignmentPoint {
    glm::dvec2 en{0.0};  // east, north (m)
    double height = 0.0; // m
    double azimuth = 0.0; // rad, clockwise from north
    double curvature = 0.0, grade = 0.0, cant = 0.0;
};

class Alignment {
public:
    Alignment(glm::dvec2 startEN, double startHeight, double startAzimuth, std::vector<HorizontalElement> horizontal,
              std::vector<VerticalElement> vertical = {}, std::vector<glm::dvec2> cant = {});
    // Distance along the rail (s) and plan length (x) of the whole alignment.
    [[nodiscard]] double length() const { return pathLength_; }
    [[nodiscard]] double planLength() const { return length_; }
    // At distance s along the rail (clamped to [0, length()]).
    [[nodiscard]] AlignmentPoint at(double s) const { return atPlan(toPlan(s)); }
    // At plan length x (clamped); beyond the vertical profile its last grade holds.
    [[nodiscard]] AlignmentPoint atPlan(double x) const;
    [[nodiscard]] double toPath(double x) const; // plan length → distance along the rail
    [[nodiscard]] double toPlan(double s) const; // and back (Newton, to 1e-12 m)

private:
    struct HStart {
        double s; // plan length at its start
        glm::dvec2 en;
        double azimuth;
    };
    struct VStart {
        double s, height, path; // plan start, height, distance along the rail at its start
    };
    [[nodiscard]] double grade(double x) const;
    std::vector<HorizontalElement> h_;
    std::vector<HStart> hs_;
    std::vector<VerticalElement> v_;
    std::vector<VStart> vs_;
    std::vector<glm::dvec2> cant_; // (plan length x, m), linear between
    double length_ = 0.0, pathLength_ = 0.0;
    double height0_ = 0.0;
};

} // namespace ots::rail
