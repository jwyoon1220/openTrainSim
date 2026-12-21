#pragma once
#include "world/WorldScene.hpp"
// The renderer (docs/architecture.md "렌더러 구조"): what the game sees is this class — settings,
// the objects to keep, render(), statistics. Inside, the frame is the work of small modules,
// each owning its own state:
//
//   RenderDevice    the Vulkan device, swapchain, frames in flight (acquire, submit, present)
//   RenderTargets   the render path for the AA mode, its images, the post-processing modules
//   ScenePipelines  the graphics pipelines of that path
//   SceneStreamer   static placements around the camera as GPU scene batches (GPU-driven)
//   DynamicScene    trains, animated objects, the cab, the control centre → flat draw arrays
//   FrameLighting   sky, sun shadows, fog, background, weather, lamps → the frame's constants
//   FrameArena      each frame slot's host buffer (constants, materials, instances, commands)
//   FrameRecorder   the passes, their image accesses declared to the render graph
//
// A frame: begin (device) → stream → view (FrameView) → light → gather → lay out → write
// (arena) → record → submit. Data flows one way: each step reads the ones before it.
#include "phx/ui/Compositor.hpp"
#include "cab/Cab.hpp"
#include "ctc/ControlCenter.hpp"
#include "render/DynamicScene.hpp"
#include "render/Exposure.hpp"
#include "render/FrameArena.hpp"
#include "render/FrameLighting.hpp"
#include "render/FrameView.hpp"
#include "render/GPUScene.hpp"
#include "render/GlobalIllumination.hpp"
#include "render/HiZ.hpp"
#include "render/LightList.hpp"
#include "render/MeshCache.hpp"
#include "render/RayScene.hpp"
#include "render/RenderDevice.hpp"
#include "render/RenderSettings.hpp"
#include "render/RenderTargets.hpp"
#include "render/ScenePipelines.hpp"
#include "render/SceneStreamer.hpp"
#include "render/SkyEnvironment.hpp"
#include "sim/World.hpp"
#include "util/Profiler.hpp"

#include "phx/gpu/RenderGraph.hpp"
#include "phx/platform/Window.hpp"
#include "phx/render/UIRenderer.hpp"

#include <chrono>
#include <cstdlib>
#include <optional>
#include <filesystem>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace ots {

class VideoCapture;
namespace world {
class WorldScene;
}

class Renderer {
public:
    Renderer(phx::Window& window, const RenderSettings& settings, ObjectLibrary& lib, ThreadPool& pool);
    ~Renderer();
    Renderer(const Renderer&) = delete;
    Renderer& operator=(const Renderer&) = delete;

    // ---- what to draw
    // Pins the train's objects (exterior cars, cab) so they are never evicted.
    void pinTrain(const TrainDef& train);
    // Pins the exterior car objects of an AI train type (see Simulation::traffic).
    void pinTrafficTrain(const TrainDef& train);
    // The 3D cab (cab.json): replaces the openBVE cab while set; its objects are pinned.
    void setCab(const Cab* cab);
    // CTC control centre (building + control room); its objects are pinned.
    void setControlCenter(const ctc::ControlCenter* centre);
    // The world runtime's scene (null: none): streamed by partition around the camera and drawn
    // with the route; `aspect` gives a signal head's aspect (RailSnapshot signal index).
    // `doors`: a platform's screen door opening (0 … 1) for the leaves (world/WorldScene ScenePlacement::door).
    // `route`: the route set from a signal, its number among the signal's routes (1 …), 0 none.
    void setWorldScene(world::WorldScene* scene, std::function<int(u32)> aspect = {}, std::function<double(u32)> doors = {}, std::function<int(u32)> route = {},
                       std::function<BoardContent(u32)> board = {}, std::function<double(u32)> switchThrow = {});
    // Requests everything around a camera without drawing (loading screen).
    void prefetch(const Route& route, double trackPosition, const glm::dvec3& camera) { streamer_->prefetch(route, trackPosition, camera, settings_.viewDistance); }
    // Anything still loading at `upTo` or more urgent (Idle = anything at all).
    [[nodiscard]] bool streaming(JobPriority upTo = JobPriority::Idle) const;
    // Uploads of new textures and meshes per frame: within [render] streamBudgetMs (false: as
    // many as fit, for the loading screen).
    void limitStreaming(bool on) { streamBudgetMs_ = on ? settings_.streamBudgetMs : 0.0f; }

