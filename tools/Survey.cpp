// ots_survey: GIS survey → native route (docs/survey.md).
//
// Reads OpenStreetMap track centre lines, platforms and stations (an Overpass extract) and the
// DEM, and writes <output>.route.json and <output>.terrain.json:
//   • the reference track (rail 0) is resampled and fitted with straights, circular curves and
//     transition curves (piecewise-linear heading by dynamic programming);
//   • the other tracks become surveyed offset profiles beside it;
//   • stations and platforms (side, length, width) come from the platform polygons;
//   • rail height is the smoothed DEM ground height, fitted with grades;
//   • terrain anchors pin the route to the map.
#include "phx/core/Log.hpp"
#include "rail/Frame.hpp"
#include "route/DesignRules.hpp"
#include "route/TrackBuilder.hpp"
#include "terrain/Geo.hpp"
#include "util/JSON.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstdio>
#include <filesystem>
#include <format>
#include <fstream>
#include <limits>
#include <map>
#include <memory>
#include <numeric>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace {

using namespace ots;
constexpr double kPi = 3.14159265358979323846;
constexpr double kInf = std::numeric_limits<double>::infinity();

struct V2 {
    double x = 0.0, y = 0.0;
};
V2 operator+(V2 a, V2 b) { return {a.x + b.x, a.y + b.y}; }
V2 operator-(V2 a, V2 b) { return {a.x - b.x, a.y - b.y}; }
V2 operator*(V2 a, double s) { return {a.x * s, a.y * s}; }
double dot(V2 a, V2 b) { return a.x * b.x + a.y * b.y; }
double length(V2 a) { return std::hypot(a.x, a.y); }

// The survey's plane: WGS84 transverse Mercator (rail::TransverseMercator, conformal) about the
// middle of the reference track, set once the OSM file is read. Used inside the survey only:
// what it writes is geodetic (terrain anchors) or along the track.
std::optional<rail::TransverseMercator> gMap;
V2 project(double lat, double lon) {
    const glm::dvec2 p = gMap->forward(lat, lon);
    return {p.x, p.y};
}
std::pair<double, double> unproject(V2 p) {
    const rail::Geodetic g = gMap->inverse({p.x, p.y});
    return {g.lat, g.lon};
}

// ---------------------------------------------------------------- OSM

struct Way {
    long long id = 0;
    std::map<std::string, std::string> tags;
    std::vector<double> lat, lon;
    std::vector<long long> nodes; // OSM node ids of the points (when the extract has them)
};
using Ways = std::map<long long, Way>;
std::map<long long, std::map<std::string, std::string>> gNodeTags; // tagged nodes (switches: their numbers)
std::map<long long, std::pair<double, double>> gNodePos;            // their lat / lon

Expected<Ways> loadOsm(const std::filesystem::path& file) {
    const auto parsed = JSON::parseFile(file);
    if (!parsed) return Unexpected(std::format("{}: {}", file.string(), parsed.error()));
    Ways ways;
    for (const JSON& e : (*parsed)["elements"].items()) {
        if (e.str("type") == "node") {
            const long long nid = static_cast<long long>(e.num("id", 0.0));
            gNodePos[nid] = {e.num("lat", 0.0), e.num("lon", 0.0)};
            auto& t = gNodeTags[nid];
            for (const auto& [k, v] : e["tags"].members()) t[k] = v.isString() ? v.string() : std::format("{:g}", v.number());
            continue;
        }
        if (e.str("type") != "way") continue;
        Way w;
        w.id = static_cast<long long>(e.num("id", 0.0));
        for (const auto& [k, v] : e["tags"].members()) w.tags[k] = v.isString() ? v.string() : std::format("{:g}", v.number());
        for (const JSON& p : e["geometry"].items()) w.lat.push_back(p.num("lat", 0.0)), w.lon.push_back(p.num("lon", 0.0));
        for (const JSON& n : e["nodes"].items()) w.nodes.push_back(static_cast<long long>(n.number()));
        if (w.lat.size() >= 2) ways[w.id] = std::move(w);
    }
    return ways;
}

// ---------------------------------------------------------------- buildings

// OSM building=* → the kinds the terrain draws (terrain/Buildings.hpp), or -1 to leave out:
// roofs, station halls and canopies stand over the tracks.
int buildingKind(const std::string& b) {
    static const std::map<std::string, int> kinds{
        {"house", 1},       {"detached", 1},    {"residential", 1}, {"semidetached_house", 1}, {"terrace", 1}, {"bungalow", 1},
        {"apartments", 2},  {"dormitory", 2},
        {"commercial", 3},  {"retail", 3},      {"office", 3},      {"hotel", 3},              {"supermarket", 3},
        {"industrial", 4},  {"warehouse", 4},   {"factory", 4},     {"manufacture", 4},        {"storage_tank", 4}, {"hangar", 4},
        {"school", 5},      {"university", 5},  {"college", 5},     {"hospital", 5},           {"church", 5},       {"public", 5}, {"government", 5},
        {"civic", 5},       {"kindergarten", 5}, {"temple", 5},     {"sports_hall", 5},
        {"greenhouse", 6},  {"farm_auxiliary", 6}, {"barn", 6},     {"shed", 6},               {"cowshed", 6},      {"farm", 6},   {"stable", 6},
        {"roof", -1},       {"train_station", -1}, {"transportation", -1}, {"carport", -1},    {"bridge", -1},      {"construction", -1}, {"ruins", -1}};
    const auto it = kinds.find(b);
    return it != kinds.end() ? it->second : 0;
}

// Height (m): `height`, else `building:levels` × 3 m + 1, else the kind's usual one.
double buildingHeight(const std::map<std::string, std::string>& tags, int kind) {
    auto number = [&](const char* key) -> std::optional<double> {
        const auto it = tags.find(key);
        if (it == tags.end()) return std::nullopt;
        char* end = nullptr;
        const double v = std::strtod(it->second.c_str(), &end);
        return end != it->second.c_str() && v > 0.0 ? std::optional(v) : std::nullopt;
    };
    if (const auto h = number("height")) return std::clamp(*h, 2.0, 600.0);
    if (const auto l = number("building:levels")) return std::clamp(*l * 3.0 + 1.0, 3.0, 600.0);
    static constexpr std::array<double, 7> kUsual{7.0, 6.0, 45.0, 12.0, 9.0, 12.0, 3.5};
    return kUsual[std::size_t(std::max(0, kind))];
}

// "buildings": { "osm": [files], "width": m } → <output>.buildings.json: every OSM building whose
// centre lies within `width` of the reference track, as a ring of map points (1e-7°, the first
// absolute from the origin, the rest as differences), its height (dm) and kind. ODbL.
template <class Near>
int writeBuildings(const JSON& cfg, const std::filesystem::path& dir, const std::string& base, Near&& nearReference) {
    const JSON& b = cfg["buildings"];
    if (!b.isObject()) return 0;
    const double width = b.num("width", 400.0);
    std::vector<std::filesystem::path> files;
    if (b["osm"].isString()) files.push_back(dir / b["osm"].string());
    for (const JSON& f : b["osm"].items()) files.push_back(dir / f.string());
    std::string out;
    std::size_t count = 0, skipped = 0;
    double lat0 = 0.0, lon0 = 0.0;
    std::set<long long> seen;
    for (const auto& file : files) {
        const auto parsed = JSON::parseFile(file);
        if (!parsed) return phx::log::error("buildings: {}: {}", file.string(), parsed.error()), -1;
        for (const JSON& e : (*parsed)["elements"].items()) {
            const long long id = static_cast<long long>(e.num("id", 0.0));
            if (e.str("type") != "way" || !seen.insert(id).second) continue;
            std::map<std::string, std::string> tags;
            for (const auto& [k, v] : e["tags"].members()) tags[k] = v.isString() ? v.string() : std::format("{:g}", v.number());
            const int kind = buildingKind(tags["building"]);
            const auto& g = e["geometry"].items();
            if (kind < 0 || g.size() < 4) {
                ++skipped;
                continue;
            }
            double la = 0.0, lo = 0.0;
            for (std::size_t i = 0; i + 1 < g.size(); ++i) la += g[i].num("lat", 0.0), lo += g[i].num("lon", 0.0); // (closed ring: the last repeats the first)
            la /= double(g.size() - 1), lo /= double(g.size() - 1);
            if (nearReference(la, lo) > width) {
                ++skipped;
                continue;
            }
            if (count == 0) lat0 = std::round(la * 1e4) / 1e4, lon0 = std::round(lo * 1e4) / 1e4;
            out += std::format("{}[{},{}", count ? ",\n  " : "  ", std::lround(buildingHeight(tags, kind) * 10.0), kind);
            long long pla = std::llround((g[0].num("lat", 0.0) - lat0) * 1e7), plo = std::llround((g[0].num("lon", 0.0) - lon0) * 1e7);
            out += std::format(",{},{}", pla, plo);
            for (std::size_t i = 1; i + 1 < g.size(); ++i) {
                const long long qa = std::llround((g[i].num("lat", 0.0) - lat0) * 1e7), qo = std::llround((g[i].num("lon", 0.0) - lon0) * 1e7);
                out += std::format(",{},{}", qa - pla, qo - plo);
                pla = qa, plo = qo;
            }
            out += "]";
            ++count;
        }
    }
    std::ofstream f(dir / (base + ".buildings.json"));
    f << std::format("// ots_survey가 만든 건물 (docs/terrain.md \"건물\"). © OpenStreetMap contributors, ODbL.\n"
                     "// 항목: [높이 dm, 종류(0 기타 1 주택 2 아파트 3 상업 4 공업 5 공공 6 농업), 첫 점 위도·경도(1e-7°, origin 기준), 다음 점들의 차분…]\n"
                     "{{\n\"origin\": [{:.4f}, {:.4f}],\n\"buildings\": [\n{}\n]\n}}\n",
                     lat0, lon0, out);
    phx::log::info("buildings: {} within {:.0f} m of the reference ({} left out)", count, width, skipped);
    return int(count);
}

// ---------------------------------------------------------------- polylines

