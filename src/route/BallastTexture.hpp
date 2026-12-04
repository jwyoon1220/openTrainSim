#pragma once
// The ballast bed's textures (docs/architecture.md "선로 메시"): crushed granite, made once into
// the user cache. One tile is 1 m × 1 m and holds about 20 × 20 angular stones (4–6 cm): a
// tileable Voronoi pattern whose cells are the stones, each with its own tilted facets, shade and
// tint, and dark gaps between them.
//   albedo  RGB8, sRGB
//   normal  RGB8 tangent space (x along u, y along v), from the stones' faceted heights
//   orm     R occlusion (the gaps), G roughness, B metallic (0)
#include <string>

namespace ots {

struct BallastTextures {
    std::string albedo, normal, orm;
    // Writes the files if missing (a few hundred ms once) and returns their paths.
    static const BallastTextures& ensure();
};

inline constexpr double kBallastTile = 1.0; // metres a texture tile covers

} // namespace ots