    // ---- a frame
    // `ui`: the DWM's composition, drawn over the tone-mapped scene (the Base layer).
    void render(const Simulation& sim, const CameraState& cam, const phx::ui::Composition& ui, double frameSeconds);
    // render() in two halves: prepare() reads the simulation (the view, the dynamic objects, the
    // frame's constants); submit() records, submits and presents without touching it, so the
    // simulation may be stepped on its own thread in between. false: no frame (minimised, the
    // swapchain made again); submit() is then a no-op.
    // `atlas`: font atlas rows that came with a composition from the UI thread (null: inline UI).
    bool prepare(const Simulation& sim, const CameraState& cam, const phx::ui::Composition& ui, double frameSeconds, const phx::ui::AtlasRows* atlas = nullptr);
    // May run on the render thread, while the game thread goes on with anything but this renderer.
    void submit();
    // Back on the game thread after submit(): its timings, the view history, the statistics.
    void finishSubmit();
    // Images presented per rendered frame (1 + frames generated by DLSS-G).
    [[nodiscard]] u32 presentedPerFrame() const { return targets_->path().frameGen + 1; }

    // ---- settings (lighting and effects take effect next frame; the rest rebuilds the path)
    void setViewDistance(f32 d) { settings_.viewDistance = d; }
    void setEarthCurvature(bool on) { settings_.earthCurvature = on; }
    // How far geometry sinks per square metre of horizontal distance from the camera (0: flat).
    [[nodiscard]] f32 curvatureDrop() const { return settings_.earthCurvature ? f32((1.0 - kRefraction) / (2.0 * kEarthRadius)) : 0.0f; }
    static constexpr double kEarthRadius = 6371008.8, kRefraction = 0.13;
    void setShadows(bool on) { settings_.shadows = on; }
    void setSsao(bool on) { settings_.ssao = on, configDirty_ = true; }
    void setBloom(f32 v) { settings_.bloom = v; }
    void setGi(bool on) { settings_.gi = on; }
    void setLampShadows(bool on) { settings_.lampShadows = on, configDirty_ = true; }
    void setAutoExposure(bool on) { settings_.autoExposure = on; }
    // Hardware ray queries (GI and lamp shadows need them).
    [[nodiscard]] bool rayQuery() const { return rays_ != nullptr; }
    void setWeather(const Weather& w) { settings_.weather = w; }
    [[nodiscard]] const Weather& weather() const { return settings_.weather; }
    void setGrade(f32 saturation, f32 contrast, f32 vignette) { settings_.saturation = saturation, settings_.contrast = contrast, settings_.vignette = vignette; }
    [[nodiscard]] const RenderSettings& settings() const { return settings_; }
    void setAaMode(AAMode m) { settings_.aa = m, configDirty_ = true; }
    void setFrameGen(u32 generated) { settings_.frameGen = generated, configDirty_ = true; }
    void setVsync(bool on) { settings_.vsync = on, swapchainDirty_ = true; }
    [[nodiscard]] AAMode aaMode() const { return settings_.aa; }
    [[nodiscard]] u32 frameGen() const { return settings_.frameGen; }
    [[nodiscard]] bool vsync() const { return settings_.vsync; }
    [[nodiscard]] bool dlssAvailable() const { return targets_->upscaler().dlssAvailable(); }
    [[nodiscard]] u32 frameGenMax() const { return targets_->upscaler().frameGenMaxGenerated(); }
    [[nodiscard]] const std::string& dlssStatus() const { return targets_->upscaler().status(); }
    // What actually runs (after DLSS fallback / MSAA limits), e.g. "FSR 1 Quality 1067x600".
    [[nodiscard]] const std::string& activeDescription() const { return targets_->path().description; }
    [[nodiscard]] f32 viewDistance() const { return settings_.viewDistance; }
    void toggleBackfaceCulling() { backfaceCulling_ = !backfaceCulling_; } // openBVE F11
    [[nodiscard]] bool backfaceCulling() const { return backfaceCulling_; }