struct Poly {
    std::vector<V2> p;
    std::vector<double> lat, lon, s; // s: arc length
    void add(double la, double lo) {
        const V2 q = project(la, lo);
        if (!p.empty() && length(q - p.back()) < 1e-6) return;
        s.push_back(p.empty() ? 0.0 : s.back() + length(q - p.back()));
        p.push_back(q), lat.push_back(la), lon.push_back(lo);
    }
    [[nodiscard]] double total() const { return s.empty() ? 0.0 : s.back(); }
    [[nodiscard]] std::size_t segment(double sv) const {
        const auto it = std::upper_bound(s.begin(), s.end(), sv);
        return std::clamp<std::size_t>(std::size_t(it - s.begin()) == 0 ? 0 : std::size_t(it - s.begin()) - 1, 0, p.size() - 2);
    }
    // Position and unit direction at arc length sv (clamped to the ends).
    void at(double sv, V2& pos, V2& dir) const {
        const std::size_t i = segment(sv);
        const double len = std::max(s[i + 1] - s[i], 1e-9), t = std::clamp((sv - s[i]) / len, 0.0, 1.0);
        pos = p[i] + (p[i + 1] - p[i]) * t;
        dir = (p[i + 1] - p[i]) * (1.0 / len);
    }
    [[nodiscard]] V2 pos(double sv) const {
        V2 a, d;
        at(sv, a, d);
        return a;
    }
    void latLon(double sv, double& la, double& lo) const {
        const std::size_t i = segment(sv);
        const double len = std::max(s[i + 1] - s[i], 1e-9), t = std::clamp((sv - s[i]) / len, 0.0, 1.0);
        la = lat[i] + (lat[i + 1] - lat[i]) * t, lo = lon[i] + (lon[i + 1] - lon[i]) * t;
    }
    struct Hit {
        double s = 0.0, lateral = 0.0, dist = kInf; // lateral: + to the right of the polyline's direction
    };
    [[nodiscard]] Hit nearest(V2 q) const {
        Hit best;
        for (std::size_t i = 0; i + 1 < p.size(); ++i) {
            const V2 d = p[i + 1] - p[i];
            const double len2 = dot(d, d), t = len2 > 0 ? std::clamp(dot(q - p[i], d) / len2, 0.0, 1.0) : 0.0;
            const V2 c = p[i] + d * t;
            const double dist = length(q - c);
            if (dist < best.dist) {
                const double len = std::sqrt(len2);
                best = {s[i] + t * len, dot(q - c, V2{d.y / len, -d.x / len}), dist};
            }
        }
        return best;
    }
};

// The ways joined end to end into one polyline running south → north.
Expected<Poly> chain(const Ways& ways, const std::vector<long long>& ids, const std::string& what) {
    using Key = std::pair<long long, long long>;
    auto key = [](double la, double lo) { return Key{std::llround(la * 1e7), std::llround(lo * 1e7)}; };
    std::vector<const Way*> w;
    for (const long long id : ids) {
        const auto it = ways.find(id);
        if (it == ways.end()) return Unexpected(std::format("{}: way {} is not in the OSM file", what, id));
        w.push_back(&it->second);
    }
    std::map<Key, std::vector<std::pair<std::size_t, int>>> ends; // endpoint → (way, 0 first / 1 last)
    for (std::size_t i = 0; i < w.size(); ++i) {
        ends[key(w[i]->lat.front(), w[i]->lon.front())].emplace_back(i, 0);
        ends[key(w[i]->lat.back(), w[i]->lon.back())].emplace_back(i, 1);
    }
    std::optional<std::pair<std::size_t, int>> start;
    double startLat = kInf;
    for (const auto& [k, list] : ends)
        if (list.size() == 1) {
            const auto [i, e] = list.front();
            const double la = e == 0 ? w[i]->lat.front() : w[i]->lat.back();
            if (la < startLat) startLat = la, start = list.front();
        }
    if (!start) return Unexpected(what + ": no free end (a closed loop?)");
    Poly out;
    std::vector<bool> used(w.size(), false);
    auto cur = *start;
    for (;;) {
        const Way& x = *w[cur.first];
        used[cur.first] = true;
        if (cur.second == 0)
            for (std::size_t i = 0; i < x.lat.size(); ++i) out.add(x.lat[i], x.lon[i]);
        else
            for (std::size_t i = x.lat.size(); i-- > 0;) out.add(x.lat[i], x.lon[i]);
        const Key far = cur.second == 0 ? key(x.lat.back(), x.lon.back()) : key(x.lat.front(), x.lon.front());
        std::optional<std::pair<std::size_t, int>> next;
        for (const auto& c : ends[far])
            if (!used[c.first]) next = c;
        if (!next) break;
        cur = *next; // `second` is the end that touches `far`: walk away from it
    }
    if (std::ranges::count(used, false) > 0)
        return Unexpected(std::format("{}: {} of {} ways do not join the chain", what, std::ranges::count(used, false), w.size()));
    return out;
}

// ---------------------------------------------------------------- alignment

struct CurveEntry {
    double at = 0.0, radius = 0.0, transition = 0.0;
};

struct Alignment {
    std::vector<CurveEntry> curves;
    double rms = 0.0, max = 0.0; // fit against the surveyed centre line (m)
    std::size_t segments = 0;
};

double roundRadius(double r) {
    const double a = std::abs(r);
    return std::copysign(a < 2000.0 ? std::round(a / 10.0) * 10.0 : std::round(a / 50.0) * 50.0, r);
}

// Curvature profile k(s) of a curve list (same rules as the route loader: a change ramps linearly
// over `transition` after `at`).
struct CurvatureModel {
    std::vector<CurveEntry> entries;
    // only the last entry at or before s counts (ramping from the one before it): a binary search,
    // since a long route has some 900 entries and the fit traces the model thousands of times
    [[nodiscard]] double at(double s) const {
        const auto it = std::upper_bound(entries.begin(), entries.end(), s, [](double v, const CurveEntry& c) { return v < c.at; });
        if (it == entries.begin()) return 0.0;
        const CurveEntry& c = *(it - 1);
        const double prev = it - 1 == entries.begin() ? 0.0 : (it - 2)->radius != 0.0 ? 1.0 / (it - 2)->radius : 0.0;
        const double target = c.radius != 0.0 ? 1.0 / c.radius : 0.0;
        const double f = c.transition > 0.0 ? std::clamp((s - c.at) / c.transition, 0.0, 1.0) : 1.0;
        return prev + (target - prev) * f;
    }
};

