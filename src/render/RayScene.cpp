#include "phx/memory/LinearAllocator.hpp"
#include "render/RayScene.hpp"

#include "phx/core/Log.hpp"
#include "phx/gpu/VulkanContext.hpp"

#include <algorithm>
#include <cstring>

namespace ots {

namespace {

struct InstancesPush {
    u64 instances, batches, objects, out, counter;
    u32 batchCount, instanceCount, capacity;
    f32 range;
    u32 objectCount; // entries of the object table (placements of objects past it: no BLAS)
};

void memoryBarrier(VkCommandBuffer cmd, VkPipelineStageFlags2 ss, VkAccessFlags2 sa, VkPipelineStageFlags2 ds, VkAccessFlags2 da) {
    VkMemoryBarrier2 b{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    b.srcStageMask = ss, b.srcAccessMask = sa, b.dstStageMask = ds, b.dstAccessMask = da;
    VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dep.memoryBarrierCount = 1;
    dep.pMemoryBarriers = &b;
    vkCmdPipelineBarrier2(cmd, &dep);
}

constexpr auto kBuild = VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR;
constexpr auto kAsWrite = VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
constexpr auto kAsRead = VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR;

VkDeviceAddress asAddress(VkDevice device, VkAccelerationStructureKHR as) {
    VkAccelerationStructureDeviceAddressInfoKHR ai{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR};
    ai.accelerationStructure = as;
    return vkGetAccelerationStructureDeviceAddressKHR(device, &ai);
}

} // namespace

RayScene::RayScene(phx::VulkanContext& ctx, phx::Bindless& bindless, phx::UploadQueue& upload, const MeshCache& meshes, MaterialTable& materials, u32 framesInFlight,
                   Settings settings)
    : ctx_(ctx), bindless_(bindless), upload_(upload), meshes_(meshes), materials_(materials), settings_(settings),
      geometries_(ctx, settings.geometryCapacity, sizeof(GPURayGeometry), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT), framesInFlight_(framesInFlight) {
    // the per-frame TLAS: sized once for the instance capacity
    VkAccelerationStructureGeometryKHR g{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
    g.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
    g.geometry.instances = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR};
    VkAccelerationStructureBuildGeometryInfoKHR bi{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR};
    bi.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
    bi.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR;
    bi.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
    bi.geometryCount = 1;
    bi.pGeometries = &g;
    VkAccelerationStructureBuildSizesInfoKHR sizes{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
    vkGetAccelerationStructureBuildSizesKHR(ctx.device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &bi, &settings_.instanceCapacity, &sizes);
    frames_.resize(framesInFlight);
    for (Frame& f : frames_) {
        f.instances = phx::createBuffer(ctx, VkDeviceSize(settings_.instanceCapacity) * sizeof(VkAccelerationStructureInstanceKHR),
                                        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                        phx::MemoryUsage::DeviceLocal);
        f.tlasBuffer = phx::createBuffer(ctx, sizes.accelerationStructureSize, VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR, phx::MemoryUsage::DeviceLocal);
        f.scratch = phx::createBuffer(ctx, sizes.buildScratchSize + ctx.caps.scratchAlignment, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, phx::MemoryUsage::DeviceLocal);
        f.counter = phx::createBuffer(ctx, 16, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, phx::MemoryUsage::DeviceLocal);
        VkAccelerationStructureCreateInfoKHR ci{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR};
        ci.buffer = f.tlasBuffer.buffer;
        ci.size = sizes.accelerationStructureSize;
        ci.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
        VK_CHECK(vkCreateAccelerationStructureKHR(ctx.device, &ci, nullptr, &f.tlas));
        f.tlasAddress = asAddress(ctx.device, f.tlas);
    }
    ensureObjectCapacity(4096);
    instancesPipeline_ = phx::createComputePipeline(ctx, bindless, "RayInstances.comp");
}

RayScene::~RayScene() {
    vkDeviceWaitIdle(ctx_.device);
    for (Blas& b : blas_) retire(b);
    for (Retired& r : retired_) {
        if (r.blas.handle) vkDestroyAccelerationStructureKHR(ctx_.device, r.blas.handle, nullptr);
        phx::destroyBuffer(ctx_, r.blas.buffer);
    }
    for (Frame& f : frames_) {
        if (f.tlas) vkDestroyAccelerationStructureKHR(ctx_.device, f.tlas, nullptr);
        for (phx::Buffer* b : {&f.instances, &f.tlasBuffer, &f.scratch, &f.counter}) phx::destroyBuffer(ctx_, *b);
    }
    for (phx::Buffer& b : oldTables_) phx::destroyBuffer(ctx_, b);
    phx::destroyBuffer(ctx_, objects_);
    phx::destroyBuffer(ctx_, scratch_);
    if (instancesPipeline_) vkDestroyPipeline(ctx_.device, instancesPipeline_, nullptr);
}

void RayScene::ensureObjectCapacity(ObjectId id) {
    if (id < objectCapacity_) return;
    const u32 capacity = std::max<u32>(objectCapacity_ * 2, (id + 1) * 3 / 2 + 1024);
    phx::Buffer table = phx::createBuffer(ctx_, VkDeviceSize(capacity) * sizeof(GPURayObject), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                          phx::MemoryUsage::DeviceLocal);
    shadow_.resize(capacity, GPURayObject{});
    uploadAllObjects_ = true; // (filled from shadow_ by the next record)
    if (objects_.buffer) {
        oldTables_.push_back(objects_); // (frames in flight still read it)
        oldTableFrames_ = framesInFlight_ + 1;
    }
    objects_ = table;
    objectCapacity_ = capacity;
    blas_.resize(capacity);
}

void RayScene::ensureScratch(VkDeviceSize bytes) {
    if (scratch_.size >= bytes) return;
    // (the builds of an earlier frame may still read it: a new one, the old one retired with the frames)
    if (scratch_.buffer) {
        oldTables_.push_back(scratch_);
        oldTableFrames_ = framesInFlight_ + 1;
    }
    scratch_ = phx::createBuffer(ctx_, std::max<VkDeviceSize>(bytes * 3 / 2, 16u << 20), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, phx::MemoryUsage::DeviceLocal);
}

void RayScene::retire(Blas& b) {
    if (b.records.valid()) geometries_.free(b.records, framesInFlight_ + 1);
    if (b.handle) {
        stats_.blasBytes -= b.buffer.size;
        --stats_.objects;
        retired_.push_back({b, framesInFlight_ + 1});
    }
    b = {};
}

// ---------------------------------------------------------------- objects

void RayScene::objectReady(ObjectId id, const GPUMesh& mesh) {
    objectGone(id); // (made again)
    Pending p;
    p.id = id;
    p.sphere = glm::vec4(mesh.center, mesh.radius);
    const VkDeviceAddress vertices = meshes_.vertexHeap().buffer().address, indices = meshes_.indexHeap().buffer().address;
    const u64 vertexEnd = mesh.vertices.offset + mesh.vertices.size;
    for (const GPUDraw& d : mesh.draws) {
        const AlphaMode mode = materials_.mode(d.material);
        if (mode == AlphaMode::Additive || d.indexCount < 3 || d.vertexOffset >= vertexEnd) continue; // (light itself: no surface)
        VkAccelerationStructureGeometryKHR g{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
        g.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
        g.flags = mode == AlphaMode::Opaque ? VK_GEOMETRY_OPAQUE_BIT_KHR : VK_GEOMETRY_NO_DUPLICATE_ANY_HIT_INVOCATION_BIT_KHR;
        VkAccelerationStructureGeometryTrianglesDataKHR& t = g.geometry.triangles;
        t = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR};
        t.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
        t.vertexData.deviceAddress = vertices + VkDeviceAddress(d.vertexOffset) * sizeof(GPUVertex);
        t.vertexStride = sizeof(GPUVertex);
        t.maxVertex = u32(vertexEnd - d.vertexOffset - 1);
        t.indexType = VK_INDEX_TYPE_UINT16;
        t.indexData.deviceAddress = indices + VkDeviceAddress(d.firstIndex) * sizeof(u16);
        p.geometries.push_back(g);
        p.primitives.push_back(d.indexCount / 3);
        p.ranges.push_back({d.indexCount / 3, 0, 0, 0});
        p.records.push_back({d.firstIndex, i32(d.vertexOffset), d.material, (d.doubleSided ? kRayDoubleSided : 0u) | (mode == AlphaMode::Opaque ? 0u : kRayAlphaTested)});
        p.triangles += d.indexCount / 3;
    }
    if (p.geometries.empty()) return;
    ready_[id] = p;
    if (wanted(id)) enqueue(std::move(p));
}

void RayScene::enqueue(Pending p) {
    const ObjectId id = p.id;
    ++stats_.pending;
    if (queued_.size() <= id) queued_.resize(std::size_t(id) + 1, 0), queuedGeneration_.resize(std::size_t(id) + 1, 0);
    queued_[id] = 1;
    p.generation = queuedGeneration_[id];
    pending_.push_back(std::move(p));
}

void RayScene::setWanted(std::vector<u8> wanted) {
    wanted_ = std::move(wanted);
    wantedKnown_ = true;
    constexpr u8 kIdleCalls = 4; // (called every 30 frames: ~2 s out of range)
    for (auto& [id, p] : ready_) {
        const bool near = this->wanted(id);
        const bool built = id < objectCapacity_ && blas_[id].handle;
        const bool queued = id < queued_.size() && queued_[id];
        if (idle_.size() <= id) idle_.resize(std::size_t(id) + 1, 0);
        if (near) {
            idle_[id] = 0;
            if (!built && !queued) enqueue(p);
        } else if (queued) { // not built yet and no longer near: dropped (as objectGone)
            queued_[id] = 0;
            ++queuedGeneration_[id];
            --stats_.pending;
        } else if (built && ++idle_[id] >= kIdleCalls) {
            idle_[id] = 0;
            shadow_[id] = {};
            dirtyObjects_.push_back(id);
            retire(blas_[id]);
        }
    }
}

void RayScene::objectGone(ObjectId id) {
    ready_.erase(id);
    if (id < queued_.size() && queued_[id]) { // its queued build is dropped where it stands (update() skips it)
        queued_[id] = 0;
        ++queuedGeneration_[id];
        --stats_.pending;
    }
    if (id < objectCapacity_ && blas_[id].handle) {
        shadow_[id] = {};
        dirtyObjects_.push_back(id);
        retire(blas_[id]);
    }
}

// ---------------------------------------------------------------- per frame

void RayScene::update() {
    geometries_.retireFrame();
    for (auto it = retired_.begin(); it != retired_.end();)
        if (--it->frames == 0) {
            if (it->blas.handle) vkDestroyAccelerationStructureKHR(ctx_.device, it->blas.handle, nullptr);
            phx::destroyBuffer(ctx_, it->blas.buffer);
            it = retired_.erase(it);
        } else {
            ++it;
        }
    if (oldTableFrames_ && --oldTableFrames_ == 0) {
        for (phx::Buffer& b : oldTables_) phx::destroyBuffer(ctx_, b);
        oldTables_.clear();
    }
    // this frame's builds: their records uploaded first (they are read through the TLAS)
    building_.clear();
    u64 triangles = 0;
    while (!pending_.empty() && (building_.empty() || triangles + pending_.front().triangles <= settings_.trianglesPerFrame)) {
        Pending& p = pending_.front();
        if (p.generation != queuedGeneration_[p.id]) { // dropped (objectGone)
            pending_.pop_front();
            continue;
        }
        ensureObjectCapacity(p.id);
        Blas& b = blas_[p.id];
        if (!geometries_.allocate(p.records.size(), b.records)) {
            static bool warned = false;
            if (!warned) phx::log::warn("Ray scene: hit record heap full ({} records)", settings_.geometryCapacity);
            warned = true;
            queued_[p.id] = 0;
            pending_.pop_front();
            --stats_.pending;
            continue;
        }
        if (!upload_.uploadBuffer(geometries_.buffer().buffer, b.records.offset * sizeof(GPURayGeometry), p.records.data(), p.records.size() * sizeof(GPURayGeometry))) {
            geometries_.free(b.records, 0);
            b.records = {};
            break; // next frame
        }
        triangles += p.triangles;
        queued_[p.id] = 0;
        building_.push_back(std::move(p));
        pending_.pop_front();
        --stats_.pending;
    }
}

void RayScene::record(VkCommandBuffer cmd, u32 slot, const GPUScene::Source& scene, std::span<const RayItem> moving) {
    phx::mem::ScratchScope frameTemp; // (the render thread's scratch: this function's temporaries)
    // 1. the new objects' BLAS (the uploads of their records and meshes are recorded before)
    if (!building_.empty()) {
        std::pmr::vector<VkAccelerationStructureBuildGeometryInfoKHR> infos(building_.size(), &frameTemp.arena());
        std::pmr::vector<const VkAccelerationStructureBuildRangeInfoKHR*> ranges(building_.size(), &frameTemp.arena());
        std::pmr::vector<VkDeviceSize> scratchAt(building_.size(), &frameTemp.arena());
        VkDeviceSize scratchBytes = 0;
        const VkDeviceSize align = ctx_.caps.scratchAlignment;
        for (std::size_t i = 0; i < building_.size(); ++i) {
            Pending& p = building_[i];
            VkAccelerationStructureBuildGeometryInfoKHR& bi = infos[i];
            bi = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR};
            bi.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
            bi.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
            bi.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
            bi.geometryCount = u32(p.geometries.size());
            bi.pGeometries = p.geometries.data();
            VkAccelerationStructureBuildSizesInfoKHR sizes{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
            vkGetAccelerationStructureBuildSizesKHR(ctx_.device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &bi, p.primitives.data(), &sizes);
            Blas& b = blas_[p.id];
            b.buffer = phx::createBuffer(ctx_, sizes.accelerationStructureSize, VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR, phx::MemoryUsage::DeviceLocal);
            VkAccelerationStructureCreateInfoKHR ci{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR};
            ci.buffer = b.buffer.buffer;
            ci.size = sizes.accelerationStructureSize;
            ci.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
            VK_CHECK(vkCreateAccelerationStructureKHR(ctx_.device, &ci, nullptr, &b.handle));
            bi.dstAccelerationStructure = b.handle;
            scratchAt[i] = scratchBytes;
            scratchBytes += (sizes.buildScratchSize + align - 1) / align * align;
            ranges[i] = p.ranges.data();
            stats_.blasBytes += b.buffer.size;
            stats_.triangles += p.triangles;
            ++stats_.objects;
            GPURayObject& o = shadow_[p.id];
            dirtyObjects_.push_back(p.id);
            o.blas = asAddress(ctx_.device, b.handle);
            o.firstGeometry = u32(b.records.offset);
            o.sphere = p.sphere;
        }
        ensureScratch(scratchBytes + align);
        const VkDeviceAddress base = (scratch_.address + align - 1) / align * align;
        for (std::size_t i = 0; i < infos.size(); ++i) infos[i].scratchData.deviceAddress = base + scratchAt[i];
        memoryBarrier(cmd, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT | kBuild, VK_ACCESS_2_TRANSFER_WRITE_BIT | kAsWrite, kBuild,
                      VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR | kAsWrite | VK_ACCESS_2_SHADER_READ_BIT);
        vkCmdBuildAccelerationStructuresKHR(cmd, u32(infos.size()), infos.data(), ranges.data());
        building_.clear();
    }
    flushObjects(cmd); // (this frame's view of the object table, in GPU order)
    // 2. this frame's instances: the placements near the camera whose object has a BLAS
    Frame& f = frames_[slot];
    vkCmdFillBuffer(cmd, f.instances.buffer, 0, VK_WHOLE_SIZE, 0); // (zero: an inactive instance)
    vkCmdFillBuffer(cmd, f.counter.buffer, 0, 16, 0);
    // the moving objects into the last slots (the compute pass fills the ones before)
    const u32 placed = settings_.instanceCapacity - settings_.movingCapacity;
    std::pmr::vector<VkAccelerationStructureInstanceKHR> dyn(&frameTemp.arena());
    dyn.reserve(std::min<std::size_t>(moving.size(), settings_.movingCapacity));
    for (const RayItem& it : moving) {
        if (dyn.size() >= settings_.movingCapacity) break;
        if (it.object >= objectCapacity_ || !blas_[it.object].handle) continue;
        const GPURayObject& o = shadow_[it.object];
        VkAccelerationStructureInstanceKHR in{};
        for (int c = 0; c < 4; ++c) in.transform.matrix[0][c] = it.row0[c], in.transform.matrix[1][c] = it.row1[c], in.transform.matrix[2][c] = it.row2[c];
        const glm::mat3 rot = glm::transpose(glm::mat3(glm::vec3(it.row0), glm::vec3(it.row1), glm::vec3(it.row2)));
        in.instanceCustomIndex = o.firstGeometry & 0xFFFFFFu;
        in.mask = 0xFF;
        in.flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR | (glm::determinant(rot) < 0.0f ? u32(VK_GEOMETRY_INSTANCE_TRIANGLE_FLIP_FACING_BIT_KHR) : 0u);
        in.accelerationStructureReference = o.blas;
        dyn.push_back(in);
    }
    if (!dyn.empty()) {
        memoryBarrier(cmd, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        vkCmdUpdateBuffer(cmd, f.instances.buffer, VkDeviceSize(placed) * sizeof(VkAccelerationStructureInstanceKHR), dyn.size() * sizeof(VkAccelerationStructureInstanceKHR),
                          dyn.data());
    }
    memoryBarrier(cmd, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT | kBuild, VK_ACCESS_2_TRANSFER_WRITE_BIT | kAsWrite, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                  VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
    if (scene.instanceCount) {
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, bindless_.pipelineLayout, 0, 1, &bindless_.set, 0, nullptr);
        InstancesPush pc{scene.instances, scene.batches, objects_.address, f.instances.address, f.counter.address, scene.batchCount, scene.instanceCount,
                         placed, settings_.range, objectCapacity_};
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, instancesPipeline_);
        vkCmdPushConstants(cmd, bindless_.pipelineLayout, VK_SHADER_STAGE_ALL, 0, sizeof(pc), &pc);
        vkCmdDispatch(cmd, (scene.instanceCount + 63) / 64, 1, 1);
    }
    memoryBarrier(cmd, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, kBuild, VK_ACCESS_2_SHADER_READ_BIT | kAsRead);
    // 3. the TLAS over all instance slots (the unused ones are inactive)
    VkAccelerationStructureGeometryKHR g{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
    g.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
    g.geometry.instances = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR};
    g.geometry.instances.data.deviceAddress = f.instances.address;
    VkAccelerationStructureBuildGeometryInfoKHR bi{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR};
    bi.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
    bi.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR;
    bi.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
    bi.geometryCount = 1;
    bi.pGeometries = &g;
    bi.dstAccelerationStructure = f.tlas;
    const VkDeviceSize align = ctx_.caps.scratchAlignment;
    bi.scratchData.deviceAddress = (f.scratch.address + align - 1) / align * align;
    const VkAccelerationStructureBuildRangeInfoKHR range{settings_.instanceCapacity, 0, 0, 0};
    const VkAccelerationStructureBuildRangeInfoKHR* ranges = &range;
    vkCmdBuildAccelerationStructuresKHR(cmd, 1, &bi, &ranges);
    memoryBarrier(cmd, kBuild, kAsWrite, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, kAsRead);
}

void RayScene::flushObjects(VkCommandBuffer cmd) {
    if (!uploadAllObjects_ && dirtyObjects_.empty()) return;
    // earlier frames' reads of the table (the instances pass) before these writes
    memoryBarrier(cmd, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                  VK_ACCESS_2_TRANSFER_WRITE_BIT);
    constexpr VkDeviceSize kChunk = 65536; // vkCmdUpdateBuffer's limit
    if (uploadAllObjects_) {
        const VkDeviceSize bytes = VkDeviceSize(shadow_.size()) * sizeof(GPURayObject);
        for (VkDeviceSize at = 0; at < bytes; at += kChunk)
            vkCmdUpdateBuffer(cmd, objects_.buffer, at, std::min(kChunk, bytes - at), reinterpret_cast<const u8*>(shadow_.data()) + at);
    } else {
        std::ranges::sort(dirtyObjects_);
        const auto end = std::unique(dirtyObjects_.begin(), dirtyObjects_.end());
        for (auto it = dirtyObjects_.begin(); it != end;) { // runs of neighbouring entries in one update
            auto run = it + 1;
            while (run != end && *run == *(run - 1) + 1 && VkDeviceSize(run - it + 1) * sizeof(GPURayObject) <= kChunk) ++run;
            vkCmdUpdateBuffer(cmd, objects_.buffer, VkDeviceSize(*it) * sizeof(GPURayObject), VkDeviceSize(run - it) * sizeof(GPURayObject), &shadow_[*it]);
            it = run;
        }
    }
    uploadAllObjects_ = false;
    dirtyObjects_.clear();
}

void RayScene::reloadPipelines() {
    if (instancesPipeline_) vkDestroyPipeline(ctx_.device, instancesPipeline_, nullptr);
    instancesPipeline_ = phx::createComputePipeline(ctx_, bindless_, "RayInstances.comp");
}

} // namespace ots
