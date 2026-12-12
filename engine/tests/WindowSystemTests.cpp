// The Window System and the DWM (docs/engine-kernel.md "창 시스템과 DWM"): handles and
// lifecycle, stacking, focus, capture, modality, popups, window-level invalidation and geometry
// caching, composition order, clipping, opacity, surfaces. CPU only (no GPU, no window): the
// same code headless programs use.
#include "phx/executive/ObjectManager.hpp"
#include "phx/ui/Compositor.hpp"
#include "phx/ui/Font.hpp"
#include "phx/ui/UI.hpp"

#include <cstdio>
#include <cstring>

using namespace phx;
using namespace phx::ui;

static int failures = 0;
#define CHECK(x)                                                                                                       \
    do {                                                                                                               \
        if (!(x)) {                                                                                                    \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x);                                          \
            ++failures;                                                                                                \
        }                                                                                                              \
    } while (false)

namespace {
WindowDesc topLevel(const char* title, f32 x, f32 y, f32 w = 200, f32 h = 120) {
    WindowDesc d;
    d.title = title;
    d.x = x, d.y = y, d.width = w, d.height = h;
    return d;
}
// A painted window that counts its builds and draws one rectangle of `colour`.
struct Painted {
    int builds = 0;
    u32 colour = rgba(255, 0, 0);
    PaintFn fn() {
        return [this](std::vector<Vertex>& out, const Rect& b) {
            ++builds;
            Theme t;
            Painter p(out, t, {0, 0, 4096, 4096});
            p.fillRect(b, colour);
        };
    }
};
WindowDesc overlay(Painted& p, f32 x, f32 y, f32 w, f32 h, LayerType layer = LayerType::Overlay) {
    WindowDesc d;
    d.role = WindowRole::Overlay;
    d.flags = WindowFlags::Visible | WindowFlags::NoInput;
    d.x = x, d.y = y, d.width = w, d.height = h;
    d.layer = layer;
    d.paint = p.fn();
    return d;
}
bool hasColour(const std::vector<Vertex>& v, u32 rgb) {
    for (const Vertex& x : v)
        if ((x.rgba & 0xFFFFFFu) == (rgb & 0xFFFFFFu)) return true;
    return false;
}
std::size_t firstWith(const std::vector<Vertex>& v, u32 rgb) {
    for (std::size_t i = 0; i < v.size(); ++i)
        if ((v[i].rgba & 0xFFFFFFu) == (rgb & 0xFFFFFFu)) return i;
    return v.size();
}
} // namespace

