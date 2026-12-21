#pragma once

#include <chrono>
// GPU residency of objects. Every object is uploaded once and drawn instanced wherever it is
// placed. Parsing and vertex packing (24-byte vertices, 16-bit indices) happen on worker
// threads; the main thread only copies into the vertex / index heaps within the frame's
// upload budget. Objects unused for a while are evicted (LRU) and re-parsed on demand.
#include "bve/ObjectLibrary.hpp"
#include "render/TextureCache.hpp"

#include <array>
#include <deque>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace ots {

struct GPUDraw {
    u32 vertexOffset = 0, firstIndex = 0, indexCount = 0;
    MaterialId material = kNone;
    bool doubleSided = false;
    // automatic LOD (meshoptimizer, big draws only): simplified index ranges of the same vertices
    // and their geometric error (m, object space); count 0: none
    std::array<u32, kLodLevels> lodFirst{}, lodCount{};
    std::array<f32, kLodLevels> lodError{};
};

struct GPUMesh {
    std::vector<GPUDraw> draws;
    std::vector<HMaterial> materials; // one reference each, as handles (released on eviction)
    phx::GPUHeap::Range vertices, indices;
    f32 radius = 0.0f;
    glm::vec3 center{0.0f};
};

struct GeometrySettings {
    u32 vertexHeapMB = 64, indexHeapMB = 16;
    f32 keepSeconds = 30.0f; // evict objects unused for this long
    bool diskCache = true;   // packed meshes kept on disk (MeshCache::meshCacheFile)
    f32 denseTrackMetres = 0.0f; // longest combined stretch of wide track in one view
};

class MeshCache {
public:
    // Told when a static object becomes drawable (resident, its textures settled) and when it
    // stops being (evicted): the GPU scene keeps its object table by this.
    class Listener {
    public:
        virtual ~Listener() = default;
        virtual void objectReady(ObjectId id, const GPUMesh& mesh) = 0;
        virtual void objectGone(ObjectId id) = 0;
    };
    void addListener(Listener* l) { listeners_.push_back(l); }
    void removeListener(Listener* l) { std::erase(listeners_, l); }
    // Asset cooking (openTrainSim --cook): parses, packs and simplifies a static object into the
    // disk cache now (no GPU), and lists the textures its materials use. False: nothing to cook
    // (animated, procedural, unreadable).
    static bool cook(ObjectLibrary& lib, ObjectId id, std::vector<Material>& materials);
    // Keeps a static object resident (LRU) and loading at `priority`, without drawing it now, as
    // used at `used` (≤ frame: an older one is evicted sooner — the far view's objects before the
    // near ones when the heaps fill).
    void keep(ObjectId id, u64 frame, JobPriority priority, u64 used);
    void keep(ObjectId id, u64 frame, JobPriority priority) { keep(id, frame, priority, frame); }
    // Evicts the resident static objects not used since `before` (what the streamer stopped
    // keeping: the far view's tiny objects, track detail out of range), freeing heap space ahead
    // of need instead of on a full heap. Returns how many.
    std::size_t evictIdle(u64 before);
    // Its bounding radius (m) once it has been resident (it stays known after eviction); < 0: not yet.
    [[nodiscard]] f32 knownRadius(ObjectId id) const { return id < radii_.size() ? radii_[id] : -1.0f; }

    MeshCache(phx::VulkanContext& ctx, phx::UploadQueue& upload, ThreadPool& pool, ObjectLibrary& lib, MaterialTable& materials,
              GeometrySettings settings);
    ~MeshCache();

    // Starts loading (parse + pack on a worker) unless already loading / resident; a queued
    // load is raised if `priority` is more urgent than before. Its textures inherit it.
    void request(ObjectId id, JobPriority priority = JobPriority::View);
    // Static object: resident and all its textures settled → drawable. Marks it used and
    // requests it at `priority` if it is not.
    const GPUMesh* drawable(ObjectId id, u64 frame, JobPriority priority = JobPriority::View);
    // Animated object definition, once loaded (its states are requested automatically, at
    // Idle: the state on show is raised when drawn).
    const AnimatedDef* animated(ObjectId id, u64 frame, JobPriority priority = JobPriority::View);
    [[nodiscard]] bool failed(ObjectId id) const;
    // Finished meshes uploaded, most urgent first, until `deadline` (see TextureCache::update).
    void update(u64 frame, double frameSeconds, std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::time_point::max());
    // Marks all objects referenced by permanent things (train, cab) as never evicted.
    void pin(ObjectId id);

