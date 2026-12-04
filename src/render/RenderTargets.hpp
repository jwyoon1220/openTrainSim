#pragma once
// The images a frame renders into and the post-processing that reads them (docs/architecture.md
// "렌더러 구조"). configure() turns the requested anti-aliasing / upscaling into a RenderPath
// (what the device supports: MSAA counts, DLSS, frame generation), then makes the targets of
// that path and sizes the post-processing modules to them:
//
//   scene (render resolution: HDR colour [+ MSAA resolve], motion vectors, depth [+ resolve])
//     → output (display resolution HDR: DLSS / TAA / FSR / SSAA) → final (display, 8-bit)
//     [→ HUD-less, UI-only and generated images with frame generation]
//
// plus the sun's shadow atlas. Every image is registered with the render graph (track()).
#include "render/RenderDevice.hpp"
#include "render/RenderSettings.hpp"

#include "phx/gpu/RenderGraph.hpp"
#include "phx/gpu/Resources.hpp"
#include "phx/render/AntiAliasing.hpp"
#include "phx/render/Bloom.hpp"
#include "phx/render/SSAO.hpp"
#include "phx/render/Upscaler.hpp"

#include <memory>
#include <string>

namespace ots {

// What actually runs for the requested AAMode on this device.
struct RenderPath {
    VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
    UpscaleMode upscale = UpscaleMode::Native;
    bool motion = false;   // motion vectors (single-sample paths)
    bool resolves = false; // the output image is written (DLSS / AntiAliasing resolve)
    u32 frameGen = 0;      // generated frames per rendered frame
    VkExtent2D render{}, display{};
    f32 mipBias = 0.0f;
    std::string description; // e.g. "FSR 1 Quality 1067x600 -> 1600x900"
    [[nodiscard]] bool msaa() const { return samples != VK_SAMPLE_COUNT_1_BIT; }
    [[nodiscard]] bool temporal() const { return isDlss(upscale) || isTemporalAA(upscale); }
};

class RenderTargets {
public:
    static constexpr VkFormat kHdrFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
    static constexpr VkFormat kMotionFormat = VK_FORMAT_R16G16_SFLOAT;
    static constexpr VkFormat kFinalFormat = VK_FORMAT_R8G8B8A8_UNORM;
    static constexpr VkFormat kDepthFormat = VK_FORMAT_D32_SFLOAT;

    explicit RenderTargets(RenderDevice& device);
    ~RenderTargets();
    RenderTargets(const RenderTargets&) = delete;
    RenderTargets& operator=(const RenderTargets&) = delete;

    // The path for `settings`, the swapchain it needs (frame generation holds more images) and
    // its targets. The GPU must be idle. `swapchainDirty`: make the swapchain again regardless.
    void configure(const RenderSettings& settings, bool swapchainDirty);
    [[nodiscard]] const RenderPath& path() const { return path_; }

    // The sun's shadow atlas: 2×2 cascades of `resolution` each (made again when it changes).
    void ensureShadowAtlas(u32 resolution);
    [[nodiscard]] u32 shadowAtlasSize() const { return shadowSize_; }
    [[nodiscard]] u32 shadowSlot() const { return shadowSlot_; }
    // The atlas was just made: no pass has given it a sampled layout yet (consumes the flag).
    bool takeShadowFresh() { return std::exchange(shadowFresh_, false); }

    // the images (empty when the path has none)
    Image sceneColor, sceneResolve, depth, depthResolve, motion, output, final, hudless, ui, fgOut, shadowAtlas;
    // the HDR scene the post-processing reads: the MSAA resolve, else the colour target
    [[nodiscard]] const Image& scene() const { return path_.msaa() ? sceneResolve : sceneColor; }

    // post-processing modules sized to the targets
    [[nodiscard]] Upscaler& upscaler() { return *upscaler_; }
    [[nodiscard]] const Upscaler& upscaler() const { return *upscaler_; }
    [[nodiscard]] AntiAliasing& antiAliasing() { return *aa_; }
    [[nodiscard]] SSAO& ssao() { return *ssao_; }
    [[nodiscard]] Bloom& bloom() { return *bloom_; }

    // The images' ids in `graph` (made or refreshed: recreated images start over from UNDEFINED).
    struct GraphIds {
        RenderGraph::ImageId shadow = RenderGraph::kNone, sceneColor = RenderGraph::kNone, sceneResolve = RenderGraph::kNone,
                             motion = RenderGraph::kNone, depth = RenderGraph::kNone, depthResolve = RenderGraph::kNone, output = RenderGraph::kNone,
                             hudless = RenderGraph::kNone, final = RenderGraph::kNone, ui = RenderGraph::kNone, fgOut = RenderGraph::kNone;
        std::array<RenderGraph::ImageId, 16> swapchain = [] {
            std::array<RenderGraph::ImageId, 16> a;
            a.fill(RenderGraph::kNone);
            return a;
        }();
        [[nodiscard]] RenderGraph::ImageId scene(bool msaa) const { return msaa ? sceneResolve : sceneColor; }
    };
    const GraphIds& track(RenderGraph& graph);
    RenderGraph::ImageId trackSwapchain(RenderGraph& graph, u32 image);

private:
    void destroy();
    RenderDevice& device_;
    VkSampleCountFlags supportedSamples_ = VK_SAMPLE_COUNT_1_BIT;
    RenderPath path_;
    u32 shadowSize_ = 0, shadowSlot_ = 0;
    bool shadowFresh_ = false;
    std::unique_ptr<Upscaler> upscaler_;
    std::unique_ptr<AntiAliasing> aa_;
    std::unique_ptr<SSAO> ssao_;
    std::unique_ptr<Bloom> bloom_;
    GraphIds ids_;
};

} // namespace ots
