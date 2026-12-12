// The UI host (docs/engine-kernel.md "UI 스레드"): the same windows inline and on the UI thread —
// input routed by what the UI published, a widget listener's command run on the Supervisor (not
// on the UI thread), snapshots published with the atlas rows the renderer has not taken, and the
// UI thread asleep while nothing happens. CPU only (no GPU, no OS window).
#include "phx/platform/UIHost.hpp"
#include "phx/ui/Font.hpp"

#include <GLFW/glfw3.h>

#include <chrono>
#include <cstdio>
#include <thread>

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
// Waits (up to a second) until `done` holds, draining the Supervisor's queue meanwhile.
template <class F>
bool waitFor(UIHost& host, F done) {
    for (int i = 0; i < 1000; ++i) {
        host.drainSupervisor();
        if (done()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
}

InputEvent move(f32 x, f32 y) { return {InputEvent::Type::Move, 0, 0, false, x, y}; }
InputEvent button(f32 x, f32 y, bool down) { return {InputEvent::Type::Button, GLFW_MOUSE_BUTTON_LEFT, 0, down, x, y}; }

void run(bool threaded) {
    UIHost host(Theme{}, threaded);
    host.setScreenSize(800, 600);
    // a window with a button, made before start (as a game makes its windows)
    ui::Window& w = host.ui().addWindow("Test");
    Button& b = w.content().add<Button>("Press");
    std::thread::id listenerThread, supervisor = std::this_thread::get_id();
    int pressed = 0;
    b.addActionListener([&] { host.toSupervisor([&] { ++pressed, listenerThread = std::this_thread::get_id(); }); });
    w.setVisible(true);
    w.pack();
    w.centre(800, 600);
    host.update(0.016); // (laid out before the thread starts: the button's place is known here)
    host.start();
    CHECK(host.threaded() == threaded);
    std::shared_ptr<const UIFrame> first;
    if (threaded) {
        CHECK(waitFor(host, [&] { return (first = host.frame()) != nullptr; }));
        CHECK(first && first->sequence == 1 && first->atlas.y0 == 0 && first->atlas.y1 == FontAtlas::kSize); // the first carries the whole atlas
    }

    // routing: over the window the UI takes the mouse, beside it not
    const Rect r = b.bounds();
    const f32 cx = r.x + r.w * 0.5f, cy = r.y + r.h * 0.5f;
    CHECK(host.input(move(cx, cy)));
    CHECK(!host.input(move(700, 550)));
    CHECK(host.anyWindowVisible());
    // a click: the listener's command runs on the Supervisor, not where the UI runs
    CHECK(host.input(move(cx, cy)));
    CHECK(host.input(button(cx, cy, true)));
    CHECK(host.input(button(cx, cy, false)));
    if (!threaded) host.update(0.016);
    CHECK(waitFor(host, [&] { return pressed == 1; }));
    CHECK(listenerThread == supervisor);
    // keys: taken exactly while a widget has the keyboard (the button clicked has the focus now)
    CHECK(host.input({InputEvent::Type::Key, GLFW_KEY_W, 0, true, 0, 0}) == host.wantsKeyboard());

    if (threaded) {
        // a change made through run() shows up in a new snapshot; its atlas rows come along until taken
        const auto before = host.frame();
        CHECK(before && !before->composition.vertices.empty());
        host.run([&](UI&) { b.setText("새 글자 Glyphs"); });
        CHECK(before && waitFor(host, [&] { const auto f = host.frame(); return f && f->sequence > before->sequence; }));
        const auto after = host.frame();
        CHECK(after && after->composition.revision != before->composition.revision);
        // asleep while nothing happens: no wake-ups for a while
        const u64 wakes = host.stats().wakes;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        CHECK(host.stats().wakes <= wakes + 1);
        host.stop();
        CHECK(!host.threaded());
    }
}
} // namespace

int main() {
    run(false);
    run(true);
    if (failures) std::fprintf(stderr, "%d failure(s)\n", failures);
    else std::printf("ui host: ok\n");
    return failures ? 1 : 0;
}