static void lifecycleTests() {
    UI ui;
    ui.setScreenSize(800, 600);
    PhxResult r = PHX_E_INTERNAL;
    const HWindow a = ui.createWindow(topLevel("A", 10, 10), &r);
    CHECK(r == PHX_OK && a.value != 0 && ui.windowValid(a));
    CHECK(phxHandleKind(a.value) == PHX_KIND_WINDOW);
    CHECK(ui.widgetWindow(a) && ui.widgetWindow(a)->handle().value == a.value);
    CHECK(ui.windowState(a)->layer == LayerType::Window && ui.windowState(a)->visible());
    // invalid arguments: nothing made
    WindowDesc bad = topLevel("bad", 0, 0, -5, 10);
    CHECK(ui.createWindow(bad, &r).value == 0 && r == PHX_E_INVALID_ARGUMENT);
    WindowDesc noPaint;
    noPaint.role = WindowRole::Overlay;
    CHECK(ui.createWindow(noPaint, &r).value == 0 && r == PHX_E_INVALID_ARGUMENT);
    WindowDesc orphan;
    orphan.role = WindowRole::Popup;
    CHECK(ui.createWindow(orphan, &r).value == 0 && r == PHX_E_INVALID_ARGUMENT);
    // stale handles: refused, and counted by the Object Manager
    const u64 staleBefore = executive::ObjectManager::get().counters(PHX_KIND_WINDOW).staleAccesses.load();
    CHECK(ui.destroyWindow(a) == PHX_OK);
    CHECK(!ui.windowValid(a));
    CHECK(ui.destroyWindow(a) == PHX_E_STALE_HANDLE);
    CHECK(ui.showWindow(a) == PHX_E_STALE_HANDLE && ui.moveWindow(a, 1, 1) == PHX_E_STALE_HANDLE);
    CHECK(ui.setWindowTitle(a, "x") == PHX_E_STALE_HANDLE && ui.invalidateWindow(a) == PHX_E_STALE_HANDLE);
    CHECK(executive::ObjectManager::get().counters(PHX_KIND_WINDOW).staleAccesses.load() > staleBefore);
    CHECK(ui.showWindow(HWindow{}) == PHX_E_STALE_HANDLE);
    const HWindow b = ui.createWindow(topLevel("B", 10, 10));
    CHECK(b.value != a.value); // (the slot is reused with a new generation, or another slot)
    // a parent with a stale handle
    WindowDesc child = topLevel("child", 0, 0);
    child.parent = a;
    CHECK(ui.createWindow(child, &r).value == 0 && r == PHX_E_STALE_HANDLE);
    // native windows: refused without a backend; a failing backend leaves nothing behind
    WindowDesc native;
    native.role = WindowRole::Native;
    CHECK(ui.createWindow(native, &r).value == 0 && r == PHX_E_UNSUPPORTED);
    int attached = 0, detached = 0;
    bool fail = true;
    ui.setNativeBackend({[&](HWindow, const WindowDesc&) { return fail ? PHX_E_IO : (++attached, PHX_OK); }, [&](HWindow) { ++detached; }, nullptr});
    Compositor dwm(ui);
    const std::size_t before = ui.stacking().size(), nodesBefore = dwm.nodes().size();
    CHECK(ui.createWindow(native, &r).value == 0 && r == PHX_E_IO);
    CHECK(ui.stacking().size() == before && dwm.nodes().size() == nodesBefore); // no state, no node
    fail = false;
    const HWindow n = ui.createWindow(native, &r);
    CHECK(r == PHX_OK && attached == 1 && ui.windowState(n)->layer == LayerType::Base);
    CHECK(ui.destroyWindow(n) == PHX_OK && detached == 1);
    // the free-function API acts on UI::current()
    UI::setCurrent(&ui);
    const HWindow f = createWindow(topLevel("free", 0, 0));
    CHECK(f.value && ui.windowValid(f) && setWindowTitle(f, "renamed") == PHX_OK && ui.widgetWindow(f)->title() == "renamed");
    CHECK(destroyWindow(f) == PHX_OK && !ui.windowValid(f));
    UI::setCurrent(nullptr);
    CHECK(createWindow(topLevel("none", 0, 0), &r).value == 0 && r == PHX_E_NOT_FOUND);
}

static void visibilityAndStackingTests() {
    UI ui;
    ui.setScreenSize(800, 600);
    const HWindow a = ui.createWindow(topLevel("A", 50, 50));
    const HWindow b = ui.createWindow(topLevel("B", 100, 80));
    CHECK(ui.widgetWindow(a)->closable()); // default top-level windows have a close button
    // later windows are in front; a press brings a window to the front
    CHECK(ui.stacking().back()->handle.value == b.value);
    ui.mouseMove(60, 100); // inside A only
    CHECK(ui.mouseButton(MouseButton::Left, true));
    ui.mouseButton(MouseButton::Left, false);
    CHECK(ui.stacking().back()->handle.value == a.value);
    // layers win over stacking: an overlay stays above every window
    Painted p;
    const HWindow o = ui.createWindow(overlay(p, 0, 0, 10, 10));
    ui.setWindowFocus(b);
    CHECK(ui.stacking().back()->handle.value == o.value);
    // hide / show are not destroy
    CHECK(ui.hideWindow(a) == PHX_OK && ui.windowValid(a) && !ui.windowState(a)->visible() && !ui.widgetWindow(a)->visible());
    CHECK(ui.showWindow(a) == PHX_OK && ui.windowState(a)->visible());
    // closing a widget window hides it (through the Window Manager)
    ui.widgetWindow(a)->close();
    CHECK(ui.windowValid(a) && !ui.windowState(a)->visible());
    ui.widgetWindow(a)->setVisible(true);
    CHECK(ui.windowState(a)->visible());
    ui.mouseMove(245, 60); // default title-bar close button
    CHECK(ui.mouseButton(MouseButton::Left, true));
    ui.mouseButton(MouseButton::Left, false);
    CHECK(ui.windowValid(a) && !ui.windowState(a)->visible());
    // the overlay takes no input
    ui.mouseMove(5, 5);
    CHECK(!ui.wantsMouse());
}

struct Field : Component {
    bool focusable() const override { return true; }
    int keys = 0;
    void onKey(Key, bool, bool, bool) override { ++keys; }
};

