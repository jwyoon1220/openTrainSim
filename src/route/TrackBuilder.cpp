#include "route/TrackBuilder.hpp"

#include "bve/Route.hpp"
#include "route/BallastTexture.hpp"
#include "route/ExternalAssets.hpp"
#include "route/MeshMaker.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <functional>

namespace ots::track {

// ---------------------------------------------------------------- block keys / registry

double Catenary::zig(double s) const {
    const double n = std::floor(s / span), phase = s / span - n;
    return ((long long)n % 2 == 0 ? 1.0 : -1.0) * stagger * (1.0 - 2.0 * phase);
}

std::string BlockSpec::key(bool withCatenary) const {
    bool local = fittings.empty();
    for (const Strand& s : strands) local = local && !s.path && s.s0 <= start && s.s1 >= start + length;
    std::string k = std::format("trk{}v{:.3f}_{:.7f}_{:.5f}_{:.4f}_{:.4f}_{:.4f}_{:.4f}_{:.7f}_{:.7f}_{:.4f}_{:d}", kBlockMeshVersion, length, this->k, pitch, cant0,
                                cant1, slack0, slack1, k0, k1, gauge, ground);
    for (const Strand& s : strands) k += std::format("_{:.3f}", s.offset);
    for (const RailGap& g : gaps) k += std::format("|gap{:.3f},{},{:.3f},{:.3f}", g.offset, g.side, g.s0, g.s1);
    for (const auto& [a, b] : noSleepers) k += std::format("|nosl{:.3f},{:.3f}", a, b);
    if (withCatenary && catenary.on)
        k += std::format("|ocs{:.2f},{:.2f},{:.1f},{:.2f},{:.1f}", catenary.height, catenary.system, catenary.span, catenary.stagger,
                         std::fmod(start, 2.0 * catenary.span)); // the zigzag repeats every two spans
    if (!local) { // turnouts, track ends: this block only
        k += std::format("@{:.3f}", start);
        for (const Strand& s : strands) k += std::format("|{:.3f},{:.3f},{:x}", s.s0, s.s1, s.path ? s.path->contentHash() : 0);
        for (const Fitting& f : fittings)
            k += std::format("|fit{},{:.3f},{:.3f},{:.3f},{:.0f},{:.0f},{:x},{:d}", int(f.kind), f.s, f.main, f.x, f.side, f.dir, f.path ? f.path->contentHash() : 0, f.movable);
    }
    return k;
}

ObjectId Registry::get(const BlockSpec& spec) {
    const std::string key = spec.key();
    if (auto it = ids_.find(key); it != ids_.end()) return it->second;
    auto shared = std::make_shared<const BlockSpec>(spec);
    const ObjectId full = lib_.addProcedural(key, [shared] { return buildBlock(*shared, Detail::Full); });
    // stones and the mid LOD carry no wires: shared by every catenary phase
    const std::string bare = spec.key(false);
    auto [it, added] = shared_.try_emplace(bare);
    if (added)
        it->second = {lib_.addProcedural(bare + "-stones", [shared] { return buildBlock(*shared, Detail::Stones); }),
                      lib_.addProcedural(bare + "-lod1", [shared] { return buildBlock(*shared, Detail::Simple); })};
    const auto [stones, simple] = it->second;
    lib_[full].detail = stones;
    lib_[full].detailDistance = kBallastDetailDistance;
    lib_[full].lod = simple;
    lib_[full].lodDistance = kTrackLODDistance;
    ids_.emplace(key, full);
    return full;
}

// ---------------------------------------------------------------- block mesh

namespace {

// KS 60 kg rail cross-section (right half, x from the rail centre line, y from the rail top), metres.
constexpr std::array<glm::vec2, 14> kRailHalfProfile{{
    {0.0f, 0.0f}, {0.020f, -0.001f}, {0.029f, -0.005f}, {0.0325f, -0.013f}, {0.0335f, -0.037f}, {0.031f, -0.047f},
    {0.010f, -0.053f}, {0.0085f, -0.062f}, {0.0085f, -0.128f}, {0.012f, -0.140f}, {0.058f, -0.158f},
    {0.0725f, -0.162f}, {0.0725f, -0.174f}, {0.0f, -0.174f},
}};
// The closed outline, clockwise seen from behind (+z): top centre → right → bottom → left.
std::vector<glm::vec2> railRing(bool detailed) {
    if (!detailed) return {{-0.0325f, 0.0f}, {0.0325f, 0.0f}, {0.0325f, -0.05f}, {0.0725f, -0.174f}, {-0.0725f, -0.174f}, {-0.0325f, -0.05f}};
    std::vector<glm::vec2> ring(kRailHalfProfile.begin(), kRailHalfProfile.end());
    for (int i = int(kRailHalfProfile.size()) - 2; i >= 1; --i) ring.push_back({-kRailHalfProfile[std::size_t(i)].x, kRailHalfProfile[std::size_t(i)].y});
    return ring;
}

constexpr f32 kRailBase = -0.174f, kPad = 0.008f;
constexpr f32 kSleeperTop = kRailBase - kPad, kSleeperH = 0.20f;
constexpr f32 kBedTop = kSleeperTop - 0.05f;   // ballast surface in the cribs: just under the sleeper tops
constexpr f32 kRailCentre = 0.0325f;            // gauge face → rail centre line
constexpr double kRailSpan = 1.5;               // rail centre distance used for cant (m)
constexpr double kSleeperPitch = 0.6, kSleeperFirst = 0.3;
constexpr double kClusterGap = 3.2;
constexpr double kBallastPhotoTile = 2.5;      // metres one repeat of the photographed stone covers (4–6 cm stones)             // tracks closer than this share long sleepers (turnouts)

struct Frame {
    glm::dvec3 c, side, fwd;
    [[nodiscard]] glm::vec3 at(double x, double y, double z = 0.0) const { return glm::vec3(c + side * x + glm::dvec3(0.0, y, 0.0) + fwd * z); }
};

class BlockBuilder {
public:
    BlockBuilder(const BlockSpec& b, Detail detail) : b_(b), detail_(detail) {
        const bool tight = !b.fittings.empty() || b.cant0 != b.cant1 || b.slack0 != b.slack1 ||
                           std::ranges::any_of(b.strands, [&](const Strand& s) { return s.connecting() || s.s0 > b.start || s.s1 < b.start + b.length; });
        double step = b.length;
        if (std::ranges::any_of(b.strands, [](const Strand& s) { return s.path && !s.connecting(); })) step = std::min(step, 5.0); // surveyed offsets
        if (std::abs(b.k) > 1e-9) step = std::min(step, std::sqrt(0.04 / std::abs(b.k))); // chord sagitta ≤ 5 mm
        if (tight) step = std::min(step, 1.0);
        const int n = std::max(1, int(std::ceil(b.length / step)));
        for (int i = 0; i <= n; ++i) samples_.push_back(b.length * i / n);
        const bool withGround = b.ground;
        shoulder_ = withGround ? 1.75 : 1.55, toe_ = withGround ? 3.3 : 2.4, toeY_ = withGround ? -0.80 : -0.55;
    }

    StaticMesh build() {
        if (detail_ == Detail::Stones) {
            stones();
        } else {
            bed();
            if (detail_ == Detail::Full) sleepers();
            for (const Strand& s : b_.strands) rails(s);
            if (detail_ == Detail::Full) fittings(), wires();
        }
        return m_.take();
    }

private:
    const BlockSpec& b_;
    Detail detail_;
    MeshMaker m_;
    std::vector<double> samples_;
    double shoulder_ = 1.75, toe_ = 3.3, toeY_ = -0.8;

