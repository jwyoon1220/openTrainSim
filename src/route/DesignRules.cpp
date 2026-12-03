#include "route/DesignRules.hpp"

#include <algorithm>
#include <cmath>
#include <initializer_list>
#include <utility>

namespace ots::rules {
namespace {

// Piecewise linear over (x, y) points, clamped at both ends.
double interp(std::initializer_list<std::pair<double, double>> pts, double x) {
    const auto* first = pts.begin();
    if (x <= first->first) return first->second;
    for (const auto* p = first; p + 1 != pts.end(); ++p)
        if (x <= (p + 1)->first) {
            const double t = (x - p->first) / ((p + 1)->first - p->first);
            return p->second + t * ((p + 1)->second - p->second);
        }
    return (pts.end() - 1)->second;
}

} // namespace

double maxCant(Bed bed) { return bed == Bed::Slab ? 180.0 : 160.0; }
double maxCantDeficiency(Bed bed) { return bed == Bed::Slab ? 120.0 : 80.0; }
double maxExcessCant() { return 110.0; }

double minRadius(double v, Bed bed) {
    if (bed == Bed::Slab) return interp({{70, 400}, {120, 600}, {150, 900}, {200, 1600}, {250, 2400}, {300, 3500}, {350, 4700}}, v);
    return interp({{70, 400}, {120, 700}, {150, 1100}, {200, 1900}, {250, 3100}, {300, 4500}, {350, 6100}}, v);
}

double equilibriumCant(double radius, double v) { return radius == 0.0 ? 0.0 : 11.8 * v * v / std::abs(radius); }

double designCant(double radius, double v, Bed bed) {
    if (radius == 0.0) return 0.0;
    const double eq = equilibriumCant(radius, v);
    const double slow = maxExcessCant() + equilibriumCant(radius, 0.5 * v); // excess cant of a train at V/2 ≤ 110
    double c = std::min({eq, maxCant(bed), slow});
    c = std::round(c / 10.0) * 10.0;
    return c <= 20.0 ? 0.0 : c;
}

double transitionRadius(double v) {
    if (v <= 250.0) return interp({{70, 600}, {100, 1500}, {120, 2500}, {150, 5000}, {200, 12000}, {250, 24000}}, v);
    return 11.8 * v * v / deficiencyChangeLimit(v); // the table's formula beyond it
}

double deficiencyChangeLimit(double v) {
    return interp({{70, 100}, {100, 83}, {120, 69}, {150, 57}, {200, 40}, {250, 32}, {300, 27}, {350, 25}}, v);
}

double transitionLength(double dc, double dcd, double v) {
    const double c1 = interp({{70, 0.60}, {120, 0.90}, {150, 1.10}, {200, 1.50}, {250, 1.85}, {300, 2.20}, {350, 2.50}}, v);
    const double c2 = interp({{70, 0.45}, {120, 0.75}, {150, 1.00}, {200, 1.30}, {250, 1.55}, {300, 1.85}, {350, 2.20}}, v);
    const double l = std::max(c1 * std::abs(dc), c2 * std::abs(dcd));
    return l > 0.0 ? std::ceil(l / 5.0) * 5.0 : 0.0;
}

double cantRampLength(double dc) { return 0.6 * std::abs(dc); }

double slack(double radius) {
    radius = std::abs(radius);
    if (radius == 0.0 || radius > 300.0) return 0.0;
    return std::min(30.0, std::round(2400.0 / radius));
}

double clearanceWidening(double radius, bool emu) { return radius == 0.0 ? 0.0 : (emu ? 24000.0 : 50000.0) / std::abs(radius); }

double minTrackSpacing(double v) { return v > 250.0 ? 4.5 : v > 150.0 ? 4.3 : v > 70.0 ? 4.0 : 3.8; }

double maxGradient(double v) { return v > 250.0 ? 35.0 : v > 200.0 ? 25.0 : v > 150.0 ? 10.0 : v > 120.0 ? 12.5 : v > 70.0 ? 15.0 : 25.0; }
double curveGradientCompensation(double radius) { return radius == 0.0 ? 0.0 : 700.0 / std::abs(radius); }
double verticalCurveThreshold(double v) { return v > 200.0 ? 1.0 : v > 70.0 ? 4.0 : 5.0; }
double verticalRadius(double v) { return v >= 265.0 ? 25000.0 : interp({{70, 1800}, {120, 5000}, {150, 8000}, {200, 14000}, {265, 25000}}, v); }
double minElementLength(double v) { return 0.5 * v; }

double crossingAngle(double number) { return 2.0 * std::atan(0.5 / number); }
double turnoutRadius(double number, double gauge) { return 2.0 * gauge * number * number; }

double turnoutFront(double n, double gauge) {
    if (n == 8.0) return 12.144;
    if (n == 10.0) return 14.655;
    if (n == 12.0) return 17.363;
    if (n == 15.0) return 21.249;
    return turnoutRadius(n, gauge) * std::tan(0.5 * crossingAngle(n)) + 0.14;
}

double turnoutBack(double n) {
    if (n == 8.0) return 14.17;
    if (n == 10.0) return 17.147;
    if (n == 12.0) return 20.514;
    if (n == 15.0) return 25.91;
    return 1.72 * n;
}

double platformHeight(bool high, Bed bed) { return high ? (bed == Bed::Slab ? 1.135 : 1.150) : 0.5; }
double platformEdge(Bed bed, bool emu) { return bed == Bed::Slab ? (emu ? 1.610 : 1.675) : 1.700; }

Bed parseBed(const std::string& s) { return s == "slab" || s == "concrete" ? Bed::Slab : Bed::Ballast; }

} // namespace ots::rules
