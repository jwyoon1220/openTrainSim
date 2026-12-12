#pragma once
// The UI's host (docs/engine-kernel.md "UI 스레드"): owns the Window Manager (ui::UI) and the DWM
// (ui::Compositor) and runs them either inline on the Supervisor (the frame loop, as before) or
// on a UI thread of their own.
//
// On the UI thread: the logical window manager, focus and hit testing, widget events, layout,
// geometry, the font atlas on the CPU and the DWM's composition. The Supervisor keeps the native
// window and GLFW's events; the render thread the atlas upload, the DWM's GPU surfaces and the
// final composition (from the snapshot published here).
//
// The UI thread is event driven: it wakes for commands, input, and when a window held back by
// its update interval is due; otherwise it sleeps.
//
// Rules for code on either side (the same code runs in both modes):
//   - Supervisor → UI: run(fn). Widgets are only touched inside fn (on the UI thread, or at once
//     inline). Values fn needs are captured by value.
//   - UI → Supervisor: toSupervisor(fn). A widget listener never changes the game's state
//     itself; it hands a command over, run by drainSupervisor() on the Supervisor.
//   - Input: input(e) answers at once whether the UI takes the event (the game must not use it
//     then). On the thread it decides from the routing the UI last published (which windows take
//     the mouse, whether a widget has the keyboard): up to one UI update old.
//   - Rendering: frame() is an immutable snapshot (the composition, and the atlas rows it needs
//     that the renderer has not taken yet): the render side never reads what the UI thread is
//     changing, and glyph positions and atlas texels always come from the same generation.
#include "phx/core/ThreadRole.hpp"
#include "phx/platform/Window.hpp"
#include "phx/ui/Compositor.hpp"
#include "phx/ui/UI.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace phx {

// What the UI published for drawing.
struct UIFrame {
    u64 sequence = 0;
    ui::Composition composition;
    ui::AtlasRows atlas; // rows changed since the last frame the renderer took (thread mode)
};

struct UIHostStats {
    bool threaded = false;
    u64 publishes = 0;      // snapshots published (thread) / compositions taken (inline)
    u64 wakes = 0;          // UI thread wake-ups
    double buildMs = 0.0;   // UI work per wake (thread) / per frame (inline), mean
    double latencyMs = 0.0; // a command or input posted → the snapshot with it published, mean
    double latencyMaxMs = 0.0;
};

class UIHost {
public:
    // threaded: the UI runs on its own thread once start() is called (inline until then).
    UIHost(ui::Theme theme, bool threaded);
    ~UIHost();
    UIHost(const UIHost&) = delete;
    UIHost& operator=(const UIHost&) = delete;

    // Starts the UI thread (thread mode). Before it, everything runs inline: construction of the
    // game's windows, the loading screen. `onThreadStart` runs first on the thread.
    void start(std::function<void()> onThreadStart = {});
    // Stops the UI thread (what was posted is not run); everything is inline again.
    void stop();
    [[nodiscard]] bool threaded() const { return threaded_ && running_; }

    // ---- Supervisor → UI
    void run(std::function<void(ui::UI&)> fn);
    void setScreenSize(f32 w, f32 h);
    // ---- UI → Supervisor
    void toSupervisor(std::function<void()> fn);
    void drainSupervisor(); // (Supervisor) the commands the UI handed over
    // ---- input (Supervisor): true when the UI takes the event
    bool input(const InputEvent& e);
    [[nodiscard]] bool wantsMouse() const;
    [[nodiscard]] bool wantsKeyboard() const;
    [[nodiscard]] bool anyWindowVisible() const;
    // ---- per frame (Supervisor): inline, the DWM's update; thread, nothing to do (dt is the UI's own)
    void update(f64 dt);
    // The latest snapshot (null before the first one). Taking it tells the UI thread which atlas
    // rows the renderer has.
    [[nodiscard]] std::shared_ptr<const UIFrame> frame();
    // inline only: the DWM's output without a copy (the renderer reads the atlas itself)
    [[nodiscard]] const ui::Composition& inlineComposition() const { return dwm_->output(); }

    // The UI itself, for code running on the UI thread (inside run(), listeners, paint
    // callbacks) or before start().
    [[nodiscard]] ui::UI& ui() { return ui_; }
    [[nodiscard]] const ui::CompositionStats& dwmStats() const { return dwm_->stats(); } // (read when stopped / inline)
    [[nodiscard]] UIHostStats stats() const;

private:
    struct Routing { // what the Supervisor decides input by (published with each snapshot)
        struct Area {
            ui::Rect rect;
            bool modal;
        };
        std::vector<Area> areas; // windows that take input, top to bottom
        bool capture = false, popup = false, keyboard = false, frontWindow = false, frontClosable = false, any = false;
        ui::Rect popupRect{};
    };
    void loop(std::function<void()> onThreadStart);
    void work(f64 dt);    // (UI thread) commands, input, the DWM, a snapshot if anything changed
    void publish();       // (UI thread)
    Routing routing() const;
    bool routes(const InputEvent& e) const; // (Supervisor) from routing_

    ui::UI ui_;
    std::unique_ptr<ui::Compositor> dwm_;
    const bool threaded_;
    std::atomic<bool> running_{false};
    std::thread thread_;
    mutable std::mutex mutex_; // queues, routing, the published frame
    std::condition_variable wake_;
    bool quit_ = false;
    std::vector<std::function<void(ui::UI&)>> commands_;
    std::vector<InputEvent> inputs_;
    std::vector<std::function<void()>> toSupervisor_;
    std::chrono::steady_clock::time_point oldestPost_{}; // the oldest command / input waiting
    bool posted_ = false;
    Routing routing_;
    f32 mouseX_ = -1.0f, mouseY_ = -1.0f; // (Supervisor) the cursor as last seen
    f32 screenW_ = -1.0f, screenH_ = -1.0f; // (Supervisor) the screen size last handed over
    std::shared_ptr<const UIFrame> published_;
    u64 sequence_ = 0;
    std::atomic<u64> taken_{0}; // the sequence the renderer took last
    // (UI thread) atlas rows not yet in a frame the renderer took
    u32 accumY0_ = 0, accumY1_ = 0;
    u32 atlasGeneration_ = 0;
    // statistics
    std::atomic<u64> publishes_{0}, wakes_{0};
    std::atomic<u64> buildNs_{0}, latencyNs_{0}, latencyMaxNs_{0}, latencyCount_{0};
    u64 inlineBuildNs_ = 0, inlineFrames_ = 0;
};

} // namespace phx
