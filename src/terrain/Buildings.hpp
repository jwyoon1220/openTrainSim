#pragma once
// Buildings beside the track (docs/terrain.md "건물"): OpenStreetMap footprints written by
// ots_survey (<route>.buildings.json), set on the terrain's ground. Each is a prism of its
// footprint — walls with a window pattern of its kind (one texture repeat = one bay × one floor),
// a flat roof triangulated by ear clipping — merged per 200 m plan cell into one object.
#include "bve/Object.hpp"
#include "terrain/Geo.hpp"
#include "util/Expected.hpp"

#include <filesystem>
#include <string>
#include <vector>

namespace ots::terrain {

class TerrainModel;

enum class BuildingKind : u8 { Other, House, Apartments, Commercial, Industrial, Public, Farm, Count };

struct Building {
    std::vector<LatLon> ring; // open (the first point not repeated)
    f32 height = 7.0f;        // m
    BuildingKind kind = BuildingKind::Other;
};
Expected<std::vector<Building>> loadBuildings(const std::filesystem::path& file);

// A building placed on the route's plan.
struct PlacedBuilding {
    std::vector<glm::dvec2> ring; // plan (x, z), clockwise seen from above
    double base = 0.0;            // its lowest ground (m)
    f32 height = 7.0f;
    BuildingKind kind = BuildingKind::Other;
    u32 seed = 0;                 // colour variation
};

// Facade and roof textures, written into the user cache the first time.
struct BuildingTextures {
    std::array<std::string, std::size_t(BuildingKind::Count)> facade;
    static BuildingTextures ensure();
};

// One merged mesh, vertices relative to `origin`.
StaticMesh buildBuildings(const std::vector<PlacedBuilding>& buildings, const glm::dvec3& origin, const BuildingTextures& tex);

// Triangulates a simple polygon (ear clipping), indexes into `ring`; clockwise in (x, z) in → clockwise out.
std::vector<u32> triangulate(const std::vector<glm::dvec2>& ring);

} // namespace ots::terrain
