#include "phx/gpu/MemoryLedger.hpp"
#include "render/RenderTargets.hpp"

#include "phx/core/Log.hpp"
#include "phx/render/PostSlots.hpp"

#include <cmath>
#include <format>

namespace ots {

namespace {

Image createTarget(VulkanContext& ctx, VkExtent2D e, VkFormat fmt, VkSampleCountFlagBits samples, VkImageUsageFlags usage, bool depth) {
    Image img;
    img.format = fmt;
    img.extent = e;
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = fmt;
    ci.extent = {e.width, e.height, 1};
    ci.mipLevels = 1;
    ci.arrayLayers = 1;
    ci.samples = samples;
    ci.usage = usage;
    VmaAllocationCreateInfo ai{};
    ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    ai.flags = VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
    if (usage & VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT) ai.preferredFlags = VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT;
    VK_CHECK(vmaCreateImage(ctx.allocator, &ci, &ai, &img.image, &img.allocation, nullptr));
    phx::gpu::track(ctx.allocator, img.allocation, phx::gpu::GpuUse::Targets);
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = img.image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = fmt;
    vi.subresourceRange = {VkImageAspectFlags(depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT), 0, 1, 0, 1};
    VK_CHECK(vkCreateImageView(ctx.device, &vi, nullptr, &img.view));
    return img;
}

struct AAChoice {
    u32 samples;
    UpscaleMode upscale;
};
AAChoice aaChoice(AAMode m) {
    using U = UpscaleMode;
    switch (m) {
    case AAMode::Msaa2: return {2, U::Native};
    case AAMode::Msaa4: return {4, U::Native};
    case AAMode::Msaa8: return {8, U::Native};
    case AAMode::Fxaa: return {1, U::FXAA};
    case AAMode::Taa: return {1, U::TAA};
    case AAMode::Ssaa: return {1, U::SSAA};
    case AAMode::FsrQuality: return {1, U::FsrQuality};
    case AAMode::FsrBalanced: return {1, U::FsrBalanced};
    case AAMode::FsrPerformance: return {1, U::FsrPerformance};
    case AAMode::FsrUltra: return {1, U::FsrUltraPerformance};
    case AAMode::Dlaa: return {1, U::DLAA};
    case AAMode::DlssQuality: return {1, U::Quality};
    case AAMode::DlssBalanced: return {1, U::Balanced};
    case AAMode::DlssPerformance: return {1, U::Performance};
    case AAMode::DlssUltra: return {1, U::UltraPerformance};
    default: return {1, U::Native};
    }
}

struct AAName {
    AAMode mode;
    std::string_view name, key;
};
constexpr auto kAaNames = std::to_array<AAName>({
    {AAMode::Off, "Off", "off"},
    {AAMode::Msaa2, "MSAA 2x", "msaa2"},
    {AAMode::Msaa4, "MSAA 4x", "msaa4"},
    {AAMode::Msaa8, "MSAA 8x", "msaa8"},
    {AAMode::Fxaa, "FXAA", "fxaa"},
    {AAMode::Taa, "TAA", "taa"},
    {AAMode::Ssaa, "SSAA 2.25x", "ssaa"},
    {AAMode::FsrQuality, "FSR 1 Quality", "fsr-quality"},
    {AAMode::FsrBalanced, "FSR 1 Balanced", "fsr-balanced"},
    {AAMode::FsrPerformance, "FSR 1 Performance", "fsr-performance"},
    {AAMode::FsrUltra, "FSR 1 Ultra Perf.", "fsr-ultra"},
    {AAMode::Dlaa, "DLAA", "dlaa"},
    {AAMode::DlssQuality, "DLSS Quality", "dlss-quality"},
    {AAMode::DlssBalanced, "DLSS Balanced", "dlss-balanced"},
    {AAMode::DlssPerformance, "DLSS Performance", "dlss-performance"},
    {AAMode::DlssUltra, "DLSS Ultra Perf.", "dlss-ultra"},
});

} // namespace

std::string_view aaModeName(AAMode m) {
    const auto it = std::ranges::find(kAaNames, m, &AAName::mode);
    return it != kAaNames.end() ? it->name : "?";
}
std::string_view aaModeKey(AAMode m) {
    const auto it = std::ranges::find(kAaNames, m, &AAName::mode);
    return it != kAaNames.end() ? it->key : "off";
}
std::optional<AAMode> parseAaMode(std::string_view s) {
    const auto it = std::ranges::find(kAaNames, s, &AAName::key);
    return it != kAaNames.end() ? std::optional(it->mode) : std::nullopt;
}

RenderTargets::RenderTargets(RenderDevice& device) : device_(device) {
    VulkanContext& ctx = device.ctx();
    upscaler_ = std::make_unique<Upscaler>(ctx);
    aa_ = std::make_unique<AntiAliasing>(ctx, device.bindless());
    ssao_ = std::make_unique<SSAO>(ctx, device.bindless());
    bloom_ = std::make_unique<Bloom>(ctx, device.bindless());
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(ctx.physicalDevice, &props);
    supportedSamples_ = props.limits.framebufferColorSampleCounts & props.limits.framebufferDepthSampleCounts;
}

RenderTargets::~RenderTargets() {
    destroy();
    aa_.reset(), ssao_.reset(), bloom_.reset(), upscaler_.reset();
}

void RenderTargets::destroy() {
    for (Image* img : {&sceneColor, &sceneResolve, &depth, &depthResolve, &motion, &output, &final, &hudless, &ui, &fgOut})
        destroyImage(device_.ctx(), *img);
    destroyImage(device_.ctx(), shadowAtlas);
    shadowSize_ = 0;
    ssao_->destroyTargets();
    aa_->destroyTargets();
}

void RenderTargets::configure(const RenderSettings& settings, bool swapchainDirty) {
    VulkanContext& ctx = device_.ctx();
    Bindless& bindless = device_.bindless();
    destroy();
    upscaler_->releaseFeature();
    upscaler_->releaseFrameGen();

    // the path: samples the device has, DLSS → FSR / TAA without NGX, frame generation only with
    // single-sample depth + motion vectors
    AAChoice want = aaChoice(settings.aa);
    if (isDlss(want.upscale) && !upscaler_->dlssAvailable()) want.upscale = fallbackWithoutDlss(want.upscale);
    u32 n = want.samples;
    while (n > 1 && !(supportedSamples_ & n)) n /= 2;
    RenderPath p;
    p.samples = VkSampleCountFlagBits(n);
    p.upscale = want.upscale;
    p.motion = !p.msaa();
    const u32 wantFg = std::min(settings.frameGen, upscaler_->frameGenMaxGenerated());
    p.frameGen = (p.motion && upscaler_->frameGenAvailable()) ? std::min(wantFg, 3u) : 0u;
    device_.ensureSwapchain(p.frameGen, settings.vsync, swapchainDirty);
    p.display = device_.swapchain().extent;
    p.render = isDlss(p.upscale) ? upscaler_->renderExtent(p.upscale, p.display) : AntiAliasing::renderExtent(p.upscale, p.display);
    p.resolves = isDlss(p.upscale) || AntiAliasing::resolves(p.upscale);
    p.mipBias = isDlss(p.upscale) ? std::log2(f32(p.render.width) / f32(p.display.width)) - 1.0f : AntiAliasing::mipBias(p.upscale, p.render, p.display);
    path_ = p;

    // the targets
    const VkImageUsageFlags sampled = VK_IMAGE_USAGE_SAMPLED_BIT;
    const VkImageUsageFlags sceneUse = sampled | VK_IMAGE_USAGE_STORAGE_BIT; // SSAO is applied in place
    const VkImageUsageFlags transient = VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT;
    const bool msaa = p.msaa();
    sceneColor = createTarget(ctx, p.render, kHdrFormat, p.samples, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | (msaa ? transient : sceneUse), false);
    if (msaa) sceneResolve = createTarget(ctx, p.render, kHdrFormat, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | sceneUse, false);
    if (msaa && settings.ssao)
        depthResolve = createTarget(ctx, p.render, kDepthFormat, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | sampled, true);
    depth = createTarget(ctx, p.render, kDepthFormat, p.samples, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | (msaa ? transient : sampled), true);
    if (p.motion) motion = createTarget(ctx, p.render, kMotionFormat, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | sampled, false);
    if (p.resolves) output = createTarget(ctx, p.display, kHdrFormat, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_USAGE_STORAGE_BIT | sampled, false);
    const VkImageUsageFlags finalUsage =
        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | sampled | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
    final = createTarget(ctx, p.display, kFinalFormat, VK_SAMPLE_COUNT_1_BIT, finalUsage, false);
    if (p.frameGen) {
        hudless = createTarget(ctx, p.display, kFinalFormat, VK_SAMPLE_COUNT_1_BIT, finalUsage, false);
        ui = createTarget(ctx, p.display, kFinalFormat, VK_SAMPLE_COUNT_1_BIT, finalUsage, false);
        fgOut = createTarget(ctx, p.display, kFinalFormat, VK_SAMPLE_COUNT_1_BIT, finalUsage, false);
    }

    // the post-processing modules' bindless inputs (engine/README.md) and sizes
    if (p.motion) {
        bindless.setSampled(kTexDepth, depth.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        bindless.setSampled(kTexMotion, motion.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    } else if (depthResolve.image) {
        bindless.setSampled(kTexDepth, depthResolve.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    }
    if (settings.ssao) ssao_->resize(p.render, scene());
    bloom_->resize(p.display);
    if (p.resolves) bindless.setSampled(kTexHdr, output.view, VK_IMAGE_LAYOUT_GENERAL);
    else bindless.setSampled(kTexHdr, scene().view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    if (!isDlss(p.upscale)) aa_->resize(p.upscale, p.render, p.display, kFinalFormat, scene(), AntiAliasing::resolves(p.upscale) ? &output : nullptr);

    path_.description = std::format("{}{} {}x{}", upscaleModeName(p.upscale), msaa ? std::format(" + MSAA {}x", n) : std::string(), p.render.width, p.render.height);
    if (p.render.width != p.display.width) path_.description += std::format(" -> {}x{}", p.display.width, p.display.height);
    if (p.frameGen) path_.description += std::format(", frame gen {}x", p.frameGen + 1);
    log::info("Render path: {} (requested {}{})", path_.description, aaModeName(settings.aa),
              settings.frameGen && !p.frameGen ? ", frame generation unavailable in this mode" : "");
}

void RenderTargets::ensureShadowAtlas(u32 resolution) {
    const u32 size = 2 * std::clamp(resolution, 512u, 4096u);
    if (shadowSize_ == size) return;
    device_.waitIdle();
    destroyImage(device_.ctx(), shadowAtlas);
    shadowAtlas = createTarget(device_.ctx(), {size, size}, kDepthFormat, VK_SAMPLE_COUNT_1_BIT,
                               VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, true);
    if (!shadowSlot_) shadowSlot_ = device_.bindless().allocateSampled();
    device_.bindless().setSampled(shadowSlot_, shadowAtlas.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    shadowSize_ = size;
    shadowFresh_ = true;
}

const RenderTargets::GraphIds& RenderTargets::track(RenderGraph& g) {
    constexpr auto color = VK_IMAGE_ASPECT_COLOR_BIT, depthAspect = VK_IMAGE_ASPECT_DEPTH_BIT;
    g.ensure(ids_.shadow, shadowAtlas.image, depthAspect, "shadow");
    g.ensure(ids_.sceneColor, sceneColor.image, color, "sceneColor");
    g.ensure(ids_.sceneResolve, sceneResolve.image, color, "sceneResolve");
    g.ensure(ids_.motion, motion.image, color, "motion");
    g.ensure(ids_.depth, depth.image, depthAspect, "depth");
    g.ensure(ids_.depthResolve, depthResolve.image, depthAspect, "depthResolve");
    g.ensure(ids_.output, output.image, color, "output");
    g.ensure(ids_.hudless, hudless.image, color, "hudless");
    g.ensure(ids_.final, final.image, color, "final");
    g.ensure(ids_.ui, ui.image, color, "ui");
    g.ensure(ids_.fgOut, fgOut.image, color, "fgOut");
    return ids_;
}

RenderGraph::ImageId RenderTargets::trackSwapchain(RenderGraph& g, u32 image) {
    g.ensure(ids_.swapchain[image], device_.swapchain().images[image], VK_IMAGE_ASPECT_COLOR_BIT, "swapchain");
    return ids_.swapchain[image];
}

} // namespace ots
