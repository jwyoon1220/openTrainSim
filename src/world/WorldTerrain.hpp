#pragma once
// Terrain of the world runtime (docs/world-compile.md "세계 모드", docs/terrain.md): the DEM
// (Terrarium tiles, terrain/Geo) around the compiled railway, shaped to its track — a flat
// formation under every track, cut and fill slopes beside it, deep valleys under high track left
// alone (bridges) — in tiles that stream with the partitions (world/WorldScene).
//
//  * Heights: each plan point's place on the map (the anchor's ENU plane → geodetic) and its DEM
//    height above sea level, made ellipsoidal with the geoid's height N there (`geoidHeight` of
//    the world file; without it N is the median of rail height − DEM along the track), then put
//    in engine coordinates like the track: the Earth's curvature is in it.
//  * Track: every edge sampled every 10 m (engine position, rail height); a point's track is the
//    nearest segment between samples.
//  * Tiles: a global grid of `tileSize` squares; each belongs to the partition with the track
//    sample nearest its centre (no tile twice), within `width` of the track. Spacing by distance
//    to the track (near / mid / far). Meshes are built on loader threads (procedural objects).
//  * Tunnels: along each edge, runs where the ground is more than `tunnels.cover` above the
//    rail for `tunnels.minLength` (gaps of up to 80 m bridged, grown while the hill still covers
//    the arch; never at platforms) become tunnels: the ground keeps a ridge over the tube, the
//    mouth gets a hole, and a lining (route/AssetLibrary) with a portal at each end is placed
//    in the partition. A tunnel that crosses a node is two tunnels.
//  * Viaducts: where the rail stays more than `bridgeHeight` above the DEM for 30 m or more
//    (gaps of up to 40 m joined), box-girder deck pieces (route/AssetLibrary) with piers down to
//    the ground, and the ground under them left natural (no column of embankment).
//  * Buildings (settings.buildings, terrain/Buildings): OSM footprints from the map onto the
//    anchor's plane, those within the clearance of a track left out, merged per 200 m cell of
//    the partition whose track is nearest, on the ground there.
//  * Not yet: anything but grass / rock / soil / water.
#include "terrain/Terrain.hpp"
#include "world/WorldScene.hpp"

#include <memory>
#include <unordered_map>
#include <vector>

namespace ots::terrain {
struct GroundPoint;
class DEM;
} // namespace ots::terrain

namespace ots::world {
using rail::EdgeHandle;

class WorldTerrain {
public:
    // Reads (downloads) the DEM over the whole railway. `geoidHeight`: NaN = estimate.
    static Expected<std::unique_ptr<WorldTerrain>> create(const WorldTrack& track, ObjectLibrary& lib, const TerrainSettings& settings,
                                                         const std::filesystem::path& settingsDir, double geoidHeight);
    ~WorldTerrain();

    // The tiles of a partition (WorldScene::build).
    void addTiles(u32 part, std::vector<ScenePlacement>& out) const;
    // The ground at a plan point (engine x, z): for tiles and tests.
    [[nodiscard]] terrain::GroundPoint ground(glm::dvec2 p) const;
    [[nodiscard]] double geoidHeight() const { return geoid_; }
    struct Stats {
        std::size_t demTiles = 0, demMissing = 0, tiles = 0, samples = 0, tunnels = 0, bridges = 0, buildings = 0, buildingCells = 0;
        double bridgeLength = 0.0;
        double tunnelLength = 0.0;
    };
    [[nodiscard]] const Stats& stats() const { return stats_; }

private:
    WorldTerrain(const WorldTrack& track, const TerrainSettings& settings);
    struct Sample {
        glm::dvec2 plan;
        double railY;
        u32 part;
        bool last; // the last of its edge: no segment on to the next
        bool tunnel = false;
        EdgeHandle edge{};
        double at = 0.0; // along the edge
        bool bridge = false; // under a viaduct: the ground stays natural
    };
    void findTunnels(ObjectLibrary& lib);
    void addBuildings(ObjectLibrary& lib);
    void findBridges(ObjectLibrary& lib);
    // The DEM ground (engine y) at a plan point; nullopt outside the DEM.
    [[nodiscard]] std::optional<double> demY(glm::dvec2 p, bool* water = nullptr) const;
    // Nearest track segment within `reach` (lateral distance, rail y, part) among `candidates`.
    struct Hit {
        double distance, railY;
        u32 part;
        bool tunnel; // on a tunnel segment
        bool bridge = false; // on a viaduct segment
    };
    [[nodiscard]] std::optional<Hit> nearest(glm::dvec2 p, const std::vector<u32>& candidates) const;
    [[nodiscard]] std::vector<u32> candidates(glm::dvec2 centre, double radius) const;
    [[nodiscard]] terrain::GroundPoint shape(glm::dvec2 p, const std::vector<u32>& candidates) const;

    const WorldTrack& track_;
    TerrainSettings settings_;
    std::unique_ptr<terrain::DEM> dem_;
    double geoid_ = 0.0;
    std::vector<Sample> samples_;
    std::unordered_map<u64, std::vector<u32>> cells_; // sample grid, kCell m
    struct Tile {
        i32 x, z;
        double spacing;
    };
    std::vector<std::vector<Tile>> partTiles_; // per part
    std::vector<ObjectId> objects_;            // per tile, in partTiles_ order flattened
    std::vector<std::vector<ObjectId>> partObjects_;
    std::vector<std::vector<ScenePlacement>> partTunnels_; // linings and portals, per part
    std::vector<std::vector<ScenePlacement>> partBuildings_; // building cells, per part
    Stats stats_;
};

} // namespace ots::world
