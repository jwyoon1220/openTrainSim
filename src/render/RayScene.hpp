#pragma once
// The scene as hardware ray queries see it (docs/architecture.md "전역 조명"): one bottom-level
// acceleration structure (BLAS) per drawable static object, built on the GPU when the mesh cache
// announces it (a triangle budget per frame), and every frame a top-level structure (TLAS) of
// the GPU scene's placements near the camera, written by a compute pass (RayInstances.comp) from
// the same instance pool the cull reads: no per-instance CPU work.
//
//  * Geometry: the mesh heaps themselves (24-byte vertices, 16-bit indices); one BLAS geometry per
//    draw that is not additive light. Opaque draws are marked opaque; alpha-tested and translucent
//    ones are not, so a trace can test their texture's alpha (RayScene.glsl).
//  * Hit records: per geometry (first index, vertex offset, material, flags) in a GPU heap; a TLAS
//    instance's custom index is its object's first record, the geometry index picks the draw.
//  * Moving objects (trains, DynamicScene::rayItems) are written into the last instance slots by
//    the CPU (their BLAS are the same objects' when they are static meshes).
//  * Coordinates: camera-relative like everything drawn; the TLAS is per frame in flight.
#include "render/DynamicScene.hpp"
#include "render/GPUScene.hpp"
#include "render/MeshCache.hpp"

#include "phx/gpu/Upload.hpp"

#include <deque>
#include <unordered_map>
#include <vector>

namespace ots {

// One BLAS geometry's record (shaders/RayScene.glsl).
struct GPURayGeometry {
    u32 firstIndex;
    i32 vertexOffset;
    u32 material;
    u32 flags; // kRayDoubleSided, kRayAlphaTested
};
static_assert(sizeof(GPURayGeometry) == 16);
inline constexpr u32 kRayDoubleSided = 1u, kRayAlphaTested = 2u;

// Per ObjectId: its BLAS (0: none) and records, its bounding sphere (object space).
struct GPURayObject {
    u64 blas;
    u32 firstGeometry, pad;
    glm::vec4 sphere;
};
static_assert(sizeof(GPURayObject) == 32);

class RayScene final : public MeshCache::Listener {
public:
    struct Settings {
        u32 instanceCapacity = 1u << 15; // TLAS instances per frame
        u32 movingCapacity = 512;        // … of them for moving objects (trains), written by the CPU
        u32 trianglesPerFrame = 600'000; // BLAS build budget
        u32 geometryCapacity = 1u << 18; // hit records of all resident objects
        f32 range = 640.0f;              // m: placements farther than this are not traced
    };
    RayScene(phx::VulkanContext& ctx, phx::Bindless& bindless, phx::UploadQueue& upload, const MeshCache& meshes, MaterialTable& materials, u32 framesInFlight,
             Settings settings);
    ~RayScene() override;
    RayScene(const RayScene&) = delete;
    RayScene& operator=(const RayScene&) = delete;

    // MeshCache::Listener
    void objectReady(ObjectId id, const GPUMesh& mesh) override;
    void objectGone(ObjectId id) override;

    // The objects placed near the camera now (GPUScene::objectsNear, the trains): only they get a
    // BLAS; one that has not been near for a few calls loses it (the far view's thousands of
    // objects held 1.3 GB of BLAS no ray reached). Before the first call every object gets one.
    void setWanted(std::vector<u8> wanted);
    // Queues this frame's hit-record uploads and picks the BLAS builds (after
    // UploadQueue::beginFrame, before its record()).
    void update();
    // Records the BLAS builds, the instance pass and the TLAS build (after the uploads are
    // recorded, outside a render pass); afterwards the TLAS of `slot` is readable by compute and
    // fragment shaders.
    void record(VkCommandBuffer cmd, u32 slot, const GPUScene::Source& scene, std::span<const RayItem> moving = {});

