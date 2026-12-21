#include "render/Renderer.hpp"
#include "render/VideoCapture.hpp"
#include "util/IOThread.hpp"
#include "phx/profile/Profiler.hpp"

#include "render/FrameRecorder.hpp"
#include "world/WorldScene.hpp"

#include "phx/core/Log.hpp"
#include "phx/core/PNG.hpp"

#include <chrono>
#include <format>

namespace ots {

Renderer::Renderer(phx::Window& window, const RenderSettings& s, ObjectLibrary& lib, ThreadPool& pool) : settings_(s), lib_(lib), pool_(pool) {
    constexpr u32 kFrames = RenderDevice::kFrames;
    device_ = std::make_unique<RenderDevice>(window, s.validation, s.vsync, VkDeviceSize(s.uploadMBPerFrame) * 1024 * 1024);
    VulkanContext& ctx = device_->ctx();
    Bindless& bindless = device_->bindless();
    // the shared resources: textures and materials, meshes, the GPU scene over them
    textures_ = std::make_unique<TextureCache>(ctx, bindless, device_->upload(), pool, s.textures);
    materials_ = std::make_unique<MaterialTable>(*textures_);
    meshes_ = std::make_unique<MeshCache>(ctx, device_->upload(), pool, lib, *materials_, s.geometry);
    scene_ = std::make_unique<GPUScene>(ctx, bindless, device_->upload(), *materials_, kFrames, GPUScene::Settings{});
    meshes_->addListener(scene_.get());
    skyEnv_ = std::make_unique<SkyEnvironment>(ctx, bindless, 0); // game storage slots 0..5
    lights_ = std::make_unique<LightList>(ctx, bindless, kFrames);
    // hardware ray queries: the scene's acceleration structures and the GI volumes over them
    if (ctx.caps.rayQuery) {
        rays_ = std::make_unique<RayScene>(ctx, bindless, device_->upload(), *meshes_, *materials_, kFrames, RayScene::Settings{});
        meshes_->addListener(rays_.get());
        gi_ = std::make_unique<GlobalIllumination>(ctx, bindless, kFrames, 6); // game storage slots 6..11
    }
    exposure_ = std::make_unique<Exposure>(ctx, bindless);
    hiz_ = std::make_unique<HiZ>(ctx, bindless, 0);               // r32f storage slots 0..11
    ui_ = std::make_unique<phx::UIRenderer>(ctx, bindless, RenderTargets::kFinalFormat, kFrames);
    // the frame's modules
    targets_ = std::make_unique<RenderTargets>(*device_);
    streamer_ = std::make_unique<SceneStreamer>(lib, *scene_, *meshes_);
    dynamic_ = std::make_unique<DynamicScene>(lib, *meshes_, *materials_);
    lighting_ = std::make_unique<FrameLighting>(*textures_, *skyEnv_, *lights_);
    arena_ = std::make_unique<FrameArena>(ctx, kFrames);
    configure();
}

Renderer::~Renderer() {
    device_->waitIdle();
    finishScreenshots();
    phx::destroyBuffer(device_->ctx(), screenshotBuffer_);
    video_.reset();
    // quitting: the caches' disk reads first (a miss would hand the workers a build), then the
    // queued prefetch is not worth waiting for
    ioThread().cancel(textures_.get());
    ioThread().cancel(meshes_.get());
    pool_.cancelQueued(); // quitting: queued prefetch is not worth waiting for
    pool_.waitIdle();
    pipelines_.destroy(device_->ctx());
    arena_.reset();
    lighting_.reset();
    dynamic_.reset();
    streamer_.reset();
    targets_.reset();
    ui_.reset();
    meshes_->removeListener(scene_.get());
    if (rays_) meshes_->removeListener(rays_.get());
    gi_.reset();
    rays_.reset();
    exposure_.reset();
    scene_.reset();
    skyEnv_.reset();
    lights_.reset();
    hiz_.reset();
    meshes_.reset();
    materials_.reset();
    textures_.reset();
    device_.reset();
}

// ---------------------------------------------------------------- what to draw

void Renderer::pin(ObjectId id) {
    if (id == kNoObject) return;
    meshes_->pin(id);
    pinned_.push_back(id);
}

void Renderer::pinTrain(const TrainDef& train) {
    for (const CarDef& c : train.cars) pin(c.exterior);
    pin(train.cab);
    dynamic_->setTrainCars(train.cars.size());
}

void Renderer::pinTrafficTrain(const TrainDef& train) {
    for (const CarDef& c : train.cars) pin(c.exterior);
}

void Renderer::setCab(const Cab* cab) {
    dynamic_->setCab(cab);
    if (!cab) return;
    for (ObjectId id : cab->bodies()) pin(id);
    for (std::size_t i = 0; i < cab->elementCount(); ++i) // every state of every element
        for (ObjectId id : cab->elementStates(i)) pin(id);
}

void Renderer::setControlCenter(const ctc::ControlCenter* centre) {
    dynamic_->setControlCenter(centre);
    if (centre)
        for (ObjectId id : centre->objects()) pin(id);
}

void Renderer::setWorldScene(world::WorldScene* scene, std::function<int(u32)> aspect, std::function<double(u32)> doors, std::function<int(u32)> route,
                             std::function<BoardContent(u32)> board, std::function<double(u32)> switchThrow) {
    streamer_->setWorld(scene);
    dynamic_->setWorld(scene, aspect, std::move(doors), std::move(route), std::move(board), std::move(switchThrow));
    lighting_->setWorld(scene, std::move(aspect));
}

bool Renderer::streaming(JobPriority upTo) const {
    if (upTo == JobPriority::Idle) return meshes_->pendingCount() > 0 || textures_->pendingCount() > 0;
    return meshes_->pendingCount(upTo) > 0 || textures_->pendingCount(upTo) > 0;
}

// ---------------------------------------------------------------- configuration

void Renderer::configure() {
    device_->waitIdle();
    pipelines_.destroy(device_->ctx());
    targets_->configure(settings_, swapchainDirty_);
    pipelines_.create(device_->ctx(), device_->bindless(), targets_->path(), rays_ && settings_.lampShadows);
    hiz_->resize(targets_->path().render);
    history_.reset = true;
    configDirty_ = swapchainDirty_ = false;
}

// [render] shaderReload / OTS_SHADER_RELOAD: when a compiled shader (.spv) changes (the build
// recompiled it), every pipeline is made again from the files
void Renderer::reloadShaders() {
    static const bool on = std::getenv("OTS_SHADER_RELOAD") != nullptr;
    if (!(on || settings_.shaderReload) || device_->frameNumber() % 30 != 0) return;
    std::error_code ec;
    auto newest = std::filesystem::file_time_type::min(); // (libstdc++'s file clock starts in 2174: today is negative)
    for (const auto& e : std::filesystem::directory_iterator(phx::shaderDirectory(), ec)) {
        if (e.path().extension() != ".spv") continue;
        std::error_code te;
        const auto t = std::filesystem::last_write_time(e.path(), te);
        if (!te) newest = std::max(newest, t);
    }
    if (!std::exchange(shaderStamped_, true)) {
        shaderStamp_ = newest;
        return;
    }
    if (newest <= shaderStamp_) return;
    shaderStamp_ = newest;
    device_->waitIdle();
    scene_->reloadPipelines();
    skyEnv_->reloadPipelines();
    lights_->reloadPipelines();
    hiz_->reloadPipelines();
    if (rays_) rays_->reloadPipelines();
    if (gi_) gi_->reloadPipelines();
    exposure_->reloadPipelines();
    configDirty_ = true; // the graphics pipelines
    phx::log::info("Shaders reloaded");
}

// ---------------------------------------------------------------- a frame

void Renderer::render(const Simulation& sim, const CameraState& cam, const phx::ui::Composition& hud, double frameSeconds) {
    if (prepare(sim, cam, hud, frameSeconds)) submit();
    finishSubmit();
}

bool Renderer::prepare(const Simulation& sim, const CameraState& cam, const phx::ui::Composition& hud, double frameSeconds, const phx::ui::AtlasRows* atlas) {
    PHX_PROFILE_SCOPE("Renderer::prepare");
    pending_.reset();
    const auto t0 = std::chrono::steady_clock::now();
    if (device_->window().framebufferSize().empty()) return false; // minimised
    // (the render thread only marks the swapchain out of date: it is made again here, on the
    // thread that owns the window)
    if (!device_->swapchainMatchesWindow()) device_->recreateSwapchain(), configDirty_ = true;
    reloadShaders();
    if (configDirty_ || swapchainDirty_) configure();

    // 1. the frame slot and the swapchain images
    const RenderPath& path = targets_->path();
    const auto frame = device_->begin(path.frameGen, settings_.vsync);
    if (!frame) {
        configDirty_ = true; // the swapchain was made again
        return false;
    }
    materials_->advanceFrame(); // (after this slot's fence: released material slots age by a frame)
    profiler_.lap(CPUStage::Wait);

    // 2. streaming: textures first (they gate drawing), then geometry
    // (a time budget in play: new images and meshes are spread over frames; the loading screen has none)
    const auto deadline = streamBudgetMs_ > 0.0f ? std::chrono::steady_clock::now() + std::chrono::microseconds(i64(streamBudgetMs_ * 1000.0f))
                                                 : std::chrono::steady_clock::time_point::max();
    textures_->update(deadline);
    meshes_->update(frame->number, frameSeconds, deadline);
    profiler_.lap(CPUStage::Streaming);

    // 3. the view, the light (shadow cascades decide what casts), the GPU scene's batches, the
    //    dynamic objects
    const FrameView view = FrameView::make(cam, path.render, path.display, path.temporal(), history_, settings_.viewDistance, curvatureDrop(), frame->number);
    lighting_->update(sim, view, settings_, *targets_);
    streamer_->update(sim.route, view);
    scene_->update();
    if (rays_) rays_->update(); // (hit records uploaded with this frame's copies)
    dynamic_->gather(sim, {view, lighting_->cascades(), *streamer_, frameSeconds, backfaceCulling_, settings_.cabSunlight, settings_.detailDistance,
                      0.5 * double(view.render.height) * std::abs(double(view.proj[1][1])), settings_.lodMinPixels});
    // the ray tracing scene's BLAS: only for what is placed within its range (+ a margin while
    // moving), and the trains near (every 30 frames)
    if (rays_ && view.frame % 30 == 0) {
        std::vector<u8> wanted;
        scene_->objectsNear(view.camera, f64(rays_->range()) + 300.0, wanted);
        for (const RayItem& r : dynamic_->rayItems()) {
            if (wanted.size() <= r.object) wanted.resize(std::size_t(r.object) + 1, 0);
            wanted[r.object] = 1;
        }
        rays_->setWanted(std::move(wanted));
    }
    profiler_.lap(CPUStage::Gather);

    // 4. the frame's data: draws laid out, constants, all in this slot's arena
    const DynamicDraws& draws = dynamic_->layOut();
    GPUFrame constants = lighting_->constants(sim, view, settings_, *targets_, frame->slot, frameSeconds);
    const bool gi = gi_ && settings_.gi;
    const bool traced = rays_ && (gi || settings_.lampShadows); // (the TLAS only when something traces it)
    if (traced) {
        constants.tlas = rays_->tlas(frame->slot);
        constants.rayGeometries = rays_->geometries();
    }
    if (gi)
        constants.gi = gi_->prepare(frame->slot, view.camera, rays_->tlas(frame->slot), rays_->geometries(), meshes_->vertexHeap().buffer().address,
                                    meshes_->indexHeap().buffer().address, view.reset);
    if (settings_.autoExposure) constants.exposure = exposure_->address();
    const FrameArena::Layout arena = arena_->write(frame->slot, constants, *materials_, draws);
    scene_->prepare(frame->slot, sceneView(view));
    ui_->upload(frame->slot, hud, frame->number, frame->number + 1 > RenderDevice::kFrames ? frame->number + 1 - RenderDevice::kFrames : 0, atlas); // (begin() waited on the fence of frame number − kFrames)
    profiler_.lap(CPUStage::Build);
    pending_.emplace(Pending{*frame, view, arena, frameSeconds, traced, gi, t0, settings_});
    return true;
}

// On the render thread (game/TaskThread): nothing here reads the simulation, the game's state or
// anything the game thread changes meanwhile (the settings are this frame's copy). What it
// leaves for the game thread is taken by finishSubmit().
void Renderer::submit() {
    if (!pending_) return;
    PHX_PROFILE_SCOPE("Renderer::submit");
    Pending p = *std::exchange(pending_, std::nullopt);
    const RenderSettings& settings = p.settings;
    Submitted& out = submitted_.emplace();
    out.recordStart = std::chrono::steady_clock::now();
    out.view = p.view, out.t0 = p.t0;
    RenderDevice::Frame* frame = &p.frame;
    const FrameView& view = p.view;
    const bool traced = p.traced, gi = p.gi;
    const DynamicDraws& draws = dynamic_->draws();

    // 5. record: uploads and the compute work before any pass, then the passes
    const VkCommandBuffer cmd = frame->cmd;
    device_->gpuProfiler().beginSide(cmd, frame->slot, "upload"); // (the timeline's "GPU uploads" lane)
    device_->upload().record(cmd);
    device_->gpuProfiler().end(cmd, frame->slot);
    if (ui_->surfaceWork(frame->slot)) { // the DWM's surfaces whose content changed (timeline-only GPU scope)
        device_->gpuProfiler().beginSide(cmd, frame->slot, "ui.surfaces");
        ui_->prepare(cmd, frame->slot);
        device_->gpuProfiler().end(cmd, frame->slot);
    } else {
        ui_->prepare(cmd, frame->slot); // font atlas rows rasterised since the last frame
    }
    scene_->recordCull(cmd, frame->slot);   // the GPU scene's draws for this frame (indirect)
    lighting_->recordSky(cmd, settings);    // the sky's light, when it moved
    lights_->record(cmd, frame->slot, glm::vec3(view.X), glm::vec3(view.Y), glm::vec3(view.Z), glm::vec2(view.proj[0][0], view.proj[1][1]));
    FrameContext ctx{*frame, view, settings, *device_, *targets_, pipelines_, graph_, *scene_, *meshes_, *ui_, *hiz_, *lighting_, draws, p.arena, p.frameSeconds,
                     traced ? rays_.get() : nullptr, dynamic_->rayItems(), gi ? gi_.get() : nullptr, settings.autoExposure ? exposure_.get() : nullptr};
    FrameRecorder(ctx).record();
    out.reconfigure = ctx.reconfigure;
    out.drawCalls = ctx.drawCalls;
    captureScreenshot(*frame);
    if (static const bool debug = std::getenv("OTS_GRAPH_DEBUG") != nullptr; debug && frame->number % 600 == 30)
        phx::log::info("Render graph (frame {}):\n{}", frame->number, graph_.describe());
    out.submitStart = std::chrono::steady_clock::now();

    // 6. submit and present (out of date: made again by the next prepare())
    out.presented = device_->submit(*frame);
    finishScreenshots();
    out.paceStart = std::chrono::steady_clock::now();
    device_->pace(); // vsync: idle here, before the next frame's input is read
    out.end = std::chrono::steady_clock::now();
}

// On the game thread, once the render thread is done with the frame: its stage times, the view
// history, the statistics.
void Renderer::finishSubmit() {
    if (!submitted_) return;
    const Submitted s = *std::exchange(submitted_, std::nullopt);
    profiler_.charge(CPUStage::Record, s.recordStart, s.submitStart);
    profiler_.charge(CPUStage::Submit, s.submitStart, s.paceStart);
    profiler_.charge(CPUStage::Pace, s.paceStart, s.end);
    if (s.reconfigure || !s.presented) configDirty_ = true;
    advance(history_, s.view);
    updateStats(s.view, s.drawCalls);
    stats_.cpuMs = std::chrono::duration<f32, std::milli>(s.paceStart - s.t0).count();
}

// The GPU scene's view of this frame (camera-relative), with occlusion against the last frame's
// depth pyramid unless there is none to trust (a jump, a new configuration).
GPUScene::View Renderer::sceneView(const FrameView& v) const {
    GPUScene::View sv;
    sv.camera = v.camera;
    sv.planes = v.planes;
    sv.viewDistance = v.viewDistance;
    sv.curvature = v.curvature;
    sv.backfaceCulling = backfaceCulling_;
    sv.pixelsPerMetre = 0.5f * f32(v.render.height) * std::abs(v.proj[1][1]);
    sv.minPixels = settings_.lodMinPixels;
    streamer_->setMinPixels(settings_.lodMinPixels);
    const auto cascades = lighting_->cascades();
    sv.cascades = u32(cascades.size());
    for (std::size_t k = 0; k < cascades.size(); ++k) {
        const phx::ShadowCascade& c = cascades[k];
        sv.cascadeCenter[k] = glm::vec4(c.center, c.radius);
        sv.cascadeX[k] = glm::vec4(c.lightX, 0.0f), sv.cascadeY[k] = glm::vec4(c.lightY, 0.0f), sv.cascadeZ[k] = glm::vec4(c.lightZ, c.texelWorld);
    }
    static const bool noOcclusion = std::getenv("OTS_NO_OCCLUSION") != nullptr;
    if (hiz_->valid() && v.prev.valid && !v.reset && !noOcclusion) {
        sv.prevViewProj = v.prev.viewProj;
        sv.cameraMotion = glm::vec3(v.cameraMotion());
        sv.hizSlot = hiz_->slot(), sv.hizLevels = hiz_->levels(), sv.hizSize = hiz_->size();
    }
    if (static const bool debug = std::getenv("OTS_SCENE_DEBUG") != nullptr; debug && v.frame % 120 == 0) {
        const auto& d = scene_->stats().drawn;
        phx::log::info("scene: {} batches, {} instances; drawn opaque {} + {}, blend {} (sorted {}), shadow {} {} {} {}; occlusion {}", scene_->stats().batches,
                       scene_->stats().instances, d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7], sv.hizLevels ? "on" : "off");
    }
    return sv;
}