static void focusCaptureModalTests() {
    UI ui;
    ui.setScreenSize(800, 600);
    const HWindow a = ui.createWindow(topLevel("A", 50, 50, 300, 200));
    const HWindow b = ui.createWindow(topLevel("B", 400, 50, 300, 200));
    Field& fa = ui.widgetWindow(a)->content().add<Field>();
    Field& fb = ui.widgetWindow(b)->content().add<Field>();
    fa.setPreferredSize({50, 20}), fb.setPreferredSize({50, 20});
    Compositor dwm(ui);
    dwm.update(0); // laid out
    // focus transfer
    CHECK(ui.setWindowFocus(a) == PHX_OK && fa.focused() && ui.focusedWindow().value == a.value);
    CHECK(ui.setWindowFocus(b) == PHX_OK && fb.focused() && !fa.focused() && ui.focusedWindow().value == b.value);
    ui.key(Key::Other, true);
    CHECK(fb.keys == 1 && fa.keys == 0);
    // pointer capture: a press captures; hiding the window releases capture and focus
    const Rect r = fb.bounds();
    ui.mouseMove(r.x + 2, r.y + 2);
    ui.mouseButton(MouseButton::Left, true);
    CHECK(ui.wantsMouse());
    ui.hideWindow(b);
    CHECK(!fb.focused() && ui.focusedWindow().value == 0);
    ui.mouseMove(790, 590); // nothing there
    CHECK(!ui.wantsMouse()); // (the capture went with the window)
    ui.mouseButton(MouseButton::Left, false);
    // destroying a focused window releases focus
    ui.showWindow(b);
    ui.setWindowFocus(b);
    CHECK(ui.destroyWindow(b) == PHX_OK && ui.focusedWindow().value == 0);
    // modal: while visible, windows under it get no pointer input
    WindowDesc md = topLevel("modal", 500, 400, 200, 100);
    md.flags = md.flags | WindowFlags::Modal;
    const HWindow m = ui.createWindow(md);
    dwm.update(0);
    const Rect ra = fa.bounds();
    ui.mouseMove(ra.x + 2, ra.y + 2);
    CHECK(!ui.wantsMouse());
    CHECK(!ui.mouseButton(MouseButton::Left, true));
    ui.mouseButton(MouseButton::Left, false);
    ui.hideWindow(m);
    ui.mouseMove(ra.x + 2, ra.y + 2);
    CHECK(ui.wantsMouse());
}

static void parentPopupTests() {
    UI ui;
    ui.setScreenSize(800, 600);
    const HWindow parent = ui.createWindow(topLevel("parent", 100, 100, 300, 200));
    WindowDesc pd = topLevel("popup", 20, 40, 120, 80);
    pd.role = WindowRole::Popup;
    pd.parent = parent;
    pd.flags = WindowFlags::Visible;
    const HWindow popup = ui.createWindow(pd);
    CHECK(popup.value && ui.widgetWindow(popup)->bounds().x == 120 && ui.widgetWindow(popup)->bounds().y == 140); // relative to the parent
    WindowDesc cd = topLevel("child", 0, 0);
    cd.parent = parent;
    const HWindow child = ui.createWindow(cd);
    // the popup moves with its parent
    ui.moveWindow(parent, 150, 100);
    CHECK(ui.widgetWindow(popup)->bounds().x == 170);
    // a press elsewhere hides the popup (it stays alive)
    ui.mouseMove(700, 500);
    ui.mouseButton(MouseButton::Left, true);
    ui.mouseButton(MouseButton::Left, false);
    CHECK(ui.windowValid(popup) && !ui.windowState(popup)->visible());
    // hiding the parent hides its popups; destroying it destroys its children
    ui.showWindow(popup);
    ui.hideWindow(parent);
    CHECK(!ui.windowState(popup)->visible());
    CHECK(ui.destroyWindow(parent) == PHX_OK);
    CHECK(!ui.windowValid(popup) && !ui.windowValid(child) && ui.stacking().empty());
}

