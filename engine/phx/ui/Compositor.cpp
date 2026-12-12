#include "phx/ui/Compositor.hpp"

#include "phx/profile/Profiler.hpp"
#include "phx/ui/Font.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>

namespace phx::ui {
namespace {
constexpr f32 kShadow = 16.0f; // ui::Window paints its drop shadow this far outside its bounds

bool inside(Rect a, Rect b) { // a ⊂ b
    return a.x >= b.x && a.y >= b.y && a.x + a.w <= b.x + b.w && a.y + a.h <= b.y + b.h;
}
Rect intersect(Rect a, Rect b) {
    const f32 x = std::max(a.x, b.x), y = std::max(a.y, b.y);
    const f32 r = std::min(a.x + a.w, b.x + b.w), d = std::min(a.y + a.h, b.y + b.h);
    return {x, y, std::max(0.0f, r - x), std::max(0.0f, d - y)};
}
u32 movePacked(u32 p, i32 dx, i32 dy) { // a packed clip corner (x | y << 16), moved
    return u32(i32(p & 0xFFFFu) + dx) | (u32(i32(p >> 16u) + dy) << 16u);
}
// Moves triangles by whole pixels (clip rectangles too). The caller made sure nothing leaves
// the packed range.
void translate(Vertex* v, std::size_t n, i32 dx, i32 dy) {
    for (std::size_t i = 0; i < n; ++i) {
        v[i].x += f32(dx), v[i].y += f32(dy);
        v[i].clipMin = movePacked(v[i].clipMin, dx, dy);
        v[i].clipMax = movePacked(v[i].clipMax, dx, dy);
    }
}
bool whole(f32 v) { return v == std::floor(v); }
u32 withOpacity(u32 c, f32 o) {
    return (c & 0x00FFFFFFu) | (u32(std::lround(f32(c >> 24u) * o)) << 24u);
}
} // namespace

Composition Composition::direct(std::vector<Vertex> vertices, u64 revision) {
    Composition c;
    c.vertices = std::move(vertices);
    if (!c.vertices.empty()) c.batches.push_back({0, u32(c.vertices.size()), 0});
    c.revision = revision;
    return c;
}

Compositor::Compositor(UI& ui, Options o) : ui_(ui), options_(o) {
    if (const char* e = std::getenv("PHX_DWM_CACHE"); e && std::strcmp(e, "off") == 0) options_.caching = false;
    if (const char* e = std::getenv("PHX_DWM_SURFACES"); e && std::strcmp(e, "off") == 0) options_.surfaces = false;
    // windows made before the DWM, then every later one as it is made (automatic registration)
    for (const WindowState* s : ui_.stacking()) attach(s->handle);
    listener_ = ui_.addListener([this](HWindow h, WindowEvent e) {
        if (e == WindowEvent::Created) attach(h);
        else if (e == WindowEvent::Destroyed) detach(h);
        changed_ = true;
    });
}
Compositor::~Compositor() { ui_.removeListener(listener_); }

std::size_t Compositor::index(HWindow h) const {
    for (std::size_t i = 0; i < nodes_.size(); ++i)
        if (nodes_[i].window.value == h.value) return i;
    return nodes_.size();
}
const CompositionNode* Compositor::node(HWindow h) const {
    const std::size_t i = index(h);
    return i < nodes_.size() ? &nodes_[i] : nullptr;
}
void Compositor::attach(HWindow h) {
    if (index(h) < nodes_.size()) return;
    CompositionNode n;
    n.window = h;
    if (const WindowState* s = ui_.windowState(h)) n.type = s->layer, n.visible = s->visible(), n.opacity = s->opacity;
    nodes_.push_back(n);
    caches_.emplace_back();
    stackingSeen_ = 0; // order again
}
void Compositor::detach(HWindow h) {
    const std::size_t i = index(h);
    if (i == nodes_.size()) return;
    nodes_.erase(nodes_.begin() + std::ptrdiff_t(i)); // (its surface leaves the composition: the renderer retires it)
    caches_.erase(caches_.begin() + std::ptrdiff_t(i));
}

// The window's pixels: its bounds, and the shadow of a widget window.
Rect Compositor::extent(const WindowState& s) const {
    Rect b = s.widget ? s.widget->bounds() : s.bounds;
    if (s.widget) b = {b.x - kShadow, b.y - kShadow, b.w + 2 * kShadow, b.h + 2 * kShadow};
    return b;
}

void Compositor::rebuild(const WindowState& s, CompositionNode& n, Cache& c) {
    const Size screen = ui_.screen();
    const Rect sc{0, 0, screen.w, screen.h};
    const Rect e = extent(s);
    c.geometry.clear();
    c.built = intersect(e, sc);
    ui_.buildWindow(s, c.geometry, c.built);
    c.complete = inside(e, sc);
    c.valid = true;
    c.age = 0.0;
    n.transform = {};
    ++stats_.rebuilds;
    // a surface: when wanted, possible (whole pixels, nothing cut off) and allowed
    const bool surface = options_.surfaces && has(s.flags, WindowFlags::Surface) && c.complete && e.w >= 1 && e.h >= 1;
    if (surface) {
        if (!c.surface) c.surface = nextSurface_++;
        c.surfaceRevision = ++surfaceRevision_;
    } else {
        c.surface = 0;
    }
}

bool Compositor::update(f64 dt) {
    PHX_PROFILE_SCOPE("DWM::Update");
    const Size screen = ui_.screen();
    const Rect sc{0, 0, screen.w, screen.h};
    if (ui_.stackingRevision() != stackingSeen_) { // the Window Manager's order, bottom to top
        stackingSeen_ = ui_.stackingRevision();
        std::vector<CompositionNode> nodes;
        std::vector<Cache> caches;
        nodes.reserve(nodes_.size()), caches.reserve(caches_.size());
        for (const WindowState* s : ui_.stacking())
            if (const std::size_t i = index(s->handle); i < nodes_.size()) nodes.push_back(nodes_[i]), caches.push_back(std::move(caches_[i]));
        nodes_ = std::move(nodes), caches_ = std::move(caches);
        changed_ = true;
    }
    bool rebuiltAny = false;
    nextDue_ = -1.0;
    for (int pass = 0; pass < 2; ++pass) {
        const u32 generation = fonts().generation();
        if (generation != fontGeneration_) { // atlas cleared: every cached glyph UV is stale
            for (Cache& c : caches_) c.valid = false;
            fontGeneration_ = generation;
        }
        // which windows need their geometry built again
        u32 dirtyCount = 0;
        std::vector<u8>& need = need_;
        need.assign(nodes_.size(), 0);
        for (std::size_t i = 0; i < nodes_.size(); ++i) {
            const WindowState* s = ui_.windowState(nodes_[i].window);
            CompositionNode& n = nodes_[i];
            Cache& c = caches_[i];
            if (!s) continue;
            if (pass == 0) c.age += dt;
            const bool visible = s->visible() && s->role != WindowRole::Native; // (the Base layer is the renderer's)
            if (n.visible != visible || n.opacity != s->opacity) changed_ = true;
            n.visible = visible, n.opacity = s->opacity, n.type = s->layer, n.zOrder = i32(i);
            n.bounds = s->widget ? s->widget->bounds() : s->bounds;
            n.clip = intersect(extent(*s), sc);
            if (!visible) {
                if (s->dirty != InvalidationFlags::None && pass == 0) ++stats_.skipped; // (built when shown)
                continue;
            }
            const InvalidationFlags d = s->dirty;
            bool content = !c.valid || has(d, InvalidationFlags::Layout | InvalidationFlags::Content | InvalidationFlags::Surface);
            if (has(d, InvalidationFlags::Transform)) {
                changed_ = true;
                const f32 dx = s->movedX, dy = s->movedY;
                if (dx != 0 || dy != 0) {
                    const Rect e = extent(*s);
                    if (c.valid && c.complete && whole(dx) && whole(dy) && inside(e, sc) && options_.caching) {
                        translate(c.geometry.data(), c.geometry.size(), i32(dx), i32(dy)); // moved: the geometry is reused
                        c.built.x += dx, c.built.y += dy;
                        n.transform.tx += dx, n.transform.ty += dy;
                        ++stats_.cacheHits;
                    } else {
                        content = true, c.valid = false; // (cut off by the screen, or not by whole pixels)
                    }
                }
            }
            if (content && c.valid && !has(d, InvalidationFlags::Layout | InvalidationFlags::Surface) && s->updateInterval > 0.0 &&
                c.age < s->updateInterval) { // not yet: the cache stays (a new layout / size never waits)
                ++stats_.skipped;
                nextDue_ = nextDue_ < 0.0 ? s->updateInterval - c.age : std::min(nextDue_, s->updateInterval - c.age);
                ui_.clearDirty(n.window);
                ui_.invalidateWindow(n.window, d & (InvalidationFlags::Layout | InvalidationFlags::Content | InvalidationFlags::Surface));
                continue;
            }
            if (content) need[i] = 1, ++dirtyCount;
            else ui_.clearDirty(n.window);
        }
        if (!options_.caching && dirtyCount) // the old way: one change rebuilds every window
            for (std::size_t i = 0; i < nodes_.size(); ++i)
                if (nodes_[i].visible) need[i] = 1;
        stats_.dirty = dirtyCount;
        for (std::size_t i = 0; i < nodes_.size(); ++i) {
            if (!need[i]) {
                if (dirtyCount && nodes_[i].visible && caches_[i].valid) ++stats_.cacheHits; // spared by window-level caching
                continue;
            }
            const WindowState* s = ui_.windowState(nodes_[i].window);
            rebuild(*s, nodes_[i], caches_[i]);
            ui_.clearDirty(nodes_[i].window);
            rebuiltAny = changed_ = true;
        }
        if (ui_.popupDirty() || popupShown_ != ui_.popupOpen()) { // the combo box drop-down
            popup_.clear();
            ui_.buildPopup(popup_);
            popupShown_ = ui_.popupOpen();
            changed_ = true;
        }
        if (fonts().generation() == fontGeneration_) break; // (painting itself may clear the atlas: then once more)
    }
    (void)rebuiltAny;
    const bool changed = changed_;
    if (changed_) compose();
    changed_ = false;
    publishCounters();
    return changed;
}

void Compositor::compose() {
    PHX_PROFILE_SCOPE("DWM::Composition");
    Composition& o = out_;
    o.vertices.clear(), o.batches.clear(), o.surfaces.clear();
    const Size screen = ui_.screen();
    auto appendDirect = [&](const std::vector<Vertex>& g, f32 opacity) {
        if (g.empty()) return;
        const u32 first = u32(o.vertices.size());
        o.vertices.insert(o.vertices.end(), g.begin(), g.end());
        if (opacity < 1.0f)
            for (std::size_t k = first; k < o.vertices.size(); ++k) o.vertices[k].rgba = withOpacity(o.vertices[k].rgba, opacity);
        if (!o.batches.empty() && o.batches.back().surface == 0) o.batches.back().count += u32(g.size());
        else o.batches.push_back({first, u32(g.size()), 0});
    };
    bool popupDone = false;
    u32 visible = 0, cached = 0;
    for (std::size_t i = 0; i < nodes_.size(); ++i) {
        const CompositionNode& n = nodes_[i];
        const Cache& c = caches_[i];
        if (!popupDone && n.type > LayerType::Window) appendDirect(popup_, 1.0f), popupDone = true; // drop-downs above windows
        if (c.valid) ++cached;
        if (!n.visible || !c.valid) continue;
        ++visible;
        if (c.surface) { // one premultiplied quad, tinted by the opacity
            const WindowState* s = ui_.windowState(n.window);
            const Rect e = s ? extent(*s) : n.bounds;
            const f32 x0 = std::floor(e.x), y0 = std::floor(e.y), x1 = x0 + std::ceil(e.w), y1 = y0 + std::ceil(e.h);
            const u8 a = u8(std::lround(n.opacity * 255.0f));
            const u32 tint = u32(a) | (u32(a) << 8u) | (u32(a) << 16u) | (u32(a) << 24u);
            const u32 cmin = 0, cmax = u32(std::min(screen.w, 65535.0f)) | (u32(std::min(screen.h, 65535.0f)) << 16u);
            const u32 first = u32(o.vertices.size());
            const Vertex q[6] = {{x0, y0, 0, 0, tint, cmin, cmax, c.surface}, {x1, y0, 1, 0, tint, cmin, cmax, c.surface},
                                 {x1, y1, 1, 1, tint, cmin, cmax, c.surface}, {x0, y0, 0, 0, tint, cmin, cmax, c.surface},
                                 {x1, y1, 1, 1, tint, cmin, cmax, c.surface}, {x0, y1, 0, 1, tint, cmin, cmax, c.surface}};
            o.vertices.insert(o.vertices.end(), q, q + 6);
            o.batches.push_back({first, 6, c.surface});
        } else {
            appendDirect(c.geometry, n.opacity);
        }
    }
    if (!popupDone) appendDirect(popup_, 1.0f);
    // the surfaces' contents, in their own pixels (drawn by the renderer only when their revision changed)
    u64 bytes = 0;
    for (std::size_t i = 0; i < nodes_.size(); ++i) {
        const Cache& c = caches_[i];
        if (!c.surface) continue;
        const WindowState* s = ui_.windowState(nodes_[i].window);
        if (!s) continue;
        const Rect e = extent(*s);
        const i32 ox = i32(std::floor(e.x)), oy = i32(std::floor(e.y));
        SurfaceContent sc;
        sc.id = c.surface;
        sc.width = u32(std::ceil(e.w)), sc.height = u32(std::ceil(e.h));
        sc.first = u32(o.vertices.size());
        sc.count = u32(c.geometry.size());
        sc.revision = c.surfaceRevision;
        o.vertices.insert(o.vertices.end(), c.geometry.begin(), c.geometry.end());
        translate(o.vertices.data() + sc.first, sc.count, -ox, -oy);
        o.surfaces.push_back(sc);
        bytes += u64(sc.width) * sc.height * 4;
    }
    ++o.revision;
    stats_.windows = u32(ui_.stacking().size());
    stats_.nodes = u32(nodes_.size());
    stats_.visible = visible;
    stats_.cached = cached;
    stats_.surfaces = u32(o.surfaces.size());
    stats_.surfaceBytes = bytes;
    stats_.vertices = u32(o.vertices.size());
    stats_.drawCalls = u32(o.batches.size() + o.surfaces.size());
    ++stats_.compositions;
}

void Compositor::publishCounters() const {
    if (profile::mode() == PHX_PROFILE_OFF) return;
    const CompositionStats& s = stats_;
    profile::counter(PHX_PROFILE_NAME("dwm.windows"), s.windows);
    profile::counter(PHX_PROFILE_NAME("dwm.visibleWindows"), s.visible);
    profile::counter(PHX_PROFILE_NAME("dwm.dirtyWindows"), s.dirty);
    profile::counter(PHX_PROFILE_NAME("dwm.cachedWindows"), s.cached);
    profile::counter(PHX_PROFILE_NAME("dwm.nodes"), s.nodes);
    profile::counter(PHX_PROFILE_NAME("dwm.surfaces"), s.surfaces);
    profile::counter(PHX_PROFILE_NAME("dwm.surfaceBytes"), i64(s.surfaceBytes));
    profile::counter(PHX_PROFILE_NAME("ui.vertices"), s.vertices);
    profile::counter(PHX_PROFILE_NAME("ui.geometryRebuilds"), i64(s.rebuilds));
    const u64 looked = s.rebuilds + s.cacheHits;
    profile::counter(PHX_PROFILE_NAME("ui.geometryCacheHitPct"), looked ? i64(s.cacheHits * 100 / looked) : 0);
    profile::counter(PHX_PROFILE_NAME("dwm.drawCalls"), s.drawCalls);
    profile::counter(PHX_PROFILE_NAME("dwm.skippedUpdates"), i64(s.skipped));
}

} // namespace phx::ui