// ---------------------------------------------------------------- screenshots

// The final image (a transfer source after the frame) into a host buffer; written as a PNG
// once the frame's fence signals (finishScreenshots).
void Renderer::startVideo(const std::filesystem::path& path, unsigned fps) {
    const auto e = targets_->path().display;
    video_ = std::make_unique<VideoCapture>(path, e.width, e.height, fps);
}

void Renderer::captureScreenshot(const RenderDevice::Frame& f) {
    if (video_ && screenshotPath_.empty() && screenshotPending_.empty() && video_->due()) {
        const auto e = targets_->path().display;
        if (e.width == video_->width() && e.height == video_->height()) screenshotPath_ = "#video";
    }
    if (frameCheck_ && screenshotPath_.empty() && screenshotPending_.empty()) screenshotPath_ = "#check";
    if (screenshotPath_.empty() || !screenshotPending_.empty()) return;
    const VkExtent2D e = targets_->path().display;
    if (!screenshotBuffer_.buffer || screenshotExtent_.width != e.width || screenshotExtent_.height != e.height) {
        phx::destroyBuffer(device_->ctx(), screenshotBuffer_);
        screenshotExtent_ = e;
        screenshotBuffer_ = phx::createBuffer(device_->ctx(), VkDeviceSize(e.width) * e.height * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, phx::MemoryUsage::HostReadback);
    }
    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {e.width, e.height, 1};
    vkCmdCopyImageToBuffer(f.cmd, targets_->final.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, screenshotBuffer_.buffer, 1, &region);
    screenshotPending_ = std::exchange(screenshotPath_, {});
    screenshotFence_ = device_->fence(f);
}

