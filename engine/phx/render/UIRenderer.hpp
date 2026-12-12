#pragma once
// GPU side of the UI library (phx/ui): draws phx::ui::Vertex triangle lists (pixel
// coordinates, top-left origin, colours already display-encoded) with src-alpha blending into
// a colour attachment — normally the swapchain image after tonemapping. Owns the GPU copy of
// the font atlas (ui::fonts()): rows the CPU rasterised since the last frame are copied in
// prepare(). One host-visible vertex buffer and atlas staging buffer per frame in flight.
//
// It also draws the DWM's composition (phx/ui/Compositor.hpp): direct batches with the
// straight-alpha pipeline, surface quads with a premultiplied one, and the surfaces themselves —
// each window on the surface path has its own colour image, drawn again in prepare() only when its
// content revision changed. A surface that left the composition is destroyed once the GPU has
// finished the last frame that used it (completedFrame, from the frame fences).
#include "phx/gpu/Resources.hpp"
#include "phx/ui/Compositor.hpp"
#include "phx/ui/Font.hpp"
#include "phx/ui/UI.hpp"

#include <span>
#include <vector>

namespace phx {

class UIRenderer {
public:
    UIRenderer(VulkanContext& ctx, Bindless& bindless, VkFormat colorFormat, u32 framesInFlight, u32 maxVertices = 393216);
    ~UIRenderer();
    UIRenderer(const UIRenderer&) = delete;
    UIRenderer& operator=(const UIRenderer&) = delete;

    // Replaces this slot's triangles (vertices beyond maxVertices are dropped, whole
    // triangles only) and stages the font atlas rows that changed.
    void upload(u32 slot, std::span<const ui::Vertex> vertices);
    // The DWM's composition. Copied into the slot only when its revision differs from what the
    // slot holds. frameNumber: the frame being recorded; completedFrame: every frame numbered below
    // it is known finished (its fence signalled), so surfaces last used before it are destroyed.
    // `atlas`: the font atlas rows that came with a composition made on another thread (the UI
    // thread owns the atlas then); null: the atlas is read here, on the thread that paints.
    void upload(u32 slot, const ui::Composition& composition, u64 frameNumber, u64 completedFrame, const ui::AtlasRows* atlas = nullptr);
    // Outside any rendering pass, before record(): copies the staged atlas rows and draws the
    // surfaces whose content changed.
    void prepare(VkCommandBuffer cmd, u32 slot);
    // Inside a dynamic-rendering pass on a target of `colorFormat`; viewport set by the caller.
    void record(VkCommandBuffer cmd, u32 slot, VkExtent2D target) const;

    [[nodiscard]] u32 vertexCount(u32 slot) const { return vertexCounts_[slot]; }
    [[nodiscard]] u32 maxVertices() const { return maxVertices_; }
    [[nodiscard]] VkFormat colorFormat() const { return format_; }
    [[nodiscard]] u32 atlasSlot() const { return atlasSlot_; }
    [[nodiscard]] bool surfaceWork(u32 slot) const { return !pendingSurfaces_[slot].empty(); }
    [[nodiscard]] u32 drawCalls(u32 slot) const { return u32(batches_[slot].size()); }
    [[nodiscard]] u32 surfaceCount() const { return u32(surfaces_.size()); }
    [[nodiscard]] u64 surfaceBytes() const; // live and retired-but-not-yet-destroyed surfaces
    [[nodiscard]] u64 surfaceDraws() const { return surfaceDrawCount_; } // surface contents drawn since the start

private:
    struct Surface {
        u32 id = 0;
        Image image;
        u32 sampled = 0; // bindless slot
        u32 width = 0, height = 0;
        u64 revision = ~0ull; // the content drawn into it
        u64 lastUse = 0;      // frame number
        bool ready = false;   // left UNDEFINED
    };
    struct SurfaceDraw {
        u32 surface; // its id (surfaces_ may be reordered while uploading)
        u32 first, count;
    };
    Surface* surface(u32 id);
    void stageAtlas(u32 slot, const ui::AtlasRows* atlas = nullptr);
    void prepareAtlas(VkCommandBuffer cmd, u32 slot);
    void retireSurfaces(const ui::Composition& c, u64 frameNumber, u64 completedFrame);
    VulkanContext& ctx_;
    Bindless& bindless_;
    VkFormat format_;
    u32 maxVertices_;
    VkPipeline pipe_ = VK_NULL_HANDLE;
    VkPipeline premultiplied_ = VK_NULL_HANDLE; // surface quads
    std::vector<Buffer> buffers_;
    std::vector<u32> vertexCounts_;
    std::vector<std::vector<ui::CompositionBatch>> batches_; // per slot
    std::vector<u64> revisions_;                             // per slot: the composition it holds
    std::vector<std::vector<SurfaceDraw>> pendingSurfaces_;   // per slot: drawn by prepare()
    std::vector<Surface> surfaces_;
    std::vector<Surface> retired_;
    u64 surfaceDrawCount_ = 0;
    // font atlas
    Image atlas_;
    u32 atlasSlot_ = 0;
    bool atlasReady_ = false; // transitioned out of UNDEFINED
    std::vector<Buffer> staging_;
    std::vector<ui::FontAtlas::Band> pending_; // per slot: rows staged, not yet copied
};

} // namespace phx
