#pragma once
// Driving overlay drawn with the engine's UI painter: clock, speed / limit, handles, next
// station, signal ahead, the profiler box in the top-right corner (frame-time graph, CPU
// stages, GPU passes, streaming queue) and optional renderer statistics (VRAM, draws, streaming).
#include "render/Renderer.hpp"

#include "phx/ui/UI.hpp"

namespace ots {

struct HUDOptions {
    bool visible = true;
    // false: the player is not in a train (on foot, control room): no driving panel, only the
    // clock, `helpText`, messages and tooltips
    bool driving = true;
    std::string helpText; // replaces the driving key help when not empty
    bool stats = false;
    bool profiler = true;                    // box in the top-right corner
    const FrameProfiler* frames = nullptr;   // its CPU timings
    bool help = true;
    f32 fps = 0.0f;
    std::string cameraName;
    std::string message; // transient message (e.g. "Paused")
    std::string audio;   // sound statistics line (stats panel)
    std::vector<std::string> runtime; // the PHX runtime monitor panel (empty: hidden; drawn by buildRuntimeMonitor)
    std::vector<std::pair<std::string, u32>> serviceLines; // 운행 모드: the service's timetable lines (text, colour)
    std::string tooltip; // cab element under the mouse
    f32 tooltipX = 0, tooltipY = 0;
};

// What the HUD shows, taken from the simulation on the game thread (makeHudModel): painting it
// (paintHud) reads nothing else, so it may happen on the UI thread.
struct HudModel {
    HUDOptions opt;     // (frames: unused, see `frames`)
    RenderStats stats;
    FrameProfiler frames; // the profiler box's CPU timings, as they were
    bool haveFrames = false;
    std::string clockLine; // not driving: the clock, top left
    std::vector<std::pair<std::string, u32>> lines; // driving: the panel's lines and colours
    struct Dmi {             // the built-in train protection's driver–machine interface
        safety::Display display;
        std::string system;
        f32 kmh = 0.0f, vmax = 120.0f;
        double time = 0.0; // (blinking)
    };
    std::optional<Dmi> dmi;
    std::vector<PluginMessage> messages;
};
HudModel makeHudModel(const Simulation& sim, const RenderStats& stats, const HUDOptions& opt);
void paintHud(std::vector<phx::ui::Vertex>& out, const HudModel& model, f32 width, f32 height, const phx::ui::Theme& theme);
// Both at once (the loading screen, on the thread that has the UI).
void buildHud(std::vector<phx::ui::Vertex>& out, const Simulation& sim, const RenderStats& stats, const HUDOptions& opt, f32 width, f32 height,
              const phx::ui::Theme& theme);

void buildRuntimeMonitor(std::vector<phx::ui::Vertex>& out, const std::vector<std::string>& lines, f32 width, f32 height, const phx::ui::Theme& theme);

std::string displayName(const std::string& stationName); // "seoul[서울역]" → "서울역" (or "seoul" without a Hangul font)

} // namespace ots
