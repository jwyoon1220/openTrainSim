#include "render/GlobalIllumination.hpp"

#include "render/GPUTypes.hpp"

#include "phx/gpu/VulkanContext.hpp"

#include <glm/gtc/quaternion.hpp>

#include <cmath>
#include <cstring>

namespace ots {

namespace {

struct GIPush {
    u64 frame, volume, materials;
    u32 reset;
};

constexpr u32 kZWrap = 8; // atlas layout (shaders/GI.glsl GI_ZWRAP)
constexpr u32 kIrrTile = 8, kVisTile = 16;
constexpr u32 kProbes = GlobalIllumination::kDims.x * GlobalIllumination::kDims.y * GlobalIllumination::kDims.z;

void memoryBarrier(VkCommandBuffer cmd, VkPipelineStageFlags2 ss, VkAccessFlags2 sa, VkPipelineStageFlags2 ds, VkAccessFlags2 da) {
    VkMemoryBarrier2 b{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    b.srcStageMask = ss, b.srcAccessMask = sa, b.dstStageMask = ds, b.dstAccessMask = da;
    VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dep.memoryBarrierCount = 1;
    dep.pMemoryBarriers = &b;
    vkCmdPipelineBarrier2(cmd, &dep);
}

i32 floorDiv(double x, double s) { return i32(std::floor(x / s)); }
i32 wrap(i32 x, i32 d) { return ((x % d) + d) % d; }
glm::ivec4 wrap3(const glm::ivec3& x) {
    const glm::ivec3 d(GlobalIllumination::kDims);
    return {wrap(x.x, d.x), wrap(x.y, d.y), wrap(x.z, d.z), 0};
}

} // namespace

GlobalIllumination::GlobalIllumination(phx::VulkanContext& ctx, phx::Bindless& bindless, u32 framesInFlight, u32 storageBase)
    : ctx_(ctx), bindless_(bindless), storageBase_(storageBase) {
    const VkExtent2D tiles{kDims.x * kZWrap, kDims.y * (kDims.z / kZWrap)};
    for (u32 k = 0; k < kCascades; ++k) {
        Cascade& c = cascades_[k];
        constexpr VkImageUsageFlags usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        c.irradiance = phx::createImage2D(ctx, {tiles.width * kIrrTile, tiles.height * kIrrTile}, VK_FORMAT_R16G16B16A16_SFLOAT, usage);
        c.visibility = phx::createImage2D(ctx, {tiles.width * kVisTile, tiles.height * kVisTile}, VK_FORMAT_R16G16B16A16_SFLOAT, usage);
        c.irradianceSlot = bindless.allocateSampled();
        c.visibilitySlot = bindless.allocateSampled();
        bindless.setSampled(c.irradianceSlot, c.irradiance.view, VK_IMAGE_LAYOUT_GENERAL);
        bindless.setSampled(c.visibilitySlot, c.visibility.view, VK_IMAGE_LAYOUT_GENERAL);
        bindless.setStorage(storageBase + 2 * k, c.irradiance.view);
        bindless.setStorage(storageBase + 2 * k + 1, c.visibility.view);
        c.state = phx::createBuffer(ctx, kProbes * sizeof(u32), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, phx::MemoryUsage::DeviceLocal);
        c.rays = phx::createBuffer(ctx, VkDeviceSize(kProbes) * kRays * 8, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, phx::MemoryUsage::DeviceLocal);
    }
    // (the list is rebuilt every frame on the queue, after the last frame's trace and update)
    due_ = phx::createBuffer(ctx, 16 + VkDeviceSize(kProbes) * kCascades * sizeof(u32),
                             VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, phx::MemoryUsage::DeviceLocal);
    volumes_.resize(framesInFlight);
    for (phx::Buffer& b : volumes_) b = phx::createBuffer(ctx, sizeof(GPUGIVolume), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, phx::MemoryUsage::HostUpload);
    reloadPipelines();
}

GlobalIllumination::~GlobalIllumination() {
    for (VkPipeline p : {scroll_, trace_, update_})
        if (p) vkDestroyPipeline(ctx_.device, p, nullptr);
    for (Cascade& c : cascades_) {
        phx::destroyImage(ctx_, c.irradiance);
        phx::destroyImage(ctx_, c.visibility);
        bindless_.freeSampled(c.irradianceSlot);
        bindless_.freeSampled(c.visibilitySlot);
        phx::destroyBuffer(ctx_, c.state);
        phx::destroyBuffer(ctx_, c.rays);
    }
    for (phx::Buffer& b : volumes_) phx::destroyBuffer(ctx_, b);
    phx::destroyBuffer(ctx_, due_);
}

void GlobalIllumination::reloadPipelines() {
    for (VkPipeline* p : {&scroll_, &trace_, &update_})
        if (*p) vkDestroyPipeline(ctx_.device, *p, nullptr);
    scroll_ = phx::createComputePipeline(ctx_, bindless_, "GIScroll.comp");
    trace_ = phx::createComputePipeline(ctx_, bindless_, "GITrace.comp");
    update_ = phx::createComputePipeline(ctx_, bindless_, "GIUpdate.comp");
}

VkDeviceAddress GlobalIllumination::prepare(u32 slot, const glm::dvec3& camera, VkDeviceAddress tlas, VkDeviceAddress geometries, VkDeviceAddress vertices,
                                            VkDeviceAddress indices, bool reset) {
    reset_ = reset_ || reset;
    GPUGIVolume v{};
    const glm::ivec3 dims(kDims);
    for (u32 k = 0; k < kCascades; ++k) {
        Cascade& c = cascades_[k];
        const double s = kSpacing[k];
        const glm::ivec3 cam(floorDiv(camera.x, s), floorDiv(camera.y, s), floorDiv(camera.z, s));
        // centred on the camera across, a third of it below (more of what matters is above the rail)
        const glm::ivec3 base = cam - glm::ivec3(dims.x / 2, dims.y / 3, dims.z / 2);
        c.prevBase = reset_ ? base : c.base;
        c.base = base;
        GPUGICascade& g = v.c[k];
        g.baseRel = glm::ivec4(base - cam, 0);
        g.baseWrap = wrap3(base);
        g.prevBaseWrap = wrap3(c.prevBase);
        g.baseDelta = glm::ivec4(base - c.prevBase, 0);
        g.camWrap = wrap3(cam);
        g.camFrac = glm::vec4(glm::vec3(camera - glm::dvec3(cam) * s), f32(s));
        g.slots = glm::uvec4(c.irradianceSlot, c.visibilitySlot, storageBase_ + 2 * k, storageBase_ + 2 * k + 1);
        g.state = c.state.address;
        g.rays = c.rays.address;
    }
    v.dims = glm::uvec4(kDims, kRays);
    v.params = glm::vec4(0.94f, f32(kCascades), f32(frame_ % 1000003), 0.95f);
    // a random rotation of the ray directions every frame (the probes' averages see the whole sphere)
    auto rnd = [&] {
        seed_ ^= seed_ << 13, seed_ ^= seed_ >> 17, seed_ ^= seed_ << 5;
        return f32(seed_) / 4294967296.0f;
    };
    const f32 u1 = rnd(), u2 = rnd(), u3 = rnd(); // (uniform random quaternion, Shoemake)
    const glm::quat q(std::sqrt(u1) * std::cos(6.2831853f * u3), std::sqrt(1 - u1) * std::sin(6.2831853f * u2), std::sqrt(1 - u1) * std::cos(6.2831853f * u2),
                      std::sqrt(u1) * std::sin(6.2831853f * u3));
    v.rotation = glm::mat4_cast(q);
    v.update = glm::uvec4(kUpdateEvery[0], kUpdateEvery[1], kUpdateEvery[2], 1);
    v.tlas = tlas, v.geometries = geometries, v.vertices = vertices, v.indices = indices;
    v.due = due_.address;
    std::memcpy(volumes_[slot].mapped, &v, sizeof(v));
    vmaFlushAllocation(ctx_.allocator, volumes_[slot].allocation, 0, sizeof(v));
    return volumes_[slot].address;
}

void GlobalIllumination::record(VkCommandBuffer cmd, u32 slot, VkDeviceAddress frame, VkDeviceAddress materials) {
    constexpr auto kComp = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
    constexpr auto kRW = VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
    if (fresh_) { // the images' layout, everything empty
        for (Cascade& c : cascades_) {
            for (phx::Image* img : {&c.irradiance, &c.visibility}) {
                phx::imageBarrier(cmd, img->image, VK_PIPELINE_STAGE_2_NONE, 0, VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                                  VK_IMAGE_LAYOUT_GENERAL);
                const VkClearColorValue zero{};
                const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
                vkCmdClearColorImage(cmd, img->image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &range);
            }
            vkCmdFillBuffer(cmd, c.state.buffer, 0, VK_WHOLE_SIZE, 0);
        }
        memoryBarrier(cmd, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT | VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, kComp, kRW);
        fresh_ = false;
    }
    // (last frame's shading read the volumes; this frame's scroll and rays read and write them)
    memoryBarrier(cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                  kComp | VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, kRW | VK_ACCESS_2_TRANSFER_WRITE_BIT);
    // the due list starts empty: a dispatch of (0, 1, 1) the scroll counts up
    const u32 emptyDispatch[4] = {0, 1, 1, 0};
    vkCmdUpdateBuffer(cmd, due_.buffer, 0, sizeof(emptyDispatch), emptyDispatch);
    memoryBarrier(cmd, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, kComp, kRW);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, bindless_.pipelineLayout, 0, 1, &bindless_.set, 0, nullptr);
    GIPush pc{frame, volumes_[slot].address, materials, reset_ ? 1u : 0u};
    reset_ = false;
    vkCmdPushConstants(cmd, bindless_.pipelineLayout, VK_SHADER_STAGE_ALL, 0, sizeof(pc), &pc);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, scroll_);
    vkCmdDispatch(cmd, (kProbes + 63) / 64, kCascades, 1);
    // trace and update: one workgroup per due probe (not one per probe, most of them idle)
    memoryBarrier(cmd, kComp, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, kComp | VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT, kRW | VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, trace_);
    vkCmdDispatchIndirect(cmd, due_.buffer, 0);
    memoryBarrier(cmd, kComp, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, kComp, kRW);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, update_);
    vkCmdDispatchIndirect(cmd, due_.buffer, 0);
    memoryBarrier(cmd, kComp, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | kComp,
                  VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
    ++frame_;
}

} // namespace ots
