#include "rail/Alignment.hpp"

#include <algorithm>
#include <cmath>

namespace ots::rail {

namespace {

// position change along an element from its start to t, heading a0 at its start
glm::dvec2 advance(const HorizontalElement& e, double a0, double t) {
    switch (e.kind) {
    case HorizontalElement::Kind::Straight: return {std::sin(a0) * t, std::cos(a0) * t};
    case HorizontalElement::Kind::Arc: {
        const double k = e.k0;
        if (std::abs(k) < 1e-15) return {std::sin(a0) * t, std::cos(a0) * t};
        const double a1 = a0 + k * t; // d(east)/ds = sin a, d(north)/ds = cos a
        return {(std::cos(a0) - std::cos(a1)) / k, (std::sin(a1) - std::sin(a0)) / k};
    }
    case HorizontalElement::Kind::Clothoid: {
        // a(u) = a0 + k0 u + (k1 − k0) u² / (2 L); integrate (sin a, cos a) by 5-point Gauss–Legendre
        static constexpr double x[5] = {-0.9061798459386640, -0.5384693101056831, 0.0, 0.5384693101056831, 0.9061798459386640};
        static constexpr double w[5] = {0.2369268850561891, 0.4786286704993665, 0.5688888888888889, 0.4786286704993665, 0.2369268850561891};
        const double dk = e.length > 0.0 ? (e.k1 - e.k0) / e.length : 0.0;
        const int pieces = std::max(1, int(std::ceil(t / 10.0)));
        const double h = t / pieces;
        glm::dvec2 out(0.0);
        for (int p = 0; p < pieces; ++p) {
            const double mid = (p + 0.5) * h;
            for (int i = 0; i < 5; ++i) {
                const double u = mid + 0.5 * h * x[i];
                const double a = a0 + e.k0 * u + 0.5 * dk * u * u;
                out += 0.5 * h * w[i] * glm::dvec2(std::sin(a), std::cos(a));
            }
        }
        return out;
    }
    }
    return {};
}

double turn(const HorizontalElement& e, double t) {
    const double dk = e.kind == HorizontalElement::Kind::Clothoid && e.length > 0.0 ? (e.k1 - e.k0) / e.length : 0.0;
    return e.kind == HorizontalElement::Kind::Straight ? 0.0 : e.k0 * t + 0.5 * dk * t * t;
}

// ∫ √(1 + g²) dg: the distance along a grade changing linearly (a parabolic vertical curve)
double primitive(double g) { return 0.5 * (g * std::sqrt(1.0 + g * g) + std::asinh(g)); }

// distance along the rail over plan length t of a vertical element
double pathOver(const VerticalElement& e, double t) {
    const double c = e.length > 0.0 ? (e.grade1 - e.grade0) / e.length : 0.0;
    if (std::abs(c) < 1e-15) return t * std::sqrt(1.0 + e.grade0 * e.grade0);
    return (primitive(e.grade0 + c * t) - primitive(e.grade0)) / c;
}

double curvatureAt(const HorizontalElement& e, double t) {
    switch (e.kind) {
    case HorizontalElement::Kind::Straight: return 0.0;
    case HorizontalElement::Kind::Arc: return e.k0;
    case HorizontalElement::Kind::Clothoid: return e.length > 0.0 ? e.k0 + (e.k1 - e.k0) * t / e.length : e.k0;
    }
    return 0.0;
}

} // namespace

Alignment::Alignment(glm::dvec2 startEN, double startHeight, double startAzimuth, std::vector<HorizontalElement> horizontal,
                     std::vector<VerticalElement> vertical, std::vector<glm::dvec2> cant)
    : h_(std::move(horizontal)), v_(std::move(vertical)), cant_(std::move(cant)), height0_(startHeight) {
    double s = 0.0, a = startAzimuth;
    glm::dvec2 p = startEN;
    for (const HorizontalElement& e : h_) {
        hs_.push_back({s, p, a});
        p += advance(e, a, e.length);
        a += turn(e, e.length);
        s += e.length;
    }
    length_ = s;
    double vs = 0.0, z = startHeight, path = 0.0;
    for (const VerticalElement& e : v_) {
        vs_.push_back({vs, z, path});
        z += e.grade0 * e.length + 0.5 * (e.grade1 - e.grade0) * e.length;
        path += pathOver(e, e.length);
        vs += e.length;
    }
    pathLength_ = toPath(length_);
    std::ranges::sort(cant_, {}, [](const glm::dvec2& c) { return c.x; });
}

double Alignment::grade(double x) const {
    if (v_.empty()) return 0.0;
    const auto it = std::ranges::upper_bound(vs_, x, {}, &VStart::s);
    const std::size_t i = std::size_t(std::max<std::ptrdiff_t>(0, (it - vs_.begin()) - 1));
    const VerticalElement& e = v_[i];
    const double t = std::min(x - vs_[i].s, e.length);
    return e.grade0 + (e.length > 0.0 ? (e.grade1 - e.grade0) / e.length : 0.0) * t;
}

double Alignment::toPath(double x) const {
    x = std::clamp(x, 0.0, length_);
    if (v_.empty()) return x;
    const auto it = std::ranges::upper_bound(vs_, x, {}, &VStart::s);
    const std::size_t i = std::size_t(std::max<std::ptrdiff_t>(0, (it - vs_.begin()) - 1));
    const VerticalElement& e = v_[i];
    const double t = x - vs_[i].s;
    if (t <= e.length) return vs_[i].path + pathOver(e, t);
    return vs_[i].path + pathOver(e, e.length) + (t - e.length) * std::sqrt(1.0 + e.grade1 * e.grade1); // past the profile
}

double Alignment::toPlan(double s) const {
    if (v_.empty()) return std::clamp(s, 0.0, length_);
    s = std::clamp(s, 0.0, pathLength_);
    double x = s / std::sqrt(1.0 + grade(s) * grade(s)); // start: nearly right (x ≤ s)
    for (int it = 0; it < 8; ++it) {
        const double g = grade(x), f = toPath(x) - s;
        x = std::clamp(x - f / std::sqrt(1.0 + g * g), 0.0, length_);
        if (std::abs(f) < 1e-12) break;
    }
    return x;
}

AlignmentPoint Alignment::atPlan(double x) const {
    x = std::clamp(x, 0.0, length_);
    AlignmentPoint out;
    out.height = height0_; // no vertical profile: level at the start height
    if (!h_.empty()) {
        const auto it = std::ranges::upper_bound(hs_, x, {}, &HStart::s);
        const std::size_t i = std::size_t(std::max<std::ptrdiff_t>(0, (it - hs_.begin()) - 1));
        const double t = std::min(x - hs_[i].s, h_[i].length);
        out.en = hs_[i].en + advance(h_[i], hs_[i].azimuth, t);
        out.azimuth = hs_[i].azimuth + turn(h_[i], t);
        out.curvature = curvatureAt(h_[i], t);
    }
    if (!v_.empty()) {
        const auto it = std::ranges::upper_bound(vs_, x, {}, &VStart::s);
        const std::size_t i = std::size_t(std::max<std::ptrdiff_t>(0, (it - vs_.begin()) - 1));
        const VerticalElement& e = v_[i];
        const double t = x - vs_[i].s;
        if (t <= e.length) {
            const double dg = e.length > 0.0 ? (e.grade1 - e.grade0) / e.length : 0.0;
            out.height = vs_[i].height + e.grade0 * t + 0.5 * dg * t * t;
            out.grade = e.grade0 + dg * t;
        } else { // past the profile: its last grade carries on
            out.height = vs_[i].height + e.grade0 * e.length + 0.5 * (e.grade1 - e.grade0) * e.length + e.grade1 * (t - e.length);
            out.grade = e.grade1;
        }
    }
    if (!cant_.empty()) {
        if (x <= cant_.front().x) out.cant = cant_.front().y;
        else if (x >= cant_.back().x) out.cant = cant_.back().y;
        else {
            const auto it = std::ranges::upper_bound(cant_, x, {}, [](const glm::dvec2& c) { return c.x; });
            const glm::dvec2 &a = *(it - 1), &b = *it;
            out.cant = a.y + (b.y - a.y) * (x - a.x) / std::max(b.x - a.x, 1e-9);
        }
    }
    return out;
}

} // namespace ots::rail
