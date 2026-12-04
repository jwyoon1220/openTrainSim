#include "render/Renderer.hpp"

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
    meshes_->setListener(scene_.get());
    skyEnv_ = std::make_unique<SkyEnvironment>(ctx, bindless, 0); // game storage slots 0..5
    lights_ = std::make_unique<LightList>(ctx, bindless, kFrames);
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
    pool_.cancelQueued(); // quitting: queued prefetch is not worth waiting for
    pool_.waitIdle();
    pipelines_.destroy(device_->ctx());
    arena_.reset();
    lighting_.reset();
    dynamic_.reset();
    streamer_.reset();
    targets_.reset();
    ui_.reset();
    meshes_->setListener(nullptr);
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

void Renderer::setWorldScene(world::WorldScene* scene, std::function<int(u32)> aspect) {
    streamer_->setWorld(scene);
    dynamic_->setWorld(scene, aspect);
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
    pipelines_.create(device_->ctx(), device_->bindless(), targets_->path());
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
    configDirty_ = true; // the graphics pipelines
    phx::log::info("Shaders reloaded");
}

// ---------------------------------------------------------------- a frame

void Renderer::render(const Simulation& sim, const CameraState& cam, std::span<const phx::ui::Vertex> hud, double frameSeconds) {
    const auto t0 = std::chrono::steady_clock::now();
    if (device_->window().framebufferSize().empty()) return; // minimised
    if (!device_->swapchainMatchesWindow()) device_->recreateSwapchain(), configDirty_ = true;
    reloadShaders();
    if (configDirty_ || swapchainDirty_) configure();

    // 1. the frame slot and the swapchain images
    const RenderPath& path = targets_->path();
    const auto frame = device_->begin(path.frameGen, settings_.vsync);
    if (!frame) {
        configDirty_ = true; // the swapchain was made again
        return;
    }
    profiler_.lap(CPUStage::Wait);

    // 2. streaming: textures first (they gate drawing), then geometry
    textures_->update();
    meshes_->update(frame->number, frameSeconds);
    profiler_.lap(CPUStage::Streaming);

    // 3. the view, the light (shadow cascades decide what casts), the GPU scene's batches, the
    //    dynamic objects
    const FrameView view = FrameView::make(cam, path.render, path.display, path.temporal(), history_, settings_.viewDistance, curvatureDrop(), frame->number);
    lighting_->update(sim, view, settings_, *targets_);
    streamer_->update(sim.route, view);
    scene_->update();
    dynamic_->gather(sim, {view, lighting_->cascades(), *streamer_, frameSeconds, backfaceCulling_, settings_.cabSunlight});
    profiler_.lap(CPUStage::Gather);

    // 4. the frame's data: draws laid out, constants, all in this slot's arena
    const DynamicDraws& draws = dynamic_->layOut();
    const GPUFrame constants = lighting_->constants(sim, view, settings_, *targets_, frame->slot, frameSeconds);
    const FrameArena::Layout arena = arena_->write(frame->slot, constants, *materials_, draws);
    scene_->prepare(frame->slot, sceneView(view));
    ui_->upload(frame->slot, hud);
    profiler_.lap(CPUStage::Build);

    // 5. record: uploads and the compute work before any pass, then the passes
    const VkCommandBuffer cmd = frame->cmd;
    device_->upload().record(cmd);
    ui_->prepare(cmd, frame->slot);         // font atlas rows rasterised since the last frame
    scene_->recordCull(cmd, frame->slot);   // the GPU scene's draws for this frame (indirect)
    lighting_->recordSky(cmd, settings_);   // the sky's light, when it moved
    lights_->record(cmd, frame->slot, glm::vec3(view.X), glm::vec3(view.Y), glm::vec3(view.Z), glm::vec2(view.proj[0][0], view.proj[1][1]));
    FrameContext ctx{*frame, view, settings_, *device_, *targets_, pipelines_, graph_, *scene_, *meshes_, *ui_, *hiz_, *lighting_, draws, arena, frameSeconds};
    FrameRecorder(ctx).record();
    if (ctx.reconfigure) configDirty_ = true;
    captureScreenshot(*frame);
    if (static const bool debug = std::getenv("OTS_GRAPH_DEBUG") != nullptr; debug && frame->number % 600 == 30)
        phx::log::info("Render graph (frame {}):\n{}", frame->number, graph_.describe());
    profiler_.lap(CPUStage::Record);

    // 6. submit and present
    if (!device_->submit(*frame)) configDirty_ = true;
    profiler_.lap(CPUStage::Submit);
    finishScreenshots();
    advance(history_, view);
    updateStats(view, ctx.drawCalls);
    stats_.cpuMs = std::chrono::duration<f32, std::milli>(std::chrono::steady_clock::now() - t0).count();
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
void Renderer::captureScreenshot(const RenderDevice::Frame& f) {
    if (frameCheck_ && screenshotPath_.empty() && screenshotPending_.empty()) screenshotPath_ = "#check";
    if (screenshotPath_.empty() || !screenshotPending_.empty()) return;
    const VkExtent2D e = targets_->path().display;
    phx::destroyBuffer(device_->ctx(), screenshotBuffer_);
    screenshotExtent_ = e;
    screenshotBuffer_ = phx::createBuffer(device_->ctx(), VkDeviceSize(e.width) * e.height * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, phx::MemoryUsage::HostReadback);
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
    std::vector<u8> rgb(std::size_t(w) * h * 3);
    const u8* src = static_cast<const u8*>(screenshotBuffer_.mapped); // final image: RGBA8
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
    } else if (phx::writePngRgb(screenshotPending_, w, h, rgb.data())) {
        phx::log::info("Screenshot: {}", screenshotPending_);
    }
    screenshotPending_.clear();
    phx::destroyBuffer(device_->ctx(), screenshotBuffer_);
}

// ---------------------------------------------------------------- statistics

void Renderer::updateStats(const FrameView& v, u32 cpuDrawCalls) {
    // the GPU scene's draws are counted on the GPU (a frame or two late)
    const GPUScene::Stats& ss = scene_->stats();
    u32 gpuDraws = 0;
    for (u32 k = 0; k < u32(DrawBucket::Count); ++k)
        if (k != u32(DrawBucket::Blend)) gpuDraws += ss.drawn[k];
    stats_.drawCalls = cpuDrawCalls + gpuDraws;
    stats_.instances = u32(dynamic_->draws().instances.size()) + ss.instances;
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
