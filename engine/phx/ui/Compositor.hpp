#pragma once
// The DWM (docs/engine-kernel.md "창 시스템과 DWM"): composes the Window Manager's windows
// (phx::ui::UI) into one triangle list for phx::UIRenderer, which draws it over the 3D scene
// (the Base layer) after tone mapping. It never renders the scene and never lays out widgets: it
// keeps one composition node and one geometry cache per window, rebuilds a window's geometry only
// when that window was invalidated (and its update interval allows), moves cached geometry when a
// window only moved, and composes again only when something changed. CPU only; headless programs
// can use it without a GPU.
//
// Two paths:
//   direct  (default): a window's triangles go straight into the composed list (one draw call for
//                      every direct window together, as before the Window System).
//   surface (WindowFlags::Surface): the window's triangles are drawn into its own GPU image only
//                      when its content changed; composing then draws one textured quad
//                      (premultiplied). For windows that change rarely but are moved, faded or
//                      drawn over often. Never the default.
#include "phx/ui/UI.hpp"

#include <vector>

namespace phx::ui {

struct Transform2D {
    f32 tx = 0, ty = 0; // translation since the geometry was built (pixels)
};
// What composing a window needs, and nothing else.
struct CompositionNode {
    HWindow window{};
    LayerType type = LayerType::Window;
    Rect bounds{}; // where the window is
    Rect clip{};   // what of it may show (bounds with the shadow's margin, on the screen)
    Transform2D transform{};
    f32 opacity = 1.0f;
    i32 zOrder = 0; // position in the composition, bottom to top
    bool visible = false;
};

// One draw: `surface` 0 = direct triangles (straight alpha); otherwise that surface's quad
// (premultiplied alpha).
struct CompositionBatch {
    u32 first = 0, count = 0;
    u32 surface = 0;
};
// A surface's content: triangles in the surface's own pixels, at vertices[first, first + count).
struct SurfaceContent {
    u32 id = 0;
    u32 width = 0, height = 0;
    u32 first = 0, count = 0;
    u64 revision = 0; // changes when the content must be drawn again
};
struct Composition {
    std::vector<Vertex> vertices;
    std::vector<CompositionBatch> batches;
    std::vector<SurfaceContent> surfaces; // every live surface; missing ones are released
    u64 revision = 0;                     // changes whenever any of the above did
    // A composition of plain triangles (loading screens, tools without windows).
    static Composition direct(std::vector<Vertex> vertices, u64 revision);
};

// Font atlas rows handed to the renderer with a composition made on another thread: [y0, y1) of
// the kSize × kSize atlas, row-major (the renderer then never reads the atlas itself).
struct AtlasRows {
    u32 y0 = 0, y1 = 0;
    std::vector<u8> texels;
    [[nodiscard]] bool empty() const { return y1 <= y0; }
};

struct CompositionStats {
    u32 windows = 0, visible = 0, dirty = 0, cached = 0, nodes = 0;
    u32 surfaces = 0;
    u64 surfaceBytes = 0; // RGBA8, as allocated by the renderer
    u32 vertices = 0;
    u64 rebuilds = 0, cacheHits = 0, skipped = 0; // since the start
    u32 drawCalls = 0;                            // of the last composition (surface contents included)
    u64 compositions = 0;
};

struct CompositorOptions {
    bool caching = true;  // false: every window rebuilt whenever any changed (the old behaviour; PHX_DWM_CACHE=off)
    bool surfaces = true; // false: Surface windows take the direct path (PHX_DWM_SURFACES=off)
};

class Compositor {
public:
    using Options = CompositorOptions;
    explicit Compositor(UI& windows, Options options = {});
    ~Compositor();
    Compositor(const Compositor&) = delete;
    Compositor& operator=(const Compositor&) = delete;

    // Rebuilds what is due and composes again if anything changed (dt: seconds since the last
    // call, for update intervals). True when output() changed.
    bool update(f64 dt);
    [[nodiscard]] const Composition& output() const { return out_; }
    [[nodiscard]] const CompositionStats& stats() const { return stats_; }
    // Seconds until a window held back by its update interval is due (negative: none waits).
    [[nodiscard]] f64 nextDue() const { return nextDue_; }
    [[nodiscard]] const std::vector<CompositionNode>& nodes() const { return nodes_; } // by zOrder after update()
    [[nodiscard]] const CompositionNode* node(HWindow window) const;

private:
    struct Cache {
        std::vector<Vertex> geometry; // screen pixels, as built
        Rect built{};                 // the clip it was built with
        bool valid = false;
        bool complete = false; // nothing was cut off by the screen: moving it is exact
        f64 age = 1e9;         // seconds since its last rebuild
        u32 surface = 0;       // its surface (0: direct)
        u64 surfaceRevision = 0;
        Rect surfaceRect{};    // the surface's place on the screen when drawn
    };
    void attach(HWindow h);
    void detach(HWindow h);
    std::size_t index(HWindow h) const;
    Rect extent(const WindowState& s) const;
    void rebuild(const WindowState& s, CompositionNode& n, Cache& c);
    void compose();
    void publishCounters() const;

    UI& ui_;
    Options options_;
    u32 listener_ = 0;
    std::vector<CompositionNode> nodes_; // (the same order as caches_)
    std::vector<Cache> caches_;
    std::vector<Vertex> popup_;
    std::vector<u8> need_; // (kept: no allocation per update)
    bool popupShown_ = false;
    u64 stackingSeen_ = 0;
    u32 fontGeneration_ = ~0u;
    u32 nextSurface_ = 1;
    u64 surfaceRevision_ = 0;
    bool changed_ = true;
    f64 nextDue_ = -1.0;
    Composition out_;
    CompositionStats stats_;
};

} // namespace phx::ui
