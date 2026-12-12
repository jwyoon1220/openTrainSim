#pragma once
// The in-game profiler panel (docs/engine-kernel.md "프로파일러"): a viewer of the PHX unified
// profiler (phx/profile/Profiler.hpp). It only reads what the profiler collected (the rings, the
// statistics, the capture state); collection does not depend on it, and headless programs collect
// and export without it.
//
// Shown: the frame-time history with the selected frame, per-thread timelines of that frame
// (nested scopes, jobs with their queue wait, waits, GPU passes on their own lane), the functions
// sorted by inclusive or exclusive time, and memory / GC / IPC / scheduler figures. Keys (with
// Alt, so they never reach the cab): Space pause, ←/→ frame, ↑/↓ zoom, [ / ] pan, T thread
// filter, S sort, D nesting depth (4 / 8 / 16), F name filter (type, Enter / Esc ends), C capture
// 300 frames, E export the last capture, O open the newest exported trace (again: back to live).
#include "phx/core/Types.hpp"
#include "phx/profile/Profiler.hpp"
#include "phx/ui/UI.hpp"

#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace ots {

class ProfilerPanel {
public:
    ProfilerPanel();
    ~ProfilerPanel();
    ProfilerPanel(const ProfilerPanel&) = delete;
    ProfilerPanel& operator=(const ProfilerPanel&) = delete;
    void setOpen(bool open);
    [[nodiscard]] bool open() const { return open_; }
    // A key pressed with Alt while the panel is open; true when the panel used it.
    bool key(int glfwKey);
    // Whether key() uses this key (decided before it runs: key() may run on the UI thread later).
    [[nodiscard]] static bool isKey(int glfwKey);
    // While the name filter is being typed every key and character goes to the panel.
    [[nodiscard]] bool typing() const { return open_ && typing_; }
    void typeChar(unsigned codePoint);
    void typingKey(int glfwKey); // Backspace, Enter, Escape
    // Pulls new data (a few times a second; not while paused) on the panel's own thread, and
    // takes what the last pull brought. dt: seconds since the last call.
    void update(double dt);
    void draw(phx::ui::Painter& painter, const phx::ui::Rect& bounds) const;
    void click(phx::f32 x, phx::f32 y, const phx::ui::Rect& bounds);

private:
    // A live pull: what it is asked for, what it brought (made on the panel's thread: copying the
    // profiler's views took the game thread up to tens of milliseconds a few times a second).
    struct PullRequest {
        bool paused, sortExclusive;
        int selected;
        float zoom, pan;
        std::vector<phx::profile::FrameMark> frames; // kept while paused
    };
    struct Sample {
        phx::u64 t;
        double memMB, heapMB;
    };
    struct Pulled {
        std::vector<phx::profile::FrameMark> frames;
        std::vector<phx::profile::EventView> events;
        std::vector<phx::profile::ThreadInfo> threads;
        std::vector<phx::profile::Stat> stats;
        std::vector<std::string> names;
        phx::profile::CaptureStatus capture;
        std::vector<Sample> memory;
    };
    static Pulled pullLive(const PullRequest& r, std::vector<phx::u8>& memoryKind);
    void pullerLoop();
    std::mutex pullMutex_;
    std::condition_variable pullCv_;
    std::optional<PullRequest> request_;
    std::optional<Pulled> pulled_;
    bool pulling_ = false, quit_ = false;
    std::vector<phx::u8> memoryKind_; // (the puller's) per name id: 0 other, 1 "mem.*" (summed), 2 "gc.heapBytes"
    std::thread puller_;
    void pull();     // asks the panel's thread for a live pull (or reads the opened file)
    void pullFile();
    void openNewestTrace();
    [[nodiscard]] bool matches(const std::string& name) const;
    std::atomic<bool> typing_{false}; // (read by the game thread; the panel may live on the UI thread)
    std::string filter_;
    int maxDepth_ = 4;
    // an exported trace opened again (Alt+O): shown instead of the live rings
    bool file_ = false;
    std::string fileName_;
    std::vector<phx::profile::EventView> fileEvents_;
    std::vector<phx::profile::FrameMark> fileFrames_;
    std::vector<phx::profile::ThreadInfo> fileThreads_;
    std::vector<std::string> fileNames_;
    std::vector<phx::profile::Stat> fileStats_;
    std::atomic<bool> open_{false};
    bool paused_ = false, sortExclusive_ = false;
    bool details_ = false;
    phx::u32 previousMode_ = PHX_PROFILE_OFF;
    int selected_ = 1; // frames back from the newest (1: the newest finished one)
    float zoom_ = 1.0f, pan_ = 0.0f; // the visible span: the frame / zoom, starting pan × frame after its start
    int roleFilter_ = -1;            // -1: every thread, else a ThreadRole
    double age_ = 1e9;
    std::string status_;
    // what pull() took
    std::vector<phx::profile::FrameMark> frames_;
    std::vector<phx::profile::EventView> events_;
    std::vector<phx::profile::ThreadInfo> threads_;
    std::vector<phx::profile::Stat> stats_;
    std::vector<std::string> names_;
    phx::profile::CaptureStatus capture_;
    std::vector<Sample> memory_; // recent counter samples
};

} // namespace ots