    [[nodiscard]] VkDeviceAddress tlas(u32 slot) const { return frames_[slot].tlasAddress; }
    [[nodiscard]] VkDeviceAddress geometries() const { return geometries_.buffer().address; }
    [[nodiscard]] f32 range() const { return settings_.range; }

    struct Stats {
        u32 objects = 0, pending = 0;       // with a BLAS, waiting for one
        std::size_t blasBytes = 0;
        u64 triangles = 0;
    };
    [[nodiscard]] const Stats& stats() const { return stats_; }
    void reloadPipelines();

private:
    struct Blas {
        VkAccelerationStructureKHR handle = VK_NULL_HANDLE;
        phx::Buffer buffer;
        phx::GPUHeap::Range records;
    };
    struct Pending {
        ObjectId id;
        u32 generation = 0; // queuedGeneration_[id] when queued: another one means it was dropped
        std::vector<VkAccelerationStructureGeometryKHR> geometries;
        std::vector<VkAccelerationStructureBuildRangeInfoKHR> ranges;
        std::vector<u32> primitives;
        std::vector<GPURayGeometry> records;
        glm::vec4 sphere;
        u64 triangles = 0;
    };
    struct Frame {
        phx::Buffer instances, tlasBuffer, scratch, counter;
        VkAccelerationStructureKHR tlas = VK_NULL_HANDLE;
        VkDeviceAddress tlasAddress = 0;
    };
    struct Retired {
        Blas blas;
        u32 frames;
    };
    void ensureObjectCapacity(ObjectId id);
    void enqueue(Pending p);
    [[nodiscard]] bool wanted(ObjectId id) const { return !wantedKnown_ || (id < wanted_.size() && wanted_[id]); }
    void ensureScratch(VkDeviceSize bytes);
    void retire(Blas& b);

    phx::VulkanContext& ctx_;
    phx::Bindless& bindless_;
    phx::UploadQueue& upload_;
    const MeshCache& meshes_;
    MaterialTable& materials_;
    Settings settings_;
    phx::GPUHeap geometries_;
    std::vector<Blas> blas_;              // by ObjectId
    // GPURayObject by ObjectId. Device-local and changed only through the frame's command buffer
    // (flushObjects): frames still on the GPU keep reading the table as it was when they were
    // recorded. (It was a mapped buffer written at once: a frame in flight could pick up the BLAS of
    // an object whose build was only recorded in the next frame — a device loss when the CPU ran
    // ahead of the GPU.)
    phx::Buffer objects_;
    std::vector<GPURayObject> shadow_; // the CPU's copy (what the next recorded frame will see)
    std::vector<u32> dirtyObjects_;    // entries to copy into objects_ with the next record()
    bool uploadAllObjects_ = false;    // objects_ is new: all of shadow_
    void flushObjects(VkCommandBuffer cmd);
    u32 objectCapacity_ = 0;
    std::vector<phx::Buffer> oldTables_;  // freed once no frame can read them
    u32 oldTableFrames_ = 0;
    std::deque<Pending> pending_;
    // per object: queued in pending_, and the count of times its queued build was dropped (O(1)
    // objectGone instead of a search through the queue for every object evicted or made again)
    std::vector<u8> queued_;
    std::vector<u32> queuedGeneration_;
    std::vector<Pending> building_;       // this frame's (records uploaded)
    // every resident object's build description (kept to build it again when it comes near)
    std::unordered_map<ObjectId, Pending> ready_;
    std::vector<u8> wanted_;
    std::vector<u8> idle_; // per object with a BLAS: setWanted calls since it was last near
    bool wantedKnown_ = false;
    std::vector<Retired> retired_;
    phx::Buffer scratch_;                 // BLAS builds
    u32 framesInFlight_;
    std::vector<Frame> frames_;
    VkPipeline instancesPipeline_ = VK_NULL_HANDLE;
    Stats stats_;
};

} // namespace ots
