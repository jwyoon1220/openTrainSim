#pragma once
// One frame's GPU work, recorded pass by pass (docs/architecture.md "렌더러 구조"):
//
//   gi       new objects' BLAS, this frame's TLAS, the GI probe rays and update (ray queries)
//   shadow   the sun's cascades into the 2×2 atlas (GPU scene + dynamic casters)
//   scene    sky / background, opaque, translucent (back to front), rain and snow
//   ssao     ambient occlusion into the scene; then the depth pyramid for the next frame
//   aa       DLSS, or TAA / FSR / SSAA resolve → output-resolution HDR
//   post     the eye's adaptation, bloom, tonemap (+ FXAA)
//   ui       the HUD (with frame generation also into HUD-less and UI-only images)
//   present  generated frames (DLSS-G), then the rendered one, blitted to the swapchain
//
// Every image access goes through the render graph, which places the barriers. The GPU
// profiler opens one scope per pass in this order (kGpuPassNames).
#include "render/DynamicScene.hpp"
#include "render/FrameArena.hpp"
#include "render/FrameLighting.hpp"
#include "render/FrameView.hpp"
#include "render/RenderDevice.hpp"
#include "render/RenderTargets.hpp"
#include "render/ScenePipelines.hpp"

#include "phx/gpu/RenderGraph.hpp"
#include "phx/render/UIRenderer.hpp"

namespace ots {

class GPUScene;
class HiZ;
class RayScene;
class GlobalIllumination;
class Exposure;

struct FrameContext {
    const RenderDevice::Frame& frame;
    const FrameView& view;
    const RenderSettings& settings;
    RenderDevice& device;
    RenderTargets& targets;
    const ScenePipelines& pipelines;
    RenderGraph& graph;
    GPUScene& scene;
    MeshCache& meshes;
    UIRenderer& ui;
    HiZ& hiz;
    const FrameLighting& lighting;
    const DynamicDraws& draws;
    const FrameArena::Layout& arena;
    double frameSeconds = 0.0;
    RayScene* rays = nullptr;              // ray queries (none: no device support)
    std::span<const RayItem> rayItems;     // moving objects for them (trains)
    GlobalIllumination* gi = nullptr;      // GI volumes this frame (none: off)
    Exposure* exposure = nullptr;          // the eye's adaptation (none: off)
    // results
    u32 drawCalls = 0;          // recorded on the CPU (the GPU scene counts its own)
    bool reconfigure = false;   // DLSS or frame generation failed: choose the path again
};

class FrameRecorder {
public:
    explicit FrameRecorder(FrameContext& c);
    // Every pass, ending with the rendered image in the swapchain and `final` readable as a
    // transfer source (screenshots).
    void record();

private:
    void globalIllumination();
    void shadows();
    void scene();
    void ambientOcclusion();
    void upscale();
    void post();
    void present();

    void gpuPass(std::size_t index);
    void drawList(DynamicDraws::List list);
    void pushConstants(const PushConstants& pc) const;
    void beginDisplayPass(const Image& target, bool clear) const;
    void drawTonemap(VkCommandBuffer cmd) const;
    void blitToSwapchain(const Image& src, VkImageLayout srcLayout, u32 image);

    FrameContext& c_;
    VkCommandBuffer cmd_;
    const RenderPath& path_;
    const RenderTargets::GraphIds& ids_;
    PushConstants pc_{};
    bool ssao_ = false;
};

} // namespace ots
