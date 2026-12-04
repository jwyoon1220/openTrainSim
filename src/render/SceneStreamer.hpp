#pragma once
// What of the world is on the GPU (docs/architecture.md "렌더러 구조"): static placements around
// the camera as GPU scene batches — a route's blocks within the view distance, the world
// runtime's loaded partitions — added as they come into range and removed as they leave, with
// their objects kept loading at the priority of where they are. Animated placements are noted
// per block for the CPU (DynamicScene), which runs their functions.
#include "render/FrameView.hpp"
#include "render/GPUScene.hpp"

#include <span>
#include <unordered_map>
#include <vector>

namespace ots {

struct Route;
namespace world {
class WorldScene;
}

class SceneStreamer {
public:
    SceneStreamer(ObjectLibrary& lib, GPUScene& scene, MeshCache& meshes) : lib_(lib), scene_(scene), meshes_(meshes) {}
    void setWorld(world::WorldScene* world) { world_ = world; }

    // Batches in and out with the camera (at most 64 new route blocks a frame).
    void update(const Route& route, const FrameView& view);
    // Requests everything around a track position without drawing (loading screen).
    void prefetch(const Route& route, double trackPosition, f32 viewDistance);
    // The animated placements of a route block (indexes into Route::placements); empty until
    // the block has been streamed in once.
    [[nodiscard]] std::span<const u32> animatedIn(int block) const {
        return block >= 0 && std::size_t(block) < blockAnimated_.size() ? std::span<const u32>(blockAnimated_[std::size_t(block)]) : std::span<const u32>{};
    }

private:
    // a static object's placement (its LOD and its detail object as further instances)
    void addPlacement(ObjectId id, const glm::mat3& rot, const glm::vec3& pos);
    void streamRoute(const Route& route, const FrameView& view);
    void streamWorld(const FrameView& view);
    void keepLoaded(const FrameView& view);

    ObjectLibrary& lib_;
    GPUScene& scene_;
    MeshCache& meshes_;
    world::WorldScene* world_ = nullptr;
    const Route* route_ = nullptr;
    std::unordered_map<int, GPUScene::BatchId> blockBatches_; // route block → its batch
    std::vector<std::vector<u32>> blockAnimated_;             // per route block
    struct PartitionBatch {
        GPUScene::BatchId id = GPUScene::kNoBatch;
        u64 version = 0;
    };
    std::unordered_map<u32, PartitionBatch> partitionBatches_; // world partition → its batch
    std::vector<GPUScene::Placement> scratch_;
};

} // namespace ots
