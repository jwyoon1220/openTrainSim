#include "render/SceneStreamer.hpp"

#include "bve/Route.hpp"
#include "world/WorldScene.hpp"

namespace ots {
namespace {
// Loading and residency must agree, including the overlap around LOD transitions.
constexpr f32 kLoadMargin = 200.0f;

template<class Request>
void requestLevels(ObjectId object, ObjectId lod, f32 switchAt, f32 distance, Request&& request) {
    if (lod == kNoObject || distance < switchAt + kLoadMargin) request(object, distance);
    if (lod != kNoObject && distance > switchAt - kLoadMargin) request(lod, distance);
}
} // namespace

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
            if (!p.signal && !p.animated && lib_[p.object].kind == ObjectKind::Static) addPlacement(p.object, glm::mat3(p.rotation), glm::vec3(p.position - centre));
        partitionBatches_[part] = {scene_.addBatch(centre, scratch_), version};
    });
}

// what the batches draw stays loaded (LRU), at the priority of where it is. The far view: an
// object too small on screen where it is nearest (its radius known from a time it was resident)
// is let go; the others are kept as used longer ago the farther they are (1 frame per km), so a
// full heap evicts the far ones first, never the platform under the camera.
void SceneStreamer::keepLoaded(const FrameView& view) {
    const f64 ppm = 0.5 * f64(view.render.height) * std::abs(f64(view.proj[1][1]));
    auto keep = [&](GPUScene::BatchId id) {
        if (id == GPUScene::kNoBatch) return;
        const glm::dvec3 origin = scene_.batchOrigin(id);
        const glm::vec3 c(view.camera - origin);
        auto note = [&](ObjectId o, f32 d) {
            if (o == kNoObject) return;
            if (o >= nearest_.size()) nearest_.resize(std::max(lib_.size(), std::size_t(o) + 1), -1.0f);
            f32& best = nearest_[o];
            if (best < 0.0f) touched_.push_back(o);
            if (best < 0.0f || d < best) best = d;
        };
        // a placement with a LOD stand-in needs its full object only within lodDistance (with
        // 200 m to load it in before it shows) and the stand-in beyond (the far view's track: the
        // detailed blocks were most of the heap)
        for (const GPUScene::Place& p : scene_.batchPlaces(id)) {
            const f32 d = glm::length(p.at - c);
            if (p.maxDistance > 0.0f && d > p.maxDistance + kLoadMargin) continue; // (detail objects)
            requestLevels(p.object, p.lod, p.lodDistance, d, note);
        }
    };
    for (const auto& [b, id] : blockBatches_) keep(id);
    for (const auto& [p, pb] : partitionBatches_) keep(pb.id);
    // The nearest eligible placement also has the highest priority and newest LRU stamp.
    for (ObjectId o : touched_) {
        const f32 d = nearest_[o];
        nearest_[o] = -1.0f;
        const f32 r = meshes_.knownRadius(o);
        if (r >= 0.0f && f64(r) * ppm < f64(minPixels_) * f64(d)) continue;
        const u64 age = std::min<u64>(u64(d / 1000.0f), view.frame);
        const JobPriority priority = d < 300.0f ? JobPriority::Near : d < view.viewDistance ? JobPriority::View : JobPriority::Ahead; // (FrameView::priority)
        meshes_.keep(o, view.frame, priority, view.frame - age);
    }
    touched_.clear();
    // what nothing kept (or drew) for 10 s: out of the heaps now (every 4 s)
    if (view.frame % 240 == 0 && view.frame > 600) meshes_.evictIdle(view.frame - 600);
}

void SceneStreamer::prefetch(const Route& route, double tp, const glm::dvec3& camera, f32 viewDistance) {
    if (route.blocks.empty()) return;
    const double d = viewDistance;
    const int b0 = route.blockAt(tp - d - 50.0), b1 = route.blockAt(tp + d + 300.0);
    for (int b = b0; b <= b1; ++b) {
        const RouteBlock& blk = route.blocks[std::size_t(b)];
        const glm::vec3 localCamera(camera - blk.origin);
        for (u32 i = 0; i < blk.placementCount; ++i) {
            const Placement& p = route.placements[blk.firstPlacement + i];
            if (p.object == kNoObject) continue;
            const ObjectRecord& rec = lib_[p.object];
            const f32 distance = glm::length(p.pos - localCamera);
            const auto request = [&](ObjectId id, f32 metres) {
                meshes_.request(id, metres < 300.0f ? JobPriority::Near : metres < viewDistance ? JobPriority::View : JobPriority::Ahead);
            };
            requestLevels(p.object, rec.lod, rec.lodDistance, distance, request);
            if (rec.detail != kNoObject && distance <= rec.detailDistance + kLoadMargin) request(rec.detail, distance);
        }
    }
    // only requests: uploads are queued by the frames (UploadQueue::beginFrame … record)
}

} // namespace ots