Alignment fitAlignment(const Poly& ref, double s0, double s1, double window, double penalty, double straightRadius, double lineSpeed) {
    constexpr double h = 5.0;
    const int n = int(std::floor((s1 - s0) / h)) + 1;
    // heading from the chord ±window (compass bearing, unwrapped): rises on a right turn
    std::vector<double> theta(static_cast<std::size_t>(n), 0.0);
    for (int i = 0; i < n; ++i) {
        const double s = s0 + i * h;
        const V2 d = ref.pos(s + window) - ref.pos(s - window);
        theta[std::size_t(i)] = std::atan2(d.x, d.y);
        if (i > 0)
            while (theta[std::size_t(i)] - theta[std::size_t(i - 1)] > kPi) theta[std::size_t(i)] -= 2 * kPi;
        if (i > 0)
            while (theta[std::size_t(i)] - theta[std::size_t(i - 1)] < -kPi) theta[std::size_t(i)] += 2 * kPi;
    }
    // prefix sums for least-squares lines
    std::vector<double> px(std::size_t(n) + 1), pxx(std::size_t(n) + 1), py(std::size_t(n) + 1), pxy(std::size_t(n) + 1), pyy(std::size_t(n) + 1);
    for (int i = 0; i < n; ++i) {
        const double x = i, y = theta[std::size_t(i)];
        px[std::size_t(i) + 1] = px[std::size_t(i)] + x, pxx[std::size_t(i) + 1] = pxx[std::size_t(i)] + x * x;
        py[std::size_t(i) + 1] = py[std::size_t(i)] + y, pxy[std::size_t(i) + 1] = pxy[std::size_t(i)] + x * y, pyy[std::size_t(i) + 1] = pyy[std::size_t(i)] + y * y;
    }
    auto fit = [&](int i, int e, double& slope, double* intercept = nullptr) { // slope in rad per sample, returns the residual sum of squares
        const double c = e - i, sx = px[std::size_t(e)] - px[std::size_t(i)], sy = py[std::size_t(e)] - py[std::size_t(i)];
        const double sxx = pxx[std::size_t(e)] - pxx[std::size_t(i)], sxy = pxy[std::size_t(e)] - pxy[std::size_t(i)], syy = pyy[std::size_t(e)] - pyy[std::size_t(i)];
        const double den = c * sxx - sx * sx;
        slope = den > 1e-9 ? (c * sxy - sx * sy) / den : 0.0;
        const double a = (sy - slope * sx) / c;
        if (intercept) *intercept = a;
        return std::max(0.0, syy - a * sy - slope * sxy);
    };
    constexpr int kMin = 8; // 40 m
    std::vector<double> best(std::size_t(n) + 1, kInf);
    std::vector<int> from(std::size_t(n) + 1, -1);
    best[0] = 0.0;
    for (int e = kMin; e <= n; ++e)
        for (int i = 0; i + kMin <= e; ++i) {
            if (best[std::size_t(i)] == kInf) continue;
            double slope;
            const double cost = best[std::size_t(i)] + fit(i, e, slope) + penalty;
            if (cost < best[std::size_t(e)]) best[std::size_t(e)] = cost, from[std::size_t(e)] = i;
        }
    struct Seg {
        double a = 0.0, b = 0.0, k = 0.0; // start / end (m from s0), curvature (1/m)
        double thetaEnd = 0.0, thetaMean = 0.0; // fitted heading at the end, and on average over the segment (rad)
        bool curve = false;
    };
    std::vector<Seg> segs;
    for (int e = n; e > 0; e = from[std::size_t(e)]) {
        const int i = from[std::size_t(e)];
        double slope, a0;
        fit(i, e, slope, &a0);
        segs.push_back({i * h, (e - 1) * h, slope / h, a0 + slope * (e - 1), a0 + slope * 0.5 * (i + e - 1)});
    }
    std::ranges::reverse(segs);
    segs.front().a = 0.0, segs.back().b = (n - 1) * h;
    for (std::size_t i = 0; i + 1 < segs.size(); ++i) segs[i + 1].a = segs[i].b = 0.5 * (segs[i].b + segs[i + 1].a);
    Alignment out;
    out.segments = segs.size();
    // classify, then merge neighbours that are the same element
    for (Seg& g : segs) {
        g.curve = std::abs(g.k) > 1.0 / straightRadius;
        if (g.curve && g.b - g.a < 50.0 && std::abs(g.k) < 1.0 / 3000.0) g.curve = false; // a short wobble
        if (!g.curve) g.k = 0.0;
    }
    std::vector<Seg> merged;
    for (const Seg& g : segs) {
        if (!merged.empty()) {
            Seg& m = merged.back();
            const bool same = (!m.curve && !g.curve) || (m.curve && g.curve && m.k * g.k > 0.0 && std::abs(1.0 / m.k - 1.0 / g.k) / std::abs(1.0 / m.k) < 0.12);
            if (same) {
                const double lm = m.b - m.a, lg = g.b - g.a;
                m.k = (m.k * lm + g.k * lg) / (lm + lg), m.thetaMean = (m.thetaMean * lm + g.thetaMean * lg) / (lm + lg), m.b = g.b, m.thetaEnd = g.thetaEnd;
                continue;
            }
        }
        merged.push_back(g);
    }
    // The curvature of every curve is chosen so that the model leaves it with the heading of the
    // straight that follows (that straight's surveyed mean heading, plus a correction below). The
    // transition curves are centred on the boundaries between the elements, which leaves the
    // heading gained over a curve unchanged. A straight whose curvature is dropped carries its
    // error into the next curve instead of building up.
    auto cantOf = [&](double r) { return r == 0.0 ? 0.0 : std::copysign(rules::designCant(std::abs(r), lineSpeed, rules::Bed::Ballast), r); };
    auto deficiencyOf = [&](double r) { return r == 0.0 ? 0.0 : std::copysign(rules::equilibriumCant(std::abs(r), lineSpeed) - std::abs(cantOf(r)), r); };
    auto toCurves = [&](std::vector<Seg> elems, const std::vector<double>& bias) {
        double heading = elems.front().curve ? theta.front() : elems.front().thetaMean + bias.front();
        for (std::size_t i = 0; i < elems.size(); ++i) {
            Seg& g = elems[i];
            if (!g.curve) continue;
            // a curve followed by a curve (reverse curves in the mountains) aims at its own surveyed
            // end heading, corrected like a straight so that the position error doesn't build up
            const double target = i + 1 < elems.size() && !elems[i + 1].curve ? elems[i + 1].thetaMean + bias[i + 1] : g.thetaEnd + bias[i];
            g.k = (target - heading) / std::max(g.b - g.a, 1.0);
            if (std::abs(g.k) < 1.0 / 60000.0) {
                g.curve = false, g.k = 0.0; // the carried error left nothing of it: a straight
                continue;
            }
            // the heading the rounded radius really reaches: the next curve makes up the rounding
            // (on mountain lines, chains of reverse curves without a straight would build it up)
            g.k = 1.0 / roundRadius(1.0 / g.k);
            heading += g.k * std::max(g.b - g.a, 1.0);
        }
        // entries with transition curves from the design rules (KR C-14020 3.5), centred on the
        // boundary between two elements and short enough to leave room for the neighbours
        std::vector<CurveEntry> curves;
        for (std::size_t i = 0; i < elems.size(); ++i) {
            const Seg& g = elems[i];
            CurveEntry c;
            c.radius = g.curve ? roundRadius(1.0 / g.k) : 0.0;
            c.at = g.a;
            if (!curves.empty() && curves.back().radius == c.radius) continue;
            if (i > 0) {
                const double prevRadius = curves.empty() ? 0.0 : curves.back().radius;
                double len = rules::transitionLength((cantOf(c.radius) - cantOf(prevRadius)), deficiencyOf(c.radius) - deficiencyOf(prevRadius), lineSpeed);
                const double room = 0.5 * std::min(elems[i - 1].b - elems[i - 1].a, g.b - g.a); // half of every element stays circular
                len = std::floor(std::min(len, room) / 5.0) * 5.0;
                if (len >= 10.0) c.at = std::max(g.a - 0.5 * len, curves.empty() ? 0.0 : curves.back().at + curves.back().transition), c.transition = len;
            }
            curves.push_back(c);
        }
        if (curves.empty() || curves.front().at > 0.0) curves.insert(curves.begin(), CurveEntry{});
        for (CurveEntry& c : curves) c.at = std::round(c.at * 10.0) / 10.0, c.transition = std::round(c.transition);
        return curves;
    };
    // Rounded radii and transition curves each move the line sideways a little; over a long route
    // (230 curves on 160 km) that adds up. So the model is traced and every straight's heading
    // corrected to steer its end back onto the survey, a few times over.
    auto traceFrom = [&](const std::vector<CurveEntry>& curves, double heading, std::vector<V2>& pts) {
        const CurvatureModel model{curves};
        pts.clear();
        V2 pos = ref.pos(s0);
        double th = heading;
        for (double s = 0.0; s <= (n - 1) * h + 1e-9; s += 1.0) {
            if (std::fmod(s, 25.0) < 1e-6) pts.push_back(pos);
            const double k = model.at(s + 0.5);
            th += k * 0.5;
            pos = pos + V2{std::sin(th), std::cos(th)} * 1.0;
            th += k * 0.5;
        }
    };
    std::vector<double> bias(merged.size(), 0.0);
    std::vector<V2> track;
    const double startHeading = merged.front().curve ? theta.front() : merged.front().thetaMean;
    auto offsetAtEnd = [&](std::size_t i) -> std::optional<double> { // the model's side offset where straight i ends
        const std::size_t at = std::min(track.size() - 1, std::size_t(merged[i].b / 25.0));
        const Poly::Hit hit = ref.nearest(track[at]);
        if (std::abs(hit.s - (s0 + merged[i].b)) > 1000.0) return std::nullopt;
        return hit.lateral;
    };
    // front to back: each correction moves everything after it, so the next straight is judged
    // on the corrected trace (two passes settle what the curves' rounding still moves)
    for (int pass = 0; pass < 2; ++pass)
        for (std::size_t i = 0; i < merged.size(); ++i) {
            if (merged[i].curve) continue;
            for (int k = 0; k < 3; ++k) {
                out.curves = toCurves(merged, bias);
                traceFrom(out.curves, startHeading + bias.front(), track);
                const auto off = offsetAtEnd(i);
                if (!off || std::abs(*off) < 0.5) break;
                // a right-hand offset (lateral > 0) is steered out by turning left (heading down)
                bias[i] += std::clamp(-*off / std::max(merged[i].b - merged[i].a, 300.0), -0.02, 0.02);
            }
        }
    out.curves = toCurves(merged, bias);
    // fit quality: integrate the model from the start and compare with the survey. The route is
    // rotated freely (the terrain anchors orient it), so the start heading is searched.
    auto trace = [&](double heading, std::vector<V2>& pts) { traceFrom(out.curves, heading, pts); };
    auto error = [&](const std::vector<V2>& pts, double& max) {
        double sum = 0.0;
        max = 0.0;
        for (std::size_t i = 0; i < pts.size(); ++i) {
            const double d = std::abs(ref.nearest(pts[i]).lateral);
            sum += d * d, max = std::max(max, d);
        }
        return std::sqrt(sum / double(std::max<std::size_t>(pts.size(), 1)));
    };
    std::vector<V2> pts;
    double bestRms = kInf, bestHeading = startHeading + bias.front();
    for (double dh = -0.01; dh <= 0.0101; dh += 0.0002) { // ±0.57° in 0.011° steps
        double mx;
        trace(startHeading + bias.front() + dh, pts);
        const double r = error(pts, mx);
        if (r < bestRms) bestRms = r, bestHeading = startHeading + bias.front() + dh;
    }
    trace(bestHeading, pts);
    out.rms = error(pts, out.max);
    if (std::getenv("OTS_SURVEY_DEBUG")) // the model's distance from the survey along the route
        for (std::size_t i = 0; i < pts.size(); i += 200) {
            const Poly::Hit hit = ref.nearest(pts[i]);
            phx::log::info("alignment at {:.1f} km: {:.1f} m off (nearest survey s {:.0f})", i * 25.0 / 1000.0, hit.lateral, hit.s - s0);
        }
    return out;
}

// ---------------------------------------------------------------- 1-D helpers

std::vector<double> medianFilter(const std::vector<double>& v, int half) {
    std::vector<double> out(v.size());
    for (std::size_t i = 0; i < v.size(); ++i) {
        std::vector<double> w(v.begin() + std::ptrdiff_t(i > std::size_t(half) ? i - std::size_t(half) : 0), v.begin() + std::ptrdiff_t(std::min(v.size(), i + std::size_t(half) + 1)));
        std::ranges::nth_element(w, w.begin() + std::ptrdiff_t(w.size() / 2));
        out[i] = w[w.size() / 2];
    }
    return out;
}

std::vector<double> meanFilter(const std::vector<double>& v, int half) {
    std::vector<double> out(v.size());
    for (std::size_t i = 0; i < v.size(); ++i) {
        const std::size_t a = i > std::size_t(half) ? i - std::size_t(half) : 0, b = std::min(v.size(), i + std::size_t(half) + 1);
        out[i] = std::accumulate(v.begin() + std::ptrdiff_t(a), v.begin() + std::ptrdiff_t(b), 0.0) / double(b - a);
    }
    return out;
}

// Douglas–Peucker over (x, y): the indices to keep so the polyline stays within `tol` in y.
void simplify(const std::vector<double>& x, const std::vector<double>& y, std::size_t a, std::size_t b, double tol, std::vector<bool>& keep) {
    double worst = 0.0;
    std::size_t at = a;
    for (std::size_t i = a + 1; i < b; ++i) {
        const double t = (x[i] - x[a]) / std::max(x[b] - x[a], 1e-9), e = std::abs(y[i] - (y[a] + (y[b] - y[a]) * t));
        if (e > worst) worst = e, at = i;
    }
    if (worst > tol) {
        keep[at] = true;
        simplify(x, y, a, at, tol, keep);
        simplify(x, y, at, b, tol, keep);
    }
}

// ---------------------------------------------------------------- output helpers

std::string num(double v, int digits) {
    std::string s = std::format("{:.{}f}", v, digits);
    if (s == "-0" || (s.starts_with("-0.") && s.find_first_not_of("-0.") == std::string::npos)) s.erase(0, 1);
    return s;
}

std::string clock(double seconds) {
    const int t = int(std::lround(seconds));
    return std::format("{:02d}:{:02d}:{:02d}", (t / 3600) % 24, (t / 60) % 60, t % 60);
}

