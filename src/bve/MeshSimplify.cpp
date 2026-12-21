#include "bve/MeshSimplify.hpp"

#include <meshoptimizer.h>

#include <algorithm>

namespace ots {

StaticMesh simplifiedMesh(const StaticMesh& mesh, f32 keep) {
    StaticMesh out;
    for (const SubMesh& part : mesh.parts) {
        if (part.indices.size() < 3 || part.vertices.empty()) continue;
        const std::size_t target = std::max<std::size_t>(3, std::size_t(f32(part.indices.size()) * keep) / 3 * 3);
        std::vector<u32> idx(part.indices.size());
        const std::size_t n = meshopt_simplifySloppy(idx.data(), part.indices.data(), part.indices.size(), &part.vertices[0].pos.x, part.vertices.size(),
                                                     sizeof(MeshVertex), target, 1.0f, nullptr);
        if (n == 0) continue;
        idx.resize(n);
        // only the vertices still used, in first-use order
        std::vector<u32> remap(part.vertices.size(), ~0u);
        SubMesh s;
        s.material = part.material, s.doubleSided = part.doubleSided;
        for (u32& i : idx) {
            if (remap[i] == ~0u) remap[i] = u32(s.vertices.size()), s.vertices.push_back(part.vertices[i]);
            i = remap[i];
        }
        s.indices = std::move(idx);
        out.parts.push_back(std::move(s));
    }
    out.computeBounds();
    return out;
}

} // namespace ots
