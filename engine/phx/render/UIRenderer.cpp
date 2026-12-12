#include "phx/render/UIRenderer.hpp"

#include "phx/gpu/VulkanContext.hpp"
#include "phx/profile/Profiler.hpp"
#include "phx/ui/Font.hpp"

#include <algorithm>
#include <cstring>

namespace phx {

namespace {
constexpr u32 kAtlas = ui::FontAtlas::kSize;

void atlasBarrier(VkCommandBuffer cmd, VkImage image, VkImageLayout from, VkImageLayout to, VkPipelineStageFlags2 srcStage,
                  VkAccessFlags2 srcAccess, VkPipelineStageFlags2 dstStage, VkAccessFlags2 dstAccess) {
    VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    b.srcStageMask = srcStage;
    b.srcAccessMask = srcAccess;
    b.dstStageMask = dstStage;
    b.dstAccessMask = dstAccess;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkDependencyInfo d{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    d.imageMemoryBarrierCount = 1;
    d.pImageMemoryBarriers = &b;
    vkCmdPipelineBarrier2(cmd, &d);
}
} // namespace

UIRenderer::UIRenderer(VulkanContext& ctx, Bindless& bindless, VkFormat colorFormat, u32 framesInFlight, u32 maxVertices)
    : ctx_(ctx), bindless_(bindless), format_(colorFormat), maxVertices_(maxVertices - maxVertices % 3) {
    GraphicsPipelineDesc d{"phx/UI.vert", "phx/UI.frag", colorFormat};
    d.alphaBlend = true;
    pipe_ = createGraphicsPipeline(ctx, bindless, d);
    d.alphaBlend = false;
    d.blend = BlendMode::Premultiplied; // surfaces hold premultiplied colour (drawn into a cleared image)
    premultiplied_ = createGraphicsPipeline(ctx, bindless, d);
    for (u32 i = 0; i < framesInFlight; ++i) {
        buffers_.push_back(createBuffer(ctx, VkDeviceSize(maxVertices_) * sizeof(ui::Vertex), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                                        MemoryUsage::HostUpload));
        staging_.push_back(createBuffer(ctx, VkDeviceSize(kAtlas) * kAtlas, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, MemoryUsage::HostUpload));
    }
    vertexCounts_.assign(framesInFlight, 0);
    batches_.assign(framesInFlight, {});
    revisions_.assign(framesInFlight, ~0ull);
    pendingSurfaces_.assign(framesInFlight, {});
    pending_.assign(framesInFlight, {});
    atlas_ = createImage2D(ctx, {kAtlas, kAtlas}, VK_FORMAT_R8_UNORM, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    atlasSlot_ = bindless.allocateSampled();
    bindless.setSampled(atlasSlot_, atlas_.view); // linear clamp
}

UIRenderer::~UIRenderer() {
    vkDestroyPipeline(ctx_.device, pipe_, nullptr);
    vkDestroyPipeline(ctx_.device, premultiplied_, nullptr);
    for (std::vector<Surface>* list : {&surfaces_, &retired_})
        for (Surface& s : *list) {
            bindless_.freeSampled(s.sampled);
            destroyImage(ctx_, s.image);
        }
    for (Buffer& b : buffers_) destroyBuffer(ctx_, b);
    for (Buffer& b : staging_) destroyBuffer(ctx_, b);
    bindless_.freeSampled(atlasSlot_);
    destroyImage(ctx_, atlas_);
}

void UIRenderer::upload(u32 slot, std::span<const ui::Vertex> vertices) {
    const std::size_t count = std::min<std::size_t>(vertices.size() - vertices.size() % 3, maxVertices_);
    vertexCounts_[slot] = u32(count);
    revisions_[slot] = ~0ull;
    batches_[slot].clear();
    if (count) {
        batches_[slot].push_back({0, u32(count), 0});
        std::memcpy(buffers_[slot].mapped, vertices.data(), count * sizeof(ui::Vertex));
        vmaFlushAllocation(ctx_.allocator, buffers_[slot].allocation, 0, VK_WHOLE_SIZE);
    }
    pendingSurfaces_[slot].clear();
    stageAtlas(slot);
}

UIRenderer::Surface* UIRenderer::surface(u32 id) {
    for (Surface& s : surfaces_)
        if (s.id == id) return &s;
    return nullptr;
}

u64 UIRenderer::surfaceBytes() const {
    u64 bytes = 0;
    for (const std::vector<Surface>* list : {&surfaces_, &retired_})
        for (const Surface& s : *list) bytes += u64(s.width) * s.height * 4;
    return bytes;
}

// Surfaces no longer in the composition wait for the GPU to finish the last frame that used them.
void UIRenderer::retireSurfaces(const ui::Composition& c, u64 frameNumber, u64 completedFrame) {
    for (std::size_t i = 0; i < surfaces_.size();) {
        const bool kept = std::any_of(c.surfaces.begin(), c.surfaces.end(), [&](const ui::SurfaceContent& sc) { return sc.id == surfaces_[i].id; });
        if (kept) {
            ++i;
            continue;
        }
        retired_.push_back(std::move(surfaces_[i]));
        surfaces_.erase(surfaces_.begin() + std::ptrdiff_t(i));
    }
    (void)frameNumber;
    std::erase_if(retired_, [&](Surface& s) {
        if (s.lastUse >= completedFrame) return false; // (frames numbered below completedFrame are finished)
        bindless_.freeSampled(s.sampled); // (the bindless allocator waits a few frames more before reusing it)
        destroyImage(ctx_, s.image);
        return true;
    });
}

void UIRenderer::upload(u32 slot, const ui::Composition& c, u64 frameNumber, u64 completedFrame, const ui::AtlasRows* atlas) {
    PHX_PROFILE_SCOPE("DWM::Upload");
    // surfaces: made (or made again at a new size), and marked for drawing when their content changed
    retireSurfaces(c, frameNumber, completedFrame);
    pendingSurfaces_[slot].clear();
    for (const ui::SurfaceContent& sc : c.surfaces) {
        Surface* s = surface(sc.id);
        if (s && (s->width != sc.width || s->height != sc.height)) { // resized: the old image retires
            s->id = 0;
            retired_.push_back(std::move(*s));
            std::erase_if(surfaces_, [](const Surface& x) { return x.id == 0; });
            s = nullptr;
        }
        if (!s) {
            Surface n;
            n.id = sc.id;
            n.width = sc.width, n.height = sc.height;
            n.image = createImage2D(ctx_, {sc.width, sc.height}, format_, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
            n.sampled = bindless_.allocateSampled();
            bindless_.setSampled(n.sampled, n.image.view);
            surfaces_.push_back(std::move(n));
            s = &surfaces_.back();
        }
        s->lastUse = frameNumber;
        if (s->revision != sc.revision && sc.count && sc.first + sc.count <= maxVertices_) {
            s->revision = sc.revision;
            pendingSurfaces_[slot].push_back({s->id, sc.first, sc.count});
        }
    }
    // the triangles, when this slot does not hold this composition yet
    if (revisions_[slot] != c.revision) {
        revisions_[slot] = c.revision;
        const std::size_t count = std::min<std::size_t>(c.vertices.size(), maxVertices_);
        vertexCounts_[slot] = u32(count);
        auto* mapped = static_cast<ui::Vertex*>(buffers_[slot].mapped);
        if (count) std::memcpy(mapped, c.vertices.data(), count * sizeof(ui::Vertex));
        batches_[slot].clear();
        for (const ui::CompositionBatch& b : c.batches) {
            if (b.first + b.count > count) continue; // (past the buffer: dropped)
            ui::CompositionBatch out = b;
            if (b.surface) { // a surface quad: its texture is the surface's bindless slot
                const Surface* s = surface(b.surface);
                if (!s) continue;
                for (u32 k = 0; k < b.count; ++k) mapped[b.first + k].texture = s->sampled;
            }
            batches_[slot].push_back(out);
        }
        if (count) vmaFlushAllocation(ctx_.allocator, buffers_[slot].allocation, 0, VK_WHOLE_SIZE);
    }
    stageAtlas(slot, atlas);
}

void UIRenderer::stageAtlas(u32 slot, const ui::AtlasRows* rows) {
    if (rows) { // rows handed over with the composition (another thread owns the atlas)
        if (rows->empty()) return;
        ui::FontAtlas::Band& p = pending_[slot];
        // (rows of an earlier, unprepared upload of this slot stay in the staging buffer: merged)
        p = p.empty() ? ui::FontAtlas::Band{rows->y0, rows->y1} : ui::FontAtlas::Band{std::min(p.y0, rows->y0), std::max(p.y1, rows->y1)};
        const std::size_t offset = std::size_t(rows->y0) * kAtlas, n = std::size_t(rows->y1 - rows->y0) * kAtlas;
        std::memcpy(static_cast<u8*>(staging_[slot].mapped) + offset, rows->texels.data(), std::min(n, rows->texels.size()));
        vmaFlushAllocation(ctx_.allocator, staging_[slot].allocation, offset, n);
        return;
    }
    // atlas rows written since the last upload (the whole atlas the first time)
    ui::FontAtlas& fonts = ui::fonts();
    ui::FontAtlas::Band band = fonts.takeDirty();
    if (!atlasReady_) band = {0, kAtlas};
    if (band.empty()) return;
    // copied by prepare() of this same frame; merged in case a frame uploaded without preparing
    ui::FontAtlas::Band& p = pending_[slot];
    p = p.empty() ? band : ui::FontAtlas::Band{std::min(p.y0, band.y0), std::max(p.y1, band.y1)};
    const std::size_t offset = std::size_t(p.y0) * kAtlas;
    std::memcpy(static_cast<u8*>(staging_[slot].mapped) + offset, fonts.pixels() + offset, std::size_t(p.y1 - p.y0) * kAtlas);
    vmaFlushAllocation(ctx_.allocator, staging_[slot].allocation, offset, std::size_t(p.y1 - p.y0) * kAtlas);
}

void UIRenderer::prepare(VkCommandBuffer cmd, u32 slot) {
    prepareAtlas(cmd, slot);
    if (pendingSurfaces_[slot].empty() || !atlasReady_) return;
    PHX_PROFILE_SCOPE("DWM::SurfaceUpdate");
    for (const SurfaceDraw& d : pendingSurfaces_[slot]) {
        Surface* found = surface(d.surface);
        if (!found) continue;
        Surface& s = *found;
        // the whole surface is drawn again: its old content is discarded (earlier frames' reads first)
        imageBarrier(cmd, s.image.image, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
                     VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT,
                     VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        VkRenderingAttachmentInfo a{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        a.imageView = s.image.view;
        a.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        a.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        a.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        a.clearValue.color = {{0.0f, 0.0f, 0.0f, 0.0f}};
        VkRenderingInfo r{VK_STRUCTURE_TYPE_RENDERING_INFO};
        r.renderArea = {{0, 0}, {s.width, s.height}};
        r.layerCount = 1;
        r.colorAttachmentCount = 1;
        r.pColorAttachments = &a;
        vkCmdBeginRendering(cmd, &r);
        const VkViewport vp{0, 0, f32(s.width), f32(s.height), 0, 1};
        vkCmdSetViewport(cmd, 0, 1, &vp);
        vkCmdSetScissor(cmd, 0, 1, &r.renderArea);
        struct {
            u64 vertices;
            u32 width, height;
            u32 atlas;
        } pc{buffers_[slot].address, s.width, s.height, atlasSlot_};
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe_);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, bindless_.pipelineLayout, 0, 1, &bindless_.set, 0, nullptr);
        vkCmdPushConstants(cmd, bindless_.pipelineLayout, VK_SHADER_STAGE_ALL, 0, sizeof(pc), &pc);
        vkCmdDraw(cmd, d.count, 1, d.first, 0);
        vkCmdEndRendering(cmd);
        imageBarrier(cmd, s.image.image, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                     VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                     VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        s.ready = true;
        ++surfaceDrawCount_;
    }
    pendingSurfaces_[slot].clear();
}

void UIRenderer::prepareAtlas(VkCommandBuffer cmd, u32 slot) {
    ui::FontAtlas::Band& p = pending_[slot];
    if (p.empty()) return;
    // earlier frames on this queue may still sample the atlas: their reads come first
    atlasBarrier(cmd, atlas_.image, atlasReady_ ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED,
                 VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
                 VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    VkBufferImageCopy region{};
    region.bufferOffset = VkDeviceSize(p.y0) * kAtlas;
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageOffset = {0, i32(p.y0), 0};
    region.imageExtent = {kAtlas, p.y1 - p.y0, 1};
    vkCmdCopyBufferToImage(cmd, staging_[slot].buffer, atlas_.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    atlasBarrier(cmd, atlas_.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_COPY_BIT,
                 VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    atlasReady_ = true;
    p = {};
}

void UIRenderer::record(VkCommandBuffer cmd, u32 slot, VkExtent2D target) const {
    if (!vertexCounts_[slot] || !atlasReady_ || batches_[slot].empty()) return;
    PHX_PROFILE_SCOPE("DWM::Present");
    struct {
        u64 vertices;
        u32 width, height;
        u32 atlas;
    } pc{buffers_[slot].address, target.width, target.height, atlasSlot_};
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, bindless_.pipelineLayout, 0, 1, &bindless_.set, 0, nullptr);
    vkCmdPushConstants(cmd, bindless_.pipelineLayout, VK_SHADER_STAGE_ALL, 0, sizeof(pc), &pc);
    VkPipeline bound = VK_NULL_HANDLE;
    for (const ui::CompositionBatch& b : batches_[slot]) { // bottom to top
        if (b.surface && std::none_of(surfaces_.begin(), surfaces_.end(), [&](const Surface& s) { return s.id == b.surface && s.ready; }))
            continue; // (not drawn yet)
        const VkPipeline p = b.surface ? premultiplied_ : pipe_;
        if (p != bound) vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, bound = p);
        vkCmdDraw(cmd, b.count, 1, b.first, 0);
    }
}

} // namespace phx