    [[nodiscard]] double t(double d) const { return std::clamp(d / b_.length, 0.0, 1.0); }
    [[nodiscard]] double kAt(double d) const { return b_.k0 + (b_.k1 - b_.k0) * t(d); }
    [[nodiscard]] double cantAt(double d) const { return b_.cant0 + (b_.cant1 - b_.cant0) * t(d); }
    [[nodiscard]] double slackAt(double d) const { return b_.slack0 + (b_.slack1 - b_.slack0) * t(d); }

    [[nodiscard]] Frame frame(double d) const {
        const double u = d / std::sqrt(1.0 + b_.pitch * b_.pitch), th = b_.k * u;
        Frame f;
        const double x = std::abs(b_.k) > 1e-12 ? (1.0 - std::cos(th)) / b_.k : 0.0;
        const double z = std::abs(b_.k) > 1e-12 ? std::sin(th) / b_.k : u;
        f.c = {x, u * b_.pitch, z};
        f.side = {std::cos(th), 0.0, -std::sin(th)};
        f.fwd = {std::sin(th), 0.0, std::cos(th)};
        return f;
    }

    // Centre line of a strand at d (block-local), with curve spacing widening for parallel tracks.
    [[nodiscard]] double offset(const Strand& s, double d) const {
        if (s.path) return s.path->offsetAt(b_.start + d);
        if (s.offset == 0.0) return 0.0;
        const double k = kAt(d);
        if (std::abs(k) < 1e-9) return s.offset;
        return s.offset + (s.offset > 0.0 ? 1.0 : -1.0) * curveSpacingWidening(1.0 / k, cantAt(d), slackAt(d), (s.offset > 0.0) == (k > 0.0));
    }
    [[nodiscard]] bool active(const Strand& s, double d) const { return s.covers(b_.start + d); }
    // Cant: the track rolls about its centre line, the outer rail rises.
    [[nodiscard]] double lift(const Strand& s, double x, double xc, double d) const { return s.connecting() ? 0.0 : -(x - xc) * cantAt(d) / kRailSpan; }

    // Lateral extent of all tracks at d (false: none).
    bool extent(double d, double& lo, double& hi) const {
        lo = 1e9, hi = -1e9;
        for (const Strand& s : b_.strands)
            if (active(s, d)) {
                const double o = offset(s, d);
                lo = std::min(lo, o), hi = std::max(hi, o);
            }
        return lo <= hi;
    }

    // Groups of tracks standing together (a gap above kClusterApart starts a new group, e.g.
    // the platform tracks of a big station): the lateral extent of each, left to right.
    static constexpr double kClusterApart = 12.0;
    [[nodiscard]] std::vector<std::pair<double, double>> clusters(double d) const {
        std::vector<double> o;
        for (const Strand& s : b_.strands)
            if (active(s, d)) o.push_back(offset(s, d));
        std::ranges::sort(o);
        std::vector<std::pair<double, double>> out;
        for (const double v : o) {
            if (out.empty() || v - out.back().second > kClusterApart) out.emplace_back(v, v);
            else out.back().second = v;
        }
        return out;
    }

    // Sweeps a cross-section (traversed left to right over its top) between two sample positions.
    void sweep(SubMesh& part, const Frame& f0, const Frame& f1, std::initializer_list<glm::dvec2> a, std::initializer_list<glm::dvec2> c) {
        auto i = a.begin(), j = c.begin();
        for (; i + 1 != a.end(); ++i, ++j) m_.quad(part, f0.at(i->x, i->y), f1.at(j->x, j->y), f1.at((j + 1)->x, (j + 1)->y), f0.at((i + 1)->x, (i + 1)->y));
    }

    // Quads of the ballast bed between two cross-sections (same point count), its texture laid by
    // lateral and along-track metres (`tile` m a repeat).
    void sweepBallast(SubMesh& part, const Frame& f0, const Frame& f1, double d0, double d1, const std::vector<glm::dvec2>& a, const std::vector<glm::dvec2>& c,
                      double tile) {
        const f32 v0 = f32((b_.start + d0) / tile), v1 = f32((b_.start + d1) / tile);
        // u across: the distance along the profile from its first point (slopes keep their scale)
        auto across = [&](const std::vector<glm::dvec2>& prof) {
            std::vector<f32> u(prof.size(), 0.0f);
            double s = 0.0;
            for (std::size_t k = 1; k < prof.size(); ++k) s += glm::length(prof[k] - prof[k - 1]), u[k] = f32(s / tile);
            return u;
        };
        const std::vector<f32> ua = across(a), uc = across(c);
        for (std::size_t i = 0; i + 1 < a.size(); ++i) {
            const glm::vec3 p0 = f0.at(a[i].x, a[i].y), p1 = f1.at(c[i].x, c[i].y), p2 = f1.at(c[i + 1].x, c[i + 1].y), p3 = f0.at(a[i + 1].x, a[i + 1].y);
            const glm::vec3 cr = glm::cross(p1 - p0, p3 - p0);
            if (!(glm::length(cr) > 1e-12f)) continue;
            const glm::vec3 n = glm::normalize(cr);
            const u32 base = u32(part.vertices.size());
            part.vertices.push_back({p0, n, {ua[i], v0}});
            part.vertices.push_back({p1, n, {uc[i], v1}});
            part.vertices.push_back({p2, n, {uc[i + 1], v1}});
            part.vertices.push_back({p3, n, {ua[i + 1], v0}});
            part.indices.insert(part.indices.end(), {base, base + 1, base + 2, base, base + 2, base + 3});
        }
    }