    // ---- output and diagnostics
    // Saves the next presented frame as a PNG (written after the GPU finished it).
    void requestScreenshot(std::string path) { screenshotPath_ = std::move(path); }
    void finishScreenshots();
    void startVideo(const std::filesystem::path& path, unsigned fps);
    // Debug: logs the objects whose bounding spheres the ray through screen point (u, v ∈ [-1, 1]) hits.
    void pick(f32 u, f32 v) { dynamic_->pick(u, v); }
    [[nodiscard]] const RenderStats& stats() const { return stats_; }
    // Main-thread frame timing: the game laps its own stages, render() laps the renderer's.
    [[nodiscard]] FrameProfiler& profiler() { return profiler_; }
    [[nodiscard]] const FrameProfiler& profiler() const { return profiler_; }
    [[nodiscard]] phx::Extent2D extent() const { return {device_->swapchain().extent.width, device_->swapchain().extent.height}; }
    [[nodiscard]] const std::string& gpuName() const { return device_->ctx().caps.deviceName; }

private:
    void configure();     // the render path, its targets and pipelines (GPU idle)
    void reloadShaders(); // development: pipelines made again when a .spv changes
    void pin(ObjectId id);
    GPUScene::View sceneView(const FrameView& v) const;
    void captureScreenshot(const RenderDevice::Frame& f);
    void updateStats(const FrameView& v, u32 cpuDrawCalls);

    RenderSettings settings_;
    ObjectLibrary& lib_;
    ThreadPool& pool_;
    // the device and the resources everything shares
    std::unique_ptr<RenderDevice> device_;
    std::unique_ptr<TextureCache> textures_;
    std::unique_ptr<MaterialTable> materials_;
    std::unique_ptr<MeshCache> meshes_;
    std::unique_ptr<GPUScene> scene_;
    std::unique_ptr<SkyEnvironment> skyEnv_;
    std::unique_ptr<LightList> lights_;
    std::unique_ptr<RayScene> rays_;               // with ray queries only
    std::unique_ptr<GlobalIllumination> gi_;       // with ray queries only
    std::unique_ptr<Exposure> exposure_;
    std::unique_ptr<HiZ> hiz_;
    std::unique_ptr<phx::UIRenderer> ui_;
    // the frame's modules
    std::unique_ptr<RenderTargets> targets_;
    ScenePipelines pipelines_;
    phx::RenderGraph graph_;
    std::unique_ptr<SceneStreamer> streamer_;
    std::unique_ptr<DynamicScene> dynamic_;
    std::unique_ptr<FrameLighting> lighting_;
    std::unique_ptr<FrameArena> arena_;
    ViewHistory history_;
    // state
    bool configDirty_ = true, swapchainDirty_ = false;
    f32 streamBudgetMs_ = 0.0f; // limitStreaming()
    bool backfaceCulling_ = true;
    std::vector<ObjectId> pinned_;
    std::filesystem::file_time_type shaderStamp_{};
    bool shaderStamped_ = false;
    // screenshots (and OTS_FRAMECHECK: dark-frame detection)
    std::string screenshotPath_, screenshotPending_;
    std::unique_ptr<VideoCapture> video_;
    phx::Buffer screenshotBuffer_;
    VkExtent2D screenshotExtent_{};
    VkFence screenshotFence_ = VK_NULL_HANDLE;
    bool frameCheck_ = std::getenv("OTS_FRAMECHECK") != nullptr;
    double checkMean_ = 0.0;
    int checkSaved_ = 0;
    // the frame between prepare() and submit()
    struct Pending {
        RenderDevice::Frame frame;
        FrameView view;
        FrameArena::Layout arena;
        double frameSeconds;
        bool traced, gi;
        std::chrono::steady_clock::time_point t0;
        RenderSettings settings; // as they were at prepare() (the game thread may change them meanwhile)
    };
    std::optional<Pending> pending_;
    // what submit() leaves for finishSubmit()
    struct Submitted {
        FrameView view;
        u32 drawCalls = 0;
        bool reconfigure = false, presented = true;
        std::chrono::steady_clock::time_point t0, recordStart, submitStart, paceStart, end;
    };
    std::optional<Submitted> submitted_;
    // reporting
    RenderStats stats_;
    FrameProfiler profiler_;
};

} // namespace ots
