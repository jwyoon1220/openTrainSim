#include "render/MeshCache.hpp"

#include <meshoptimizer.h>
#include "util/Platform.hpp"
#include <thread>
#include <format>
#include <fstream>
#include <cstring>

#include "phx/core/Log.hpp"
#include "phx/gpu/VulkanContext.hpp"

#include <algorithm>
#include <unordered_map>

namespace ots {

MeshCache::MeshCache(phx::VulkanContext& ctx, phx::UploadQueue& upload, ThreadPool& pool, ObjectLibrary& lib, MaterialTable& materials,
                     GeometrySettings s)
    : ctx_(ctx), upload_(upload), pool_(pool), lib_(lib), materials_(materials), settings_(s),
      vertices_(ctx, VkDeviceSize(s.vertexHeapMB) * 1024 * 1024 / sizeof(GPUVertex), sizeof(GPUVertex), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT),
      indices_(ctx, VkDeviceSize(s.indexHeapMB) * 1024 * 1024 / sizeof(u16), sizeof(u16), VK_BUFFER_USAGE_INDEX_BUFFER_BIT) {}

MeshCache::~MeshCache() {
    for (Entry& e : entries_) pool_.cancel(e.job);
    pool_.waitIdle();
    for (Entry& e : entries_)
        if (e.state == State::Resident && !e.animated) {
            vertices_.free(e.mesh.vertices, 0);
            indices_.free(e.mesh.indices, 0);
        }
}

MeshCache::Entry& MeshCache::entry(ObjectId id) {
    if (id >= entries_.size()) entries_.resize(std::max<std::size_t>(id + 1, entries_.size() * 2));
    return entries_[id];
}

void MeshCache::pin(ObjectId id) {
    if (id == kNoObject) return;
    entry(id).pinned = true;
    request(id, JobPriority::Critical);
}

bool MeshCache::failed(ObjectId id) const { return id < entries_.size() && entries_[id].state == State::Failed; }

// ---------------------------------------------------------------- disk cache
// One file per object file (and variant): everything pack() made, so a later run (or the asset
// cooker: openTrainSim --cook) skips parsing, packing and simplification. Keyed by the file's
// path, size and time; animated and procedural objects are not cached.
namespace {
constexpr char kMeshMagic[8] = {'O', 'T', 'S', 'M', 'E', 'S', 'H', '1'};
u64 fnv(const void* d, std::size_t n, u64 h = 0xcbf29ce484222325ull) {
    const auto* p = static_cast<const u8*>(d);
    for (std::size_t i = 0; i < n; ++i) h = (h ^ p[i]) * 0x100000001b3ull;
    return h;
}
template <class T>
void put(std::ofstream& o, const T& v) { o.write(reinterpret_cast<const char*>(&v), sizeof(T)); }
void putStr(std::ofstream& o, const std::string& s) {
    put(o, u32(s.size()));
    o.write(s.data(), std::streamsize(s.size()));
}
template <class T>
bool get(std::ifstream& f, T& v) { return bool(f.read(reinterpret_cast<char*>(&v), sizeof(T))); }
bool getStr(std::ifstream& f, std::string& s) {
    u32 n = 0;
    if (!get(f, n) || n > (1u << 16)) return false;
    s.resize(n);
    return bool(f.read(s.data(), n));
}
} // namespace

std::filesystem::path MeshCache::meshCacheFile(const ObjectRecord& r) {
    const std::string path = r.path.string();
    if (path.empty() || path.starts_with("<procedural>") || r.path.extension() == ".animated" || r.path.extension() == ".ANIMATED") return {};
    std::error_code ec;
    const auto size = std::filesystem::file_size(r.path, ec);
    if (ec) return {};
    const i64 mtime = i64(std::filesystem::last_write_time(r.path, ec).time_since_epoch().count());
    if (ec) return {};
    u64 h = fnv(path.data(), path.size());
    const u64 sz = u64(size);
    h = fnv(&sz, sizeof(sz), h);
    h = fnv(&mtime, sizeof(mtime), h);
    const u8 v[4] = {u8(r.variant.mirror), u8(r.variant.deform), 2 /* pack format */, 0};
    h = fnv(v, sizeof(v), h);
    h = fnv(&r.variant.nearDistance, sizeof(f32), h);
    h = fnv(&r.variant.farDistance, sizeof(f32), h);
    static const std::filesystem::path dir = userCacheDir() / "meshes" / "v1";
    return dir / std::format("{:02x}", u32(h & 0xFF)) / std::format("{:016x}.mesh", h);
}

bool MeshCache::cook(ObjectLibrary& lib, ObjectId id, std::vector<Material>& materials) {
    ObjectRecord& r = lib[id];
    const std::filesystem::path file = meshCacheFile(r);
    if (file.empty()) return false;
    Packed p;
    std::error_code ec;
    if (!(std::filesystem::exists(file, ec) && loadCachedMesh(file, p))) {
        if (!lib.load(id) || r.kind != ObjectKind::Static || !r.mesh) return false;
        pack(*r.mesh, p);
        p.radius = r.radius;
        p.center = 0.5f * (r.bmin + r.bmax);
        lib.releaseMesh(id, true);
        saveCachedMesh(file, p);
    }
    materials = std::move(p.materials);
    return true;
}

bool MeshCache::loadCachedMesh(const std::filesystem::path& file, Packed& p) {
    std::ifstream f(file, std::ios::binary);
    if (!f) return false;
    char magic[8];
    if (!f.read(magic, 8) || std::memcmp(magic, kMeshMagic, 8) != 0) return false;
    u32 nv = 0, ni = 0, nd = 0, nm = 0;
    if (!get(f, nv) || !get(f, ni) || !get(f, nd) || !get(f, nm) || nv > (1u << 24) || ni > (1u << 26) || nd > (1u << 16) || nm > (1u << 16)) return false;
    if (!get(f, p.radius) || !get(f, p.center)) return false;
    p.vertices.resize(nv), p.indices.resize(ni), p.draws.resize(nd), p.materials.resize(nm);
    if (!f.read(reinterpret_cast<char*>(p.vertices.data()), std::streamsize(nv * sizeof(GPUVertex)))) return false;
    if (!f.read(reinterpret_cast<char*>(p.indices.data()), std::streamsize(ni * sizeof(u16)))) return false;
    for (PackedDraw& d : p.draws) {
        u8 ds = 0;
        if (!get(f, d.vertexBase) || !get(f, d.indexBase) || !get(f, d.indexCount) || !get(f, d.material) || !get(f, ds) || !get(f, d.lodBase) ||
            !get(f, d.lodCount) || !get(f, d.lodError))
            return false;
        d.doubleSided = ds != 0;
        if (u64(d.indexBase) + d.indexCount > ni || d.material >= nm || d.vertexBase >= std::max(nv, 1u)) return false;
        for (int k = 0; k < 2; ++k)
            if (u64(d.lodBase[k]) + d.lodCount[k] > ni) return false;
    }
    for (Material& m : p.materials) {
        u8 ck = 0, blend = 0, wrap = 0;
        if (!get(f, m.color) || !get(f, m.emissive) || !getStr(f, m.texture) || !get(f, ck) || !get(f, m.keyR) || !get(f, m.keyG) || !get(f, m.keyB) ||
            !get(f, blend) || !get(f, wrap) || !get(f, m.glowHalfDistance) || !getStr(f, m.normalTexture) || !getStr(f, m.ormTexture) || !get(f, m.roughness) ||
            !get(f, m.metallic) || !get(f, m.normalScale) || !get(f, m.emissiveStrength))
            return false;
        m.colorKey = ck != 0, m.blend = MaterialBlend(blend), m.wrap = WrapMode(wrap);
    }
    return true;
}

void MeshCache::saveCachedMesh(const std::filesystem::path& file, const Packed& p) {
    std::error_code ec;
    std::filesystem::create_directories(file.parent_path(), ec);
    const std::filesystem::path tmp = file.string() + std::format(".{:x}.tmp", std::hash<std::thread::id>{}(std::this_thread::get_id()));
    {
        std::ofstream o(tmp, std::ios::binary);
        if (!o) return;
        o.write(kMeshMagic, 8);
        put(o, u32(p.vertices.size())), put(o, u32(p.indices.size())), put(o, u32(p.draws.size())), put(o, u32(p.materials.size()));
        put(o, p.radius), put(o, p.center);
        o.write(reinterpret_cast<const char*>(p.vertices.data()), std::streamsize(p.vertices.size() * sizeof(GPUVertex)));
        o.write(reinterpret_cast<const char*>(p.indices.data()), std::streamsize(p.indices.size() * sizeof(u16)));
        for (const PackedDraw& d : p.draws) {
            put(o, d.vertexBase), put(o, d.indexBase), put(o, d.indexCount), put(o, d.material), put(o, u8(d.doubleSided));
            put(o, d.lodBase), put(o, d.lodCount), put(o, d.lodError);
        }
        for (const Material& m : p.materials) {
            put(o, m.color), put(o, m.emissive), putStr(o, m.texture), put(o, u8(m.colorKey)), put(o, m.keyR), put(o, m.keyG), put(o, m.keyB);
            put(o, u8(m.blend)), put(o, u8(m.wrap)), put(o, m.glowHalfDistance), putStr(o, m.normalTexture), putStr(o, m.ormTexture);
            put(o, m.roughness), put(o, m.metallic), put(o, m.normalScale), put(o, m.emissiveStrength);
        }
        if (!o) return;
    }
    std::filesystem::rename(tmp, file, ec);
    if (ec) std::filesystem::remove(tmp, ec);
}

void MeshCache::request(ObjectId id, JobPriority priority) {
    if (id == kNoObject) return;
    Entry& e = entry(id);
    e.lastUsed = frame_;
    if (e.state == State::Loading && priority < e.priority) {
        e.priority = priority;
        pool_.raise(e.job, priority); // no-op once a worker has it; the upload order still follows
    }
    if (e.state != State::None) return;
    e.state = State::Loading;
    e.priority = priority;
    ++inFlight_;
    e.job = pool_.submit(
        [this, id] {
            Packed p;
            p.id = id;
            ObjectRecord& r = lib_[id];
            // the disk cache: parsed, packed, simplified before (asset cooking, earlier runs)
            const std::filesystem::path cacheFile = settings_.diskCache ? meshCacheFile(r) : std::filesystem::path{};
            if (!cacheFile.empty() && loadCachedMesh(cacheFile, p)) {
                p.ok = true;
                std::lock_guard lock(doneMutex_);
                done_.push_back(std::move(p));
                return;
            }
            if (lib_.load(id)) {
                if (r.kind == ObjectKind::Animated) {
                    p.ok = true;
                    p.animated = true;
                } else if (auto mesh = r.mesh) {
                    pack(*mesh, p);
                    p.ok = true;
                    p.radius = r.radius;
                    p.center = 0.5f * (r.bmin + r.bmax);
                    lib_.releaseMesh(id, true); // the GPU copy is the only one kept
                    if (!cacheFile.empty()) saveCachedMesh(cacheFile, p);
                }
            }
            std::lock_guard lock(doneMutex_);
            done_.push_back(std::move(p));
        },
        priority);
}

// Automatic LOD: a big draw (600+ triangles) gets two simplified index lists over its own vertices
// (meshoptimizer: ≈ 40 % and ≈ 12 % of the triangles, borders kept so seams do not open), with
// their error in metres; the GPU scene picks one by its size on screen (Cull.comp).
void MeshCache::simplify(Packed& out, PackedDraw& d) {
    constexpr u32 kMinTriangles = 600;
    if (d.indexCount < kMinTriangles * 3) return;
    const u32 vcount = u32(out.vertices.size()) - d.vertexBase;
    std::vector<u32> src(out.indices.begin() + d.indexBase, out.indices.begin() + d.indexBase + d.indexCount);
    const f32* positions = &out.vertices[d.vertexBase].px;
    const f32 scale = meshopt_simplifyScale(positions, vcount, sizeof(GPUVertex));
    constexpr std::array<f32, 2> kKeep{0.4f, 0.12f}, kMaxError{0.01f, 0.04f};
    std::vector<u32> dst(src.size());
    for (std::size_t level = 0; level < 2; ++level) {
        const std::size_t target = std::size_t(f32(src.size()) * kKeep[level]) / 3 * 3;
        f32 err = 0.0f;
        const std::size_t n = meshopt_simplify(dst.data(), src.data(), src.size(), positions, vcount, sizeof(GPUVertex), target, kMaxError[level], meshopt_SimplifyLockBorder, &err);
        if (n == 0 || n > src.size() * 9 / 10) break; // no real gain: stop here
        d.lodBase[level] = u32(out.indices.size());
        d.lodCount[level] = u32(n);
        d.lodError[level] = err * scale;
        for (std::size_t i = 0; i < n; ++i) out.indices.push_back(u16(dst[i]));
        src.assign(dst.begin(), dst.begin() + std::ptrdiff_t(n)); // the next level from this one
    }
}

void MeshCache::pack(const StaticMesh& mesh, Packed& out) {
    for (const SubMesh& part : mesh.parts) {
        const u32 matIndex = u32(out.materials.size());
        out.materials.push_back(part.material);
        auto emit = [&](const std::vector<u32>& vmap, const std::vector<u16>& idx) {
            PackedDraw d{u32(out.vertices.size()), u32(out.indices.size()), u32(idx.size()), matIndex, part.doubleSided};
            for (u32 vi : vmap) {
                const MeshVertex& v = part.vertices[vi];
                out.vertices.push_back({v.pos.x, v.pos.y, v.pos.z, packOctNormal(v.normal), v.uv.x, v.uv.y});
            }
            out.indices.insert(out.indices.end(), idx.begin(), idx.end());
            simplify(out, d);
            out.draws.push_back(d);
        };
        if (part.vertices.size() <= 65535) {
            std::vector<u32> vmap(part.vertices.size());
            for (u32 i = 0; i < vmap.size(); ++i) vmap[i] = i;
            std::vector<u16> idx(part.indices.begin(), part.indices.end());
            emit(vmap, idx);
            continue;
        }
        // split: chunks of triangles referencing at most 65535 distinct vertices
        std::unordered_map<u32, u16> remap;
        std::vector<u32> vmap;
        std::vector<u16> idx;
        for (std::size_t t = 0; t + 2 < part.indices.size(); t += 3) {
            if (vmap.size() + 3 > 65535) {
                emit(vmap, idx);
                remap.clear(), vmap.clear(), idx.clear();
            }
            for (int k = 0; k < 3; ++k) {
                const u32 vi = part.indices[t + std::size_t(k)];
                auto [it, inserted] = remap.try_emplace(vi, u16(vmap.size()));
                if (inserted) vmap.push_back(vi);
                idx.push_back(it->second);
            }
        }
        if (!idx.empty()) emit(vmap, idx);
    }
}

bool MeshCache::upload(Packed& p) {
    Entry& e = entry(p.id);
    if (p.animated) {
        e.animated = true;
        e.state = State::Resident;
        ++resident_;
        e.job = {};
        const bool pinned = e.pinned; // `e` may dangle once request() grows entries_
        if (const auto& def = lib_[p.id].anim)
            for (const AnimatedPart& part : def->parts)
                for (ObjectId s : part.states)
                    if (s != kNoObject) {
                        if (pinned) pin(s);
                        else request(s, JobPriority::Idle);
                    }
        return true;
    }
    const VkDeviceSize vbytes = p.vertices.size() * sizeof(GPUVertex), ibytes = p.indices.size() * sizeof(u16);
    if (!upload_.canFit(vbytes + ibytes + 64)) return false;
    GPUMesh m;
    if (!p.vertices.empty()) {
        if (!vertices_.allocate(p.vertices.size(), m.vertices) || !indices_.allocate(p.indices.size(), m.indices)) {
            vertices_.free(m.vertices, 0);
            // heap full: evict the least recently used unpinned object and retry next frame
            ObjectId victim = kNoObject;
            u64 oldest = ~0ull;
            for (ObjectId i = 0; i < entries_.size(); ++i) {
                const Entry& x = entries_[i];
                if (x.state == State::Resident && !x.pinned && !x.animated && x.lastUsed + 2 < frame_ && x.lastUsed < oldest) {
                    oldest = x.lastUsed;
                    victim = i;
                }
            }
            if (victim == kNoObject) {
                if (!heapFullWarned_) // once: it repeats every frame while the scene doesn't fit
                    phx::log::warn("geometry heap full ({} MB vertices / {} MB indices): raise [render] vertexHeapMB / indexHeapMB",
                                   settings_.vertexHeapMB, settings_.indexHeapMB);
                heapFullWarned_ = true;
                return false;
            }
            evict(victim);
            return false;
        }
        upload_.uploadBuffer(vertices_.buffer().buffer, m.vertices.offset * sizeof(GPUVertex), p.vertices.data(), vbytes);
        upload_.uploadBuffer(indices_.buffer().buffer, m.indices.offset * sizeof(u16), p.indices.data(), ibytes);
    }
    std::vector<MaterialId> mats(p.materials.size());
    for (std::size_t i = 0; i < mats.size(); ++i) mats[i] = materials_.acquire(p.materials[i], e.priority);
    for (const PackedDraw& d : p.draws) {
        GPUDraw g{u32(m.vertices.offset) + d.vertexBase, u32(m.indices.offset) + d.indexBase, d.indexCount, mats[d.material], d.doubleSided};
        for (int k = 0; k < 2; ++k) g.lodFirst[k] = d.lodCount[k] ? u32(m.indices.offset) + d.lodBase[k] : 0, g.lodCount[k] = d.lodCount[k], g.lodError[k] = d.lodError[k];
        m.draws.push_back(g);
    }
    m.materials = std::move(mats);
    m.radius = p.radius;
    m.center = p.center;
    e.mesh = std::move(m);
    e.readyVersion = 0;
    e.state = State::Resident;
    e.animated = false;
    e.announced = false;
    e.job = {};
    ++resident_;
    unannounced_.push_back(p.id);
    announcedVersion_ = ~0ull; // look again
    return true;
}

void MeshCache::evict(ObjectId id) {
    Entry& e = entries_[id];
    if (e.state != State::Resident || e.animated) return;
    if (e.announced && listener_) listener_->objectGone(id);
    e.announced = false;
    vertices_.free(e.mesh.vertices);
    indices_.free(e.mesh.indices);
    for (MaterialId m : e.mesh.materials) materials_.release(m);
    e.mesh = {};
    e.state = State::None;
    --resident_;
}

void MeshCache::update(u64 frame, double frameSeconds) {
    frame_ = frame;
    if (frameSeconds > 0) framesPerSecond_ = 0.95 * framesPerSecond_ + 0.05 * (1.0 / frameSeconds);
    vertices_.retireFrame();
    indices_.retireFrame();
    {
        std::lock_guard lock(doneMutex_);
        for (Packed& p : done_) waiting_.push_back(std::move(p));
        done_.clear();
    }
    // most urgent first: the upload budget goes to what is visible
    const auto meshPriority = [&](const Packed& p) { return entries_[p.id].priority; };
    if (!std::ranges::is_sorted(waiting_, {}, meshPriority)) std::ranges::stable_sort(waiting_, {}, meshPriority);
    std::size_t keep = 0;
    for (std::size_t i = 0; i < waiting_.size(); ++i) {
        Packed& p = waiting_[i];
        Entry& e = entry(p.id);
        if (!p.ok) {
            e.state = State::Failed;
            e.job = {};
            --inFlight_;
            continue;
        }
        if (upload(p)) {
            --inFlight_;
        } else {
            if (keep != i) waiting_[keep] = std::move(p); // self-move would empty the buffers
            ++keep;
        }
    }
    waiting_.resize(keep);

    // static objects that became drawable (their textures settled): tell the listener. Readiness
    // only changes with the material table's version.
    if (listener_ && !unannounced_.empty() && announcedVersion_ != materials_.version()) {
        announcedVersion_ = materials_.version();
        std::erase_if(unannounced_, [&](ObjectId id) {
            Entry& e = entries_[id];
            if (e.state != State::Resident || e.animated || e.announced) return true; // gone or done meanwhile
            if (!std::ranges::all_of(e.mesh.draws, [&](const GPUDraw& d) { return materials_.ready(d.material); })) return false;
            e.announced = true;
            listener_->objectReady(id, e.mesh);
            return true;
        });
    }

    // LRU eviction of objects not drawn for keepSeconds (time measured in frames)
    if (frame % 30 == 0) {
        const u64 keepFrames = u64(std::max(1.0, settings_.keepSeconds * framesPerSecond_));
        for (ObjectId id = 0; id < entries_.size(); ++id) {
            Entry& e = entries_[id];
            if (e.state == State::Resident && !e.pinned && !e.animated && e.lastUsed + keepFrames < frame) evict(id);
        }
    }
}

std::size_t MeshCache::pendingCount(JobPriority upTo) const {
    return std::size_t(std::ranges::count_if(entries_, [&](const Entry& e) { return e.state == State::Loading && e.priority <= upTo; }));
}

const GPUMesh* MeshCache::drawable(ObjectId id, u64 frame, JobPriority priority) {
    if (id == kNoObject) return nullptr;
    Entry& e = entry(id);
    e.lastUsed = frame;
    if (e.state == State::None || e.state == State::Loading) {
        request(id, priority);
        return nullptr;
    }
    if (e.state != State::Resident || e.animated) return nullptr;
    if (priority <= JobPriority::Near && !e.nearTextures) { // near now: the textures' full mip chains
        e.nearTextures = true;
        for (const MaterialId m : e.mesh.materials) materials_.prioritize(m, JobPriority::Near);
    }
    // Material readiness only changes with the material table's version: cache it per mesh
    // instead of walking every draw every frame.
    const u64 v = materials_.version();
    if (e.readyVersion != v) {
        e.readyVersion = v;
        e.ready = std::ranges::all_of(e.mesh.draws, [&](const GPUDraw& d) { return materials_.ready(d.material); });
    }
    return e.ready ? &e.mesh : nullptr;
}

const AnimatedDef* MeshCache::animated(ObjectId id, u64 frame, JobPriority priority) {
    if (id == kNoObject) return nullptr;
    Entry& e = entry(id);
    e.lastUsed = frame;
    if (e.state == State::None || e.state == State::Loading) {
        request(id, priority);
        return nullptr;
    }
    if (e.state != State::Resident || !e.animated) return nullptr;
    return lib_[id].anim.get();
}

} // namespace ots