    // The bed's surface height `out` m beyond the edge of its crest: the crest's edge rounds off,
    // the slope steepens to about the stones' angle of repose (≈ 35°) and spreads out again at
    // the toe into the ground (a smoothstep: level at both ends), as tamped ballast lies — no
    // sharp break at the shoulder or the foot.
    [[nodiscard]] double bedY(double out, double crest = kBedTop) const {
        const double t = std::clamp(out / (toe_ - shoulder_), 0.0, 1.0), s = t * t * (3.0 - 2.0 * t);
        return crest + (toeY_ - crest) * s;
    }
    // The crest's height at x: a canted track rolls its sleepers about its own centre line, and the
    // tamped bed under them rolls with it (else the low side's sleepers and rail foot sink into the
    // stones). Where several tracks stand together each one's bed follows its own roll (rolling
    // the group about its middle buried the high side's track), blended between them; a turnout's
    // connecting track does not roll, so the bed under it stays level.
    [[nodiscard]] double crestY(double x, double d) const {
        // under a track (to its sleepers' ends) its own roll; between two tracks a smooth blend from
        // one's sleeper end to the other's (no ridge where the nearer track changes)
        constexpr double kReach = 1.3; // half a sleeper
        struct At {
            double o;
            const Strand* s;
        };
        std::vector<At> at;
        for (const Strand& st : b_.strands)
            if (active(st, d)) at.push_back({offset(st, d), &st});
        if (at.empty()) return kBedTop;
        std::ranges::sort(at, {}, &At::o);
        auto h = [&](const At& a, double px) { return kBedTop + lift(*a.s, px, a.o, d); };
        if (x <= at.front().o + kReach) return h(at.front(), x);
        if (x >= at.back().o - kReach) return h(at.back(), x);
        for (std::size_t i = 0; i + 1 < at.size(); ++i) {
            const At &l = at[i], &r = at[i + 1];
            if (x > r.o + kReach) continue;
            if (x <= l.o + kReach) return h(l, x);
            if (x >= r.o - kReach) return h(r, x);
            const double x0 = l.o + kReach, x1 = r.o - kReach;
            const double t = std::clamp((x - x0) / std::max(x1 - x0, 1e-6), 0.0, 1.0), sm = t * t * (3.0 - 2.0 * t);
            return h(l, x0) + (h(r, x1) - h(l, x0)) * sm;
        }
        return h(at.back(), x);
    }
    // Crest points across a group's bed: as many at both ends of a sweep (`n`), about 0.5 m apart.
    [[nodiscard]] static int crestPoints(double lo0, double hi0, double lo1, double hi1, double shoulder) {
        return 2 + int(std::ceil((std::max(hi0 - lo0, hi1 - lo1) + 2.0 * shoulder) / 0.5));
    }
    static constexpr int kSlopeSteps = 6;
    // The cross-section of one group's bed from its lateral extent: left toe → crest → right toe.
    [[nodiscard]] std::vector<glm::dvec2> bedProfile(double lo, double hi, double d, int crest) const {
        std::vector<glm::dvec2> p;
        const double xl = lo - shoulder_, xr = hi + shoulder_;
        const double yl = crestY(xl, d), yr = crestY(xr, d);
        for (int i = kSlopeSteps; i >= 1; --i) {
            const double out = (toe_ - shoulder_) * i / kSlopeSteps;
            p.push_back({xl - out, bedY(out, yl)});
        }
        for (int i = 0; i < crest; ++i) { // the crest, under every track's own roll
            const double x = xl + (xr - xl) * i / (crest - 1);
            p.push_back({x, crestY(x, d)});
        }
        for (int i = 1; i <= kSlopeSteps; ++i) {
            const double out = (toe_ - shoulder_) * i / kSlopeSteps;
            p.push_back({hi + shoulder_ + out, bedY(out, yr)});
        }
        return p;
    }

    void bed() {
        // crushed granite (route/BallastTexture): textured, normal-mapped, rough
        // (the photographed stone of tools/FetchAssets.sh when it is there, else the generated one)
        SubMesh& bedPart = m_.part(rgb(255, 255, 255, 254)); // (its own part: no other part is this colour)
        const assets::TextureSet* photo = assets::texture("Rocks006", kBallastPhotoTile, 0.8);
        const double tile = photo ? photo->tile : kBallastTile;
        if (bedPart.material.texture.empty()) {
            if (photo) {
                bedPart.material.texture = photo->albedo, bedPart.material.normalTexture = photo->normal, bedPart.material.ormTexture = photo->orm;
            } else {
                const BallastTextures& t = BallastTextures::ensure();
                bedPart.material.texture = t.albedo, bedPart.material.normalTexture = t.normal, bedPart.material.ormTexture = t.orm;
            }
            bedPart.material.wrap = WrapMode::Repeat, bedPart.material.roughness = 0.9f;
        }
        SubMesh& ground = m_.part(rgb(96, 120, 70));
        for (std::size_t i = 0; i + 1 < samples_.size(); ++i) {
            auto c0 = clusters(samples_[i]), c1 = clusters(samples_[i + 1]);
            if (c0.empty() || c1.empty()) continue;
            if (c0.size() != c1.size()) { // groups merge or split between the samples: one bed across
                c0 = {{c0.front().first, c0.back().second}};
                c1 = {{c1.front().first, c1.back().second}};
            }
            const Frame f0 = frame(samples_[i]), f1 = frame(samples_[i + 1]);
            const double ty = toeY_;
            for (std::size_t k = 0; k < c0.size(); ++k) {
                const int n = crestPoints(c0[k].first, c0[k].second, c1[k].first, c1[k].second, shoulder_);
                sweepBallast(bedPart, f0, f1, samples_[i], samples_[i + 1], bedProfile(c0[k].first, c0[k].second, samples_[i], n),
                             bedProfile(c1[k].first, c1[k].second, samples_[i + 1], n), tile);
            }
            if (!b_.ground) continue;
            // ground to the horizon (and between the groups); blocks overlap by 1 m to hide seams
            const Frame g0 = i == 0 ? frame(-1.0) : f0, g1 = i + 2 == samples_.size() ? frame(b_.length + 1.0) : f1;
            sweep(ground, g0, g1, {{c0.front().first - toe_ - 3000.0, ty - 0.01}, {c0.front().first - toe_, ty}},
                  {{c1.front().first - toe_ - 3000.0, ty - 0.01}, {c1.front().first - toe_, ty}});
            sweep(ground, g0, g1, {{c0.back().second + toe_, ty}, {c0.back().second + toe_ + 3000.0, ty - 0.01}},
                  {{c1.back().second + toe_, ty}, {c1.back().second + toe_ + 3000.0, ty - 0.01}});
            for (std::size_t k = 0; k + 1 < c0.size(); ++k)
                sweep(ground, g0, g1, {{c0[k].second + toe_, ty}, {c0[k + 1].first - toe_, ty}}, {{c1[k].second + toe_, ty}, {c1[k + 1].first - toe_, ty}});
        }
    }

    // Both rails of a strand, swept along the samples where it exists.
    void rails(const Strand& s) {
        std::vector<double> ds;
        for (double d : samples_)
            if (active(s, d)) ds.push_back(d);
        const double a = std::max(0.0, s.s0 - b_.start), e = std::min(b_.length, s.s1 - b_.start);
        if (a > 0.0 && a < b_.length) ds.insert(ds.begin(), a);
        if (e > 0.0 && e < b_.length) ds.push_back(e);
        // cut exactly where a switch blade ends, so the fixed rail meets the blade's heel
        auto cut = [&](double sAbs) {
            const double d = sAbs - b_.start;
            if (d > a && d < e) ds.push_back(d);
        };
        if (s.connecting()) cut(s.path->s0 + s.path->bladeStart), cut(s.path->s1() - s.path->bladeEnd);
        for (const BlockSpec::RailGap& g : b_.gaps) cut(g.s0), cut(g.s1);
        std::ranges::sort(ds);
        ds.erase(std::unique(ds.begin(), ds.end(), [](double x, double y) { return y - x < 1e-4; }), ds.end());
        if (ds.size() < 2) return;
        const bool detailed = detail_ == Detail::Full;
        const std::vector<glm::vec2> ring = railRing(detailed);
        SubMesh& head = m_.part(rgb(196, 198, 202));
        SubMesh& sideP = m_.part(rgb(138, 92, 62)); // the head's sides: rust, a little worn
        SubMesh& rust = m_.part(rgb(104, 60, 38));  // web and foot: rust
        const double half = 0.5 * b_.gauge + kRailCentre;
        for (const int lr : {-1, 1}) {
            // gauge widening: the inner rail of a curve moves inwards
            auto railX = [&](double d) {
                const double o = offset(s, d), k = kAt(d);
                double x = o + lr * half;
                if (!s.connecting() && ((lr > 0 && k > 0.0) || (lr < 0 && k < 0.0))) x += lr * slackAt(d);
                return std::pair{x, o};
            };
            for (std::size_t i = 0; i + 1 < ds.size(); ++i) {
                // the curved switch blade near a toe is an animated part (switch objects)
                const double mid = b_.start + 0.5 * (ds[i] + ds[i + 1]);
                if (s.connecting()) {
                    const double sg = s.path->to > s.path->from ? 1.0 : -1.0;
                    if ((lr == -sg && mid - s.path->s0 < s.path->bladeStart) || (lr == sg && s.path->s1() - mid < s.path->bladeEnd)) continue;
                } else if (std::ranges::any_of(b_.gaps, [&](const BlockSpec::RailGap& g) {
                               return g.side == lr && std::abs(g.offset - s.offset) < 1e-3 && mid > g.s0 && mid < g.s1;
                           })) {
                    continue;
                }
                const Frame f0 = frame(ds[i]), f1 = frame(ds[i + 1]);
                const auto [x0, o0] = railX(ds[i]);
                const auto [x1, o1] = railX(ds[i + 1]);
                for (std::size_t r = 0; r < ring.size(); ++r) {
                    const glm::vec2 p = ring[r], q = ring[(r + 1) % ring.size()];
                    const bool top = p.y > -0.006f && q.y > -0.006f;
                    SubMesh& part = top ? head : (p.y > -0.05f && q.y > -0.05f) ? sideP : rust;
                    auto at = [&](const Frame& f, double x, double o, double d, glm::vec2 c) { return f.at(x + c.x, c.y + lift(s, x + c.x, o, d)); };
                    m_.quad(part, at(f0, x0, o0, ds[i], p), at(f1, x1, o1, ds[i + 1], p), at(f1, x1, o1, ds[i + 1], q), at(f0, x0, o0, ds[i], q));
                }
            }
        }
    }

