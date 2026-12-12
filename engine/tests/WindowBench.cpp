// CPU cost of the UI per frame in the Window System scenarios (docs/engine-kernel.md "창 시스템과
// DWM", 성능): layout, geometry and composition, without a GPU. Written against the API that
// existed before the Window System too (addWindow, setBounds, UI::build, pointer events), so the
// same file measures the old and the new implementation; with the DWM present it also measures
// the Compositor directly (the game's path) and the surface path.
//
//   phx_window_bench [frames]     → one line per scenario: median / P95 / P99 / max µs per frame,
//                                    vertices, allocations per frame
#include "phx/ui/Font.hpp"
#include "phx/ui/UI.hpp"
#if __has_include("phx/ui/Compositor.hpp")
#include "phx/ui/Compositor.hpp"
#define HAVE_DWM 1
#else
#define HAVE_DWM 0
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <new>
#include <string>
#include <vector>

using namespace phx;
using namespace phx::ui;

static std::atomic<unsigned long long> gAllocs{0};
void* operator new(std::size_t n) {
    ++gAllocs;
    if (void* p = std::malloc(n ? n : 1)) return p;
    throw std::bad_alloc();
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }

namespace {
struct Scene {
    UI ui;
    std::vector<Window*> windows;
    std::vector<Label*> labels;
    Scene() { ui.setScreenSize(1920, 1080); }
    // a settings-like window: a dozen rows of controls
    Window& add(f32 x, f32 y) {
        Window& w = ui.addWindow("Window " + std::to_string(windows.size()));
        for (int r = 0; r < 12; ++r) {
            labels.push_back(&w.content().add<Label>("row " + std::to_string(r) + " value 0.000"));
            if (r % 3 == 0) w.content().add<CheckBox>("option");
            if (r % 4 == 1) w.content().add<Slider>(0.0f, 1.0f, 0.5f);
        }
        w.setBounds({x, y, 360, 520});
        windows.push_back(&w);
        return w;
    }
};

enum class Path { Legacy, Compositor, Surfaces };
const char* pathName(Path p) { return p == Path::Legacy ? "UI::build" : p == Path::Compositor ? "Compositor" : "Compositor+surface"; }

void run(const char* name, Path path, int frames, const std::function<void(Scene&)>& setup, const std::function<void(Scene&, int)>& step) {
    Scene s;
    setup(s);
    std::vector<Vertex> out;
#if HAVE_DWM
    std::unique_ptr<Compositor> dwm;
    if (path != Path::Legacy) {
        if (path == Path::Surfaces)
            for (const WindowState* w : s.ui.stacking()) s.ui.setWindowFlags(w->handle, WindowFlags::Surface);
        dwm = std::make_unique<Compositor>(s.ui);
    }
#endif
    auto frame = [&](int f) {
        step(s, f);
#if HAVE_DWM
        if (dwm) {
            dwm->update(1.0 / 60.0);
            return;
        }
#endif
        s.ui.build(out);
    };
    for (int f = 0; f < 60; ++f) frame(f); // warm-up (fonts rasterised, buffers grown)
    std::vector<double> us;
    us.reserve(std::size_t(frames));
    const unsigned long long a0 = gAllocs.load();
    for (int f = 60; f < 60 + frames; ++f) {
        const auto t0 = std::chrono::steady_clock::now();
        frame(f);
        us.push_back(std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count());
    }
    const double allocs = double(gAllocs.load() - a0) / frames;
    std::sort(us.begin(), us.end());
    auto q = [&](double p) { return us[std::min(us.size() - 1, std::size_t(double(us.size()) * p))]; };
    std::size_t vertices = out.size();
#if HAVE_DWM
    if (dwm) vertices = dwm->output().vertices.size();
#endif
    std::printf("%-34s %-19s %8.1f %8.1f %8.1f %8.1f %8zu %8.1f\n", name, pathName(path), q(0.5), q(0.95), q(0.99), us.back(), vertices, allocs);
}
} // namespace

int main(int argc, char** argv) {
    const int frames = argc > 1 ? std::atoi(argv[1]) : 2000;
    (void)fonts().available();
    std::printf("%-34s %-19s %8s %8s %8s %8s %8s %8s   (µs per frame, %d frames)\n", "scenario", "path", "median", "p95", "p99", "max", "verts", "allocs",
                frames);
    std::vector<Path> paths{Path::Legacy};
#if HAVE_DWM
    paths.push_back(Path::Compositor);
#endif
    auto none = [](Scene&, int) {};
    auto eight = [](Scene& s) {
        for (int i = 0; i < 8; ++i) s.add(40.0f + f32(i % 4) * 400.0f, 40.0f + f32(i / 4 * 540));
    };
    for (Path p : paths) {
        run("1 no visible window", p, frames, [](Scene& s) { s.add(40, 40).setVisible(false); }, none);
        run("2 one static window", p, frames, [](Scene& s) { s.add(40, 40); }, none);
        run("3 eight static windows", p, frames, eight, none);
        run("4 one updated among eight", p, frames, eight, [](Scene& s, int f) { s.labels[0]->setText("row 0 value " + std::to_string(f)); });
        run("5 four updated among eight", p, frames, eight, [](Scene& s, int f) {
            for (int w = 0; w < 4; ++w) s.labels[std::size_t(w) * 12]->setText("row 0 value " + std::to_string(f));
        });
        run("6a dragging one of eight", p, frames, eight, [](Scene& s, int f) { // title-bar drag, 1 px a frame
            if (f == 0) s.ui.mouseMove(60, 50), s.ui.mouseButton(MouseButton::Left, true);
            s.ui.mouseMove(60.0f + f32(f % 200), 50.0f);
        });
        run("6b resizing one of eight", p, frames, eight, [](Scene& s, int f) {
            const Rect b = s.windows[0]->bounds();
            s.windows[0]->setBounds({b.x, b.y, 360.0f + f32(f % 100), b.h});
        });
        run("7 eight overlapping, raised", p, frames, [](Scene& s) { for (int i = 0; i < 8; ++i) s.add(100.0f + f32(i) * 30.0f, 100.0f + f32(i) * 30.0f); },
            [](Scene& s, int f) { // a click on the window below every 10 frames brings it up
                if (f % 10) return;
                const Rect b = s.windows[std::size_t(f / 10) % 8]->bounds();
                s.ui.mouseMove(b.x + 5, b.y + 5), s.ui.mouseButton(MouseButton::Left, true), s.ui.mouseButton(MouseButton::Left, false);
            });
    }
#if HAVE_DWM
    run("9a eight static, surfaces", Path::Surfaces, frames, eight, none);
    run("9b dragging one, surfaces", Path::Surfaces, frames, eight, [](Scene& s, int f) {
        if (f == 0) s.ui.mouseMove(60, 50), s.ui.mouseButton(MouseButton::Left, true);
        s.ui.mouseMove(60.0f + f32(f % 200), 50.0f);
    });
#endif
    return 0;
}
