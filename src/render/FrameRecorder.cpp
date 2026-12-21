#include <cstdlib>
#include "render/FrameRecorder.hpp"
#include "phx/profile/Profiler.hpp"

#include "phx/core/Log.hpp"
#include "render/GPUScene.hpp"
#include "render/Exposure.hpp"
#include "render/GlobalIllumination.hpp"
#include "render/HiZ.hpp"
#include "render/RayScene.hpp"
#include "phx/render/PostSlots.hpp"

#include <glm/gtc/matrix_transform.hpp>

namespace ots {

namespace {
using Use = RenderGraph::Use;
constexpr auto kDiscard = RenderGraph::Load::Discard;
constexpr auto kNoImage = RenderGraph::kNone;
} // namespace

FrameRecorder::FrameRecorder(FrameContext& c)
    : c_(c), cmd_(c.frame.cmd), path_(c.targets.path()), ids_(c.targets.track(c.graph)) {
    pc_.frame = c.arena.frame;
    pc_.materials = c.arena.materials;
    pc_.instances = c.arena.instances;
    pc_.drawInstances = c.arena.drawInstances;
    pc_.vertices = c.meshes.vertexHeap().buffer().address;
    ssao_ = c.settings.ssao && (path_.motion || c.targets.depthResolve.image);
}

void FrameRecorder::record() {
    // the pass log only for a frame Renderer prints (OTS_GRAPH_DEBUG, every 600th)
    static const bool graphDebug = std::getenv("OTS_GRAPH_DEBUG") != nullptr;
    c_.graph.beginFrame(graphDebug && c_.frame.number % 600 == 30);
    gpuPass(0);
    globalIllumination();
    gpuPass(1);
    shadows();
    gpuPass(2);
    scene();
    gpuPass(3);
    ambientOcclusion();
    gpuPass(4);
    upscale();
    gpuPass(5); // (post opens "ui" itself, it shares the target)
    post();
    gpuPass(7);
    present();
    c_.device.gpuProfiler().end(cmd_, c_.frame.slot);
}

// GPU timing: every pass is always opened and closed (empty when skipped), so the scopes keep
// the order of kGpuPassNames
void FrameRecorder::gpuPass(std::size_t index) {
    GPUProfiler& p = c_.device.gpuProfiler();
    if (index > 0) p.end(cmd_, c_.frame.slot);
    p.begin(cmd_, c_.frame.slot, kGpuPassNames[index].data());
}

void FrameRecorder::pushConstants(const PushConstants& pc) const {
    vkCmdPushConstants(cmd_, c_.device.bindless().pipelineLayout, VK_SHADER_STAGE_ALL, 0, sizeof(pc), &pc);
}

void FrameRecorder::drawList(DynamicDraws::List list) {
    const DynamicDraws::Range r = c_.draws.lists[list];
    if (!r.count) return;
    vkCmdDrawIndexedIndirect(cmd_, c_.arena.buffer, c_.arena.commands + VkDeviceSize(r.first) * sizeof(VkDrawIndexedIndirectCommand), r.count,
                             sizeof(VkDrawIndexedIndirectCommand));
    c_.drawCalls += r.count;
}

// ---------------------------------------------------------------- 0. ray tracing scene, GI volumes

void FrameRecorder::globalIllumination() {
    PHX_PROFILE_SCOPE("record.globalIllumination");
    if (!c_.rays) return;
    c_.rays->record(cmd_, c_.frame.slot, c_.scene.source(c_.frame.slot), c_.rayItems); // BLAS builds, this frame's TLAS
    if (c_.gi) c_.gi->record(cmd_, c_.frame.slot, c_.arena.frame, c_.arena.materials);
}

// ---------------------------------------------------------------- 1. sun shadow atlas

void FrameRecorder::shadows() {
    PHX_PROFILE_SCOPE("record.shadows");
    const RenderTargets& t = c_.targets;
    const auto cascades = c_.lighting.cascades();
    if (cascades.empty()) {
        // a new atlas no pass rendered yet: give the descriptor a valid layout
        if (c_.targets.takeShadowFresh() && t.shadowAtlasSize()) c_.graph.transition(cmd_, {{ids_.shadow, Use::ShaderRead, kDiscard}});
        return;
    }
    c_.targets.takeShadowFresh();
    c_.graph.pass(cmd_, "shadow", {{ids_.shadow, Use::DepthAttachment, kDiscard}});
    VkRenderingAttachmentInfo depth{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    depth.imageView = t.shadowAtlas.view;
    depth.imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
    depth.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    depth.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    depth.clearValue.depthStencil = {1.0f, 0};
    VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
    ri.renderArea = {{0, 0}, {t.shadowAtlasSize(), t.shadowAtlasSize()}};
    ri.layerCount = 1;
    ri.pDepthAttachment = &depth;
    vkCmdBeginRendering(cmd_, &ri);
    Bindless& bindless = c_.device.bindless();
    vkCmdBindDescriptorSets(cmd_, VK_PIPELINE_BIND_POINT_GRAPHICS, bindless.pipelineLayout, 0, 1, &bindless.set, 0, nullptr);
    vkCmdBindPipeline(cmd_, VK_PIPELINE_BIND_POINT_GRAPHICS, c_.pipelines.shadow);
    vkCmdBindIndexBuffer(cmd_, c_.meshes.indexHeap().buffer().buffer, 0, VK_INDEX_TYPE_UINT16);
    const u32 half = t.shadowAtlasSize() / 2; // one cascade per quadrant
    for (u32 k = 0; k < cascades.size(); ++k) {
        const VkViewport vp{f32((k & 1) * half), f32((k >> 1) * half), f32(half), f32(half), 0, 1};
        const VkRect2D sc{{i32((k & 1) * half), i32((k >> 1) * half)}, {half, half}};
        vkCmdSetViewport(cmd_, 0, 1, &vp);
        vkCmdSetScissor(cmd_, 0, 1, &sc);
        PushConstants pc = pc_;
        pc.cascade = k;
        pushConstants(pc);
        drawList(DynamicDraws::List(DynamicDraws::Shadow0 + k));
        c_.scene.draw(cmd_, c_.frame.slot, DrawBucket(u32(DrawBucket::Shadow0) + k), pc);
    }
    vkCmdEndRendering(cmd_);
    c_.graph.transition(cmd_, {{ids_.shadow, Use::ShaderRead}});
}

// ---------------------------------------------------------------- 2. the scene

void FrameRecorder::scene() {
    PHX_PROFILE_SCOPE("record.scene");
    const RenderTargets& t = c_.targets;
    const bool msaa = path_.msaa();
    // render resolution: HDR colour (+ MSAA resolve), motion vectors, depth (+ resolve for SSAO)
    c_.graph.pass(cmd_, "scene",
                  {{ids_.sceneColor, Use::ColorAttachment, kDiscard},
                   {msaa ? ids_.sceneResolve : kNoImage, Use::ColorAttachment, kDiscard},
                   {path_.motion ? ids_.motion : kNoImage, Use::ColorAttachment, kDiscard},
                   {ids_.depth, Use::DepthAttachment, kDiscard},
                   {msaa && ssao_ ? ids_.depthResolve : kNoImage, Use::DepthAttachment, kDiscard}});
    const glm::vec3 clear = c_.lighting.clearColor();
    VkRenderingAttachmentInfo colors[2]{{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO}, {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO}};
    colors[0].imageView = t.sceneColor.view;
    colors[0].imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    colors[0].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    colors[0].storeOp = msaa ? VK_ATTACHMENT_STORE_OP_DONT_CARE : VK_ATTACHMENT_STORE_OP_STORE;
    colors[0].clearValue.color = {{clear.r, clear.g, clear.b, 1.0f}};
    if (msaa) {
        colors[0].resolveMode = VK_RESOLVE_MODE_AVERAGE_BIT;
        colors[0].resolveImageView = t.sceneResolve.view;
        colors[0].resolveImageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    }
    colors[1].imageView = t.motion.view;
    colors[1].imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    colors[1].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    colors[1].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    colors[1].clearValue.color = {{0.0f, 0.0f, 0.0f, 0.0f}};
    VkRenderingAttachmentInfo depth{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    depth.imageView = t.depth.view;
    depth.imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
    depth.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    depth.storeOp = path_.motion ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE;
    depth.clearValue.depthStencil = {0.0f, 0}; // reverse-Z
    if (msaa && ssao_) {
        depth.resolveMode = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT;
        depth.resolveImageView = t.depthResolve.view;
        depth.resolveImageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
    }
    VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
    ri.renderArea = {{0, 0}, path_.render};
    ri.layerCount = 1;
    ri.colorAttachmentCount = path_.motion ? 2u : 1u;
    ri.pColorAttachments = colors;
    ri.pDepthAttachment = &depth;
    vkCmdBeginRendering(cmd_, &ri);
    const VkViewport vp{0, 0, f32(path_.render.width), f32(path_.render.height), 0, 1};
    vkCmdSetViewport(cmd_, 0, 1, &vp);
    vkCmdSetScissor(cmd_, 0, 1, &ri.renderArea);
    Bindless& bindless = c_.device.bindless();
    vkCmdBindDescriptorSets(cmd_, VK_PIPELINE_BIND_POINT_GRAPHICS, bindless.pipelineLayout, 0, 1, &bindless.set, 0, nullptr);

    // the route's background image, behind everything (the physical sky comes after the
    // opaque scene, see below)
    const bool physical = c_.lighting.physicalSky();
    if (!physical) {
        vkCmdBindPipeline(cmd_, VK_PIPELINE_BIND_POINT_GRAPHICS, c_.pipelines.background);
        pushConstants(pc_);
        vkCmdDraw(cmd_, 32 * 12, 1, 0, 0);
        ++c_.drawCalls;
    }

    vkCmdBindIndexBuffer(cmd_, c_.meshes.indexHeap().buffer().buffer, 0, VK_INDEX_TYPE_UINT16);
    VkPipeline bound = VK_NULL_HANDLE;
    auto bind = [&](VkPipeline p) {
        if (p != bound) vkCmdBindPipeline(cmd_, VK_PIPELINE_BIND_POINT_GRAPHICS, bound = p);
    };
    const u32 slot = c_.frame.slot;
    // opaque: the GPU scene's (indirect, one call per bucket), then the dynamic ones; first their
    // depth alone (cheap: only alpha-tested texels sample), so the shading below runs once per pixel
    if (c_.pipelines.prepass()) {
        bind(c_.pipelines.depth[0]);
        c_.scene.draw(cmd_, slot, DrawBucket::Opaque, pc_);
        bind(c_.pipelines.depth[1]);
        c_.scene.draw(cmd_, slot, DrawBucket::OpaqueDouble, pc_);
        pushConstants(pc_);
        drawList(DynamicDraws::OpaqueTwoSided);
        if (c_.draws.lists[DynamicDraws::Opaque].count) {
            bind(c_.pipelines.depth[0]);
            drawList(DynamicDraws::Opaque);
        }
    }
    bind(c_.pipelines.opaque[0]);
    c_.scene.draw(cmd_, slot, DrawBucket::Opaque, pc_);
    bind(c_.pipelines.opaque[1]);
    c_.scene.draw(cmd_, slot, DrawBucket::OpaqueDouble, pc_);
    pushConstants(pc_);
    drawList(DynamicDraws::OpaqueTwoSided);
    if (c_.draws.lists[DynamicDraws::Opaque].count) {
        bind(c_.pipelines.opaque[0]);
        drawList(DynamicDraws::Opaque);
    }
    // the physical sky and its clouds where no surface is
    if (physical) {
        bind(c_.pipelines.sky);
        pushConstants(pc_);
        vkCmdDraw(cmd_, 3, 1, 0, 0);
        ++c_.drawCalls;
    }
    // translucent: the GPU scene's (sorted on the GPU), then the dynamic ones (sorted on the
    // CPU), premultiplied, back faces of one-sided materials discarded by bit 31
    bind(c_.pipelines.blend[1]);
    c_.scene.draw(cmd_, slot, DrawBucket::BlendSorted, pc_);
    pushConstants(pc_);
    drawList(DynamicDraws::Translucent);
    // rain and snow, over everything translucent
    const Weather& w = c_.settings.weather;
    if (const f32 amount = std::max(w.rain, w.snow); amount > 0.0f) {
        bind(c_.pipelines.precipitation);
        PushConstants pp = pc_;
        pp.cascade = 24000;                   // the most particles (full rain / snow)
        pp.pad = c_.view.interior ? 3u : 0u;  // from the cab: none within 3 m (inside it)
        pushConstants(pp);
        vkCmdDraw(cmd_, 6 * u32(f32(pp.cascade) * amount), 1, 0, 0);
        ++c_.drawCalls;
    }
    vkCmdEndRendering(cmd_);
}

// ---------------------------------------------------------------- 3. ambient occlusion, depth pyramid

void FrameRecorder::ambientOcclusion() {
    PHX_PROFILE_SCOPE("record.ambientOcclusion");
    const bool msaa = path_.msaa();
    const RenderGraph::ImageId scene = ids_.scene(msaa);
    if (ssao_) { // multiplied into the scene in place
        c_.graph.pass(cmd_, "ssao", {{msaa ? ids_.depthResolve : ids_.depth, Use::ShaderRead}, {scene, Use::StorageCompute}});
        SSAOParams sp;
        sp.nearPlane = kNearPlane;
        sp.projX = c_.view.proj[0][0];
        sp.projY = c_.view.proj[1][1];
        sp.radius = c_.settings.ssaoRadius;
        sp.intensity = c_.settings.ssaoStrength;
        sp.maxDistance = std::min(250.0f, c_.settings.viewDistance);
        sp.frame = u32(c_.view.frame);
        c_.targets.ssao().record(cmd_, sp);
    }
    // the scene's images → readable by everything after (upscaling, the depth pyramid, post)
    c_.graph.transition(cmd_, {{scene, Use::ShaderRead},
                               {path_.motion ? ids_.motion : kNoImage, Use::ShaderRead},
                               {path_.motion && !ssao_ ? ids_.depth : kNoImage, Use::ShaderRead}});
    // the next frame's occlusion test reads this frame's depth pyramid (from single-sample depth)
    if (path_.motion || (msaa && ssao_)) c_.hiz.build(cmd_, kTexDepth, path_.render);
    else c_.hiz.invalidate();
}

// ---------------------------------------------------------------- 4. upscaling / temporal AA

void FrameRecorder::upscale() {
    PHX_PROFILE_SCOPE("record.upscale");
    RenderTargets& t = c_.targets;
    if (isDlss(path_.upscale)) {
        c_.graph.pass(cmd_, "upscale (DLSS)", {{ids_.output, Use::GeneralReadWrite, kDiscard}});
        UpscaleInputs in;
        in.color = &t.scene();
        in.depth = &t.depth;
        in.motion = &t.motion;
        in.output = &t.output;
        in.colorFormat = RenderTargets::kHdrFormat;
        in.depthFormat = RenderTargets::kDepthFormat;
        in.motionFormat = RenderTargets::kMotionFormat;
        in.render = path_.render;
        in.display = path_.display;
        in.jitterPx = c_.view.jitter;
        in.reset = c_.view.reset;
        in.frameMs = f32(c_.frameSeconds * 1000.0);
        if (!t.upscaler().evaluate(cmd_, path_.upscale, in)) {
            log::warn("DLSS evaluation failed: switching to {}", upscaleModeName(fallbackWithoutDlss(path_.upscale)));
            c_.reconfigure = true; // next frame: dlssAvailable() is now false → fallback
        }
        c_.graph.transition(cmd_, {{ids_.output, Use::GeneralRead}});
    } else if (AntiAliasing::resolves(path_.upscale)) {
        c_.graph.pass(cmd_, "temporal AA", {}, [&] { t.antiAliasing().resolve(cmd_, t.output, c_.view.reset); });
        c_.graph.assume(ids_.output, Use::StorageCompute); // (its own barriers inside)
        c_.graph.transition(cmd_, {{ids_.output, Use::GeneralRead}});
    }
}

// ---------------------------------------------------------------- 5. output transform and UI

void FrameRecorder::drawTonemap(VkCommandBuffer cmd) const {
    Bindless& bindless = c_.device.bindless();
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, c_.pipelines.tonemap);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, bindless.pipelineLayout, 0, 1, &bindless.set, 0, nullptr);
    vkCmdPushConstants(cmd, bindless.pipelineLayout, VK_SHADER_STAGE_ALL, 0, sizeof(pc_), &pc_);
    vkCmdDraw(cmd, 3, 1, 0, 0);
}

void FrameRecorder::beginDisplayPass(const Image& target, bool clear) const {
    const VkRect2D full{{0, 0}, path_.display};
    const VkViewport vp{0, 0, f32(path_.display.width), f32(path_.display.height), 0, 1};
    VkRenderingAttachmentInfo a{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    a.imageView = target.view;
    a.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    a.loadOp = clear ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
    a.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    a.clearValue.color = {{0.0f, 0.0f, 0.0f, 0.0f}};
    VkRenderingInfo r{VK_STRUCTURE_TYPE_RENDERING_INFO};
    r.renderArea = full;
    r.layerCount = 1;
    r.colorAttachmentCount = 1;
    r.pColorAttachments = &a;
    vkCmdBeginRendering(cmd_, &r);
    vkCmdSetViewport(cmd_, 0, 1, &vp);
    vkCmdSetScissor(cmd_, 0, 1, &full);
    Bindless& bindless = c_.device.bindless();
    vkCmdBindDescriptorSets(cmd_, VK_PIPELINE_BIND_POINT_GRAPHICS, bindless.pipelineLayout, 0, 1, &bindless.set, 0, nullptr);
}

void FrameRecorder::post() {
    PHX_PROFILE_SCOPE("record.post");
    RenderTargets& t = c_.targets;
    const u32 slot = c_.frame.slot;
    const VkExtent2D display = path_.display;
    if (c_.exposure) c_.exposure->record(cmd_, c_.arena.frame, f32(c_.frameSeconds), c_.view.reset); // the eye's adaptation (reads TEX_HDR)
    if (c_.settings.bloom > 0.0f) t.bloom().record(cmd_); // reads TEX_HDR (output resolution)
    // with frame generation the HUD-less image, the UI-only image and the final image are all needed
    const bool fg = c_.frame.generated() > 0;
    const Image& sceneOut = fg ? t.hudless : t.final;
    const RenderGraph::ImageId sceneOutId = fg ? ids_.hudless : ids_.final;
    if (path_.upscale == UpscaleMode::FXAA) {
        t.antiAliasing().recordFxaaInput(cmd_, [&](VkCommandBuffer c) { drawTonemap(c); });
        c_.graph.pass(cmd_, "FXAA", {{sceneOutId, Use::ColorAttachment, kDiscard}});
        beginDisplayPass(sceneOut, false);
        vkCmdBindPipeline(cmd_, VK_PIPELINE_BIND_POINT_GRAPHICS, t.antiAliasing().fxaaPipeline());
        vkCmdDraw(cmd_, 3, 1, 0, 0);
    } else {
        c_.graph.pass(cmd_, "tonemap", {{sceneOutId, Use::ColorAttachment, kDiscard}});
        beginDisplayPass(sceneOut, false);
        drawTonemap(cmd_);
    }
    vkCmdEndRendering(cmd_);
    gpuPass(6); // the UI: its own scope so its cost shows
    if (!fg) {
        beginDisplayPass(sceneOut, false);
        c_.ui.record(cmd_, slot, display);
        vkCmdEndRendering(cmd_);
        c_.graph.transition(cmd_, {{ids_.final, Use::GeneralRead}});
        return;
    }
    // final = HUD-less + UI; the UI alone into a cleared image (premultiplied)
    c_.graph.pass(cmd_, "HUD-less copy", {{ids_.hudless, Use::TransferSrc}, {ids_.final, Use::TransferDst, kDiscard}});
    VkImageCopy copy{};
    copy.srcSubresource = copy.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.extent = {display.width, display.height, 1};
    vkCmdCopyImage(cmd_, t.hudless.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, t.final.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
    c_.graph.pass(cmd_, "UI", {{ids_.final, Use::ColorAttachment}});
    beginDisplayPass(t.final, false);
    c_.ui.record(cmd_, slot, display);
    vkCmdEndRendering(cmd_);
    c_.graph.pass(cmd_, "UI alone", {{ids_.ui, Use::ColorAttachment, kDiscard}});
    beginDisplayPass(t.ui, true);
    c_.ui.record(cmd_, slot, display);
    vkCmdEndRendering(cmd_);
    c_.graph.transition(cmd_, {{ids_.hudless, Use::GeneralRead}, {ids_.ui, Use::GeneralRead}, {ids_.final, Use::GeneralRead}});
}

// ---------------------------------------------------------------- 6. to the swapchain

void FrameRecorder::blitToSwapchain(const Image& src, VkImageLayout srcLayout, u32 image) {
    const Swapchain& sc = c_.device.swapchain();
    const RenderGraph::ImageId dst = c_.targets.trackSwapchain(c_.graph, image);
    c_.graph.pass(cmd_, "present blit", {{dst, Use::TransferDst, kDiscard}});
    VkImageBlit b{};
    b.srcSubresource = b.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    b.srcOffsets[1] = {i32(path_.display.width), i32(path_.display.height), 1};
    b.dstOffsets[1] = {i32(sc.extent.width), i32(sc.extent.height), 1};
    vkCmdBlitImage(cmd_, src.image, srcLayout, sc.images[image], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b, VK_FILTER_NEAREST);
    c_.graph.transition(cmd_, {{dst, Use::Present}});
}

void FrameRecorder::present() {
    PHX_PROFILE_SCOPE("record.present");
    RenderTargets& t = c_.targets;
    const RenderDevice::Frame& f = c_.frame;
    const FrameView& v = c_.view;
    if (const u32 generated = f.generated(); generated > 0) { // DLSS-G: the generated frames first
        // camera matrices for NGX: unjittered, camera-relative ("view" = rotation only)
        const glm::mat4 view(v.view), prevView(v.prev.view);
        const glm::mat4 toPrev = glm::translate(glm::mat4(1.0f), glm::vec3(v.cameraMotion()));
        const glm::mat4 clipToPrevClip = (v.prev.valid ? v.prev.proj * prevView : v.proj * view) * toPrev * glm::inverse(v.proj * view);
        FrameGenInputs g;
        g.backbuffer = &t.final;
        g.hudless = &t.hudless;
        g.ui = &t.ui;
        g.depth = &t.depth;
        g.motion = &t.motion;
        g.output = &t.fgOut;
        g.colorFormat = RenderTargets::kFinalFormat;
        g.depthFormat = RenderTargets::kDepthFormat;
        g.motionFormat = RenderTargets::kMotionFormat;
        g.render = path_.render;
        g.display = path_.display;
        g.viewToClip = v.proj;
        g.clipToView = glm::inverse(v.proj);
        g.clipToPrevClip = clipToPrevClip;
        g.prevClipToClip = glm::inverse(clipToPrevClip);
        g.cameraPos = glm::vec3(v.camera - v.origin);
        g.cameraUp = glm::vec3(v.Y);
        g.cameraRight = glm::vec3(v.X);
        g.cameraFwd = glm::vec3(v.Z);
        g.nearZ = kNearPlane;
        g.farZ = 1.0e5f;
        g.fovY = v.fovY;
        g.aspect = v.aspect;
        g.reset = v.reset;
        g.count = generated;
        for (u32 k = 0; k < generated; ++k) {
            g.index = k + 1;
            c_.graph.pass(cmd_, "frame generation", {{ids_.fgOut, Use::GeneralReadWrite, kDiscard}});
            const bool ok = t.upscaler().evaluateFrameGen(cmd_, g);
            c_.graph.transition(cmd_, {{ids_.fgOut, Use::GeneralRead}});
            blitToSwapchain(ok ? t.fgOut : t.final, VK_IMAGE_LAYOUT_GENERAL, f.images[k]);
            if (!ok) c_.reconfigure = true; // frame generation became unavailable
        }
    }
    c_.graph.transition(cmd_, {{ids_.final, Use::TransferSrc}});
    blitToSwapchain(t.final, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, f.renderedImage());
}

} // namespace ots