    // An oriented box in the frame at d: x / y / z ranges in the frame's axes, y lifted by `lift`.
    void obox(SubMesh& part, const Frame& f, double x0, double x1, double y0, double y1, double z0, double z1, auto&& liftFn) {
        auto P = [&](double x, double y, double z) { return f.at(x, y + liftFn(x), z); };
        m_.box8(part, {{P(x0, y0, z0), P(x1, y0, z0), P(x1, y1, z0), P(x0, y1, z0), P(x0, y0, z1), P(x1, y0, z1), P(x1, y1, z1), P(x0, y1, z1)}});
    }

    // A Pandrol e-clip seen from the side of the track: a loop of 20 mm spring steel rising out of
    // its shoulder (`xs`), arching over and pressing down on the rail foot's toe (`xt`), with a
    // tail along the track. `sg`: the side of the rail it stands on (−1 left, +1 right).
    void eClip(SubMesh& part, const Frame& f, double xs, double xt, double sg, auto&& liftFn) {
        constexpr int kArc = 8, kRound = 5;
        constexpr double r = 0.010;
        const double y0 = kSleeperTop + 0.03, top = kRailBase + 0.075;
        // the centre line: up from the shoulder, over the top, down onto the toe (the loop's arch),
        // then back under along the track: two legs at z = ±0.022 joined by the arch
        std::vector<glm::dvec3> line;
        for (int i = 0; i <= kArc; ++i) {
            const double a = 3.14159265 * i / kArc; // 0 at the shoulder … π at the toe
            const double x = xs + (xt - xs) * 0.5 * (1.0 - std::cos(a));
            const double y = y0 + (top - y0) * std::sin(a) + (kRailBase + 0.012 - y0) * (0.5 * (1.0 - std::cos(a))) * (1.0 - std::sin(a));
            line.push_back({x, y, -0.022 + 0.044 * double(i) / kArc});
        }
        line.push_back({xs, y0 - 0.005, 0.03}); // the tail, back into the shoulder
        for (std::size_t i = 0; i + 1 < line.size(); ++i) {
            const glm::dvec3 a = line[i], b = line[i + 1];
            const glm::dvec3 t = glm::normalize(b - a);
            glm::dvec3 u = glm::normalize(glm::cross(t, glm::dvec3(0.0, 0.0, 1.0) * sg + glm::dvec3(1e-4)));
            const glm::dvec3 v = glm::cross(t, u);
            auto at = [&](const glm::dvec3& c, int k) {
                const double ang = 6.2831853 * k / kRound;
                const glm::dvec3 q = c + (u * std::cos(ang) + v * std::sin(ang)) * r;
                return f.at(q.x, q.y + liftFn(q.x), q.z);
            };
            for (int k = 0; k < kRound; ++k) m_.quad(part, at(a, k), at(b, k), at(b, k + 1), at(a, k + 1));
        }
    }

    void sleepers() {
        SubMesh& concrete = m_.part(rgb(176, 173, 165));
        SubMesh& pad = m_.part(rgb(30, 30, 32));
        SubMesh& shoulderP = m_.part(rgb(120, 118, 112));
        SubMesh& clip = m_.part(rgb(112, 58, 36)); // spring steel, rusted (Pandrol e-clips, as on KS concrete sleepers)
        const double half = 0.5 * b_.gauge + kRailCentre;
        const double first = std::ceil((b_.start - kSleeperFirst) / kSleeperPitch) * kSleeperPitch + kSleeperFirst;
        for (double s = first; s < b_.start + b_.length; s += kSleeperPitch) {
            const double d = s - b_.start;
            if (std::ranges::any_of(b_.noSleepers, [&](const auto& r) { return d >= r.first && d <= r.second; })) continue;
            struct Track {
                double o;
                const Strand* s;
            };
            std::vector<Track> at;
            for (const Strand& st : b_.strands)
                if (active(st, d)) at.push_back({offset(st, d), &st});
            if (at.empty()) continue;
            std::ranges::sort(at, {}, &Track::o);
            const Frame f = frame(d);
            for (std::size_t i = 0; i < at.size();) {
                std::size_t j = i + 1;
                while (j < at.size() && at[j].o - at[j - 1].o < kClusterGap) ++j;
                const bool single = j == i + 1 && !at[i].s->connecting();
                if (single) { // KS concrete sleeper: trapezoidal section, waisted between the rails
                    const Strand& st = *at[i].s;
                    const double o = at[i].o;
                    const double xs[4] = {o - 1.25, o - 0.35, o + 0.35, o + 1.25};
                    const double topY[4] = {kSleeperTop, kSleeperTop - 0.03, kSleeperTop - 0.03, kSleeperTop};
                    const double bot[4] = {0.14, 0.12, 0.12, 0.14}, topW = 0.085, yb = kSleeperTop - kSleeperH;
                    auto P = [&](double x, double y, double z) { return f.at(x, y + lift(st, x, o, d), z); };
                    for (int k = 0; k < 3; ++k) {
                        const glm::vec3 t0l = P(xs[k], topY[k], -topW), t0r = P(xs[k], topY[k], topW);
                        const glm::vec3 t1l = P(xs[k + 1], topY[k + 1], -topW), t1r = P(xs[k + 1], topY[k + 1], topW);
                        const glm::vec3 b0l = P(xs[k], yb, -bot[k]), b0r = P(xs[k], yb, bot[k]);
                        const glm::vec3 b1l = P(xs[k + 1], yb, -bot[k + 1]), b1r = P(xs[k + 1], yb, bot[k + 1]);
                        m_.quad(concrete, t0l, t0r, t1r, t1l);
                        m_.quad(concrete, b0l, t0l, t1l, b1l);
                        m_.quad(concrete, t0r, b0r, b1r, t1r);
                        if (k == 0) m_.quad(concrete, b0l, b0r, t0r, t0l);
                        if (k == 2) m_.quad(concrete, b1r, b1l, t1l, t1r);
                    }
                } else { // turnout bearer: one long sleeper under every track of the cluster
                    obox(concrete, f, at[i].o - 1.3, at[j - 1].o + 1.3, kSleeperTop - kSleeperH, kSleeperTop, -0.13, 0.13, [](double) { return 0.0; });
                }
                // fastenings: pad, two shoulders and two clips per rail
                for (std::size_t k = i; k < j; ++k) {
                    const Strand& st = *at[k].s;
                    const double o = at[k].o;
                    auto L = [&](double x) { return lift(st, x, o, d); };
                    for (const int lr : {-1, 1}) {
                        const double rx = o + lr * half;
                        obox(pad, f, rx - 0.09, rx + 0.09, kSleeperTop, kRailBase, -0.09, 0.09, L);
                        for (const double sg : {-1.0, 1.0}) {
                            const double x = rx + sg * 0.12;
                            obox(shoulderP, f, x - 0.022, x + 0.022, kSleeperTop, kSleeperTop + 0.045, -0.04, 0.04, L);
                            eClip(clip, f, x, rx + sg * 0.062, sg, L);
                        }
                    }
                }
                i = j;
            }
        }
    }