static void cachingTests() {
    UI ui;
    ui.setScreenSize(800, 600);
    Painted pa, pb;
    pa.colour = rgba(255, 0, 0), pb.colour = rgba(0, 255, 0);
    const HWindow a = ui.createWindow(overlay(pa, 10, 10, 100, 100));
    const HWindow b = ui.createWindow(overlay(pb, 200, 10, 100, 100));
    Compositor dwm(ui);
    CHECK(dwm.update(0.0)); // first: both built
    CHECK(pa.builds == 1 && pb.builds == 1);
    // nothing changed: nothing built, nothing composed
    const u64 rev = dwm.output().revision;
    CHECK(!dwm.update(0.016) && dwm.output().revision == rev && pa.builds == 1);
    // one window invalidated: only it is built again
    ui.invalidateWindow(a);
    CHECK(dwm.update(0.016));
    CHECK(pa.builds == 2 && pb.builds == 1);
    // moving reuses the geometry (no build), and moves it
    const u64 rebuilds = dwm.stats().rebuilds;
    ui.moveWindow(b, 300, 50);
    CHECK(dwm.update(0.016));
    CHECK(pb.builds == 1 && dwm.stats().rebuilds == rebuilds);
    const auto& v = dwm.output().vertices;
    const std::size_t i = firstWith(v, pb.colour);
    CHECK(i < v.size() && v[i].x >= 300 && v[i].y >= 50);
    CHECK((v[i].clipMin & 0xFFFFu) == 100 && (v[i].clipMin >> 16u) == 40); // (clips move with the geometry: the same pixels)
    // a move by a fraction of a pixel cannot be reused exactly: built again
    ui.moveWindow(b, 300.5f, 50);
    dwm.update(0.016);
    CHECK(pb.builds == 2);
    // a move that leaves the screen: built again (geometry cut by the screen is not moved)
    ui.moveWindow(b, 750, 50);
    dwm.update(0.016);
    CHECK(pb.builds == 3);
    // update interval: invalidations inside it wait; the cache is drawn meanwhile
    ui.setWindowUpdateInterval(a, 0.1);
    for (int k = 0; k < 5; ++k) ui.invalidateWindow(a), dwm.update(0.016);
    CHECK(pa.builds == 2 || pa.builds == 3); // (at most one build inside 0.1 s)
    const int buildsInside = pa.builds;
    ui.invalidateWindow(a), dwm.update(0.1);
    CHECK(pa.builds == buildsInside + 1);
    CHECK(dwm.stats().skipped > 0);
    // a screen resize is never deferred
    ui.setScreenSize(1024, 768);
    dwm.update(0.0);
    CHECK(pa.builds == buildsInside + 2);
    // hidden windows are not built; shown again, they are
    ui.hideWindow(b);
    ui.invalidateWindow(b);
    const int bBuilds = pb.builds;
    dwm.update(0.016);
    CHECK(pb.builds == bBuilds && !hasColour(dwm.output().vertices, pb.colour));
    ui.showWindow(b);
    dwm.update(0.016);
    CHECK(pb.builds == bBuilds + 1 && hasColour(dwm.output().vertices, pb.colour));
    // the old way (PHX_DWM_CACHE=off): one change rebuilds every window
    Painted qa, qb;
    UI ui2;
    ui2.setScreenSize(800, 600);
    const HWindow c = ui2.createWindow(overlay(qa, 0, 0, 10, 10));
    ui2.createWindow(overlay(qb, 20, 0, 10, 10));
    Compositor old(ui2, {.caching = false, .surfaces = false});
    old.update(0);
    ui2.invalidateWindow(c);
    old.update(0);
    CHECK(qa.builds == 2 && qb.builds == 2);
}

static void widgetCachingTests() {
    UI ui;
    ui.setScreenSize(1000, 700);
    const HWindow a = ui.createWindow(topLevel("A", 50, 50, 300, 200));
    const HWindow b = ui.createWindow(topLevel("B", 500, 50, 300, 200));
    Label& la = ui.widgetWindow(a)->content().add<Label>("alpha");
    ui.widgetWindow(b)->content().add<Label>("beta");
    Compositor dwm(ui);
    dwm.update(0);
    const u64 r0 = dwm.stats().rebuilds;
    // a widget change invalidates its own window only
    la.setText("alpha 2");
    dwm.update(0);
    CHECK(dwm.stats().rebuilds == r0 + 1);
    // a title-bar drag moves the window without a rebuild (whole-pixel drags)
    ui.mouseMove(60, 60); // A's title bar
    ui.mouseButton(MouseButton::Left, true);
    ui.mouseMove(80, 90);
    ui.mouseButton(MouseButton::Left, false);
    CHECK(ui.widgetWindow(a)->bounds().x == 70 && ui.widgetWindow(a)->bounds().y == 80);
    CHECK(la.bounds().x > 70); // (its widgets moved with it: hit testing stays right)
    dwm.update(0);
    CHECK(dwm.stats().rebuilds == r0 + 1);
    // the moved cache equals a fresh build
    std::vector<Vertex> fresh;
    ui.invalidateWindow(a);
    {
        Compositor again(ui);
        again.update(0);
        fresh = again.output().vertices;
    }
    CHECK(fresh.size() == dwm.output().vertices.size());
    bool same = fresh.size() == dwm.output().vertices.size();
    for (std::size_t i = 0; same && i < fresh.size(); ++i) {
        const Vertex &x = fresh[i], &y = dwm.output().vertices[i];
        same = std::abs(x.x - y.x) < 1e-3f && std::abs(x.y - y.y) < 1e-3f && x.rgba == y.rgba && x.clipMin == y.clipMin && x.clipMax == y.clipMax;
    }
    CHECK(same);
    // resizing lays out again
    CHECK(ui.resizeWindow(a, 400, 260) == PHX_OK);
    dwm.update(0);
    CHECK(dwm.stats().rebuilds >= r0 + 2 && ui.widgetWindow(a)->bounds().w == 400);
    // a cleared font atlas invalidates every window's geometry
    const u64 r1 = dwm.stats().rebuilds;
    fonts().bumpGenerationForTest();
    dwm.update(0);
    CHECK(dwm.stats().rebuilds >= r1 + 2);
    // the legacy adapter still works
    std::vector<Vertex> out;
    CHECK(ui.build(out) && !out.empty());
    CHECK(!ui.build(out)); // unchanged
}

