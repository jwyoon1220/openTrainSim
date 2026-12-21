#include "render/GPUScene.hpp"

#include "phx/core/Log.hpp"
#include "phx/gpu/Resources.hpp"
#include "phx/gpu/VulkanContext.hpp"

#include <algorithm>
#include <cstring>

namespace ots {

namespace {
constexpr u32 kBuckets = u32(DrawBucket::Count);
constexpr u32 kBlendCapacity = 4096; // BlendSort.comp sorts this many in one workgroup
constexpr u32 kRetireFrames = 4;
constexpr VkDeviceSize kHeader = 512; // GPUCullFrame, then the batch table

struct CullPush {
    u64 frame, instances, batches, objects, draws, counts, cmds, drawInstances, keys;
};
static_assert(sizeof(CullPush) <= 128);
struct SortPush {
    u64 counts, cmds, keys;
    u32 bucketCapacity, blendCapacity, blendBucket, sortedBucket;
};

void memoryBarrier(VkCommandBuffer cmd, VkPipelineStageFlags2 ss, VkAccessFlags2 sa, VkPipelineStageFlags2 ds, VkAccessFlags2 da) {
    VkMemoryBarrier2 b{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    b.srcStageMask = ss, b.srcAccessMask = sa, b.dstStageMask = ds, b.dstAccessMask = da;
    VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dep.memoryBarrierCount = 1;
    dep.pMemoryBarriers = &b;
    vkCmdPipelineBarrier2(cmd, &dep);
}
} // namespace

GPUScene::GPUScene(phx::VulkanContext& ctx, phx::Bindless& bindless, phx::UploadQueue& upload, MaterialTable& materials, u32 framesInFlight, Settings settings)
    : ctx_(ctx), bindless_(bindless), upload_(upload), materials_(materials), settings_(settings),
      instances_(ctx, settings.instanceCapacity, sizeof(GPUSceneInstance), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT),
      draws_(ctx, settings.drawCapacity, sizeof(GPUDrawRecord), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT) {
    frames_.resize(framesInFlight);
    // Opaque x2, blend input and sorted output, shadow x4. Sorted commands reuse input instances.
    const VkDeviceSize n = VkDeviceSize(kBuckets - 2) * settings.bucketCapacity + 2 * kBlendCapacity;
    for (Frame& f : frames_) {
        f.counts = phx::createBuffer(ctx, 64, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                                  VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                                     phx::MemoryUsage::DeviceLocal);
        f.cmds = phx::createBuffer(ctx, n * sizeof(VkDrawIndexedIndirectCommand), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT,
                                   phx::MemoryUsage::DeviceLocal);
        f.drawInstances = phx::createBuffer(ctx, n * sizeof(GPUDrawInstance), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, phx::MemoryUsage::DeviceLocal);
        f.keys = phx::createBuffer(ctx, kBlendCapacity * 8, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, phx::MemoryUsage::DeviceLocal);
        f.readback = phx::createBuffer(ctx, 64, VK_BUFFER_USAGE_TRANSFER_DST_BIT, phx::MemoryUsage::HostReadback);
    }
    ensureObjectCapacity(4095);
    cull_ = phx::createComputePipeline(ctx, bindless, "Cull.comp");
    sort_ = phx::createComputePipeline(ctx, bindless, "BlendSort.comp");
}

GPUScene::~GPUScene() {
    for (VkPipeline p : {cull_, sort_})
        if (p) vkDestroyPipeline(ctx_.device, p, nullptr);
    for (Frame& f : frames_)
        for (phx::Buffer* b : {&f.host, &f.counts, &f.cmds, &f.drawInstances, &f.keys, &f.readback}) phx::destroyBuffer(ctx_, *b);
    phx::destroyBuffer(ctx_, objectTable_);
    for (phx::Buffer& b : retired_) phx::destroyBuffer(ctx_, b);
}

// ---------------------------------------------------------------- batches

GPUScene::BatchId GPUScene::addBatch(const glm::dvec3& origin, std::span<const Placement> placements) {
    if (placements.empty()) return kNoBatch;
    phx::GPUHeap::Range range;
    if (!instances_.allocate(placements.size(), range)) {
        static bool warned = false;
        if (!warned) phx::log::warn("GPU scene: instance pool full ({} placements): raise its capacity", settings_.instanceCapacity);
        warned = true;
        return kNoBatch;
    }
    BatchId id;
    if (!freeBatches_.empty()) id = freeBatches_.back(), freeBatches_.pop_back();
    else id = BatchId(batches_.size()), batches_.emplace_back();
    Batch& b = batches_[id];
    b = {};
    b.origin = origin;
    b.range = range;
    b.pending.reserve(placements.size());
    for (const Placement& p : placements) {
        GPUSceneInstance s{};
        const glm::mat3& r = p.rotation;
        s.row0 = glm::vec4(r[0][0], r[1][0], r[2][0], p.position.x);
        s.row1 = glm::vec4(r[0][1], r[1][1], r[2][1], p.position.y);
        s.row2 = glm::vec4(r[0][2], r[1][2], r[2][2], p.position.z);
        s.object = p.object;
        s.lod = p.lod == kNoObject ? ~0u : p.lod;
        s.lodDistance = p.lodDistance;
        s.maxDistance = p.maxDistance;
        s.flags = p.caster ? kSceneCaster : 0u;
        s.brightness = p.brightness;
        b.pending.push_back(s);
        b.places.push_back({p.object, p.lod, p.lodDistance, p.maxDistance, p.position});
        b.radius = std::max(b.radius, glm::length(p.position));
        ensureObjectCapacity(std::max(p.object, p.lod == kNoObject ? 0u : p.lod));
    }
    return id;
}

void GPUScene::objectsNear(const glm::dvec3& camera, f64 range, std::vector<u8>& out) const {
    for (const Batch& b : batches_) {
        if (b.places.empty() || glm::length(b.origin - camera) - f64(b.radius) > range) continue;
        const glm::vec3 c(camera - b.origin);
        const f32 r2 = f32(range * range);
        for (const Place& p : b.places) {
            const glm::vec3 d = p.at - c;
            if (glm::dot(d, d) > r2 || (p.maxDistance > 0.0f && glm::length(d) > p.maxDistance)) continue;
            const ObjectId o = p.lod != kNoObject && glm::length(d) > p.lodDistance ? p.lod : p.object;
            if (out.size() <= o) out.resize(std::size_t(o) + 1, 0);
            out[o] = 1;
        }
    }
}

void GPUScene::removeBatch(BatchId id) {
    if (id >= batches_.size()) return;
    Batch& b = batches_[id];
    if (b.live) liveInstances_ -= u32(b.range.size);
    instances_.free(b.range, u32(frames_.size()) + 1); // no frame in flight reads it by then
    b = {};
    freeBatches_.push_back(id);
}

// ---------------------------------------------------------------- objects

void GPUScene::ensureObjectCapacity(ObjectId id) {
    if (id == kNoObject || id < objects_.size()) return;
    std::size_t n = std::max<std::size_t>(4096, objects_.size());
    while (n <= id) n *= 2;
    objects_.resize(n, GPUObjectEntry{});
    published_.resize(n);
    // a bigger device table: written whole on the next update; the old one lives until no
    // frame in flight can read it
    if (objectTable_.buffer) retired_.push_back(objectTable_), retireFrames_ = kRetireFrames;
    objectTable_ = phx::createBuffer(ctx_, n * sizeof(GPUObjectEntry), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                     phx::MemoryUsage::DeviceLocal);
    objectTableRebuilt_ = true;
}

void GPUScene::objectReady(ObjectId id, const GPUMesh& mesh) {
    if (mesh.draws.empty()) return;
    ensureObjectCapacity(id);
    Published& p = published_[id];
    if (p.draws.valid()) objectGone(id);
    if (!draws_.allocate(mesh.draws.size(), p.draws)) {
        static bool warned = false;
        if (!warned) phx::log::warn("GPU scene: draw table full ({} draws): raise its capacity", settings_.drawCapacity);
        warned = true;
        return;
    }
    p.pending.clear();
    for (const GPUDraw& d : mesh.draws) {
        const AlphaMode m = materials_.mode(d.material);
        const u32 mode = m == AlphaMode::Blend ? kDrawBlend : m == AlphaMode::Additive ? kDrawAdditive : kDrawOpaque;
        GPUDrawRecord r{d.indexCount, d.firstIndex, i32(d.vertexOffset), d.material, (d.doubleSided ? kDrawDoubleSided : 0u) | mode, {}, {}, {}};
        for (u32 k = 0; k < kLodLevels; ++k) r.lodFirst[k] = d.lodFirst[k], r.lodCount[k] = d.lodCount[k], r.lodError[k] = d.lodError[k];
        p.pending.push_back(r);
    }
    pendingDraws_.push_back(id);
    GPUObjectEntry& e = objects_[id];
    e = {};
    e.sphere = glm::vec4(mesh.center, mesh.radius);
    ++stats_.objects, stats_.draws += u32(mesh.draws.size());
    // the entry goes live with its draws (update(): same frame's uploads, before the cull)
}

void GPUScene::objectGone(ObjectId id) {
    if (id >= published_.size() || !published_[id].draws.valid()) return;
    Published& p = published_[id];
    --stats_.objects, stats_.draws -= u32(p.draws.size);
    draws_.free(p.draws, u32(frames_.size()) + 1);
    if (!p.pending.empty()) std::erase(pendingDraws_, id); // (only a still-pending one is in the list)
    p.pending.clear();
    objects_[id].drawCount = 0, objects_[id].firstDraw = 0;
    dirtyObjects_.push_back(id);
}

void GPUScene::writeObject(ObjectId id) { dirtyObjects_.push_back(id); }

void GPUScene::update() {
    instances_.retireFrame();
    draws_.retireFrame();
    if (retireFrames_ && --retireFrames_ == 0) {
        for (phx::Buffer& b : retired_) phx::destroyBuffer(ctx_, b);
        retired_.clear();
    }
    // draws of newly drawable objects, then their entries
    for (std::size_t i = 0; i < pendingDraws_.size();) {
        const ObjectId id = pendingDraws_[i];
        Published& p = published_[id];
        if (!upload_.uploadBuffer(draws_.buffer().buffer, p.draws.offset * sizeof(GPUDrawRecord), p.pending.data(), p.pending.size() * sizeof(GPUDrawRecord))) break;
        objects_[id].firstDraw = u32(p.draws.offset), objects_[id].drawCount = u32(p.pending.size());
        p.pending.clear();
        writeObject(id);
        pendingDraws_[i] = pendingDraws_.back(), pendingDraws_.pop_back();
    }
    if (objectTableRebuilt_) {
        if (upload_.uploadBuffer(objectTable_.buffer, 0, objects_.data(), objects_.size() * sizeof(GPUObjectEntry))) objectTableRebuilt_ = false, dirtyObjects_.clear();
    } else {
        std::ranges::sort(dirtyObjects_);
        dirtyObjects_.erase(std::unique(dirtyObjects_.begin(), dirtyObjects_.end()), dirtyObjects_.end());
        std::size_t done = 0;
        for (; done < dirtyObjects_.size();) {
            const ObjectId id = dirtyObjects_[done];
            std::size_t end = done + 1;
            while (end < dirtyObjects_.size() && dirtyObjects_[end] == dirtyObjects_[end - 1] + 1) ++end;
            const auto upload = [&](std::size_t count) {
                return upload_.uploadBuffer(objectTable_.buffer, VkDeviceSize(id) * sizeof(GPUObjectEntry), &objects_[id], count * sizeof(GPUObjectEntry));
            };
            if (upload(end - done)) done = end;
            else if (end > done + 1 && upload(1)) ++done;
            else break;
        }
        dirtyObjects_.erase(dirtyObjects_.begin(), dirtyObjects_.begin() + std::ptrdiff_t(done));
    }
    // batches waiting for their instances
    for (Batch& b : batches_) {
        if (b.live || b.pending.empty()) continue;
        if (!upload_.uploadBuffer(instances_.buffer().buffer, b.range.offset * sizeof(GPUSceneInstance), b.pending.data(), b.pending.size() * sizeof(GPUSceneInstance)))
            break;
        std::vector<GPUSceneInstance>().swap(b.pending);
        b.live = true;
        liveInstances_ += u32(b.range.size);
    }
}

// ---------------------------------------------------------------- per frame

void GPUScene::ensureHost(Frame& f, u32 batches) {
    if (f.host.buffer && batches <= f.batchCapacity) return;
    phx::destroyBuffer(ctx_, f.host);
    f.batchCapacity = std::max(batches * 3 / 2, 256u);
    f.host = phx::createBuffer(ctx_, kHeader + VkDeviceSize(f.batchCapacity) * sizeof(GPUSceneBatch), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, phx::MemoryUsage::HostUpload);
}

void GPUScene::prepare(u32 slot, const View& v) {
    Frame& f = frames_[slot];
    // the counts this slot's previous frame drew (statistics)
    if (f.readable) {
        vmaInvalidateAllocation(ctx_.allocator, f.readback.allocation, 0, VK_WHOLE_SIZE);
        std::memcpy(stats_.drawn.data(), f.readback.mapped, sizeof(stats_.drawn));
    }
    ensureHost(f, u32(batches_.size() - freeBatches_.size()));
    static_assert(sizeof(GPUCullFrame) <= kHeader);
    GPUCullFrame cf{};
    cf.planes = v.planes;
    auto* table = reinterpret_cast<GPUSceneBatch*>(static_cast<u8*>(f.host.mapped) + kHeader);
    u32 n = 0, prefix = 0;
    for (const Batch& b : batches_) {
        if (!b.live) continue;
        GPUSceneBatch& t = table[n++];
        t.first = u32(b.range.offset), t.count = u32(b.range.size), t.prefix = prefix, t.pad = 0;
        t.offset = glm::vec4(glm::vec3(b.origin - v.camera), 0.0f);
        prefix += t.count;
    }
    cf.params = glm::vec4(v.viewDistance, v.curvature, f32(v.cascades), f32(prefix));
    cf.cascadeCenter = v.cascadeCenter, cf.cascadeX = v.cascadeX, cf.cascadeY = v.cascadeY, cf.cascadeZ = v.cascadeZ;
    cf.prevViewProj = v.prevViewProj;
    cf.cameraMotion = glm::vec4(v.cameraMotion, 0.0f);
    cf.hiz = glm::vec4(f32(v.hizSlot), f32(v.hizSize.width), f32(v.hizSize.height), f32(v.hizLevels));
    cf.lod = glm::vec4(v.pixelsPerMetre, 1.0f, 4.0f, v.minPixels);
    cf.batches = n, cf.bucketCapacity = settings_.bucketCapacity, cf.blendCapacity = kBlendCapacity, cf.backfaceCulling = v.backfaceCulling ? 1u : 0u;
    std::memcpy(f.host.mapped, &cf, sizeof(cf));
    vmaFlushAllocation(ctx_.allocator, f.host.allocation, 0, kHeader + VkDeviceSize(n) * sizeof(GPUSceneBatch));
    f.batches = n, f.instances = prefix;
    stats_.batches = n, stats_.instances = prefix;
}

void GPUScene::recordCull(VkCommandBuffer cmd, u32 slot) {
    Frame& f = frames_[slot];
    vkCmdFillBuffer(cmd, f.counts.buffer, 0, 64, 0);
    memoryBarrier(cmd, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                  VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, bindless_.pipelineLayout, 0, 1, &bindless_.set, 0, nullptr);
    if (f.instances) {
        CullPush pc{f.host.address,          instances_.buffer().address, f.host.address + kHeader, objectTable_.address, draws_.buffer().address,
                    f.counts.address,        f.cmds.address,              f.drawInstances.address, f.keys.address};
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, cull_);
        vkCmdPushConstants(cmd, bindless_.pipelineLayout, VK_SHADER_STAGE_ALL, 0, sizeof(pc), &pc);
        vkCmdDispatch(cmd, (f.instances + 63) / 64, 1, 1);
        memoryBarrier(cmd, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                      VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
        SortPush sp{f.counts.address, f.cmds.address, f.keys.address, settings_.bucketCapacity, kBlendCapacity, u32(DrawBucket::Blend), u32(DrawBucket::BlendSorted)};
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, sort_);
        vkCmdPushConstants(cmd, bindless_.pipelineLayout, VK_SHADER_STAGE_ALL, 0, sizeof(sp), &sp);
        vkCmdDispatch(cmd, 1, 1, 1);
    }
    memoryBarrier(cmd, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                  VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                  VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_TRANSFER_READ_BIT);
    // the counts, for the statistics (read when this slot comes round again)
    const VkBufferCopy copy{0, 0, 64};
    vkCmdCopyBuffer(cmd, f.counts.buffer, f.readback.buffer, 1, &copy);
    f.readable = true;
}

void GPUScene::draw(VkCommandBuffer cmd, u32 slot, DrawBucket bucket, PushConstants pc) const {
    const Frame& f = frames_[slot];
    if (!f.instances) return;
    pc.drawInstances = f.drawInstances.address;
    pc.scene = instances_.buffer().address;
    pc.batches = f.host.address + kHeader;
    vkCmdPushConstants(cmd, bindless_.pipelineLayout, VK_SHADER_STAGE_ALL, 0, sizeof(pc), &pc);
    const u32 b = u32(bucket);
    const u32 blend = u32(DrawBucket::Blend), shadow = u32(DrawBucket::Shadow0);
    const u32 max = b >= blend && b < shadow ? kBlendCapacity : settings_.bucketCapacity;
    const VkDeviceSize first = VkDeviceSize(std::min(b, blend) + (b > shadow ? b - shadow : 0u)) * settings_.bucketCapacity
                             + (std::clamp(b, blend, shadow) - blend) * kBlendCapacity;
    vkCmdDrawIndexedIndirectCount(cmd, f.cmds.buffer, first * sizeof(VkDrawIndexedIndirectCommand), f.counts.buffer,
                                  VkDeviceSize(b) * sizeof(u32), max, sizeof(VkDrawIndexedIndirectCommand));
}

GPUScene::Source GPUScene::source(u32 slot) const {
    const Frame& f = frames_[slot];
    if (!f.instances) return {};
    return {instances_.buffer().address, f.host.address + kHeader, f.batches, f.instances};
}

void GPUScene::reloadPipelines() {
    if (cull_) vkDestroyPipeline(ctx_.device, cull_, nullptr);
    cull_ = phx::createComputePipeline(ctx_, bindless_, "Cull.comp");
    if (sort_) vkDestroyPipeline(ctx_.device, sort_, nullptr);
    sort_ = phx::createComputePipeline(ctx_, bindless_, "BlendSort.comp");
}

} // namespace ots