    void fittings() {
        SubMesh& steel = m_.part(rgb(150, 148, 144));
        SubMesh& dark = m_.part(rgb(60, 62, 66));
        SubMesh& yellow = m_.part(rgb(200, 170, 40));
        const double half = 0.5 * b_.gauge;
        auto none = [](double) { return 0.0; };
        for (const Fitting& ft : b_.fittings) {
            const double d = ft.s - b_.start;
            const Frame f = frame(d);
            const double sd = ft.side, dir = ft.dir;
            if (ft.kind == Fitting::Kind::Switch) {
                // point machine beside the toe, drive rod across to the switch rails
                const double mx = ft.main - sd * (half + 0.95);
                obox(dark, f, mx - 0.3, mx + 0.3, kBedTop, kBedTop + 0.35, dir * 0.4 - 0.6, dir * 0.4 + 0.6, none);
                obox(yellow, f, mx - 0.31, mx + 0.31, kBedTop + 0.35, kBedTop + 0.37, dir * 0.4 - 0.2, dir * 0.4 + 0.2, none);
                obox(steel, f, std::min(mx, ft.main + sd * half) - 0.02, std::max(mx, ft.main + sd * half) + 0.02, kRailBase + 0.01, kRailBase + 0.05,
                     dir * 0.4 - 0.02, dir * 0.4 + 0.02, none);
            } else {
                // cast crossing nose between the crossing rails (a movable nose is animated), check rails opposite
                if (!ft.movable) obox(steel, f, ft.x - 0.11, ft.x + 0.11, kRailBase, -0.006, std::min(-dir * 0.5, dir * 3.5), std::max(-dir * 0.5, dir * 3.5), none);
                const double z0 = std::min(dir * -1.5, dir * 4.5), z1 = std::max(dir * -1.5, dir * 4.5);
                const double g1 = ft.main - sd * (half - 0.075);
                obox(steel, f, g1 - 0.03, g1 + 0.03, kRailBase + 0.01, -0.02, z0, z1, none);
                if (ft.path) {
                    const double g2 = ft.path->offsetAt(ft.s + dir * 1.5) + sd * (half - 0.075);
                    obox(steel, f, g2 - 0.03, g2 + 0.03, kRailBase + 0.01, -0.02, z0, z1, none);
                }
            }
        }
    }

    // Contact wire (zigzag) and messenger (sagging between masts) over every track, droppers
    // every 5 m.
    void wires() {
        const Catenary& c = b_.catenary;
        if (!c.on) return;
        SubMesh& contact = m_.part(rgb(150, 105, 62));
        SubMesh& messenger = m_.part(rgb(92, 92, 95));
        auto messengerY = [&](double s) {
            const double phase = s / c.span - std::floor(s / c.span), q = 2.0 * phase - 1.0;
            return c.height + c.system * (0.3 + 0.7 * q * q);
        };
        auto wireSeg = [&](SubMesh& part, const Frame& f0, const Frame& f1, double x0, double y0, double x1, double y1, double r) {
            const glm::dvec2 ring[4] = {{-r, r}, {r, r}, {r, -r}, {-r, -r}};
            for (int k = 0; k < 4; ++k) {
                const glm::dvec2 p = ring[k], q = ring[(k + 1) % 4];
                m_.quad(part, f0.at(x0 + p.x, y0 + p.y), f1.at(x1 + p.x, y1 + p.y), f1.at(x1 + q.x, y1 + q.y), f0.at(x0 + q.x, y0 + q.y));
            }
        };
        for (const Strand& st : b_.strands) {
            const double a = std::max(0.0, st.s0 - b_.start), e = std::min(b_.length, st.s1 - b_.start);
            if (e - a < 0.1) continue;
            const int n = std::max(1, int(std::ceil((e - a) / 2.5)));
            for (int i = 0; i < n; ++i) {
                const double d0 = a + (e - a) * i / n, d1 = a + (e - a) * (i + 1) / n;
                const Frame f0 = frame(d0), f1 = frame(d1);
                const double x0 = offset(st, d0) + c.zig(b_.start + d0), x1 = offset(st, d1) + c.zig(b_.start + d1);
                wireSeg(contact, f0, f1, x0, c.height, x1, c.height, 0.012);
                wireSeg(messenger, f0, f1, x0, messengerY(b_.start + d0), x1, messengerY(b_.start + d1), 0.01);
            }
            const double first = std::ceil((b_.start + a) / 5.0) * 5.0;
            for (double s = first; s < b_.start + e; s += 5.0) {
                const double ph = s / c.span - std::floor(s / c.span);
                if (ph < 0.04 || ph > 0.96) continue; // no dropper at the mast
                const Frame f = frame(s - b_.start);
                const double x = offset(st, s - b_.start) + c.zig(s);
                m_.rod(messenger, f.at(x, c.height), f.at(x, messengerY(s)), 0.006f, 4);
            }
        }
    }