static void compositionTests() {
    UI ui;
    ui.setScreenSize(800, 600);
    Painted base, win, top;
    base.colour = rgba(1, 2, 3), win.colour = rgba(4, 5, 6), top.colour = rgba(7, 8, 9);
    ui.createWindow(overlay(top, 0, 0, 50, 50, LayerType::Overlay));
    const HWindow w = ui.createWindow(overlay(win, 0, 0, 50, 50, LayerType::Window));
    ui.createWindow(overlay(base, 0, 0, 50, 50, LayerType::GameUI));
    Compositor dwm(ui);
    dwm.update(0);
    const auto& v = dwm.output().vertices;
    // layer order regardless of creation order
    CHECK(firstWith(v, base.colour) < firstWith(v, win.colour) && firstWith(v, win.colour) < firstWith(v, top.colour));
    CHECK(dwm.nodes().size() == 3 && dwm.nodes()[0].type == LayerType::GameUI && dwm.nodes()[2].type == LayerType::Overlay);
    CHECK(dwm.output().batches.size() == 1); // direct windows: one draw
    // opacity scales alpha at composition (no rebuild)
    const int builds = win.builds;
    CHECK(ui.setWindowOpacity(w, 0.5f) == PHX_OK);
    CHECK(ui.setWindowOpacity(w, 2.0f) == PHX_E_INVALID_ARGUMENT);
    dwm.update(0);
    const std::size_t i = firstWith(dwm.output().vertices, win.colour);
    CHECK(win.builds == builds && i < dwm.output().vertices.size() && (dwm.output().vertices[i].rgba >> 24u) == 128);
    // clipping: a widget window's geometry is cut to the screen
    UI ui2;
    ui2.setScreenSize(400, 300);
    ui2.createWindow(topLevel("edge", 300, 200, 300, 200));
    Compositor d2(ui2);
    d2.update(0);
    bool insideScreen = true;
    for (const Vertex& x : d2.output().vertices) insideScreen &= (x.clipMax & 0xFFFFu) <= 400 && (x.clipMax >> 16u) <= 300;
    CHECK(insideScreen && !d2.output().vertices.empty());
    CHECK(d2.nodes()[0].clip.x + d2.nodes()[0].clip.w <= 400);
}

