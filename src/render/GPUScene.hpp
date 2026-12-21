#pragma once
// The GPU-driven scene (docs/architecture.md "렌더러"): static placements live on the GPU and the
// GPU decides what to draw.
//
//  * Batches: placements sharing an origin (a route block, a world partition) are uploaded once
//    into a device-local instance pool, positions relative to the batch origin (float precision
//    near any origin). Each frame the CPU only writes, per live batch, origin − camera.
//  * Objects: when a mesh becomes drawable (MeshCache::Listener) its draws are written to a draw
//    table and its entry (first draw, count, bounding sphere) to an object table indexed by
//    ObjectId; an evicted mesh's entry drops to zero draws (instances of it are skipped).
//  * Cull (shaders/Cull.comp): one thread per instance: LOD / detail by distance, frustum and
//    view distance (with the Earth's curvature), shadow cascades → indirect draws per bucket
//    (DrawBucket). Translucent draws are sorted back to front on the GPU (BlendSort.comp).
//  * Draw: one vkCmdDrawIndexedIndirectCount per bucket and pipeline.
//
// Data layout is flat arrays (GPUTypes.hpp), built for streaming in and out without per-object
// CPU work per frame.
#include "render/GPUTypes.hpp"
#include "render/MeshCache.hpp"

#include "phx/gpu/Upload.hpp"

#include <array>
#include <span>
#include <vector>

namespace phx {
class Bindless;
}

namespace ots {

class GPUScene final : public MeshCache::Listener {
public:
    struct Placement {
        ObjectId object = kNoObject, lod = kNoObject;
        f32 lodDistance = 0.0f, maxDistance = 0.0f; // maxDistance 0: the view distance
        bool caster = true;
        f32 brightness = 1.0f;
        glm::mat3 rotation{1.0f};
        glm::vec3 position{0.0f}; // relative to the batch origin
    };
    using BatchId = u32;
    static constexpr BatchId kNoBatch = ~0u;

    struct Settings {
        u32 instanceCapacity = 1u << 19; // static placements resident at once
        u32 drawCapacity = 1u << 18;     // draws of resident objects
        u32 bucketCapacity = 1u << 16;   // indirect draws per bucket per frame
    };
    GPUScene(phx::VulkanContext& ctx, phx::Bindless& bindless, phx::UploadQueue& upload, MaterialTable& materials, u32 framesInFlight, Settings settings);
    ~GPUScene() override;
    GPUScene(const GPUScene&) = delete;
    GPUScene& operator=(const GPUScene&) = delete;

    // Placements → a batch (uploaded as the frames' budgets allow). kNoBatch: the pool is full.
    BatchId addBatch(const glm::dvec3& origin, std::span<const Placement> placements);
    void removeBatch(BatchId id);
    [[nodiscard]] const glm::dvec3& batchOrigin(BatchId id) const { return batches_[id].origin; }
    // Each placement: its object, its LOD stand-in (drawn beyond lodDistance) and its position
    // from the batch origin.
    struct Place {
        ObjectId object = kNoObject, lod = kNoObject;
        f32 lodDistance = 0.0f;
        f32 maxDistance = 0.0f; // drawn only this near (0: the view distance)
        glm::vec3 at{0.0f};
    };
    [[nodiscard]] std::span<const Place> batchPlaces(BatchId id) const { return batches_[id].places; }
    // Marks (out[id] = 1, out grown as needed) the objects placed within `range` m of `camera`
    // (the ray tracing scene builds acceleration structures only for those).
    void objectsNear(const glm::dvec3& camera, f64 range, std::vector<u8>& out) const;

    // MeshCache::Listener
    void objectReady(ObjectId id, const GPUMesh& mesh) override;
    void objectGone(ObjectId id) override;

    // Queues this frame's uploads (after UploadQueue::beginFrame, before its record()).
    void update();