    // Loose ballast stones on the bed (near detail, no shadow): angular chips of crushed granite,
    // flat-shaded (every face its own normal), packed on the crest between and beside the
    // sleepers, thinner on the slopes. The textured bed (route/BallastTexture) shows between them.
    void stones() {
        const std::array<u32, 6> colors{rgb(122, 122, 121), rgb(104, 105, 107), rgb(138, 136, 131), rgb(92, 92, 94), rgb(120, 113, 104), rgb(150, 148, 143)};
        std::array<SubMesh*, 6> parts{};
        for (std::size_t k = 0; k < parts.size(); ++k) parts[k] = &m_.part(colors[k]);
        Rng rng{0x5EEDBA11A57ull ^ std::hash<std::string>{}(b_.key())};
        constexpr double kCrest = 90.0, kSlope = 25.0; // stones per m² (over the textured bed)
        double weightSum = 0.0;
        for (std::size_t i = 0; i + 1 < samples_.size(); ++i)
            for (const auto& [lo, hi] : clusters(0.5 * (samples_[i] + samples_[i + 1])))
                weightSum += ((hi - lo + 2.0 * shoulder_) * kCrest + 2.0 * (toe_ - shoulder_) * kSlope) * (samples_[i + 1] - samples_[i]);
        const int count = int(weightSum);
        for (int n = 0; n < count; ++n) {
            const double d = rng.range(0.0f, f32(b_.length));
            const auto groups = clusters(d);
            if (groups.empty()) continue;
            // a group, then crest or slope by their stone counts
            double total = 0.0;
            for (const auto& [a, e] : groups) total += (e - a + 2.0 * shoulder_) * kCrest + 2.0 * (toe_ - shoulder_) * kSlope;
            double pick = rng.uni() * total, lo = groups.front().first, hi = groups.front().second;
            for (const auto& [a, e] : groups) {
                const double w = (e - a + 2.0 * shoulder_) * kCrest + 2.0 * (toe_ - shoulder_) * kSlope;
                if (pick < w) {
                    lo = a, hi = e;
                    break;
                }
                pick -= w;
            }
            const double crestW = (hi - lo + 2.0 * shoulder_) * kCrest, slopeW = 2.0 * (toe_ - shoulder_) * kSlope;
            double x;
            if (rng.uni() * (crestW + slopeW) < crestW) x = rng.range(f32(lo - shoulder_), f32(hi + shoulder_));
            else {
                const double o = rng.range(f32(shoulder_), f32(toe_));
                x = rng.uni() < 0.5 ? lo - o : hi + o;
            }
            const f32 r = rng.range(0.018f, 0.04f);
            const double edge = std::clamp(x, lo - shoulder_, hi + shoulder_); // (the crest's edge a slope stone is below)
            double y = bedY(std::max({0.0, lo - shoulder_ - x, x - hi - shoulder_}), crestY(edge, d));
            y += r * rng.range(-0.1f, 0.45f);
            // not inside a sleeper
            if (x > lo - 1.3 && x < hi + 1.3) {
                const double ds = std::fmod(b_.start + d - kSleeperFirst + 6000.0, kSleeperPitch);
                if (std::min(ds, kSleeperPitch - ds) < 0.13 + r) continue;
            }
            const Frame f = frame(d);
            SubMesh& p = *parts[rng.next() % parts.size()];
            const f32 yaw = rng.range(0.0f, 6.2831853f), cy = std::cos(yaw), sy = std::sin(yaw);
            // an irregular octahedron: six corners pushed about, flattened a little, sharp edges
            glm::vec3 v[6] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
            const glm::vec3 stretch(rng.range(0.8f, 1.35f), rng.range(0.5f, 0.8f), rng.range(0.8f, 1.35f));
            for (glm::vec3& q : v) {
                q = q * stretch * r * rng.range(0.75f, 1.2f);
                q += glm::vec3(rng.range(-0.35f, 0.35f), rng.range(-0.2f, 0.2f), rng.range(-0.35f, 0.35f)) * r;
                q = f.at(x + q.x * cy - q.z * sy, y + q.y, q.x * sy + q.z * cy);
            }
            // six shared corners (a bed holds tens of thousands of stones: 6 vertices each, not 24),
            // their normals pushed about so the faces read as broken planes, not a smooth pebble
            const glm::vec3 centre = (v[0] + v[1] + v[2] + v[3] + v[4] + v[5]) / 6.0f;
            const u32 base = u32(p.vertices.size());
            for (const glm::vec3& q : v) {
                glm::vec3 nrm = q - centre;
                nrm = glm::length(nrm) > 1e-9f ? glm::normalize(nrm) : glm::vec3(0, 1, 0);
                nrm = glm::normalize(nrm + glm::vec3(rng.range(-0.6f, 0.6f), rng.range(0.0f, 0.5f), rng.range(-0.6f, 0.6f)));
                p.vertices.push_back({q, nrm, glm::vec2(0.0f)});
            }
            for (const u32 t : {0u, 2u, 4u, 4u, 2u, 1u, 1u, 2u, 5u, 5u, 2u, 0u, 4u, 3u, 0u, 1u, 3u, 4u, 5u, 3u, 1u, 0u, 3u, 5u}) p.indices.push_back(base + t);
        }
    }
};

} // namespace

StaticMesh buildBlock(const BlockSpec& spec, Detail detail) { return BlockBuilder(spec, detail).build(); }

// ---------------------------------------------------------------- switch blades

namespace {

constexpr double kBladeInset = 0.068; // closed: the blade centre lies this far inside the stock rail's gauge face

// One blade (curved: follows the diverging rail; straight: follows the through rail) at throw t,
// its vertices relative to `origin` (frame of the toe).
void addBlade(MeshMaker& m, const Fitting& f, double gauge, bool curvedBlade, double t, double throwGap, glm::vec3 origin) {
    const double L = f.dir > 0 ? f.path->bladeStart : f.path->bladeEnd;
    const double h = 0.5 * gauge + kRailCentre, sd = f.side;
    const std::vector<glm::vec2> ring = railRing(false);
    SubMesh& head = m.part(rgb(196, 198, 202));
    SubMesh& sideP = m.part(rgb(122, 104, 92));
    SubMesh& rust = m.part(rgb(88, 62, 46));
    // centre line x(u) at u = d / L (0 toe, 1 heel)
    auto x = [&](double u) {
        if (curvedBlade) { // follows the diverging rail; open (throw 0) it stands clear of its stock rail
            const double rail = f.path->offsetAt(f.s + f.dir * u * L) - f.main - sd * h;
            return rail + sd * (1.0 - u) * (kBladeInset + throwGap * (1.0 - t));
        }
        return sd * h - sd * (1.0 - u) * (kBladeInset + throwGap * t);
    };
    constexpr int kSteps = 16;
    for (int i = 0; i < kSteps; ++i) {
        const double u0 = double(i) / kSteps, u1 = double(i + 1) / kSteps;
        // planed down at the toe: narrow and low, the full rail at the heel
        auto P = [&](double u, glm::vec2 c) {
            const double w = 0.35 + 0.65 * u, hgt = 0.8 + 0.2 * u;
            return glm::vec3(f32(x(u) + c.x * w), f32(c.y * hgt), f32(f.dir * u * L)) - origin;
        };
        for (std::size_t r = 0; r < ring.size(); ++r) {
            const glm::vec2 p = ring[r], q = ring[(r + 1) % ring.size()];
            SubMesh& part = (p.y > -0.006f && q.y > -0.006f) ? head : (p.y > -0.05f && q.y > -0.05f) ? sideP : rust;
            if (f.dir > 0) m.quad(part, P(u0, p), P(u1, p), P(u1, q), P(u0, q));
            else m.quad(part, P(u0, q), P(u1, q), P(u1, p), P(u0, p)); // mirrored along z: keep the faces outward
        }
    }
}

// Heel of a blade (centre of the rail head there) in the frame of the toe.
glm::vec3 bladeHeel(const Fitting& f, double gauge, bool curvedBlade) {
    const double L = f.dir > 0 ? f.path->bladeStart : f.path->bladeEnd;
    const double h = 0.5 * gauge + kRailCentre;
    const double x = curvedBlade ? f.path->offsetAt(f.s + f.dir * L) - f.main - f.side * h : f.side * h;
    return {f32(x), 0.0f, f32(f.dir * L)};
}

} // namespace

StaticMesh buildSwitchBlades(const Fitting& f, double gauge, double t, double throwGap) {
    MeshMaker m;
    addBlade(m, f, gauge, true, t, throwGap, glm::vec3(0.0f));
    addBlade(m, f, gauge, false, t, throwGap, glm::vec3(0.0f));
    return m.take();
}

SwitchBlade buildSwitchBlade(const Fitting& f, double gauge, bool curvedBlade, double throwGap) {
    SwitchBlade out;
    out.pivot = bladeHeel(f, gauge, curvedBlade);
    MeshMaker m;
    addBlade(m, f, gauge, curvedBlade, curvedBlade ? 1.0 : 0.0, throwGap, out.pivot); // the closed pose, about the heel
    out.mesh = m.take();
    // opening swings the toe `throwGap` sideways: the toe lies −dir·L from the heel along z, and a
    // turn φ about y moves a point at z by z·φ along x. The curved blade opens towards the
    // diverging side, the straight one away from it.
    const double L = f.dir > 0 ? f.path->bladeStart : f.path->bladeEnd;
    out.openAngle = (curvedBlade ? -1.0 : 1.0) * f.side * f.dir * throwGap / L;
    return out;
}

// ---------------------------------------------------------------- masts

// The tracks standing together are carried together (a mast each side, a portal from three
// tracks on); groups far apart (the platform tracks of a big station) each get their own. A mast
// keeps 2.6 m from every track's centre (its own, the others carried, the obstacles): pushed
// outward (dir −1 left, +1 right) past whatever it would stand on.
struct MastLayout {
    std::vector<std::vector<double>> groups;
    std::vector<double> clear;
    MastLayout(const std::vector<double>& offsets, const std::vector<double>& obstacles) {
        std::vector<double> sorted(offsets);
        std::ranges::sort(sorted);
        for (const double v : sorted) {
            if (groups.empty() || v - groups.back().back() > 12.0) groups.push_back({v});
            else groups.back().push_back(v);
        }
        clear = sorted;
        clear.insert(clear.end(), obstacles.begin(), obstacles.end());
    }
    [[nodiscard]] f32 clearOut(f32 x, f32 dir) const {
        for (int it = 0; it < 8; ++it) {
            bool moved = false;
            for (const double o : clear)
                if (std::abs(f32(o) - x) < 2.6f) x = f32(o) + dir * 3.0f, moved = true;
            if (!moved) break;
        }
        return x;
    }
};

std::vector<double> mastPositions(const std::vector<double>& offsets, const std::vector<double>& obstacles) {
    std::vector<double> out;
    if (offsets.empty()) return out;
    const MastLayout lay(offsets, obstacles);
    for (const auto& g : lay.groups) {
        out.push_back(lay.clearOut(f32(g.front()) - 3.0f, -1.0f));
        if (g.size() >= 2) out.push_back(lay.clearOut(f32(g.back()) + 3.0f, 1.0f));
    }
    return out;
}

namespace {

// Lattice steelwork (트러스 빔하우스 / 철주) as Korean yards and stations build it: angle-section
// chords, zigzag lacing on every face, galvanised. A member is a thin square bar.
void member(MeshMaker& m, SubMesh& p, glm::vec3 a, glm::vec3 b, f32 r) { m.rod(p, a, b, r, 4); }

// A square lattice column `w` wide centred on (x, z 0) from y0 to y1: four corner chords, a
// zigzag on each face, battens every few panels.
void latticeColumn(MeshMaker& m, SubMesh& p, f32 x, f32 y0, f32 y1, f32 w) {
    const f32 h = 0.5f * w;
    const glm::vec2 corner[4] = {{-h, -h}, {h, -h}, {h, h}, {-h, h}};
    for (const glm::vec2& c : corner) member(m, p, {x + c.x, y0, c.y}, {x + c.x, y1, c.y}, 0.035f);
    const int panels = std::max(2, int(std::round((y1 - y0) / (w * 1.1f))));
    const f32 ph = (y1 - y0) / f32(panels);
    for (int f = 0; f < 4; ++f) {
        const glm::vec2 a = corner[f], b = corner[(f + 1) % 4];
        for (int k = 0; k < panels; ++k) {
            const f32 ya = y0 + ph * f32(k), yb = ya + ph;
            const bool flip = (k + f) % 2 == 1;
            const glm::vec2 from = flip ? b : a, to = flip ? a : b;
            member(m, p, {x + from.x, ya, from.y}, {x + to.x, yb, to.y}, 0.018f);
            if (k % 3 == 0) member(m, p, {x + a.x, ya, a.y}, {x + b.x, ya, b.y}, 0.018f);
        }
        member(m, p, {x + a.x, y1, a.y}, {x + b.x, y1, b.y}, 0.022f);
    }
}

// A box-truss beam from xl to xr between y0 and y1, `d` deep: four chords, a Warren pattern on
// the faces, verticals and cross bracing on top and below every other panel.
void latticeBeam(MeshMaker& m, SubMesh& p, f32 xl, f32 xr, f32 y0, f32 y1, f32 d) {
    const f32 h = 0.5f * d;
    for (const f32 y : {y0, y1})
        for (const f32 z : {-h, h}) member(m, p, {xl, y, z}, {xr, y, z}, 0.035f);
    const int panels = std::max(2, int(std::round((xr - xl) / ((y1 - y0) * 1.2f))));
    const f32 pw = (xr - xl) / f32(panels);
    for (int k = 0; k <= panels; ++k) {
        const f32 x = xl + pw * f32(k);
        for (const f32 z : {-h, h}) member(m, p, {x, y0, z}, {x, y1, z}, 0.016f); // verticals
        if (k == panels) break;
        const f32 xn = x + pw;
        for (const f32 z : {-h, h}) member(m, p, k % 2 ? glm::vec3{x, y0, z} : glm::vec3{x, y1, z}, k % 2 ? glm::vec3{xn, y1, z} : glm::vec3{xn, y0, z}, 0.018f);
        if (k % 2 == 0)
            for (const f32 y : {y0, y1}) member(m, p, {x, y, -h}, {xn, y, h}, 0.014f); // plan bracing
    }
}

} // namespace

StaticMesh buildMast(const std::vector<double>& offsets, const Catenary& c, double s, const std::vector<double>& obstacles) {
    MeshMaker m;
    if (offsets.empty()) return m.take();
    const u32 galv = rgb(140, 144, 146), pipe = rgb(165, 168, 170), insul = rgb(120, 70, 45), concrete = rgb(165, 162, 155);
    const f32 H = f32(c.height), sys = f32(c.system), zig = f32(c.zig(s));
    const f32 top = H + sys + 1.1f;
    // H-section steel mast on a concrete foundation, flanges facing along the track
    auto mast = [&](f32 x) {
        m.box({x - 0.4f, -1.0f, -0.4f}, {x + 0.4f, -0.5f, 0.4f}, concrete);
        m.box({x - 0.125f, -0.5f, -0.012f}, {x + 0.125f, top, 0.012f}, galv);  // web
        for (const f32 z : {-0.125f, 0.113f}) m.box({x - 0.125f, -0.5f, z}, {x + 0.125f, top, z + 0.012f}, galv); // flanges
        m.box({x - 0.14f, top, -0.14f}, {x + 0.14f, top + 0.02f, 0.14f}, galv);
    };
    // swivel cantilever: inclined tube, stay tube, registration arm, insulators at the mast
    auto cantilever = [&](f32 xm, f32 xt, f32 hang) {
        const f32 sg = xt > xm ? 1.0f : -1.0f, xw = xt + zig;
        SubMesh& p = m.part(pipe);
        const glm::vec3 low{xm + sg * 0.15f, H - 0.45f, 0.0f}, up{xm + sg * 0.15f, hang, 0.0f};
        const glm::vec3 support{xw, H + sys, 0.0f};
        m.rod(m.part(insul), low, low + glm::normalize(support - low) * 0.5f, 0.055f, 10);
        m.rod(p, low + glm::normalize(support - low) * 0.5f, support + glm::vec3(sg * 0.3f, 0.06f, 0.0f), 0.03f, 8);
        m.rod(m.part(insul), up, up + glm::normalize(support - up) * 0.45f, 0.05f, 10);
        m.rod(p, up + glm::normalize(support - up) * 0.45f, support + glm::vec3(0.0f, 0.05f, 0.0f), 0.022f, 8);
        // registration arm from the cantilever tube down to the contact wire
        const glm::vec3 onTube = low + (support - low) * 0.78f;
        m.rod(p, onTube, {xw, H + 0.02f, 0.0f}, 0.014f, 6);
        m.rod(m.part(rgb(60, 60, 62)), {xw, H + sys - 0.02f, 0.0f}, {xw, H + sys + 0.06f, 0.0f}, 0.03f, 6); // messenger clamp
    };
    const MastLayout lay(offsets, obstacles);
    const auto& groups = lay.groups;
    auto clearOut = [&](f32 x, f32 dir) { return lay.clearOut(x, dir); };
    for (const std::vector<double>& g : groups) {
        const f32 xl = clearOut(f32(g.front()) - 3.0f, -1.0f), xr = clearOut(f32(g.back()) + 3.0f, 1.0f);
        if (g.size() >= 3) { // portal (빔하우스): two lattice columns and a box-truss beam, a drop over every track
            SubMesh& steel = m.part(galv);
            const f32 beamTop = top + 0.9f, beamBot = beamTop - 0.85f, colW = 0.5f;
            for (const f32 x : {xl, xr}) {
                m.box({x - 0.55f, -1.0f, -0.55f}, {x + 0.55f, -0.35f, 0.55f}, concrete); // foundation
                m.box({x - 0.32f, -0.35f, -0.32f}, {x + 0.32f, -0.3f, 0.32f}, galv);      // base plate
                latticeColumn(m, steel, x, -0.3f, beamTop, colW);
                // knee braces from the column into the beam
                const f32 in = x < 0.5f * (xl + xr) ? 1.0f : -1.0f;
                for (const f32 z : {-0.25f, 0.25f}) member(m, steel, {x + in * 0.25f, beamBot - 1.3f, z}, {x + in * 1.5f, beamBot, z}, 0.025f);
            }
            latticeBeam(m, steel, xl, xr, beamBot, beamTop, 0.6f);
            for (const double o : g) {
                const f32 x = f32(o);
                // the drop (가동브래킷 지지): an angle hanger from the beam, the cantilever's insulators on it
                member(m, steel, {x - 0.4f, beamBot, -0.05f}, {x - 0.4f, H - 0.6f, -0.05f}, 0.04f);
                member(m, steel, {x - 0.4f, beamBot, 0.05f}, {x - 0.4f, H - 0.6f, 0.05f}, 0.04f);
                cantilever(x - 0.4f, x, H + sys + 0.5f);
            }
        } else {
            mast(xl);
            cantilever(xl, f32(g.front()), H + sys + 0.6f);
            if (g.size() == 2) {
                mast(xr);
                cantilever(xr, f32(g.back()), H + sys + 0.6f);
            }
        }
    }
    return m.take();
}

// ---------------------------------------------------------------- far chunk

// ---------------------------------------------------------------- track parts outside blocks

void sweepRail(MeshMaker& m, const std::vector<glm::dvec3>& centre, const std::vector<glm::dvec2>& scale) {
    const std::vector<glm::vec2> ring = railRing(true);
    SubMesh& head = m.part(rgb(196, 198, 202));
    SubMesh& sideP = m.part(rgb(138, 92, 62));
    SubMesh& rust = m.part(rgb(104, 60, 38));
    auto at = [&](std::size_t i, glm::vec2 c) {
        const glm::dvec2 k = i < scale.size() ? scale[i] : glm::dvec2(1.0);
        return glm::vec3(f32(centre[i].x + c.x * k.x), f32(centre[i].y + c.y * k.y), f32(centre[i].z));
    };
    for (std::size_t i = 0; i + 1 < centre.size(); ++i)
        for (std::size_t r = 0; r < ring.size(); ++r) {
            const glm::vec2 p = ring[r], q = ring[(r + 1) % ring.size()];
            SubMesh& part = (p.y > -0.006f && q.y > -0.006f) ? head : (p.y > -0.05f && q.y > -0.05f) ? sideP : rust;
            m.quad(part, at(i, p), at(i + 1, p), at(i + 1, q), at(i, q));
        }
}

void railFastening(MeshMaker& m, double x, double y, double z) {
    SubMesh& pad = m.part(rgb(30, 30, 32));
    SubMesh& shoulderP = m.part(rgb(120, 118, 112));
    SubMesh& clip = m.part(rgb(112, 58, 36));
    auto box = [&](SubMesh& p, double x0, double x1, double y0, double y1, double z0, double z1) {
        m.box8(p, {{{f32(x0), f32(y + y0), f32(z + z0)}, {f32(x1), f32(y + y0), f32(z + z0)}, {f32(x1), f32(y + y1), f32(z + z0)}, {f32(x0), f32(y + y1), f32(z + z0)},
                    {f32(x0), f32(y + y0), f32(z + z1)}, {f32(x1), f32(y + y0), f32(z + z1)}, {f32(x1), f32(y + y1), f32(z + z1)}, {f32(x0), f32(y + y1), f32(z + z1)}}});
    };
    box(pad, x - 0.09, x + 0.09, kSleeperTop, kRailBase, -0.09, 0.09);
    for (const double sg : {-1.0, 1.0}) {
        const double xs = x + sg * 0.12, xt = x + sg * 0.062;
        box(shoulderP, xs - 0.022, xs + 0.022, kSleeperTop, kSleeperTop + 0.045, -0.04, 0.04);
        // the e-clip (as BlockBuilder::eClip): up from the shoulder, over, down onto the foot's toe
        constexpr int kArc = 8, kRound = 5;
        constexpr double r = 0.010;
        const double y0 = kSleeperTop + 0.03, top = kRailBase + 0.075;
        std::vector<glm::dvec3> line;
        for (int i = 0; i <= kArc; ++i) {
            const double a = 3.14159265 * i / kArc;
            const double cx = xs + (xt - xs) * 0.5 * (1.0 - std::cos(a));
            const double cy = y0 + (top - y0) * std::sin(a) + (kRailBase + 0.012 - y0) * (0.5 * (1.0 - std::cos(a))) * (1.0 - std::sin(a));
            line.push_back({cx, cy, -0.022 + 0.044 * double(i) / kArc});
        }
        line.push_back({xs, y0 - 0.005, 0.03});
        for (std::size_t i = 0; i + 1 < line.size(); ++i) {
            const glm::dvec3 a = line[i], b = line[i + 1];
            const glm::dvec3 t = glm::normalize(b - a);
            const glm::dvec3 u = glm::normalize(glm::cross(t, glm::dvec3(0.0, 0.0, 1.0) * sg + glm::dvec3(1e-4)));
            const glm::dvec3 v = glm::cross(t, u);
            auto P = [&](const glm::dvec3& c, int k) {
                const double ang = 6.2831853 * k / kRound;
                const glm::dvec3 q = c + (u * std::cos(ang) + v * std::sin(ang)) * r;
                return glm::vec3(f32(q.x), f32(y + q.y), f32(z + q.z));
            };
            for (int k = 0; k < kRound; ++k) m.quad(clip, P(a, k), P(b, k), P(b, k + 1), P(a, k + 1));
        }
    }
}

} // namespace ots::track
