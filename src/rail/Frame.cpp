#include "rail/Frame.hpp"

#include <cmath>

namespace ots::rail {

namespace {
constexpr double kPi = 3.14159265358979323846;
constexpr double kDeg = kPi / 180.0;
constexpr double kE2 = kWgs84F * (2.0 - kWgs84F);              // first eccentricity²
constexpr double kB = kWgs84A * (1.0 - kWgs84F);               // semi-minor axis
constexpr double kEp2 = (kWgs84A * kWgs84A - kB * kB) / (kB * kB); // second eccentricity²
} // namespace

glm::dvec3 toECEF(const Geodetic& g) {
    const double phi = g.lat * kDeg, lam = g.lon * kDeg;
    const double s = std::sin(phi), c = std::cos(phi);
    const double N = kWgs84A / std::sqrt(1.0 - kE2 * s * s);
    return {(N + g.height) * c * std::cos(lam), (N + g.height) * c * std::sin(lam), (N * (1.0 - kE2) + g.height) * s};
}

Geodetic toGeodetic(const glm::dvec3& p) {
    const double lon = std::atan2(p.y, p.x);
    const double r = std::hypot(p.x, p.y);
    // Bowring's parametric latitude as the start, then Newton-like refinement of the latitude
    const double beta0 = std::atan2(p.z * kWgs84A, r * kB);
    double phi = std::atan2(p.z + kEp2 * kB * std::pow(std::sin(beta0), 3), r - kE2 * kWgs84A * std::pow(std::cos(beta0), 3));
    double h = 0.0;
    for (int it = 0; it < 5; ++it) {
        const double s = std::sin(phi), c = std::cos(phi);
        const double N = kWgs84A / std::sqrt(1.0 - kE2 * s * s);
        h = std::abs(c) > 1e-12 ? r / c - N : std::abs(p.z) / std::abs(s) - N * (1.0 - kE2);
        const double next = std::atan2(p.z, r * (1.0 - kE2 * N / (N + h)));
        if (std::abs(next - phi) < 1e-15) {
            phi = next;
            break;
        }
        phi = next;
    }
    const double s = std::sin(phi), c = std::cos(phi);
    const double N = kWgs84A / std::sqrt(1.0 - kE2 * s * s);
    h = std::abs(c) > 1e-12 ? r / c - N : std::abs(p.z) / std::abs(s) - N * (1.0 - kE2);
    return {phi / kDeg, lon / kDeg, h};
}

ENUFrame::ENUFrame(const Geodetic& origin) : origin_(origin), originECEF_(rail::toECEF(origin)) {
    const double phi = origin.lat * kDeg, lam = origin.lon * kDeg;
    const glm::dvec3 east(-std::sin(lam), std::cos(lam), 0.0);
    const glm::dvec3 north(-std::sin(phi) * std::cos(lam), -std::sin(phi) * std::sin(lam), std::cos(phi));
    const glm::dvec3 up(std::cos(phi) * std::cos(lam), std::cos(phi) * std::sin(lam), std::sin(phi));
    enuToEcef_ = glm::dmat3(east, north, up);
}

glm::dvec3 ENUFrame::fromECEF(const glm::dvec3& ecef) const { return glm::transpose(enuToEcef_) * (ecef - originECEF_); }
glm::dvec3 ENUFrame::toECEF(const glm::dvec3& enu) const { return originECEF_ + enuToEcef_ * enu; }

glm::dvec3 ENUFrame::upAt(const glm::dvec3& enu) const {
    const Geodetic g = toGeodetic(toECEF(enu));
    const double phi = g.lat * kDeg, lam = g.lon * kDeg;
    const glm::dvec3 upEcef(std::cos(phi) * std::cos(lam), std::cos(phi) * std::sin(lam), std::sin(phi));
    return glm::transpose(enuToEcef_) * upEcef;
}

namespace {
constexpr double kN = kWgs84F / (2.0 - kWgs84F); // third flattening
constexpr double kN2 = kN * kN, kN3 = kN2 * kN, kN4 = kN3 * kN;
constexpr double kRect = kWgs84A / (1.0 + kN) * (1.0 + kN2 / 4.0 + kN4 / 64.0); // rectifying radius
constexpr double kAlpha[4] = {kN / 2.0 - 2.0 * kN2 / 3.0 + 5.0 * kN3 / 16.0 + 41.0 * kN4 / 180.0, 13.0 * kN2 / 48.0 - 3.0 * kN3 / 5.0 + 557.0 * kN4 / 1440.0,
                              61.0 * kN3 / 240.0 - 103.0 * kN4 / 140.0, 49561.0 * kN4 / 161280.0};
constexpr double kBeta[4] = {kN / 2.0 - 2.0 * kN2 / 3.0 + 37.0 * kN3 / 96.0 - kN4 / 360.0, kN2 / 48.0 + kN3 / 15.0 - 437.0 * kN4 / 1440.0,
                             17.0 * kN3 / 480.0 - 37.0 * kN4 / 840.0, 4397.0 * kN4 / 161280.0};
const double kE = std::sqrt(kE2);
} // namespace

TransverseMercator::TransverseMercator(double lat0, double lon0, double k0) : lon0_(lon0), k0_(k0) { y0_ = raw(lat0, lon0).y; }

glm::dvec2 TransverseMercator::raw(double lat, double lon) const {
    const double phi = lat * kDeg, lam = (lon - lon0_) * kDeg;
    const double sp = std::sin(phi);
    const double t = std::sinh(std::atanh(sp) - kE * std::atanh(kE * sp)); // tan of the conformal latitude
    const double xi1 = std::atan2(t, std::cos(lam)), eta1 = std::atanh(std::sin(lam) / std::sqrt(1.0 + t * t));
    double xi = xi1, eta = eta1;
    for (int j = 1; j <= 4; ++j) {
        xi += kAlpha[j - 1] * std::sin(2.0 * j * xi1) * std::cosh(2.0 * j * eta1);
        eta += kAlpha[j - 1] * std::cos(2.0 * j * xi1) * std::sinh(2.0 * j * eta1);
    }
    return {k0_ * kRect * eta, k0_ * kRect * xi};
}

glm::dvec2 TransverseMercator::forward(double lat, double lon) const {
    const glm::dvec2 p = raw(lat, lon);
    return {p.x, p.y - y0_};
}

Geodetic TransverseMercator::inverse(glm::dvec2 xy) const {
    const double xi = (xy.y + y0_) / (k0_ * kRect), eta = xy.x / (k0_ * kRect);
    double xi1 = xi, eta1 = eta;
    for (int j = 1; j <= 4; ++j) {
        xi1 -= kBeta[j - 1] * std::sin(2.0 * j * xi) * std::cosh(2.0 * j * eta);
        eta1 -= kBeta[j - 1] * std::cos(2.0 * j * xi) * std::sinh(2.0 * j * eta);
    }
    const double chi = std::asin(std::sin(xi1) / std::cosh(eta1)); // conformal latitude
    const double lam = std::atan2(std::sinh(eta1), std::cos(xi1));
    // the latitude whose conformal latitude is chi
    const double q = std::atanh(std::sin(chi));
    double phi = chi;
    for (int it = 0; it < 10; ++it) {
        const double next = std::asin(std::tanh(q + kE * std::atanh(kE * std::sin(phi))));
        if (std::abs(next - phi) < 1e-15) {
            phi = next;
            break;
        }
        phi = next;
    }
    return {phi / kDeg, std::remainder(lon0_ + lam / kDeg, 360.0), 0.0}; // (−180°, 180°] across the antimeridian
}

glm::dvec2 azimuthToEngineDir(double azimuthDeg) {
    // azimuth 0 = north (+z), 90 = east (+x)
    const double a = azimuthDeg * kDeg;
    return {std::sin(a), std::cos(a)};
}

double engineDirToAzimuth(const glm::dvec2& d) {
    double a = std::atan2(d.x, d.y) / kDeg;
    if (a < 0.0) a += 360.0;
    return a;
}

} // namespace ots::rail