std::optional<double> parseClock(const std::string& s) {
    int h = 0, m = 0, sec = 0;
    if (std::sscanf(s.c_str(), "%d:%d:%d", &h, &m, &sec) < 2) return std::nullopt;
    return h * 3600.0 + m * 60.0 + sec;
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) return std::fputs("usage: ots_survey <survey.json>\n", stderr), 2;
    const std::filesystem::path configFile = argv[1], dir = configFile.parent_path();
    const auto cfgParsed = JSON::parseFile(configFile);
    if (!cfgParsed) return phx::log::error("{}", cfgParsed.error()), 1;
    const JSON& cfg = *cfgParsed;
    auto osm = loadOsm(dir / cfg.str("osm", "osm.json"));
    if (!osm) return phx::log::error("{}", osm.error()), 1;
    // A way list holds OSM way ids, or {"way", "from", "to"} for the part of a way between two of
    // its nodes (where a track runs into the middle of a way at a switch): that part becomes a way
    // of its own with a negative id.
    std::map<std::tuple<long long, long long, long long>, long long> slices;
    std::string sliceError;
    auto idsOf = [&](const JSON& list) {
        std::vector<long long> ids;
        for (const JSON& v : list.items()) {
            if (!v.isObject()) {
                ids.push_back(static_cast<long long>(v.number()));
                continue;
            }
            const auto key = std::tuple{static_cast<long long>(v.num("way", 0.0)), static_cast<long long>(v.num("from", 0.0)), static_cast<long long>(v.num("to", 0.0))};
            if (const auto it = slices.find(key); it != slices.end()) {
                ids.push_back(it->second);
                continue;
            }
            const auto it = osm->find(std::get<0>(key));
            const auto a = it == osm->end() ? -1 : std::ranges::find(it->second.nodes, std::get<1>(key)) - it->second.nodes.begin();
            const auto b = it == osm->end() ? -1 : std::ranges::find(it->second.nodes, std::get<2>(key)) - it->second.nodes.begin();
            if (it == osm->end() || a >= std::ssize(it->second.nodes) || b >= std::ssize(it->second.nodes) || a == b) {
                sliceError = std::format("way {}: nodes {} and {} are not two of its nodes", std::get<0>(key), std::get<1>(key), std::get<2>(key));
                continue;
            }
            Way part{-1 - static_cast<long long>(slices.size()), it->second.tags, {}, {}, {}};
            for (auto i = std::min(a, b); i <= std::max(a, b); ++i)
                part.lat.push_back(it->second.lat[std::size_t(i)]), part.lon.push_back(it->second.lon[std::size_t(i)]),
                    part.nodes.push_back(it->second.nodes[std::size_t(i)]);
            slices[key] = part.id;
            ids.push_back(part.id);
            (*osm)[part.id] = std::move(part);
        }
        return ids;
    };
    idsOf(cfg["reference"]["ways"]);
    for (const JSON& t : cfg["tracks"].items()) idsOf(t["ways"]);
    if (!sliceError.empty()) return phx::log::error("{}", sliceError), 1;

    // ---- the plane: about the middle of the reference ways' extent
    {
        double lat0 = 90.0, lat1 = -90.0, lon0 = 180.0, lon1 = -180.0;
        for (const long long id : idsOf(cfg["reference"]["ways"]))
            if (const auto it = osm->find(id); it != osm->end())
                for (std::size_t i = 0; i < it->second.lat.size(); ++i)
                    lat0 = std::min(lat0, it->second.lat[i]), lat1 = std::max(lat1, it->second.lat[i]), lon0 = std::min(lon0, it->second.lon[i]),
                    lon1 = std::max(lon1, it->second.lon[i]);
        if (lat0 > lat1) return phx::log::error("reference: none of its ways is in the OSM file"), 1;
        gMap.emplace(0.5 * (lat0 + lat1), 0.5 * (lon0 + lon1));
    }

    // ---- tracks
    const auto ref = chain(*osm, idsOf(cfg["reference"]["ways"]), "reference");
    if (!ref) return phx::log::error("{}", ref.error()), 1;
    std::vector<std::pair<std::string, Poly>> others;
    for (const JSON& t : cfg["tracks"].items()) {
        auto c = chain(*osm, idsOf(t["ways"]), t.str("name"));
        if (!c) return phx::log::error("{}", c.error()), 1;
        others.emplace_back(t.str("name"), std::move(*c));
    }
    phx::log::info("reference track '{}': {:.0f} m, {} points; {} more tracks", cfg["reference"].str("name"), ref->total(), ref->p.size(), others.size());

    // ---- platforms a station's "layout" lays out (where OSM has no outline: the platforms are
    // built from the station's published track layout, docs/survey.md "승강장 배치"). Each is an
    // outline beside one surveyed track: `length` along it, centred on the station's `position`,
    // its edge `edge` (1.7 m) from the track centre and `width` wide, on the track's "outer" side
    // (away from the other line of its pair: 상행 ↔ 하행), "inner", "left" or "right". The outlines
    // join the OSM ways (ids from 8e15) and are written to <output>.platforms.osm.json, which
    // ots_world_export reads with the OSM file.
    std::map<std::size_t, std::vector<long long>> layoutOwn; // station index → its outlines beside the reference
    std::string layoutOsm;
    {
        long long nextWay = 8'000'000'000'000'000LL, nextNode = 8'000'000'000'000'000LL;
        std::size_t si = 0, made = 0;
        for (const JSON& js : cfg["stations"].items()) {
            const std::size_t station = si++;
            if (!js.has("layout")) continue;
            const std::string name = js.str("name");
            if (!js.has("position")) return phx::log::error("station {}: a \"layout\" needs a \"position\"", name), 1;
            const V2 at = project(js["position"].num("lat", 0.0), js["position"].num("lon", 0.0));
            for (const JSON& pl : js["layout"].items()) {
                const std::string trackName = pl.str("track");
                const Poly* track = trackName == cfg["reference"].str("name") ? &*ref : nullptr;
                for (const auto& [n, poly] : others)
                    if (n == trackName) track = &poly;
                if (!track) return phx::log::error("station {}: layout track '{}' is not surveyed", name, trackName), 1;
                const Poly::Hit c = track->nearest(at);
                if (c.dist > 400.0) return phx::log::error("station {}: track '{}' is {:.0f} m from the station", name, trackName, c.dist), 1;
                V2 cp, cd;
                track->at(c.s, cp, cd);
                const V2 rightN{cd.y, -cd.x};
                int side = 0;
                const std::string how = pl.str("side", "outer");
                if (how == "left") side = -1;
                else if (how == "right") side = 1;
                else { // the other line of the pair: 상행 ↔ 하행
                    std::string partner = trackName;
                    if (const auto k = partner.find("상행"); k != std::string::npos) partner.replace(k, std::string("상행").size(), "하행");
                    else if (const auto k2 = partner.find("하행"); k2 != std::string::npos) partner.replace(k2, std::string("하행").size(), "상행");
                    const Poly* other = partner == cfg["reference"].str("name") ? &*ref : nullptr;
                    for (const auto& [n, poly] : others)
                        if (n == partner) other = &poly;
                    if (!other || other == track) return phx::log::error("station {}: '{}' has no pair line for side '{}'", name, trackName, how), 1;
                    const int towards = dot(other->pos(other->nearest(cp).s) - cp, rightN) > 0.0 ? 1 : -1;
                    side = how == "inner" ? towards : -towards;
                }
                const double len = pl.num("length", js.num("platformLength", 300.0)), edge = pl.num("edge", 1.7);
                double width = pl.num("width", 4.0);
                if (pl["width"].isString() && pl.str("width") == "loop") {
                    // an island between this track and the loop beside it: as wide as OSM draws the
                    // loop off the track, less an edge each side. Measured across the middle of the
                    // platform (the nearest other rail line on that side at each of five points,
                    // their median: a turnout leg near one end doesn't count); 6 m where OSM draws
                    // no loop at most of them
                    std::vector<double> found;
                    for (int q = -2; q <= 2; ++q) {
                        V2 p, d;
                        track->at(c.s + 0.15 * len * q, p, d);
                        const V2 n = V2{d.y, -d.x} * double(side);
                        double nearest = kInf;
                        for (const auto& [id, w] : *osm) {
                            const auto r = w.tags.find("railway");
                            if (r == w.tags.end() || r->second != "rail" || (w.tags.contains("service") && w.tags.at("service") == "crossover")) continue;
                            for (std::size_t i = 0; i + 1 < w.lat.size(); ++i) {
                                const V2 a0 = project(w.lat[i], w.lon[i]), a1 = project(w.lat[i + 1], w.lon[i + 1]), e = a1 - a0;
                                const double den = n.x * e.y - n.y * e.x;
                                if (std::abs(den) < 1e-9) continue;
                                const V2 q0 = a0 - p;
                                const double t = (q0.x * e.y - q0.y * e.x) / den, u = (q0.x * n.y - q0.y * n.x) / den;
                                if (u >= 0.0 && u <= 1.0 && t > 2.0 * edge + 0.5 && t < 20.0) nearest = std::min(nearest, t);
                            }
                        }
                        if (nearest < kInf) found.push_back(nearest);
                    }
                    std::ranges::sort(found);
                    const bool loop = found.size() >= 3;
                    width = loop ? std::clamp(found[found.size() / 2] - 2.0 * edge, 2.0, 12.0) : 6.0;
                    phx::log::info("station {}: island beside '{}' {:.1f} m wide ({})", name, trackName, width, loop ? "to the loop OSM draws" : "no loop in OSM");
                }
                const double a = std::max(c.s - 0.5 * len, 0.0), b = std::min(c.s + 0.5 * len, track->total());
                std::vector<V2> ring;
                for (double sv = a;; sv = std::min(sv + 10.0, b)) {
                    V2 p, d;
                    track->at(sv, p, d);
                    ring.push_back(p + V2{d.y, -d.x} * (side * edge));
                    if (sv >= b) break;
                }
                for (double sv = b;; sv = std::max(sv - 10.0, a)) {
                    V2 p, d;
                    track->at(sv, p, d);
                    ring.push_back(p + V2{d.y, -d.x} * (side * (edge + width)));
                    if (sv <= a) break;
                }
                ring.push_back(ring.front());
                Way w;
                w.id = nextWay++;
                w.tags = {{"railway", "platform"}, {"public_transport", "platform"}, {"train", "yes"}, {"name", name}, {"source", "ots_survey layout"}};
                std::string nodes, geom;
                for (std::size_t i = 0; i < ring.size(); ++i) {
                    const long long nid = i + 1 == ring.size() ? w.nodes.front() : nextNode++;
                    const auto [la, lo] = unproject(ring[i]);
                    w.lat.push_back(la), w.lon.push_back(lo), w.nodes.push_back(nid);
                    nodes += std::format("{}{}", i ? "," : "", nid);
                    geom += std::format("{}{{\"lat\":{:.8f},\"lon\":{:.8f}}}", i ? "," : "", la, lo);
                }
                layoutOsm += std::format("{}\n  {{\"type\":\"way\",\"id\":{},\"nodes\":[{}],\"geometry\":[{}],\"tags\":{{\"railway\":\"platform\",\"public_transport\":\"platform\",\"train\":\"yes\",\"name\":\"{}\",\"source\":\"ots_survey layout\"}}}}",
                                         layoutOsm.empty() ? "" : ",", w.id, nodes, geom, name);
                if (track == &*ref) layoutOwn[station].push_back(w.id);
                (*osm)[w.id] = std::move(w);
                ++made;
            }
        }
        if (made) phx::log::info("layout: {} platforms laid out from the stations' track layouts", made);
    }

    // ---- stations and platforms: where the route starts and ends
    struct Station {
        std::string name;
        bool terminal = false;
        bool pass = false;               // no platform on the reference track: trains pass
        bool stop = true;                // false: a platform, but the trains of this timetable pass
        bool bare = false;               // a stop without a platform (a yard, a depot): "at" a map position
        double lo = kInf, hi = -kInf; // platform extent along the reference (survey s)
        double edge = kInf, far = 0.0; // lateral of the platform edge nearest the track, and of its far side
        int side = 1;                   // −1 left, +1 right
    };
    std::vector<Station> stations;
    std::size_t stationIndex = 0;
    for (const JSON& js : cfg["stations"].items()) {
        std::vector<long long> ownPlatforms = idsOf(js["platforms"]);
        if (const auto it = layoutOwn.find(stationIndex++); it != layoutOwn.end()) ownPlatforms.insert(ownPlatforms.end(), it->second.begin(), it->second.end());
        Station st;
        st.name = js.str("name"), st.terminal = js.flag("terminal", false), st.stop = js.flag("stop", true);
        if (js.has("at")) { // a stop without a platform at a map position (a yard: trains start or end there)
            const Poly::Hit h = ref->nearest(project(js["at"].num("lat", 0.0), js["at"].num("lon", 0.0)));
            if (h.dist > 400.0) return phx::log::error("station {}: \"at\" is {:.0f} m from the reference track", st.name, h.dist), 1;
            st.lo = st.hi = h.s, st.edge = st.far = 0.0;
            if (st.stop) st.bare = true;
            else st.pass = true; // "stop": false — a passed station where OSM has neither platform nor station node
            phx::log::info("station {}: {} at a map position, s {:.0f} ({:.0f} m from the track)", st.name, st.stop ? "a stop without a platform" : "passed",
                           h.s, h.dist);
            stations.push_back(std::move(st));
            continue;
        }
        if (ownPlatforms.empty() && js.has("position")) { // laid out beside other tracks only: passed here, at its position
            const Poly::Hit h = ref->nearest(project(js["position"].num("lat", 0.0), js["position"].num("lon", 0.0)));
            st.pass = true, st.lo = st.hi = h.s, st.edge = st.far = 0.0;
            phx::log::info("station {}: passed (its platforms are beside other tracks), s {:.0f}", st.name, h.s);
            stations.push_back(std::move(st));
            continue;
        }
        if (ownPlatforms.empty()) { // a station without a platform on the reference: where its OSM node projects
            std::optional<Poly::Hit> at;
            for (const auto& [id, tags] : gNodeTags) {
                const auto n = tags.find("name"), r = tags.find("railway");
                if (n == tags.end() || n->second != st.name || r == tags.end() || (r->second != "station" && r->second != "halt")) continue;
                const Poly::Hit h = ref->nearest(project(gNodePos[id].first, gNodePos[id].second));
                if (h.dist < 400.0 && (!at || h.dist < at->dist)) at = h;
            }
            if (!at) return phx::log::error("station {}: no platforms and no OSM station node near the reference track", st.name), 1;
            st.pass = true, st.lo = st.hi = at->s, st.edge = st.far = 0.0;
            phx::log::info("station {}: passed (no platform on the reference), s {:.0f} ({:.0f} m from the track)", st.name, at->s, at->dist);
            stations.push_back(std::move(st));
            continue;
        }
        std::vector<Poly::Hit> hits;
        for (const long long id : ownPlatforms) {
            const auto it = osm->find(id);
            if (it == osm->end()) return phx::log::error("station {}: platform way {} is not in the OSM file", st.name, id), 1;
            for (std::size_t i = 0; i < it->second.lat.size(); ++i) {
                const Poly::Hit h = ref->nearest(project(it->second.lat[i], it->second.lon[i]));
                if (h.dist < 60.0) hits.push_back(h);
            }
        }
        if (hits.empty()) return phx::log::error("station {}: the platforms are not near the reference track", st.name), 1;
        double mean = 0.0;
        for (const auto& h : hits) mean += h.lateral / double(hits.size());
        st.side = mean < 0.0 ? -1 : 1;
        for (const auto& h : hits) {
            if (h.lateral * st.side <= 0.0) continue;
            st.lo = std::min(st.lo, h.s), st.hi = std::max(st.hi, h.s);
            st.edge = std::min(st.edge, std::abs(h.lateral)), st.far = std::max(st.far, std::abs(h.lateral));
        }
        phx::log::info("station {}: platform {} side, s {:.0f}..{:.0f} (length {:.0f} m), edge {:.2f} m from the track, {:.1f} m wide", st.name, st.side < 0 ? "left" : "right", st.lo,
                       st.hi, st.hi - st.lo, st.edge, st.far - st.edge);
        stations.push_back(std::move(st));
    }
    if (stations.size() < 2) return phx::log::error("at least two stations are needed"), 1;
    const double s0 = stations.front().lo - cfg.num("startMargin", 300.0), s1 = stations.back().hi + cfg.num("endMargin", 400.0);
    const double length = std::ceil((s1 - s0) / 25.0) * 25.0;
    phx::log::info("route: survey s {:.0f} .. {:.0f} (length {:.0f} m)", s0, s1, length);

    // ---- horizontal alignment
    const JSON& al = cfg["alignment"];
    const Alignment fit = fitAlignment(*ref, s0, s1, al.num("window", 45.0), al.num("penalty", 4e-5), al.num("minStraightRadius", 7000.0), cfg.num("lineSpeed", 120.0));
    int curveCount = 0;
    for (const CurveEntry& c : fit.curves) curveCount += c.radius != 0.0;
    phx::log::info("alignment: {} fitted segments → {} curves; against the survey: rms {:.2f} m, max {:.2f} m", fit.segments, curveCount, fit.rms, fit.max);

    // ---- other tracks: offset profiles beside the reference
    const double minSpacing = 4.06, stationSpacing = 4.36; // the design minimum (4.0 / 4.3 m) plus a margin for the simplification
    auto nearStation = [&](double t) {
        return std::ranges::any_of(stations, [&](const Station& st) { return t + s0 > st.lo - 600.0 && t + s0 < st.hi + 600.0; });
    };
    const int steps = int(std::floor(length / 25.0)) + 1;
    std::vector<std::vector<double>> offsets(others.size(), std::vector<double>(std::size_t(steps), kInf));
    std::vector<std::pair<int, int>> cover(others.size(), {steps, -1}); // first / last step a track is beside the reference
    for (std::size_t k = 0; k < others.size(); ++k)
        for (int i = 0; i < steps; ++i) {
            V2 p, d;
            ref->at(s0 + i * 25.0, p, d);
            const Poly& o = others[k].second;
            const Poly::Hit h = o.nearest(p);
            if (h.dist > 150.0 || h.s < 1.0 || h.s > o.total() - 1.0) continue; // not here (beyond its ends)
            offsets[k][std::size_t(i)] = dot(o.pos(h.s) - p, V2{d.y, -d.x}); // + right of the reference
            cover[k].first = std::min(cover[k].first, i), cover[k].second = std::max(cover[k].second, i);
        }
    for (std::size_t k = 0; k < others.size(); ++k) {
        auto& o = offsets[k];
        const auto [a, b] = cover[k];
        if (b < a) continue;
        // gaps inside the covered stretch: interpolate; outside it the track doesn't exist
        for (int i = a, last = a; i <= b; ++i)
            if (o[std::size_t(i)] != kInf) {
                for (int g = last + 1; g < i; ++g) o[std::size_t(g)] = o[std::size_t(last)] + (o[std::size_t(i)] - o[std::size_t(last)]) * double(g - last) / double(i - last);
                last = i;
            }
        std::vector<double> part(o.begin() + a, o.begin() + b + 1);
        part = meanFilter(medianFilter(part, 2), 1); // the surveyed lines wobble by about a metre
        std::ranges::copy(part, o.begin() + a);
    }
    for (int i = 0; i < steps; ++i) { // keep the standard spacing between neighbouring tracks, on either side
        const double need = nearStation(i * 25.0) ? stationSpacing : minSpacing;
        std::vector<std::size_t> right, left;
        for (std::size_t k = 0; k < others.size(); ++k)
            if (i >= cover[k].first && i <= cover[k].second) (offsets[k][std::size_t(i)] >= 0.0 ? right : left).push_back(k);
        std::ranges::sort(right, {}, [&](std::size_t k) { return offsets[k][std::size_t(i)]; });
        std::ranges::sort(left, {}, [&](std::size_t k) { return -offsets[k][std::size_t(i)]; });
        double prev = 0.0;
        for (std::size_t k : right) prev = offsets[k][std::size_t(i)] = std::max(offsets[k][std::size_t(i)], prev + need);
        prev = 0.0;
        for (std::size_t k : left) prev = offsets[k][std::size_t(i)] = std::min(offsets[k][std::size_t(i)], prev - need);
    }

    // simplified profiles as written (crossovers must land on exactly these offsets)
    std::vector<std::vector<std::pair<double, double>>> profiles(others.size());
    for (std::size_t k = 0; k < others.size(); ++k) {
        const auto [a, b] = cover[k];
        if (b <= a) {
            phx::log::warn("track '{}' never runs beside the reference: left out", others[k].first);
            continue;
        }
        const std::size_t n = std::size_t(b - a + 1);
        std::vector<double> x(n), y(n);
        for (std::size_t i = 0; i < n; ++i) x[i] = (a + int(i)) * 25.0, y[i] = std::round(offsets[k][std::size_t(a) + i] * 100.0) / 100.0;
        std::vector<bool> keep(n, false);
        keep.front() = keep.back() = true;
        simplify(x, y, 0, n - 1, 0.04, keep);
        for (std::size_t i = 0; i < n; ++i)
            if (keep[i]) profiles[k].emplace_back(x[i], y[i]);
    }
    auto offsetOf = [&](int track, double t) { // −1 = the reference
        if (track < 0) return 0.0;
        const auto& pr = profiles[std::size_t(track)];
        if (pr.empty() || t < pr.front().first || t > pr.back().first) return kInf;
        if (t <= pr.front().first) return pr.front().second;
        for (std::size_t i = 1; i < pr.size(); ++i)
            if (t <= pr[i].first) return pr[i - 1].second + (pr[i].second - pr[i - 1].second) * (t - pr[i - 1].first) / (pr[i].first - pr[i - 1].first);
        return pr.back().second;
    };

    // ---- turnouts where a surveyed track starts or ends on another one (편개: 구내선, 측선)
    struct Branch {
        double at, from, to, number;
        bool trailing;
        std::string name;
        double s0, s1; // the lead
    };
    std::vector<Branch> branches;
    {
        auto onOther = [&](V2 q, std::size_t self) -> std::optional<int> {
            int best = -2;
            double bestD = 1.5;
            if (const double d = ref->nearest(q).dist; d < bestD) bestD = d, best = -1;
            for (std::size_t k = 0; k < others.size(); ++k)
                if (k != self && !profiles[k].empty())
                    if (const auto h = others[k].second.nearest(q); h.dist < bestD && h.s > 1.0 && h.s < others[k].second.total() - 1.0) bestD = h.dist, best = int(k);
            if (best == -2) return std::nullopt;
            return best;
        };
        for (std::size_t k = 0; k < others.size(); ++k) {
            if (profiles[k].size() < 2) continue;
            const Poly& poly = others[k].second;
            const std::string& nm = others[k].first;
            const double number = nm.find("승강장") != std::string::npos ? 10.0 : cfg.num("yardTurnoutNumber", 8.0);
            const double angle = rules::crossingAngle(number), R = rules::turnoutRadius(number, 1.435);
            for (const bool atStart : {true, false}) {
                auto& pr = profiles[k];
                if (pr.size() < 2) break;
                const V2 end = atStart ? poly.p.front() : poly.p.back();
                const auto parent = onOther(end, k);
                if (!parent) continue;
                const double toe = (atStart ? pr.front().first : pr.back().first);
                const double from = offsetOf(*parent, toe);
                double to = offsetOf(int(k), atStart ? toe + 60.0 : toe - 60.0);
                if (!std::isfinite(from) || !std::isfinite(to) || std::abs(to - from) < 2.5) continue;
                double s0 = 0, s1 = 0;
                for (int it = 0; it < 4; ++it) {
                    const auto path = track::makePath(toe, from, to, R, angle);
                    s0 = atStart ? toe : toe - path->length, s1 = atStart ? toe + path->length : toe;
                    const double t = offsetOf(int(k), atStart ? s1 : s0);
                    if (!std::isfinite(t)) break;
                    to = t;
                }
                // the track begins (ends) exactly where the lead, as the route will build it, joins it
                if (!std::isfinite(offsetOf(int(k), atStart ? s1 : s0))) continue;
                const double cutOffset = std::round(offsetOf(int(k), atStart ? s1 : s0) * 100.0) / 100.0;
                const double leadLength = track::makePath(0.0, std::round(from * 100.0) / 100.0, cutOffset, R, angle)->length;
                const double toeR = std::round(toe * 10.0) / 10.0;
                s0 = atStart ? toeR : toeR - leadLength, s1 = atStart ? toeR + leadLength : toeR;
                const double cut = atStart ? s1 : s0;
                if (cut <= pr.front().first + 1.0 || cut >= pr.back().first - 1.0) continue;
                std::vector<std::pair<double, double>> kept;
                if (atStart) {
                    kept.emplace_back(cut, cutOffset);
                    for (const auto& q : pr)
                        if (q.first > cut + 0.5) kept.push_back(q);
                } else {
                    for (const auto& q : pr)
                        if (q.first < cut - 0.5) kept.push_back(q);
                    kept.emplace_back(cut, cutOffset);
                }
                if (kept.size() < 2) continue;
                pr = std::move(kept);
                branches.push_back({std::round(toe * 10.0) / 10.0, std::round(from * 100.0) / 100.0, cutOffset, number, !atStart, nm, s0, s1});
            }
        }
        phx::log::info("branch turnouts: {} (surveyed tracks starting or ending on another track)", branches.size());
    }

    // ---- crossovers (건넘선): OSM service=crossover ways between two of the surveyed tracks
    struct Crossover {
        double at, from, to, number;
        std::string name, type = "crossover";
        double end; // track position of the far end (survey)
    };
    std::vector<Crossover> crossovers;
    if (cfg.flag("crossovers", true)) {
        auto onTrack = [&](V2 q, double& t) -> std::optional<int> { // which track the point lies on
            int best = -2;
            double bestD = 1.5;
            const Poly::Hit r = ref->nearest(q);
            if (r.dist < bestD) bestD = r.dist, best = -1;
            for (std::size_t k = 0; k < others.size(); ++k)
                if (const double d = others[k].second.nearest(q).dist; d < bestD) bestD = d, best = int(k);
            t = r.s - s0;
            if (best == -2 || t < 0.0 || t > length) return std::nullopt;
            return best;
        };
        auto switchName = [&](long long node) -> std::string {
            const auto it = gNodeTags.find(node);
            if (it == gNodeTags.end()) return {};
            for (const char* k : {"railway:switch:ref", "ref", "name"})
                if (const auto j = it->second.find(k); j != it->second.end()) return j->second;
            return {};
        };
        int skipped = 0;
        for (const auto& [id, w] : *osm) {
            const auto svc = w.tags.find("service");
            if (svc == w.tags.end() || svc->second != "crossover" || w.tags.count("railway") == 0 || w.tags.at("railway") != "rail") continue;
            double ta = 0, tb = 0;
            const auto a = onTrack(project(w.lat.front(), w.lon.front()), ta), b = onTrack(project(w.lat.back(), w.lon.back()), tb);
            if (!a || !b || *a == *b) {
                ++skipped;
                continue;
            }
            const bool forward = ta <= tb;
            Crossover c;
            c.at = std::min(ta, tb), c.end = std::max(ta, tb);
            const int fromTrack = forward ? *a : *b, toTrack = forward ? *b : *a;
            const double d = std::abs(offsetOf(toTrack, c.end) - offsetOf(fromTrack, c.at));
            if (!std::isfinite(d)) { // an end beyond where its track is surveyed
                ++skipped;
                continue;
            }
            // OSM draws crossovers shorter than the real turnouts (often between the switch nodes):
            // use the line's standard number and centre the crossover on the surveyed one
            c.number = cfg.num("crossoverNumber", 12.0);
            const double angle = rules::crossingAngle(c.number), R = rules::turnoutRadius(c.number, 1.435);
            const double real = track::makePath(0.0, 0.0, std::max(d, 3.0), R, angle)->length;
            c.at = 0.5 * (c.at + c.end - real);
            c.from = std::round(offsetOf(fromTrack, c.at) * 100.0) / 100.0;
            c.to = std::round(offsetOf(toTrack, c.end) * 100.0) / 100.0;
            for (int it = 0; it < 3; ++it) { // land on the target track's offset where the path really ends
                c.end = track::makePath(c.at, c.from, c.to, R, angle)->s1();
                c.to = std::round(offsetOf(toTrack, c.end) * 100.0) / 100.0;
            }
            const double landed = offsetOf(toTrack, track::makePath(c.at, c.from, c.to, R, angle)->s1());
            if (!std::isfinite(c.from) || !std::isfinite(c.to) || std::abs(c.to - c.from) < 3.0 || !std::isfinite(landed) || std::abs(landed - c.to) > 0.1) {
                ++skipped;
                continue;
            }
            const std::string na = w.nodes.empty() ? std::string() : switchName(forward ? w.nodes.front() : w.nodes.back());
            const std::string nb = w.nodes.empty() ? std::string() : switchName(forward ? w.nodes.back() : w.nodes.front());
            c.name = !na.empty() && !nb.empty() ? na + "/" + nb : !na.empty() ? na : nb;
            crossovers.push_back(std::move(c));
        }
        std::ranges::sort(crossovers, {}, &Crossover::at);
        // two crossovers crossing each other between the same tracks: a scissors crossover
        for (std::size_t i = 0; i < crossovers.size(); ++i)
            for (std::size_t j = i + 1; j < crossovers.size() && crossovers[j].at < crossovers[i].end; ++j) {
                Crossover &x = crossovers[i], &y = crossovers[j];
                if (x.type == "crossover" && y.type == "crossover" && std::abs(x.from - y.to) < 0.5 && std::abs(x.to - y.from) < 0.5 && std::abs(x.at - y.at) < 15.0) {
                    x.type = "scissors", y.type = "drop";
                }
            }
        std::erase_if(crossovers, [](const Crossover& c) { return c.type == "drop"; });
        // turnouts overlapping one another would share switch blades: keep the first
        std::vector<Crossover> kept;
        for (const Crossover& c : crossovers) {
            // each end takes its switch (toe to heel, about 30 m) on its own track; a ladder of
            // crossovers sharing a track is fine as long as those stretches don't overlap
            auto ends = [](const Crossover& x) {
                std::vector<std::tuple<double, double, double>> e{{x.from, x.at, x.at + 30.0}, {x.to, x.end - 30.0, x.end}};
                if (x.type == "scissors") e.push_back({x.to, x.at, x.at + 30.0}), e.push_back({x.from, x.end - 30.0, x.end});
                return e;
            };
            const bool clash = std::ranges::any_of(kept, [&](const Crossover& k) {
                for (const auto& [o1, a1, b1] : ends(k))
                    for (const auto& [o2, a2, b2] : ends(c))
                        if (std::abs(o1 - o2) < 0.5 && a1 < b2 + 5.0 && a2 < b1 + 5.0) return true;
                return false;
            });
            if (clash) ++skipped;
            else kept.push_back(c);
        }
        crossovers = std::move(kept);
        phx::log::info("crossovers: {} from OSM ({} skipped: not between two surveyed tracks, or overlapping)", crossovers.size(), skipped);
    }

    // ---- every OSM platform beside a surveyed track (the stations' own reference platforms aside)
    struct Platform {
        double from, to, track, width;
        int side;
        std::string station;
    };
    std::vector<Platform> platforms;
    {
        std::set<long long> own; // drawn by the stopping stations already
        for (std::size_t i = 0; i < stations.size(); ++i)
            if (!stations[i].pass)
                for (const long long id : idsOf(cfg["stations"][i]["platforms"])) own.insert(id);
        for (const auto& [i, ids] : layoutOwn)
            if (i < stations.size() && !stations[i].pass) own.insert(ids.begin(), ids.end());
        for (const auto& [id, w] : *osm) {
            const auto r = w.tags.find("railway"), pt = w.tags.find("public_transport");
            if (!((r != w.tags.end() && r->second == "platform") || (pt != w.tags.end() && pt->second == "platform"))) continue;
            std::vector<Poly::Hit> hits;
            for (std::size_t i = 0; i < w.lat.size(); ++i) hits.push_back(ref->nearest(project(w.lat[i], w.lon[i])));
            double lo = kInf, hi = -kInf, far = 0.0;
            for (const auto& h : hits) lo = std::min(lo, h.s - s0), hi = std::max(hi, h.s - s0), far = std::max(far, h.dist);
            if (far > 160.0 || hi < 0.0 || lo > length || hi - lo < 20.0) continue;
            for (int t = -1; t < int(others.size()); ++t) {
                if (t < 0 && own.count(id)) continue;
                double edge = kInf, wide = 0.0;
                int right = 0, left = 0;
                for (const auto& h : hits) {
                    const double o = offsetOf(t, h.s - s0);
                    if (!std::isfinite(o)) continue;
                    const double rel = h.lateral - o;
                    edge = std::min(edge, std::abs(rel)), wide = std::max(wide, std::abs(rel));
                    (rel > 0.0 ? right : left)++;
                }
                const int n = right + left;
                if (n == 0 || edge > 3.5 || std::max(right, left) < 0.8 * n) continue; // not along this track
                const double mid = 0.5 * (lo + hi);
                if (!std::isfinite(offsetOf(t, mid))) continue;
                std::string name;
                double best = 800.0;
                for (const Station& st : stations)
                    if (std::abs(0.5 * (st.lo + st.hi) - s0 - mid) < best) best = std::abs(0.5 * (st.lo + st.hi) - s0 - mid), name = st.name;
                platforms.push_back({std::max(lo, 0.0), std::min(hi, length), std::round(offsetOf(t, mid) * 100.0) / 100.0,
                                     std::clamp(std::round((wide - edge) * 10.0) / 10.0, 2.0, 12.0), right > left ? 1 : -1, name});
            }
        }
        std::ranges::sort(platforms, {}, &Platform::from);
        phx::log::info("platforms: {} beside the other tracks (and the stations passed)", platforms.size());
    }

    // ---- elevation: DEM ground height along the reference → rail height with grades
    const int zoom = int(cfg["dem"].num("zoom", 14.0));
    const double demWidth = cfg["dem"].num("width", 800.0);
    std::vector<terrain::TileId> tiles;
    {
        std::set<std::pair<int, int>> seen;
        for (double s = s0 - 100.0; s <= s1 + 100.0; s += 100.0) {
            double la, lo;
            ref->latLon(s, la, lo);
            const terrain::TileId c = terrain::TileId::of({la, lo}, zoom);
            for (int dx = -1; dx <= 1; ++dx)
                for (int dy = -1; dy <= 1; ++dy)
                    if (seen.insert({c.x + dx, c.y + dy}).second) tiles.push_back({c.x + dx, c.y + dy});
        }
    }
    const terrain::DemSource source("https://s3.amazonaws.com/elevation-tiles-prod/terrarium/{z}/{x}/{y}.png", zoom, dir);
    const auto fetched = source.fetchMissing(tiles);
    terrain::DEM dem(zoom, tiles);
    std::size_t loadedTiles = 0;
    for (const terrain::TileId& t : tiles) loadedTiles += dem.load(t, source.file(t));
    phx::log::info("DEM: {} of {} tiles loaded (zoom {}), {} downloaded, {} failed", loadedTiles, tiles.size(), zoom, fetched.fetched, fetched.failed);
    if (loadedTiles == 0) return phx::log::error("no DEM tile could be read (is curl installed and the network reachable?)"), 1;
    std::vector<double> ground(std::size_t(steps), 0.0);
    for (int i = 0; i < steps; ++i) {
        double la, lo;
        ref->latLon(s0 + i * 25.0, la, lo);
        const auto hgt = dem.height({la, lo});
        ground[std::size_t(i)] = hgt ? *hgt : (i > 0 ? ground[std::size_t(i) - 1] : 0.0);
    }
    std::vector<double> rail = meanFilter(medianFilter(ground, 20), 10); // the rail ignores local bumps: ~1 km median, ~500 m mean
    // the rail is level along every platform (the design rules allow 2 permille there): flat over the
    // platform and 100 m beyond, blended back into the ground profile over the next 600 m
    for (const Station& st : stations) {
        const double a = st.lo - s0 - 100.0, b = st.hi - s0 + 100.0;
        double level = 0.0;
        int count = 0;
        for (int i = 0; i < steps; ++i)
            if (i * 25.0 >= st.lo - s0 && i * 25.0 <= st.hi - s0) level += rail[std::size_t(i)], ++count;
        if (count == 0) continue;
        level /= count;
        for (int i = 0; i < steps; ++i) {
            const double t = i * 25.0, d = t < a ? a - t : t > b ? t - b : 0.0;
            const double w = d <= 0.0 ? 1.0 : d < 600.0 ? 0.5 * (1.0 + std::cos(kPi * d / 600.0)) : 0.0;
            rail[std::size_t(i)] = rail[std::size_t(i)] * (1.0 - w) + level * w;
        }
    }
    // grades: piecewise-linear fit of the rail height (min 300 m, at most the line's limit)
    struct Grade {
        double at = 0.0, permille = 0.0;
    };
    std::vector<Grade> grades;
    double z0 = rail.front();
    struct FitPiece {
        int first, second;
        double slope, intercept; // height = intercept + slope · sample index
    };
    std::vector<FitPiece> fitted;
    {
        const int n = steps, kMin = 12;
        std::vector<double> px(std::size_t(n) + 1), pxx(px), py(px), pxy(px), pyy(px);
        for (int i = 0; i < n; ++i) {
            const double x = i, y = rail[std::size_t(i)];
            px[std::size_t(i) + 1] = px[std::size_t(i)] + x, pxx[std::size_t(i) + 1] = pxx[std::size_t(i)] + x * x, py[std::size_t(i) + 1] = py[std::size_t(i)] + y;
            pxy[std::size_t(i) + 1] = pxy[std::size_t(i)] + x * y, pyy[std::size_t(i) + 1] = pyy[std::size_t(i)] + y * y;
        }
        auto line = [&](int i, int e, double& slope, double& a) {
            const double c = e - i, sx = px[std::size_t(e)] - px[std::size_t(i)], sy = py[std::size_t(e)] - py[std::size_t(i)];
            const double sxx = pxx[std::size_t(e)] - pxx[std::size_t(i)], sxy = pxy[std::size_t(e)] - pxy[std::size_t(i)], syy = pyy[std::size_t(e)] - pyy[std::size_t(i)];
            const double den = c * sxx - sx * sx;
            slope = den > 1e-9 ? (c * sxy - sx * sy) / den : 0.0;
            a = (sy - slope * sx) / c;
            return std::max(0.0, syy - a * sy - slope * sxy);
        };
        // a grade never runs through a platform: the fit is cut at both ends of every platform window
        std::vector<int> cuts;
        for (const Station& st : stations) {
            cuts.push_back(int(std::floor((st.lo - s0 - 100.0) / 25.0)));
            cuts.push_back(int(std::ceil((st.hi - s0 + 100.0) / 25.0)));
        }
        auto crosses = [&](int i, int e) { return std::ranges::any_of(cuts, [&](int c) { return i < c && c < e; }); };
        std::vector<double> best(std::size_t(n) + 1, kInf);
        std::vector<int> from(std::size_t(n) + 1, -1);
        best[0] = 0.0;
        for (int e = 1; e <= n; ++e)
            for (int i = 0; i < e; ++i) {
                if (best[std::size_t(i)] == kInf) continue;
                const bool forced = std::ranges::find(cuts, i) != cuts.end() || std::ranges::find(cuts, e) != cuts.end();
                if (crosses(i, e) || (e - i < kMin && !forced && e != n && i != 0)) continue;
                double sl, a;
                const double permille = sl / 25.0 * 1000.0;
                // m² of residual · weight + a penalty per grade change + a preference for gentle grades
                const double cost = best[std::size_t(i)] + line(i, e, sl, a) * 0.05 + 1.0 + 0.004 * permille * permille * (e - i);
                if (cost < best[std::size_t(e)]) best[std::size_t(e)] = cost, from[std::size_t(e)] = i;
            }
        std::vector<std::pair<int, int>> pieces;
        for (int e = n; e > 0; e = from[std::size_t(e)]) pieces.emplace_back(from[std::size_t(e)], e);
        std::ranges::reverse(pieces);
        const double limit = 10.0; // ‰: well inside the 15 permille of KR C-14020 3.7 at 120 km/h
        // each grade aims at the fitted line's height at its end from where the grades so far
        // have got to: rounding (0.1 permille), the limit and merged grades are made up for on the
        // next piece instead of adding up over the line (they once put Seoul 38 m in the air)
        double sl0, a0;
        line(pieces.front().first, pieces.front().second, sl0, a0);
        z0 = a0;
        double z = z0, current = 0.0;
        for (std::size_t k = 0; k < pieces.size(); ++k) {
            double sl, a;
            line(pieces[k].first, pieces[k].second, sl, a);
            fitted.push_back({pieces[k].first, pieces[k].second, sl, a});
            const double length = (pieces[k].second - pieces[k].first) * 25.0, target = a + sl * pieces[k].second;
            const double permille = std::clamp(std::round((target - z) / length * 10000.0) / 10.0, -limit, limit);
            if (grades.empty() || std::abs(current - permille) >= 0.5) grades.push_back({k == 0 ? 0.0 : pieces[k].first * 25.0, permille}), current = permille;
            z += current / 1000.0 * length;
        }
    }
    // a vertical curve never overlaps a transition curve (KR C-14020 4.2): move the change of grade
    // beyond the transition (the vertical curve is the radius 0.35·V² times the change)
    {
        const double speed = cfg.num("lineSpeed", 120.0);
        const double rv = std::clamp(0.35 * speed * speed, 3000.0, 25000.0);
        for (std::size_t k = 1; k < grades.size(); ++k) {
            const double lv = rv * std::abs(grades[k].permille - grades[k - 1].permille) / 1000.0;
            for (const CurveEntry& c : fit.curves) {
                const double a = c.at, b = c.at + c.transition;
                if (c.transition > 0.0 && grades[k].at + 0.5 * lv > a && grades[k].at - 0.5 * lv < b) {
                    const double next = std::ceil((b + 0.5 * lv + 5.0) / 25.0) * 25.0;
                    if (k + 1 >= grades.size() || next + 100.0 < grades[k + 1].at) grades[k].at = next;
                }
            }
        }
    }
    // every grade aimed again, after the changes of grade were moved, at the fitted height where
    // it ends, from where the grades before it got to (no bias adds up along the line)
    {
        auto fitAt = [&](double t) {
            const double x = t / 25.0;
            for (const FitPiece& f : fitted)
                if (x <= f.second || &f == &fitted.back()) return f.intercept + f.slope * x;
            return z0;
        };
        const double limit = 10.0, total = (steps - 1) * 25.0;
        double z = z0;
        for (std::size_t k = 0; k < grades.size(); ++k) {
            const double a = grades[k].at, b = k + 1 < grades.size() ? grades[k + 1].at : total;
            if (b - a < 1.0) continue;
            grades[k].permille = std::clamp(std::round((fitAt(b) - z) / (b - a) * 10000.0) / 10.0, -limit, limit);
            z += grades[k].permille / 1000.0 * (b - a);
        }
    }
    auto railHeight = [&](double t) { // the route's own height: the grades integrated from the start
        double z = z0;
        for (std::size_t k = 0; k < grades.size(); ++k) {
            const double a = grades[k].at, b = k + 1 < grades.size() ? grades[k + 1].at : kInf;
            if (t <= a) break;
            z += grades[k].permille / 1000.0 * (std::min(t, b) - a);
        }
        return z;
    };
    if (std::getenv("OTS_SURVEY_DEBUG"))
        for (int i = 0; i < steps; i += 40) phx::log::info("profile {:.0f} ground {:.1f} smooth {:.1f} rail {:.1f}", i * 25.0, ground[std::size_t(i)], rail[std::size_t(i)], railHeight(i * 25.0));
    double rmsHeight = 0.0;
    for (int i = 0; i < steps; ++i) rmsHeight += std::pow(railHeight(i * 25.0) - rail[std::size_t(i)], 2) / steps;
    phx::log::info("elevation: ground {:.1f}..{:.1f} m; {} grades, the fit differs from the smoothed DEM by {:.2f} m rms", *std::ranges::min_element(ground),
                   *std::ranges::max_element(ground), grades.size(), std::sqrt(rmsHeight));

    // ---- speed limits (OSM maxspeed of the reference ways) and bridges
    std::vector<std::pair<double, double>> limits; // (track position, km/h)
    std::vector<std::pair<double, double>> bridges;
    for (const long long id : idsOf(cfg["reference"]["ways"])) {
        const Way& w = osm->at(id);
        const Poly::Hit a = ref->nearest(project(w.lat.front(), w.lon.front())), b = ref->nearest(project(w.lat.back(), w.lon.back()));
        const double lo = std::min(a.s, b.s) - s0, hi = std::max(a.s, b.s) - s0;
        if (hi < 0.0 || lo > length) continue;
        if (const auto it = w.tags.find("maxspeed"); it != w.tags.end()) limits.emplace_back(std::max(lo, 0.0), std::atof(it->second.c_str()));
        if (const auto it = w.tags.find("bridge"); it != w.tags.end() && it->second != "no") bridges.emplace_back(std::max(lo, 0.0), std::min(hi, length));
    }
    std::ranges::sort(limits);
    std::ranges::sort(bridges);
    // A bridge zone leaves the ground alone (no cut, no fill, no flat formation), so the terrain
    // may cover the track beside it or step at the ends of the zone. The terrain module already
    // finds the real viaducts by itself (rail more than `bridgeHeight` = 12 m above the ground):
    // zones are only worth writing where the ground lies at least `bridgeClearance` m below the rail.
    // The default is that same 12 m, i.e. no OSM bridge becomes a zone unless it is really a viaduct.
    const double bridgeClearance = cfg["dem"].num("bridgeClearance", 12.0);
    {
        std::vector<std::pair<double, double>> kept;
        for (const auto& [a, b] : bridges) {
            double from = -1.0;
            double worst = -kInf;
            for (double t = std::floor(a / 25.0) * 25.0; t <= b + 25.0; t += 25.0) {
                const std::size_t i = std::min<std::size_t>(std::size_t(std::max(0.0, t) / 25.0), std::size_t(steps) - 1);
                const double clearance = railHeight(t) - ground[i]; // how far the ground lies below the rail
                const bool clear = clearance >= bridgeClearance && t >= a - 1e-6 && t <= b + 1e-6;
                if (clear && from < 0.0) from = t;
                if (!clear && from >= 0.0) {
                    if (t - from >= 50.0) kept.emplace_back(from, t);
                    from = -1.0;
                }
                if (t >= a && t <= b) worst = std::max(worst, -clearance);
            }
            if (from >= 0.0 && b - from >= 50.0) kept.emplace_back(from, b);
            phx::log::info("bridge {:.0f}..{:.0f} m: the ground reaches {:+.1f} m from the rail at its highest", a, b, worst);
        }
        bridges = kept;
    }
    std::vector<std::pair<double, double>> mergedBridges;
    for (const auto& b : bridges) {
        if (!mergedBridges.empty() && b.first - mergedBridges.back().second < 10.0) mergedBridges.back().second = std::max(mergedBridges.back().second, b.second);
        else mergedBridges.push_back(b);
    }

    // ---- write the route
    const std::string base = cfg.str("output", "survey");
    const double lineSpeed = cfg.num("lineSpeed", 120.0);
    std::string out;
    auto line = [&](const std::string& s) { out += s + "\n"; };
    line("// " + cfg.str("name") + ": ots_survey가 survey.json과 OSM·DEM 자료로 만든 파일입니다 (docs/survey.md). 직접 고치지 말고 설정을 고쳐 다시 만드세요.");
    line("// 선로 중심선·승강장: © OpenStreetMap contributors (ODbL), 표고: Terrain Tiles. 시각표는 합성입니다.");
    line("{");
    line(std::format("  \"name\": \"{}\",", cfg.str("name")));
    line(std::format("  \"length\": {:.0f},", length));
    line(std::format("  \"startTime\": \"{}\",", cfg["timetable"].str("start", "09:00:00")));
    line(std::format("  \"designSpeed\": {:.0f},", lineSpeed));
    line("  \"trackBed\": \"ballast\",");
    line("");
    line("  // 평면 선형: 직선·원곡선·완화곡선(transition). radius 양수 = 오른쪽. 캔트·슬랙은 설계기준으로 정합니다");
    line("  \"curves\": [");
    for (std::size_t i = 0; i < fit.curves.size(); ++i) {
        const CurveEntry& c = fit.curves[i];
        line(std::format("    {{ \"at\": {}, \"radius\": {:.0f}, \"transition\": {:.0f} }}{}", num(c.at, 1), c.radius, c.transition, i + 1 < fit.curves.size() ? "," : ""));
    }
    line("  ],");
    line("  // 종단 선형: DEM 지반고를 평활화해 맞춘 근사 구배(‰). 실제 종단면도가 아닙니다");
    line("  \"grades\": [");
    for (std::size_t i = 0; i < grades.size(); ++i) line(std::format("    {{ \"at\": {:.0f}, \"permille\": {} }}{}", grades[i].at, num(grades[i].permille, 1), i + 1 < grades.size() ? "," : ""));
    line("  ],");
    line("  \"speedLimits\": [");
    {
        std::vector<std::pair<double, double>> sl;
        sl.emplace_back(0.0, lineSpeed);
        for (const auto& l : limits)
            if (l.second > 0.0 && l.second != sl.back().second) sl.emplace_back(l.first, l.second);
        for (std::size_t i = 0; i < sl.size(); ++i) line(std::format("    {{ \"at\": {:.0f}, \"kmh\": {:.0f} }}{}", sl[i].first, sl[i].second, i + 1 < sl.size() ? "," : ""));
    }
    line("  ],");
    line("  // 나머지 선로: 기준선 옆 거리(m, + 오른쪽)를 25 m 간격으로 측량해 단순화한 값");
    line("  \"tracks\": [");
    std::vector<std::size_t> written;
    for (std::size_t k = 0; k < others.size(); ++k)
        if (!profiles[k].empty()) written.push_back(k);
    for (const std::size_t k : written) {
        std::string pts;
        double lo = kInf, hi = -kInf;
        for (std::size_t i = 0; i < profiles[k].size(); ++i) {
            pts += std::format("{}[{},{}]", i ? "," : "", num(profiles[k][i].first, 1), num(profiles[k][i].second, 2));
            lo = std::min(lo, profiles[k][i].second), hi = std::max(hi, profiles[k][i].second);
        }
        line(std::format("    {{ \"name\": \"{}\", \"profile\": [{}] }}{}", others[k].first, pts, k != written.back() ? "," : ""));
        phx::log::info("track '{}': {} profile points, offset {:.1f}..{:.1f} m", others[k].first, profiles[k].size(), lo, hi);
    }
    line("  ],");
    line("  // 건넘선: OSM service=crossover way를 측량 선로 사이의 분기기로 바꾼 것 (번수는 길이로 추정)");
    line("  \"turnouts\": [");
    for (const Branch& b : branches)
        line(std::format("    {{ \"at\": {}, \"type\": \"single\", \"from\": {}, \"to\": {}, \"number\": {:g}{}, \"name\": \"{}\" }}{}", num(b.at, 1), num(b.from, 2), num(b.to, 2), b.number,
                         b.trailing ? ", \"direction\": \"trailing\"" : "", b.name + (b.trailing ? " 합류" : " 분기"), crossovers.empty() && &b == &branches.back() ? "" : ","));
    for (std::size_t i = 0; i < crossovers.size(); ++i) {
        const auto& c = crossovers[i];
        line(std::format("    {{ \"at\": {}, \"type\": \"{}\", \"from\": {}, \"to\": {}, \"number\": {:g}{} }}{}", num(c.at, 1), c.type, num(c.from, 2), num(c.to, 2), c.number,
                         c.name.empty() ? std::string() : std::format(", \"name\": \"{}\"", c.name), i + 1 < crossovers.size() ? "," : ""));
    }
    line("  ],");
    line("  // 정차역: 승강장 측량값(at = 열차 앞이 서는 자리 = 승강장 북단 − 10 m). 시각표는 합성");
    line("  \"stations\": [");
    {
        const double avg = cfg["timetable"].num("averageKmh", 72.0) / 3.6, dwell = cfg["timetable"].num("dwellSeconds", 30.0);
        double clockNow = parseClock(cfg["timetable"].str("start", "09:00:00")).value_or(32400.0), prevAt = 0.0;
        bool started = false; // the first stop departs, the others arrive and depart
        for (std::size_t i = 0; i < stations.size(); ++i) {
            const Station& st = stations[i];
            if (st.pass) {
                const double at = std::round(st.hi - s0);
                line(std::format("    {{ \"name\": \"{}\", \"at\": {:.0f}, \"pass\": true, \"platformLength\": 0 }}{}", st.name, at, i + 1 < stations.size() ? "," : ""));
                continue;
            }
            const double at = std::round(st.hi - s0 - (st.bare ? 0.0 : 10.0));
            if (!st.stop) {
                line(std::format("    {{ \"name\": \"{}\", \"at\": {:.0f}, \"pass\": true, \"platform\": \"{}\", \"platformLength\": {:.0f}, \"platformWidth\": {:.1f} }}{}", st.name, at,
                                 st.side < 0 ? "left" : "right", std::round(st.hi - st.lo), std::round((st.far - st.edge) * 10.0) / 10.0, i + 1 < stations.size() ? "," : ""));
                continue;
            }
            std::string timing;
            if (!started) {
                started = true;
                clockNow += dwell;
                timing = std::format(", \"departure\": \"{}\"", clock(clockNow));
            } else {
                clockNow += (at - prevAt) / avg + 20.0; // run + braking
                timing = std::format(", \"arrival\": \"{}\"", clock(clockNow));
                if (!st.terminal) timing += std::format(", \"departure\": \"{}\"", clock(clockNow + dwell)), clockNow += dwell;
            }
            prevAt = at;
            line(std::format("    {{ \"name\": \"{}\", \"at\": {:.0f}, \"platform\": \"{}\", \"platformLength\": {:.0f}, \"platformWidth\": {:.1f}{}{} }}{}", st.name, at,
                             st.bare ? "none" : st.side < 0 ? "left" : "right", std::round(st.hi - st.lo), std::round((st.far - st.edge) * 10.0) / 10.0, timing, st.terminal ? ", \"terminal\": true" : "",
                             i + 1 < stations.size() ? "," : ""));
        }
    }
    line("  ],");
    line("  // 다른 선로 옆 승강장 (OSM 승강장을 가장 가까운 측량 선로에 붙인 것). 정차하지 않고 그리기만 합니다");
    line("  \"platforms\": [");
    for (std::size_t i = 0; i < platforms.size(); ++i) {
        const Platform& p = platforms[i];
        line(std::format("    {{ \"from\": {:.0f}, \"to\": {:.0f}, \"track\": {}, \"side\": \"{}\", \"width\": {:.1f}{} }}{}", p.from, p.to, num(p.track, 2),
                         p.side < 0 ? "left" : "right", p.width, p.station.empty() ? std::string() : std::format(", \"station\": \"{}\"", p.station),
                         i + 1 < platforms.size() ? "," : ""));
    }
    line("  ],");
    line("  \"signals\": { \"spacing\": 800, \"side\": \"left\" },");
    line("  \"safety\": [ { \"at\": 0, \"system\": \"ats\" } ]");
    line("}");
    {
        std::ofstream f(dir / (base + ".route.json"));
        f << out;
    }

    // ---- terrain: anchors every 500 m, the survey position and the route's rail height
    std::string terr;
    terr += "// ots_survey가 만든 지형 설정 (docs/terrain.md). 기준점은 기준선 500 m마다의 실제 위치와 레일 표고입니다.\n{\n  \"anchors\": [\n";
    std::vector<double> anchorAt;
    for (double t = 0.0; t <= length + 1e-6; t += 500.0) anchorAt.push_back(t);
    if (length - anchorAt.back() > 1.0) anchorAt.push_back(length); // and the route's end: what lies past the last 500 m stays on the map
    for (std::size_t i = 0; i < anchorAt.size(); ++i) {
        const double t = anchorAt[i];
        double la, lo;
        const double surveyAt = s0 + t;
        if (surveyAt < 0.0 || surveyAt > ref->total()) {
            // Station margins can extend past the surveyed polyline. Clamping
            // both anchors to its end compresses or collapses the terrain.
            V2 end, tangent;
            ref->at(surveyAt, end, tangent);
            const auto geo = unproject(end + tangent * (surveyAt - std::clamp(surveyAt, 0.0, ref->total())));
            la = geo.first, lo = geo.second;
        } else {
            ref->latLon(surveyAt, la, lo);
        }
        terr += std::format("    {{ \"track\": {:.0f}, \"lat\": {:.6f}, \"lon\": {:.6f}, \"elevation\": {:.1f} }}{}\n", t, la, lo, railHeight(t), i + 1 < anchorAt.size() ? "," : "");
    }
    terr += std::format("  ],\n  \"zoom\": {},\n  \"width\": {:.0f}", zoom, demWidth);
    const int buildingCount = writeBuildings(cfg, dir, base, [&](double la, double lo) { return ref->nearest(project(la, lo)).dist; });
    if (buildingCount < 0) return 1;
    if (buildingCount > 0) terr += std::format(",\n  \"buildings\": \"{}.buildings.json\"", base);
    if (!mergedBridges.empty()) {
        terr += ",\n  \"zones\": [\n";
        for (std::size_t i = 0; i < mergedBridges.size(); ++i)
            terr += std::format("    {{ \"from\": {:.0f}, \"to\": {:.0f}, \"type\": \"bridge\" }}{}\n", mergedBridges[i].first, mergedBridges[i].second, i + 1 < mergedBridges.size() ? "," : "");
        terr += "  ]";
    }
    terr += "\n}\n";
    if (!layoutOsm.empty()) {
        std::ofstream f(dir / (base + ".platforms.osm.json"));
        f << "{\"generator\":\"ots_survey (station layouts, docs/survey.md)\",\"elements\":[" << layoutOsm << "\n]}\n";
    }
    {
        std::ofstream f(dir / (base + ".terrain.json"));
        f << terr;
    }
    phx::log::info("wrote {}.route.json and {}.terrain.json ({} bridges)", base, base, mergedBridges.size());
    return 0;
}
