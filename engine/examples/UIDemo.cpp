// Minimal engine client: window + Vulkan + swapchain, the UI library drawn through
// UIRenderer, and the post-processing modules created (DLSS probe, AA, bloom) — the
// skeleton a new game starts from. One frame in flight for brevity.
//   ./phx_ui_demo [frames]   (frames > 0: quit after that many frames; smoke test)
#include "phx/core/Log.hpp"
#include "phx/gpu/Resources.hpp"
#include "phx/gpu/Swapchain.hpp"
#include "phx/gpu/VulkanContext.hpp"
#include "phx/platform/UIInput.hpp"
#include "phx/platform/Window.hpp"
#include "phx/render/AntiAliasing.hpp"
#include "phx/render/Bloom.hpp"
#include "phx/render/UIPresenter.hpp"
#include "phx/render/Upscaler.hpp"
#include "phx/ui/UI.hpp"

#include <cstdlib>
#include <format>
#include <memory>

using namespace phx;

int main(int argc, char** argv) {
    const long maxFrames = argc > 1 ? std::strtol(argv[1], nullptr, 10) : 0;
    Window window(1280, 720, "phx engine — UI demo");
    VulkanContext ctx(window, false);
    Bindless bindless(ctx);

    // Post-processing modules a game wires into its frame (see engine/README.md).
    Upscaler upscaler(ctx);
    AntiAliasing aa(ctx, bindless);
    Bloom bloom(ctx, bindless);
    log::info("DLSS: {}", upscaler.status());

    // UI: one window with a label and two buttons.
    ui::UI gui;
    ui::Window& win = gui.addWindow("Hello from phx");
    ui::Label& label = win.content().add<ui::Label>("Clicks: 0");
    int clicks = 0;
    win.content().add<ui::Button>("Click me").addActionListener([&] { label.setText(std::format("Clicks: {}", ++clicks)); });
    win.content().add<ui::Button>("Quit").addActionListener([&] { window.requestClose(); });
    bool placed = false;
    std::vector<ui::Vertex> verts;
    UIPresenter presenter(ctx, bindless, window);
    constexpr float kClear[4] = {0.08f, 0.10f, 0.14f, 1.0f};
    for (long frame = 0; !window.shouldClose() && (maxFrames <= 0 || frame < maxFrames); ++frame) {
        window.pollEvents();
        for (const InputEvent& e : window.drainInput().events) feedUi(gui, e);
        const Extent2D fb = window.framebufferSize();
        if (fb.empty()) {
            window.waitEvents(0.1);
            continue;
        }
        gui.setScreenSize(f32(fb.width), f32(fb.height));
        if (!placed) {
            win.pack();
            win.centre(f32(fb.width), f32(fb.height));
            placed = true;
        }
        const bool changed = gui.build(verts); // only when the UI changed
        presenter.present(verts, changed, kClear);
    }
    return 0;
}
