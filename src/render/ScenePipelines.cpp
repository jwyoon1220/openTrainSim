#include "render/ScenePipelines.hpp"

namespace ots {

void ScenePipelines::create(VulkanContext& ctx, Bindless& bindless, const RenderPath& path, bool rayQuery) {
    // meshes: HDR colour (+ motion vectors), reverse-Z depth; openBVE faces are clockwise as
    // seen from the front
    GraphicsPipelineDesc d;
    d.vertex = "Mesh.vert";
    d.fragment = rayQuery ? "MeshRT.frag" : "Mesh.frag";
    d.colorFormat = RenderTargets::kHdrFormat;
    d.colorFormat2 = path.motion ? RenderTargets::kMotionFormat : VK_FORMAT_UNDEFINED;
    d.depthFormat = RenderTargets::kDepthFormat;
    d.depthTest = true;
    d.depthWrite = true;
    d.depthCompare = VK_COMPARE_OP_GREATER_OR_EQUAL;
    d.samples = path.samples;
    d.alphaToCoverage = path.msaa();
    d.frontFace = VK_FRONT_FACE_CLOCKWISE;
    // (no pre-pass with MSAA: alpha to coverage writes per-sample masks the pre-pass would have to match)
    const bool prepass = !path.msaa();
    if (prepass) {
        GraphicsPipelineDesc z = d;
        z.fragment = "MeshDepth.frag";
        z.colorWriteMask = 0, z.colorWriteMask2 = 0;
        z.cullMode = VK_CULL_MODE_BACK_BIT;
        depth[0] = createGraphicsPipeline(ctx, bindless, z);
        z.cullMode = VK_CULL_MODE_NONE;
        depth[1] = createGraphicsPipeline(ctx, bindless, z);
        d.depthWrite = false; // (the pre-pass wrote it: equal depth passes GREATER_OR_EQUAL)
    }
    d.cullMode = VK_CULL_MODE_BACK_BIT;
    opaque[0] = createGraphicsPipeline(ctx, bindless, d);
    d.cullMode = VK_CULL_MODE_NONE;
    opaque[1] = createGraphicsPipeline(ctx, bindless, d);
    // translucent: premultiplied (MeshBody.glsl: alpha covers, additive adds with alpha 0), no
    // depth writes, the opaque motion vectors kept
    d.fragment = "MeshBlend.frag";
    d.alphaToCoverage = false;
    d.depthWrite = false;
    d.blend = BlendMode::Premultiplied;
    d.colorWriteMask2 = 0;
    d.cullMode = VK_CULL_MODE_BACK_BIT;
    blend[0] = createGraphicsPipeline(ctx, bindless, d);
    d.cullMode = VK_CULL_MODE_NONE;
    blend[1] = createGraphicsPipeline(ctx, bindless, d);
    additive = createGraphicsPipeline(ctx, bindless, d);
    GraphicsPipelineDesc pd = d; // premultiplied, depth-tested, no depth writes, two-sided
    pd.vertex = "Precip.vert", pd.fragment = "Precip.frag";
    precipitation = createGraphicsPipeline(ctx, bindless, pd);

    // backgrounds: behind everything (drawn first, no depth)
    GraphicsPipelineDesc b;
    b.vertex = "Background.vert";
    b.fragment = "Background.frag";
    b.colorFormat = RenderTargets::kHdrFormat;
    b.colorFormat2 = d.colorFormat2;
    b.depthFormat = RenderTargets::kDepthFormat;
    b.samples = path.samples;
    b.blend = BlendMode::Alpha;
    b.colorWriteMask2 = 0xF;
    background = createGraphicsPipeline(ctx, bindless, b);
    // the physical sky after the opaque scene, only where nothing was drawn (reverse-Z: the
    // cleared depth 0 is the far plane): its clouds are marched for the sky that shows
    b.vertex = "Sky.vert";
    b.fragment = "Sky.frag";
    b.blend = BlendMode::Opaque;
    b.depthTest = true;
    b.depthCompare = VK_COMPARE_OP_GREATER_OR_EQUAL;
    sky = createGraphicsPipeline(ctx, bindless, b);

    GraphicsPipelineDesc t;
    t.vertex = "phx/Fullscreen.vert";
    t.fragment = "Tonemap.frag";
    t.colorFormat = RenderTargets::kFinalFormat;
    tonemap = createGraphicsPipeline(ctx, bindless, t);

    // shadows: depth only, both faces (openBVE models are often open shells), biased
    GraphicsPipelineDesc sh;
    sh.vertex = "MeshShadow.vert";
    sh.fragment = "MeshShadow.frag";
    sh.depthFormat = RenderTargets::kDepthFormat;
    sh.depthTest = true;
    sh.depthWrite = true;
    sh.depthCompare = VK_COMPARE_OP_LESS_OR_EQUAL;
    sh.cullMode = VK_CULL_MODE_NONE;
    sh.depthBiasConstant = 1.0f;
    sh.depthBiasSlope = 2.0f;
    shadow = createGraphicsPipeline(ctx, bindless, sh);
}

void ScenePipelines::destroy(VulkanContext& ctx) {
    for (VkPipeline* p : {&depth[0], &depth[1], &opaque[0], &opaque[1], &blend[0], &blend[1], &additive, &precipitation, &background, &sky, &tonemap, &shadow}) {
        if (*p) vkDestroyPipeline(ctx.device, *p, nullptr);
        *p = VK_NULL_HANDLE;
    }
}

} // namespace ots
