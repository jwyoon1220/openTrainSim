#pragma once
// Far stand-ins (docs/architecture.md "원경"): a mesh reduced to a fraction of its triangles,
// ignoring topology (meshoptimizer's sloppy simplification), for an object's LOD drawn far away
// (ObjectRecord::lod): only the stand-in stays resident there, not the full mesh.
#include "bve/Object.hpp"

namespace ots {

// Each part to about `keep` of its triangles (at least one), unused vertices dropped.
[[nodiscard]] StaticMesh simplifiedMesh(const StaticMesh& mesh, f32 keep);

} // namespace ots