void Renderer::finishScreenshots() {
    if (screenshotPending_.empty() || vkGetFenceStatus(device_->ctx().device, screenshotFence_) != VK_SUCCESS) return;
    vmaInvalidateAllocation(device_->ctx().allocator, screenshotBuffer_.allocation, 0, VK_WHOLE_SIZE);
    const u32 w = screenshotExtent_.width, h = screenshotExtent_.height;
    const u8* src = static_cast<const u8*>(screenshotBuffer_.mapped); // final image: RGBA8
    if (screenshotPending_ == "#video") {
        if (video_) video_->submit(src);
        screenshotPending_.clear();
        return;
    }
    std::vector<u8> rgb(std::size_t(w) * h * 3);
    for (std::size_t i = 0; i < std::size_t(w) * h; ++i) rgb[i * 3] = src[i * 4], rgb[i * 3 + 1] = src[i * 4 + 1], rgb[i * 3 + 2] = src[i * 4 + 2];
    if (screenshotPending_ == "#check") {
        // diagnostic: the frame's mean brightness, sudden drops reported
        double sum = 0;
        for (std::size_t i = 0; i < rgb.size(); i += 3 * 7) sum += rgb[i] + rgb[i + 1] + rgb[i + 2];
        const double mean = sum / (rgb.size() / 21.0) / 3.0;
        if (checkMean_ > 20.0 && mean < 0.5 * checkMean_) {
            const std::string out = std::format("/tmp/ots_black_{}.png", checkSaved_);
            if (checkSaved_ < 8 && phx::writePngRgb(out, w, h, rgb.data())) ++checkSaved_;
            phx::log::warn("frame {}: dark frame mean {:.1f} (avg {:.1f}) -> {}", device_->frameNumber(), mean, checkMean_, out);
        }
        checkMean_ = checkMean_ <= 0.0 ? mean : 0.9 * checkMean_ + 0.1 * mean;
    } else {
        // The readback slot can be reused next frame. Only owned pixels cross threads.
        // Ownerless writes drain on shutdown, even when queued prefetch is cancelled.
        ioThread().post(nullptr, JobPriority::View, [path = std::move(screenshotPending_), w, h, rgb = std::move(rgb)] {
            if (phx::writePngRgb(path, w, h, rgb.data())) phx::log::info("Screenshot: {}", path);
            else phx::log::warn("Could not write screenshot: {}", path);
        });
    }
    screenshotPending_.clear();
}

