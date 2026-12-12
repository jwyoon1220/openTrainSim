#pragma once
// The settings window (Esc): graphics, simulation and controls tabs. Every change takes effect
// at once and goes into the config; "Save settings" writes it.
#include "phx/platform/UIHost.hpp"
#include "phx/platform/Window.hpp"
#include "phx/ui/UI.hpp"
#include "render/HUD.hpp"
#include "util/Config.hpp"

#include <filesystem>

namespace ots {

// What the window changes.
struct SettingsTargets {
    Renderer& renderer;
    const RenderSettings& initial;
    Config& cfg;
    std::filesystem::path configFile;
    std::filesystem::path controlsFile;
    double& fovDeg;
    double& mouseSensitivity;
    double& timeFactor;
    HUDOptions& hud;
    phx::Window& window;
};

class SettingsWindow {
public:
    // Made on the game thread before the UI thread starts (its widgets made inline).
    SettingsWindow(phx::UIHost& host, SettingsTargets t);
    void toggle(f32 screenW, f32 screenH);
    // First frame: size and centre it (the font is measured by then).
    void place(f32 screenW, f32 screenH, bool open);
    // The active anti-aliasing description changes when the renderer falls back.
    void refresh();

private:
    phx::UIHost& host_;
    SettingsTargets t_;
    std::string shown_; // (game thread) the description last handed to the UI
    phx::ui::Window& window_;
    phx::ui::Label* active_ = nullptr;
};

} // namespace ots
