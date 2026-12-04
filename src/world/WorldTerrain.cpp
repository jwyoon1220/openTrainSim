#include "world/WorldTerrain.hpp"

#include "phx/core/Log.hpp"
#include "route/AssetLibrary.hpp"
#include "terrain/Buildings.hpp"
#include "terrain/Geo.hpp"
#include "terrain/Mesh.hpp"
#include "terrain/Model.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <format>
#include <map>
#include <set>
#include <tuple>

namespace ots::world {

using rail::EdgeHandle;

namespace {
constexpr double kStep = 10.0;  // track samples
constexpr double kCell = 100.0; // sample grid
u64 cellKey(i64 x, i64 z) { return (u64(u32(i32(x))) << 32) | u64(u32(i32(z))); }
} // namespace

WorldTerrain::WorldTerrain(const WorldTrack& track, const TerrainSettings& settings) : track_(track), settings_(settings) {}
WorldTerrain::~WorldTerrain() = default;

Expected<std::unique_ptr<WorldTerrain>> WorldTerrain::create(const WorldTrack& track, ObjectLibrary& lib, const TerrainSettings& settings,
                                                             const std::filesystem::path& settingsDir, double geoidHeight) {
    const rail::RailSnapshot& s = track.snapshot;
    auto t = std::unique_ptr<WorldTerrain>(new WorldTerrain(track, settings));
    // the track, sampled
    for (u32 ei = 0; ei < s.edges.size(); ++ei) {
        const double len = s.topology.edge(EdgeHandle(ei)).length;
        const int n = std::max(1, int(std::ceil(len / kStep)));
        for (int k = 0; k <= n; ++k) {
            const glm::dvec3 p = track.engineAt({EdgeHandle(ei), len * k / n});
            t->samples_.push_back({{p.x, p.z}, p.y, s.edgePart[ei], k == n, false, EdgeHandle(ei), len * k / n});
        }
    }
    for (u32 i = 0; i < t->samples_.size(); ++i) {
        const glm::dvec2 p = t->samples_[i].plan;
        t->cells_[cellKey(i64(std::floor(p.x / kCell)), i64(std::floor(p.y / kCell)))].push_back(i);
    }
    t->stats_.samples = t->samples_.size();
    if (t->samples_.empty()) return Unexpected(std::string("no track"));
    // the DEM tiles under the railway and its width
    auto latLon = [&](glm::dvec2 plan) {
        const rail::Geodetic g = rail::toGeodetic(track.anchor.toECEF({plan.x, plan.y, 0.0}));
        return terrain::LatLon{g.lat, g.lon};
    };
    std::set<std::pair<int, int>> want;
    const double reach = settings.width + settings.tileSize;
    for (std::size_t i = 0; i < t->samples_.size(); i += 5)
        for (const glm::dvec2 d : {glm::dvec2(0, 0), glm::dvec2(reach, 0), glm::dvec2(-reach, 0), glm::dvec2(0, reach), glm::dvec2(0, -reach)}) {
            const terrain::TileId id = terrain::TileId::of(latLon(t->samples_[i].plan + d), settings.zoom);
            want.insert({id.x, id.y});
        }
    if (want.size() > 8192) return Unexpected(std::format("the railway needs {} DEM tiles at zoom {} (at most 8192): use a lower zoom", want.size(), settings.zoom));
    std::vector<terrain::TileId> tiles;
    for (const auto& [x, y] : want) tiles.push_back({x, y});
    const terrain::DemSource source(settings.dem, settings.zoom, settingsDir);
    if (source.remote()) source.fetchMissing(tiles);
    t->dem_ = std::make_unique<terrain::DEM>(settings.zoom, tiles);
    for (const terrain::TileId& id : tiles)
        if (!t->dem_->load(id, source.file(id))) ++t->stats_.demMissing;
    t->stats_.demTiles = tiles.size();
    if (t->stats_.demMissing == tiles.size()) return Unexpected(std::format("no DEM tile could be read ({} wanted, e.g. {})", tiles.size(), source.file(tiles.front()).string()));
    // the geoid's height: given, or the median of rail height − DEM height along the track
    if (std::isfinite(geoidHeight)) {
        t->geoid_ = geoidHeight;
    } else {
        std::vector<double> d;
        for (std::size_t i = 0; i < t->samples_.size(); i += 3) {
            const Sample& x = t->samples_[i];
            const terrain::LatLon ll = latLon(x.plan);
            const auto H = t->dem_->height(ll);
            if (!H) continue;
            // the rail's ellipsoidal height there: its engine point back to geodetic
            const rail::Geodetic g = rail::toGeodetic(track.anchor.toECEF(rail::engineToEnu({x.plan.x, x.railY, x.plan.y})));
            d.push_back(g.height - *H);
        }
        if (!d.empty()) {
            std::ranges::nth_element(d, d.begin() + std::ptrdiff_t(d.size() / 2));
            t->geoid_ = d[d.size() / 2];
        }
        phx::log::info("World terrain: geoid height estimated {:.1f} m (median rail − DEM)", t->geoid_);
    }
    t->partTunnels_.resize(s.parts.size());
    if (settings.tunnels) t->findTunnels(lib);
    t->findBridges(lib);
    t->partBuildings_.resize(s.parts.size());
    if (!settings.buildings.empty()) t->addBuildings(lib);
    // the tiles: owned by the partition nearest their centre, within the width of the track
    const double size = settings.tileSize;
    glm::dvec2 lo(1e18), hi(-1e18);
    for (const Sample& x : t->samples_) lo = glm::min(lo, x.plan), hi = glm::max(hi, x.plan);
    lo -= settings.width, hi += settings.width;
    t->partTiles_.resize(s.parts.size());
    t->partObjects_.resize(s.parts.size());
    const terrain::TerrainTextures tex = terrain::TerrainTextures::ensure();
    const WorldTerrain* self = t.get();
    for (i64 tz = i64(std::floor(lo.y / size)); tz <= i64(std::floor(hi.y / size)); ++tz)
        for (i64 tx = i64(std::floor(lo.x / size)); tx <= i64(std::floor(hi.x / size)); ++tx) {
            const glm::dvec2 centre((double(tx) + 0.5) * size, (double(tz) + 0.5) * size);
            const auto near = t->nearest(centre, t->candidates(centre, settings.width + size));
            if (!near || near->distance > settings.width + 0.75 * size) continue;
            const double spacing = near->distance < settings.nearDistance ? settings.nearSpacing : near->distance < settings.midDistance ? settings.midSpacing : settings.farSpacing;
            t->partTiles_[near->part].push_back({i32(tx), i32(tz), spacing});
            const std::string key = std::format("world-terrain/{:016x}/{}_{}", s.infraHash ^ std::hash<std::string>{}(settings.dem), tx, tz);
            const ObjectId id = lib.addProcedural(key, [self, tex, tx, tz, size, spacing] {
                terrain::TileSpec spec;
                spec.corner = {double(tx) * size, double(tz) * size};
                spec.size = size, spec.spacing = spacing;
                spec.origin = {spec.corner.x, 0.0, spec.corner.y};
                const glm::dvec2 centre = spec.corner + glm::dvec2(0.5 * size);
                const std::vector<u32> cand = self->candidates(centre, self->settings_.width + size);
                return terrain::buildTile([&](glm::dvec2 p) { return self->shape(p, cand); }, tex, spec);
            });
            t->partObjects_[near->part].push_back(id);
            ++t->stats_.tiles;
        }
    phx::log::info("World terrain: {} tiles, {} tunnels ({:.1f} km), {} viaducts ({:.1f} km), {} buildings in {} cells, DEM {} tiles ({} missing), {} track samples, geoid {:.1f} m", t->stats_.tiles,
                   t->stats_.tunnels, t->stats_.tunnelLength / 1000.0, t->stats_.bridges, t->stats_.bridgeLength / 1000.0, t->stats_.buildings, t->stats_.buildingCells, t->stats_.demTiles, t->stats_.demMissing, t->stats_.samples,
                   t->geoid_);
    return t;
}

// Tunnels along each edge (see the header): the cover (ground − rail) per sample, runs of deep
// cover, their linings and portals.
void WorldTerrain::findTunnels(ObjectLibrary& lib) {
    const rail::RailSnapshot& s = track_.snapshot;
    const double crown = 1.5 + settings_.tunnelRadius, portalCover = crown + 1.5;
    const auto minLen = std::size_t(std::ceil(settings_.tunnelMinLength / kStep));
    auto onPlatform = [&](const Sample& x) {
        return std::ranges::any_of(s.platforms, [&](const rail::PlatformDef& p) { return p.edge == x.edge && x.at >= p.from - 20.0 && x.at <= p.to + 20.0; });
    };
    const double width = 2.0 * settings_.tunnelRadius, wall = 1.5;
    const ObjectId portal = assets::tunnelPortalObject(lib, width, wall);
    for (std::size_t first = 0; first < samples_.size();) {
        std::size_t end = first; // this edge's samples: [first, end]
        while (end < samples_.size() && !samples_[end].last) ++end;
        const std::size_t n = std::min(end, samples_.size() - 1) - first + 1;
        std::vector<double> cover(n);
        std::vector<bool> free(n);
        for (std::size_t k = 0; k < n; ++k) {
            const Sample& x = samples_[first + k];
            cover[k] = demY(x.plan).value_or(x.railY) - x.railY;
            free[k] = !onPlatform(x);
        }
        // runs of deep cover (gaps of 8 samples joined), long enough, grown while the arch is covered
        std::vector<std::pair<std::size_t, std::size_t>> runs;
        for (std::size_t k = 0; k < n;) {
            if (!(cover[k] > settings_.tunnelCover && free[k])) {
                ++k;
                continue;
            }
            std::size_t j = k;
            while (j < n && cover[j] > settings_.tunnelCover && free[j]) ++j;
            if (!runs.empty() && k - runs.back().second <= 8) runs.back().second = j;
            else runs.push_back({k, j});
            k = j;
        }
        std::erase_if(runs, [&](const auto& r) { return r.second - r.first < minLen; });
        for (auto& [b, e] : runs) {
            while (b > 0 && cover[b - 1] > portalCover && free[b - 1]) --b;
            while (e < n && cover[e] > portalCover && free[e]) ++e;
            e = std::min(e, n - 1); // [b, e]: tunnel samples
            if (e <= b) continue;
            for (std::size_t k = b; k <= e; ++k) samples_[first + k].tunnel = true;
            const Sample& a = samples_[first + b];
            const double len = s.topology.edge(a.edge).length;
            auto frame = [&](double at, bool forward) {
                const glm::dvec3 pos = track_.engineAt({a.edge, at});
                const glm::dvec3 p0 = track_.engineAt({a.edge, std::max(0.0, at - 0.5)}), p1 = track_.engineAt({a.edge, std::min(len, at + 0.5)});
                const glm::dvec3 up = glm::normalize(rail::enuToEngine(track_.anchor.upAt(rail::engineToEnu(pos))));
                glm::dvec3 z = (p1 - p0) * (forward ? 1.0 : -1.0);
                z = glm::normalize(z - up * glm::dot(z, up));
                return std::pair{pos, glm::dmat3(glm::cross(up, z), up, z)};
            };
            const double from = samples_[first + b].at, to = samples_[first + e].at;
            for (std::size_t k = b; k < e; ++k) { // the lining, a piece per sample step
                const Sample& x = samples_[first + k];
                const double step = samples_[first + k + 1].at - x.at;
                const auto [pos, rot] = frame(x.at, true);
                partTunnels_[x.part].push_back({assets::tunnelLiningObject(lib, width, wall, std::round(step * 10.0) / 10.0 + 0.05), pos, rot, std::nullopt});
            }
            { // portals facing out of each end
                const auto [p0, r0] = frame(from, true);
                partTunnels_[samples_[first + b].part].push_back({portal, p0, r0, std::nullopt});
                const auto [p1, r1] = frame(to, false);
                partTunnels_[samples_[first + e].part].push_back({portal, p1, r1, std::nullopt});
            }
            ++stats_.tunnels;
            stats_.tunnelLength += to - from;
            if (std::getenv("OTS_TERRAIN_DEBUG"))
                phx::log::info("World tunnel: edge {} ({}) {:.0f}–{:.0f} m of {:.0f} m (cover up to {:.0f} m)", a.edge.index(), s.parts[s.edgePart[a.edge.index()]].id.str(), from, to, len,
                               *std::max_element(cover.begin() + std::ptrdiff_t(b), cover.begin() + std::ptrdiff_t(e) + 1));
        }
        first = end + 1;
    }
}

// Viaducts: runs of an edge's samples more than `bridgeHeight` above the DEM (not in a tunnel;
// gaps of up to 4 samples joined, 30 m long at least), laid with 25 m box-girder pieces whose
// piers reach the ground in the middle of each.
void WorldTerrain::findBridges(ObjectLibrary& lib) {
    const rail::RailSnapshot& s = track_.snapshot;
    constexpr double kDeck = 25.0, kWidth = 6.0;
    for (std::size_t first = 0; first < samples_.size();) {
        std::size_t end = first;
        while (end < samples_.size() && !samples_[end].last) ++end;
        const std::size_t n = std::min(end, samples_.size() - 1) - first + 1;
        std::vector<char> high(n);
        for (std::size_t k = 0; k < n; ++k) {
            const Sample& x = samples_[first + k];
            high[k] = !x.tunnel && x.railY - demY(x.plan).value_or(x.railY) > settings_.bridgeHeight;
        }
        std::vector<std::pair<std::size_t, std::size_t>> runs; // [b, e)
        for (std::size_t k = 0; k < n;) {
            if (!high[k]) {
                ++k;
                continue;
            }
            std::size_t j = k;
            while (j < n && high[j]) ++j;
            if (!runs.empty() && k - runs.back().second <= 4) runs.back().second = j;
            else runs.push_back({k, j});
            k = j;
        }
        for (auto [b, e] : runs) {
            // one sample more on each side: the abutments stand on the ground
            b = b > 0 ? b - 1 : b, e = std::min(n - 1, e);
            const Sample& a = samples_[first + b];
            const double from = a.at, to = samples_[first + e].at, len = s.topology.edge(a.edge).length;
            if (to - from < 30.0) continue;
            for (std::size_t k = b; k <= e; ++k) samples_[first + k].bridge = true;
            const int pieces = std::max(1, int(std::ceil((to - from) / kDeck))); // overlapping a little
            const double step = (to - from) / pieces;
            for (int q = 0; q < pieces; ++q) {
                const double at = from + step * q;
                const glm::dvec3 pos = track_.engineAt({a.edge, at});
                const glm::dvec3 p0 = track_.engineAt({a.edge, std::max(0.0, at - 0.5)}), p1 = track_.engineAt({a.edge, std::min(len, at + 0.5)});
                const glm::dvec3 up = glm::normalize(rail::enuToEngine(track_.anchor.upAt(rail::engineToEnu(pos))));
                glm::dvec3 z = p1 - p0;
                z = glm::normalize(z - up * glm::dot(z, up));
                const glm::dvec3 mid = track_.engineAt({a.edge, std::min(len, at + kDeck * 0.5)}); // the pier
                const glm::dvec2 plan(rail::engineToEnu(mid).x, rail::engineToEnu(mid).y);
                const double depth = std::max(0.0, std::round(mid.y - demY(plan).value_or(mid.y - 4.0)) + 1.0); // to 1 m below the ground
                const glm::dmat3 rot(glm::cross(up, z), up, z);
                partTunnels_[a.part].push_back({assets::bridgeObject(lib, kWidth, depth), pos, rot, std::nullopt});
            }
            ++stats_.bridges;
            stats_.bridgeLength += to - from;
        }
        first = end + 1;
    }
}

// OSM buildings (terrain/Buildings): each footprint from the map onto the anchor's plane, left
// out within the clearance of a track, into the partition whose track is nearest, merged per
// 200 m cell there; the ground under each is read when its cell's mesh is built.
void WorldTerrain::addBuildings(ObjectLibrary& lib) {
    auto list = terrain::loadBuildings(settings_.buildings);
    if (!list) {
        phx::log::warn("Buildings {}: {}", settings_.buildings.string(), list.error());
        return;
    }
    const auto tex = std::make_shared<const terrain::BuildingTextures>(terrain::BuildingTextures::ensure());
    auto plan = [&](terrain::LatLon p) {
        const glm::dvec3 enu = track_.anchor.fromECEF(rail::toECEF({p.lat, p.lon, 0.0}));
        return glm::dvec2(enu.x, enu.y);
    };
    constexpr double kCell = 200.0;
    std::map<std::tuple<u32, i64, i64>, std::vector<terrain::PlacedBuilding>> cells;
    u32 seed = 0;
    for (const terrain::Building& b : *list) {
        terrain::PlacedBuilding pb;
        for (const terrain::LatLon& p : b.ring) pb.ring.push_back(plan(p));
        glm::dvec2 centre(0.0);
        for (const glm::dvec2& p : pb.ring) centre += p / double(pb.ring.size());
        double radius = 0.0, area = 0.0;
        for (std::size_t i = 0; i < pb.ring.size(); ++i) {
            const glm::dvec2 a = pb.ring[i], d = pb.ring[(i + 1) % pb.ring.size()];
            radius = std::max(radius, glm::length(a - centre));
            area += a.x * d.y - d.x * a.y;
        }
        const auto hit = nearest(centre, candidates(centre, settings_.width));
        if (!hit || hit->distance > settings_.width || hit->distance - radius < settings_.buildingClearance) continue; // beyond the terrain, or over a track
        if (area > 0.0) std::ranges::reverse(pb.ring); // clockwise from above
        pb.height = b.height, pb.kind = b.kind, pb.seed = seed++ * 2654435761u >> 7;
        cells[{hit->part, i64(std::floor(centre.x / kCell)), i64(std::floor(centre.y / kCell))}].push_back(std::move(pb));
        ++stats_.buildings;
    }
    const WorldTerrain* self = this;
    for (auto& [key, list] : cells) {
        const auto [part, cx, cz] = key;
        const glm::dvec2 centre((double(cx) + 0.5) * kCell, (double(cz) + 0.5) * kCell);
        const auto hit = nearest(centre, candidates(centre, settings_.width + kCell));
        const glm::dvec3 origin(centre.x, hit ? hit->railY : 0.0, centre.y); // engine: x east, y up, z north
        auto shared = std::make_shared<std::vector<terrain::PlacedBuilding>>(std::move(list));
        const ObjectId id = lib.addProcedural(std::format("world-buildings/{:016x}/{}_{}_{}", track_.snapshot.infraHash, part, cx, cz), [self, tex, shared, origin] {
            std::vector<terrain::PlacedBuilding> placed = *shared;
            for (terrain::PlacedBuilding& b : placed) {
                double base = 1e9;
                for (const glm::dvec2& p : b.ring) base = std::min(base, self->ground(p).y);
                b.base = base - 0.3;
            }
            return terrain::buildBuildings(placed, origin, *tex);
        });
        partBuildings_[part].push_back({id, origin, glm::dmat3(1.0), std::nullopt});
        ++stats_.buildingCells;
    }
}

void WorldTerrain::addTiles(u32 part, std::vector<ScenePlacement>& out) const {
    if (part >= partTiles_.size()) return;
    for (std::size_t i = 0; i < partTiles_[part].size(); ++i) {
        const Tile& tile = partTiles_[part][i];
        out.push_back({partObjects_[part][i], {double(tile.x) * settings_.tileSize, 0.0, double(tile.z) * settings_.tileSize}, glm::dmat3(1.0), std::nullopt});
    }
    out.insert(out.end(), partTunnels_[part].begin(), partTunnels_[part].end());
    out.insert(out.end(), partBuildings_[part].begin(), partBuildings_[part].end());
}

std::optional<double> WorldTerrain::demY(glm::dvec2 p, bool* water) const {
    const rail::Geodetic g = rail::toGeodetic(track_.anchor.toECEF({p.x, p.y, 0.0}));
    const auto H = dem_->height({g.lat, g.lon});
    if (!H) return std::nullopt;
    if (water) *water = *H <= 0.0;
    // that ground point, ellipsoidal, in engine coordinates (its height: the Earth's curvature)
    const glm::dvec3 e = rail::enuToEngine(track_.anchor.fromECEF(rail::toECEF({g.lat, g.lon, *H + geoid_})));
    return e.y;
}

std::vector<u32> WorldTerrain::candidates(glm::dvec2 centre, double radius) const {
    std::vector<u32> out;
    const i64 r = i64(std::ceil(radius / kCell)) + 1;
    const i64 cx = i64(std::floor(centre.x / kCell)), cz = i64(std::floor(centre.y / kCell));
    for (i64 z = cz - r; z <= cz + r; ++z)
        for (i64 x = cx - r; x <= cx + r; ++x)
            if (const auto it = cells_.find(cellKey(x, z)); it != cells_.end())
                for (const u32 i : it->second)
                    if (glm::length(samples_[i].plan - centre) <= radius + kCell) out.push_back(i);
    return out;
}

std::optional<WorldTerrain::Hit> WorldTerrain::nearest(glm::dvec2 p, const std::vector<u32>& candidates) const {
    std::optional<Hit> best;
    for (const u32 i : candidates) {
        const Sample& a = samples_[i];
        // the segment to the next sample of the same edge (or the point alone)
        double d = glm::length(p - a.plan), y = a.railY;
        if (!a.last && i + 1 < samples_.size()) {
            const Sample& b = samples_[i + 1];
            const glm::dvec2 ab = b.plan - a.plan;
            const double l2 = glm::dot(ab, ab);
            if (l2 > 1e-9) {
                const double k = std::clamp(glm::dot(p - a.plan, ab) / l2, 0.0, 1.0);
                d = glm::length(p - (a.plan + ab * k)), y = a.railY + (b.railY - a.railY) * k;
            }
        }
        const bool next = !a.last && i + 1 < samples_.size();
        if (!best || d < best->distance)
            best = Hit{d, y, a.part, a.tunnel && (!next || samples_[i + 1].tunnel), a.bridge && (!next || samples_[i + 1].bridge)};
    }
    return best;
}

terrain::GroundPoint WorldTerrain::ground(glm::dvec2 p) const { return shape(p, candidates(p, settings_.width + settings_.tileSize)); }

terrain::GroundPoint WorldTerrain::shape(glm::dvec2 p, const std::vector<u32>& cand) const {
    terrain::GroundPoint g;
    bool water = false;
    const auto dem = demY(p, &water);
    const auto hit = nearest(p, cand);
    g.water = water;
    if (!hit) {
        g.y = dem.value_or(0.0);
        return g;
    }
    const double formation = hit->railY - settings_.formationDepth;
    const double natural = dem.value_or(formation);
    const double off = std::max(0.0, hit->distance - settings_.formationWidth);
    const double tube = settings_.tunnelRadius + 4.0; // the portal opening's half width
    if (hit->tunnel) { // the hill stays, with at least a ridge over the tube
        const double ridge = hit->railY + 1.5 + settings_.tunnelRadius + 3.0 - std::max(0.0, hit->distance - tube) * settings_.fillSlope;
        g.y = std::max(natural, ridge);
        g.modified = ridge > natural;
        g.core = hit->distance < tube;
        g.water = false;
        return g;
    }
    g.mouth = hit->distance < tube;
    if (hit->bridge) {
        g.y = std::min(natural, hit->railY - 3.5); // under a viaduct: left alone (below its girder)
        g.viaduct = true;
        return g;
    }
    double y = natural;
    if (natural > formation) y = std::min(natural, formation + off * settings_.cutSlope);  // cutting
    else y = std::max(natural, formation - off * settings_.fillSlope);                      // embankment
    g.y = y;
    g.modified = std::abs(y - natural) > 0.05;
    if (g.modified) g.water = false;
    return g;
}

} // namespace ots::world