// ---------------------------------------------------------------- statistics

void Renderer::updateStats(const FrameView& v, u32 cpuDrawCalls) {
    PHX_PROFILE_SCOPE("Renderer::updateStats");
    // the GPU scene's draws are counted on the GPU (a frame or two late)
    const GPUScene::Stats& ss = scene_->stats();
    u32 gpuDraws = 0;
    for (u32 k = 0; k < u32(DrawBucket::Count); ++k)
        if (k != u32(DrawBucket::Blend)) gpuDraws += ss.drawn[k];
    stats_.drawCalls = cpuDrawCalls + gpuDraws;
    stats_.instances = dynamic_->draws().instanceCount + ss.instances;
    stats_.placementsVisible = dynamic_->stats().placementsVisible;
    stats_.animatedEvaluated = dynamic_->stats().animatedEvaluated;
    stats_.textureBytes = textures_->residentBytes();
    stats_.texturesPartial = textures_->partialCount(), stats_.textureUpgrades = textures_->upgradeCount();
    stats_.textureRawBytes = textures_->uncompressedBytes();
    stats_.textureCount = textures_->residentCount();
    stats_.texturesPending = textures_->pendingCount();
    stats_.vertexBytes = meshes_->vertexHeap().used() * sizeof(GPUVertex);
    stats_.indexBytes = meshes_->indexHeap().used() * sizeof(u16);
    stats_.vertexCapacity = meshes_->vertexHeap().capacity() * sizeof(GPUVertex);
    stats_.indexCapacity = meshes_->indexHeap().capacity() * sizeof(u16);
    stats_.meshesResident = meshes_->residentCount();
    stats_.meshesPending = meshes_->pendingCount();
    stats_.jobs = pool_.load();
    stats_.presentedPerFrame = targets_->path().frameGen + 1;
    stats_.rayQuery = rays_ != nullptr, stats_.gi = gi_ && settings_.gi;
    if (rays_) {
        const RayScene::Stats& rs = rays_->stats();
        stats_.rayObjects = rs.objects, stats_.rayPending = rs.pending, stats_.blasBytes = rs.blasBytes;
    }
    if (settings_.autoExposure && v.frame % 10 == 0) {
        const glm::vec2 e = exposure_->read();
        stats_.adaptation = e.x, stats_.sceneLuminance = e.y;
    } else if (!settings_.autoExposure) {
        stats_.adaptation = 1.0f;
    }
    if (static const bool debug = std::getenv("OTS_GI_DEBUG") != nullptr; debug && v.frame % 120 == 0)
        phx::log::info("gi: {} ray objects ({} waiting, {:.0f} MB BLAS), adaptation x{:.2f} (scene {:.3f}, sky exposure 2^{:.1f}), gpu gi {:.2f} ms", stats_.rayObjects,
                       stats_.rayPending, f64(stats_.blasBytes) / 1048576.0, stats_.adaptation, stats_.sceneLuminance,
                       std::log2(std::max(skyEnv_->readLight()[9].w, 1e-9f)), stats_.gpuMs[0]);
    const auto& gpu = device_->gpuProfiler().smoothed();
    stats_.gpuTimed = gpu.size() == kGpuPassNames.size();
    for (std::size_t i = 0; i < stats_.gpuMs.size(); ++i) stats_.gpuMs[i] = i < gpu.size() ? f32(gpu[i].second) : 0.0f;
    if (TraceWriter* t = profiler_.trace(); t && stats_.gpuTimed && profiler_.samples() > 0) { // the GPU's passes, laid end to end from the frame's start
        double at = t->us(profiler_.frameStart());
        for (std::size_t i = 0; i < gpu.size(); ++i) t->add(kGpuPassNames[i], TraceWriter::Gpu, at, gpu[i].second * 1000.0), at += gpu[i].second * 1000.0;
    }
    if (v.frame % 30 == 0) {
        const VulkanContext& ctx = device_->ctx();
        std::array<VmaBudget, VK_MAX_MEMORY_HEAPS> budgets;
        vmaGetHeapBudgets(ctx.allocator, budgets.data());
        VkPhysicalDeviceMemoryProperties mp;
        vkGetPhysicalDeviceMemoryProperties(ctx.physicalDevice, &mp);
        stats_.vramUsage = stats_.vramBudget = 0;
        for (u32 h = 0; h < mp.memoryHeapCount; ++h)
            if (mp.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) {
                stats_.vramUsage += budgets[h].statistics.allocationBytes;
                stats_.vramBudget += budgets[h].budget;
            }
    }
}

} // namespace ots
