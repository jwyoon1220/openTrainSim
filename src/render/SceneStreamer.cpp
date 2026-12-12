#include "render/SceneStreamer.hpp"

#include "bve/Route.hpp"
#include "world/WorldScene.hpp"

namespace ots {

void SceneStreamer::update(const Route& route, const FrameView& view) {
    if (route_ != &route) { // another route: start over
        for (const auto& [b, id] : blockBatches_) scene_.removeBatch(id);
        blockBatches_.clear();
        route_ = &route;
        blockAnimated_.assign(route.blocks.size(), {});
    }
    streamRoute(route, view);
    streamWorld(view);
    if (view.frame % 15 == 0) keepLoaded(view);
}

void SceneStreamer::addPlacement(ObjectId id, const glm::mat3& rot, const glm::vec3& pos) {
    const ObjectRecord& rec = lib_[id];
    GPUScene::Placement p;
    p.object = id, p.rotation = rot, p.position = pos;
    if (rec.lod != kNoObject) p.lod = rec.lod, p.lodDistance = rec.lodDistance;
    scratch_.push_back(p);
    if (rec.detail != kNoObject) { // detail objects never cast
        GPUScene::Placement q;
        q.object = rec.detail, q.rotation = rot, q.position = pos, q.maxDistance = std::max(0.01f, f32(rec.detailDistance)), q.caster = false;
        scratch_.push_back(q);
    }
}

void SceneStreamer::streamRoute(const Route& route, const FrameView& view) {
    if (route.blocks.empty()) return;
    const double d = view.viewDistance;
    const int b0 = route.blockAt(view.trackPosition - d - 50.0), b1 = route.blockAt(view.trackPosition + d + 300.0);
    // out of range, with some slack so a block at the edge does not come and go
    std::erase_if(blockBatches_, [&](const auto& kv) {
        const bool out = kv.first < b0 - 4 || kv.first > b1 + 4;
        if (out) scene_.removeBatch(kv.second);
        return out;
    });
    u32 built = 0;
    for (int b = b0; b <= b1 && built < 64; ++b) {
        if (blockBatches_.contains(b)) continue;
        const RouteBlock& blk = route.blocks[std::size_t(b)];
        scratch_.clear();
        std::vector<u32>& animated = blockAnimated_[std::size_t(b)];
        animated.clear();
        for (u32 i = 0; i < blk.placementCount; ++i) {
            const u32 pi = blk.firstPlacement + i;
            const Placement& p = route.placements[pi];
            const ObjectKind kind = lib_[p.object].kind;
            if (kind == ObjectKind::Unsupported) continue;
            if (kind == ObjectKind::Animated) animated.push_back(pi);
            else addPlacement(p.object, glm::mat3_cast(p.rot), p.pos);
        }
        blockBatches_[b] = scene_.addBatch(blk.origin, scratch_);
        ++built;
    }
}

void SceneStreamer::streamWorld(const FrameView& view) {
    if (!world_) return;
    const double d = view.viewDistance;
    world_->update(view.camera, d + 1500.0, d + 3000.0); // partitions in and out (hysteresis)
    world_->forEachPartition([&](u32 part, bool loaded, u64 version, const std::vector<world::ScenePlacement>& placements, const glm::dvec3& centre) {
        auto it = partitionBatches_.find(part);
        if (it != partitionBatches_.end() && (!loaded || it->second.version != version)) { // gone or rebuilt
            scene_.removeBatch(it->second.id);
            partitionBatches_.erase(it);
            it = partitionBatches_.end();
        }
        if (!loaded || it != partitionBatches_.end()) return;
        scratch_.clear();
        for (const world::ScenePlacement& p : placements)
            if (!p.signal && !p.door && lib_[p.object].kind == ObjectKind::Static) addPlacement(p.object, glm::mat3(p.rotation), glm::vec3(p.position - centre));
        partitionBatches_[part] = {scene_.addBatch(centre, scratch_), version};
    });
}

// what the batches draw stays loaded (LRU), at the priority of where the batch is
void SceneStreamer::keepLoaded(const FrameView& view) {
    auto keep = [&](GPUScene::BatchId id) {
        if (id == GPUScene::kNoBatch) return;
        const JobPriority priority = view.priority(scene_.batchOrigin(id));
        for (const ObjectId o : scene_.batchObjects(id)) meshes_.keep(o, view.frame, priority);
    };
    for (const auto& [b, id] : blockBatches_) keep(id);
    for (const auto& [p, pb] : partitionBatches_) keep(pb.id);
}

void SceneStreamer::prefetch(const Route& route, double tp, f32 viewDistance) {
    if (route.blocks.empty()) return;
    const double d = viewDistance;
    const int b0 = route.blockAt(tp - d - 50.0), b1 = route.blockAt(tp + d + 300.0);
    for (int b = b0; b <= b1; ++b) {
        const RouteBlock& blk = route.blocks[std::size_t(b)];
        const double along = std::abs((b + 0.5) * route.blockLength - tp);
        const JobPriority priority = along < 300.0 ? JobPriority::Near : along < d ? JobPriority::View : JobPriority::Ahead;
        for (u32 i = 0; i < blk.placementCount; ++i) meshes_.request(route.placements[blk.firstPlacement + i].object, priority);
    }
    // only requests: uploads are queued by the frames (UploadQueue::beginFrame … record)
}

} // namespace ots