    [[nodiscard]] const phx::GPUHeap& vertexHeap() const { return vertices_; }
    [[nodiscard]] const phx::GPUHeap& indexHeap() const { return indices_; }
    [[nodiscard]] std::size_t residentCount() const { return resident_; }
    [[nodiscard]] std::size_t pendingCount() const { return inFlight_; }
    // Loads still pending at `upTo` or more urgent (including requests not yet admitted).
    [[nodiscard]] std::size_t pendingCount(JobPriority upTo) const;

private:
    std::size_t evictCursor_ = 0;      // update(): where the LRU scan goes on (in residentIds_)
    std::vector<ObjectId> residentIds_; // the resident static meshes (what eviction looks at)
    bool heapFullWarned_ = false;
    u64 heapFullFrame_ = ~0ull; // the frame the heap was found full: no more uploads (or eviction scans) in it
    enum class State : u8 { None, Loading, Resident, Failed };
    struct Entry {
        State state = State::None;
        bool pinned = false;
        bool animated = false;
        JobPriority priority = JobPriority::Idle; // most urgent request so far (this load)
        bool queued = false; // waiting for admission, without packed buffers
        u64 lastUsed = 0;
        u64 readyVersion = 0; // MaterialTable::version() when `ready` was computed (0 = never)
        bool ready = false;
        bool announced = false; // the listener was told it is drawable
        bool nearTextures = false; // its textures were asked for in full (streaming)
        u32 residentSlot = 0;      // index in residentIds_ while a resident static mesh
        GPUMesh mesh;
    };
    struct PackedDraw {
        u32 vertexBase, indexBase, indexCount, material;
        bool doubleSided;
        std::array<u32, kLodLevels> lodBase{}, lodCount{};
        std::array<f32, kLodLevels> lodError{};
    };
    struct Packed {
        ObjectId id;
        bool ok = false, animated = false;
        std::vector<GPUVertex> vertices;
        std::vector<u16> indices;
        std::vector<PackedDraw> draws;
        std::vector<Material> materials;
        f32 radius = 0.0f;
        glm::vec3 center{0.0f};
    };
    Entry& entry(ObjectId id);
    bool upload(Packed& p);
    void evict(ObjectId id);
    static void pack(const StaticMesh& mesh, Packed& out);
    static void simplify(Packed& out, PackedDraw& d);
    static std::filesystem::path meshCacheFile(const ObjectRecord& r);
    static bool loadCachedMesh(const std::filesystem::path& file, Packed& p);
    void dispatchLoads();
    void startLoad(ObjectId id, JobPriority priority);
    static void saveCachedMesh(const std::filesystem::path& file, const Packed& p);
    static std::string serializeMesh(const Packed& p);
    void build(ObjectId id, const std::filesystem::path& cacheFile); // a worker's: parsed and packed

    phx::VulkanContext& ctx_;
    phx::UploadQueue& upload_;
    ThreadPool& pool_;
    ObjectLibrary& lib_;
    MaterialTable& materials_;
    GeometrySettings settings_;
    phx::GPUHeap vertices_, indices_;
    // Rehashing preserves references. Only the radius survives a static mesh eviction.
    std::unordered_map<ObjectId, Entry> entries_;
    std::vector<f32> radii_;
    std::array<std::deque<ObjectId>, kJobLevels> requests_;
    std::array<std::size_t, kJobLevels> pending_{};
    std::size_t active_ = 0;
    std::mutex doneMutex_;
    std::vector<Packed> done_, waiting_;
    std::size_t resident_ = 0, inFlight_ = 0;
    u64 frame_ = 0;
    double framesPerSecond_ = 60.0;
    std::vector<Listener*> listeners_;
    std::vector<ObjectId> unannounced_; // resident static objects not yet drawable
    u64 announcedVersion_ = ~0ull;
};

} // namespace ots