static void surfaceTests() {
    UI ui;
    ui.setScreenSize(800, 600);
    Painted p, q;
    WindowDesc d = overlay(p, 100, 100, 64, 32);
    d.flags = d.flags | WindowFlags::Surface;
    const HWindow s = ui.createWindow(d);
    ui.createWindow(overlay(q, 0, 0, 10, 10, LayerType::Cursor));
    Compositor dwm(ui);
    dwm.update(0);
    const Composition& c = dwm.output();
    CHECK(c.surfaces.size() == 1 && c.surfaces[0].width == 64 && c.surfaces[0].height == 32);
    CHECK(dwm.stats().surfaceBytes == 64u * 32u * 4u);
    // the composed list holds a quad for it, its own batch; its content is in surface pixels
    CHECK(c.batches.size() == 2 && c.batches[0].surface == c.surfaces[0].id && c.batches[0].count == 6);
    const Vertex& first = c.vertices[c.surfaces[0].first];
    CHECK(first.x >= 0 && first.x <= 64 && first.y >= 0 && first.y <= 32);
    const u64 rev = c.surfaces[0].revision;
    // moving it moves the quad, not the content
    ui.moveWindow(s, 200, 120);
    dwm.update(0);
    CHECK(dwm.output().surfaces[0].revision == rev && p.builds == 1);
    CHECK(dwm.output().vertices[dwm.output().batches[0].first].x == 200);
    // opacity tints the quad (premultiplied)
    ui.setWindowOpacity(s, 0.5f);
    dwm.update(0);
    CHECK((dwm.output().vertices[dwm.output().batches[0].first].rgba & 0xFFu) == 128 && dwm.output().surfaces[0].revision == rev);
    // new content: a new revision
    ui.invalidateWindow(s);
    dwm.update(0);
    CHECK(dwm.output().surfaces[0].revision != rev);
    // destroyed: the surface leaves the composition (the renderer retires it after the GPU is done)
    ui.destroyWindow(s);
    dwm.update(0);
    CHECK(dwm.output().surfaces.empty() && dwm.stats().surfaceBytes == 0 && dwm.nodes().size() == 1);
    // surfaces disabled: the direct path
    UI ui2;
    ui2.setScreenSize(800, 600);
    Painted r;
    WindowDesc e = overlay(r, 10, 10, 20, 20);
    e.flags = e.flags | WindowFlags::Surface;
    ui2.createWindow(e);
    Compositor direct(ui2, {.caching = true, .surfaces = false});
    direct.update(0);
    CHECK(direct.output().surfaces.empty() && hasColour(direct.output().vertices, r.colour));
}

// Composition cost of a few scenarios (printed; the benchmark proper is tools/WindowBench.cpp).
static void headlessTest() {
    // no window, no GPU: the Window System and the DWM run anyway
    UI ui;
    Compositor dwm(ui);
    CHECK(!dwm.update(0.016) || dwm.output().vertices.empty());
    CHECK(dwm.output().batches.empty());
}

// Resizing with the mouse: the corner grip and the edges, over content that covers them; a
// window without Resizable keeps its size.
static void resizeTests() {
    UI ui;
    ui.setScreenSize(1000, 700);
    WindowDesc d;
    d.title = "R";
    d.x = 100, d.y = 100, d.width = 300, d.height = 200; // (Resizable by default)
    const HWindow w = ui.createWindow(d);
    Window& win = *ui.widgetWindow(w);
    win.content().setLayout(std::make_unique<BorderLayout>());
    win.content().add<Label>("covers the window");
    auto drag = [&](f32 x0, f32 y0, f32 x1, f32 y1) {
        ui.mouseMove(x0, y0), ui.mouseButton(MouseButton::Left, true), ui.mouseMove(x1, y1), ui.mouseButton(MouseButton::Left, false);
    };
    drag(397, 297, 447, 327); // the corner grip
    CHECK(win.bounds().w == 350 && win.bounds().h == 230);
    drag(448, 200, 468, 200); // the right edge
    CHECK(win.bounds().w == 370 && win.bounds().h == 230);
    drag(101, 200, 81, 200); // the left edge: wider, its right side stays
    CHECK(win.bounds().x == 80 && win.bounds().w == 390);
    d.title = "Fixed";
    d.x = 600, d.flags = d.flags & ~WindowFlags::Resizable;
    const HWindow f = ui.createWindow(d);
    ui.widgetWindow(f)->content().setLayout(std::make_unique<BorderLayout>());
    ui.widgetWindow(f)->content().add<Label>("fixed");
    drag(897, 297, 947, 327);
    CHECK(ui.widgetWindow(f)->bounds().w == 300 && ui.widgetWindow(f)->bounds().h == 200);
    ui.setWindowFlags(w, WindowFlags::None, WindowFlags::Resizable); // turned off later
    drag(468, 200, 500, 200);
    CHECK(win.bounds().w == 390);
}

int main() {
    lifecycleTests();
    resizeTests();
    visibilityAndStackingTests();
    focusCaptureModalTests();
    parentPopupTests();
    cachingTests();
    widgetCachingTests();
    compositionTests();
    surfaceTests();
    headlessTest();
    if (failures) {
        std::fprintf(stderr, "%d window system test(s) failed\n", failures);
        return 1;
    }
    std::printf("all window system tests passed\n");
    return 0;
}