    struct View {
        glm::dvec3 camera{0.0};
        std::array<glm::vec4, 5> planes{};
        f32 viewDistance = 1500.0f, curvature = 0.0f;
        bool backfaceCulling = true;
        u32 cascades = 0;
        std::array<glm::vec4, 4> cascadeCenter{}, cascadeX{}, cascadeY{}, cascadeZ{};
        glm::mat4 prevViewProj{1.0f};
        glm::vec3 cameraMotion{0.0f};
        u32 hizSlot = 0, hizLevels = 0; // levels 0: no occlusion test
        VkExtent2D hizSize{};
        f32 pixelsPerMetre = 500.0f; // at 1 m (render height / 2 × the projection's y scale): LOD choice
        f32 minPixels = 0.0f;        // smaller on screen than this radius (px): not drawn in the view
    };
    // Writes this frame's batch table and cull inputs (slot: the frame in flight).
    void prepare(u32 slot, const View& view);
    // Records the cull and the translucent sort (outside a render pass), with their barriers.
    void recordCull(VkCommandBuffer cmd, u32 slot);
    // Draws one bucket (pipeline, index buffer and descriptor set bound by the caller);
    // `pc` gets this scene's addresses.
    void draw(VkCommandBuffer cmd, u32 slot, DrawBucket bucket, PushConstants pc) const;
    [[nodiscard]] bool empty() const { return liveInstances_ == 0; }
    // This frame's placements for other passes (the ray tracing instances): the instance pool,
    // the batch table of `slot` (written by prepare()) and their counts.
    struct Source {
        VkDeviceAddress instances = 0, batches = 0;
        u32 batchCount = 0, instanceCount = 0;
    };
    [[nodiscard]] Source source(u32 slot) const;

    struct Stats {
        u32 batches = 0, instances = 0;          // live
        u32 objects = 0, draws = 0;              // published
        std::array<u32, std::size_t(DrawBucket::Count)> drawn{}; // per bucket, a few frames late
    };
    [[nodiscard]] const Stats& stats() const { return stats_; }

    // Its compute pipelines made again from the shader files (hot reload; the GPU idle).
    void reloadPipelines();

private:
    struct Batch {
        glm::dvec3 origin{0.0};
        phx::GPUHeap::Range range;
        std::vector<GPUSceneInstance> pending; // not uploaded yet
        // where each placement is (object, position from the origin) and how far they spread:
        // which objects are near the camera (objectsNear)
        std::vector<Place> places;
        f32 radius = 0.0f;
        bool live = false;
    };
    struct Published {
        phx::GPUHeap::Range draws;
        std::vector<GPUDrawRecord> pending; // not uploaded yet
    };
    struct Frame {
        phx::Buffer host;      // GPUCullFrame + batch table
        u32 batchCapacity = 0;
        phx::Buffer counts, cmds, drawInstances, keys, readback;
        u32 batches = 0, instances = 0;
        bool readable = false; // counts copied to readback by a submitted frame
    };
    void ensureObjectCapacity(ObjectId id);
    void ensureHost(Frame& f, u32 batches);
    void writeObject(ObjectId id);

    phx::VulkanContext& ctx_;
    phx::Bindless& bindless_;
    phx::UploadQueue& upload_;
    MaterialTable& materials_;
    Settings settings_;
    phx::GPUHeap instances_, draws_;
    std::vector<Batch> batches_;
    std::vector<BatchId> freeBatches_;
    u32 liveInstances_ = 0;
    // object table: CPU mirror, device copy, entries waiting for upload
    std::vector<GPUObjectEntry> objects_;
    std::vector<Published> published_;
    phx::Buffer objectTable_;
    std::vector<phx::Buffer> retired_; // old object tables, freed once no frame can read them
    u32 retireFrames_ = 0;
    std::vector<ObjectId> dirtyObjects_;
    std::vector<ObjectId> pendingDraws_;
    bool objectTableRebuilt_ = false;
    std::vector<Frame> frames_;
    VkPipeline cull_ = VK_NULL_HANDLE, sort_ = VK_NULL_HANDLE;
    Stats stats_;
};

} // namespace ots
