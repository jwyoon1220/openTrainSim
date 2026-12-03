#include "game/SettingsWindow.hpp"

#include "util/Text.hpp"

#include <format>

namespace ots {

namespace ui = phx::ui;

SettingsWindow::SettingsWindow(ui::UI& gui, SettingsTargets t) : t_(t), window_(gui.addWindow("Settings")) {
    window_.setClosable(true);
    Renderer& renderer = t_.renderer;
    Config& cfg = t_.cfg;
    const RenderSettings& rset = t_.initial;
    auto& tabs = window_.content().add<ui::TabbedPane>();
    // --- graphics
    auto& gfx = tabs.addTab("Graphics");
    gfx.setLayout(std::make_unique<ui::FormLayout>(12, 6));
    std::vector<std::string> aaNames;
    for (int i = 0; i < static_cast<int>(AAMode::Count); ++i) aaNames.emplace_back(aaModeName(AAMode(i)));
    gfx.add<ui::Label>("Anti-aliasing");
    auto& aaBox = gfx.add<ui::ComboBox>(aaNames);
    aaBox.setSelectedIndex(static_cast<int>(renderer.aaMode()));
    for (int i = 0; i < static_cast<int>(AAMode::Count); ++i)
        if (isDlssMode(AAMode(i)) && !renderer.dlssAvailable()) aaBox.setItemEnabled(i, false);
    aaBox.addActionListener([&renderer, &cfg](int i) {
        renderer.setAaMode(AAMode(i));
        cfg.set("render", "aa", std::string(aaModeKey(AAMode(i))));
    });
    gfx.add<ui::Label>("Frame generation");
    auto& fgBox = gfx.add<ui::ComboBox>(std::vector<std::string>{"Off", "DLSS-G 2x", "DLSS-G 3x", "DLSS-G 4x"});
    fgBox.setSelectedIndex(int(renderer.frameGen()));
    for (int i = 1; i < 4; ++i)
        if (u32(i) > renderer.frameGenMax()) fgBox.setItemEnabled(i, false);
    fgBox.addActionListener([&renderer, &cfg](int i) {
        renderer.setFrameGen(u32(i));
        cfg.set("render", "frameGeneration", std::to_string(i));
    });
    gfx.add<ui::Label>("VSync");
    gfx.add<ui::CheckBox>("", renderer.vsync()).addItemListener([&renderer, &cfg](bool b) {
        renderer.setVsync(b);
        cfg.set("display", "vsync", b ? "1" : "0");
    });
    gfx.add<ui::Label>("View distance");
    auto& vd = gfx.add<ui::Slider>(300.0f, 6000.0f, rset.viewDistance, 100.0f);
    vd.setValueFormatter([](f32 v) { return std::format("{:.0f} m", v); });
    vd.addChangeListener([&renderer, &cfg](f32 v) {
        renderer.setViewDistance(v);
        cfg.setNumber("render", "viewDistance", v);
    });
    gfx.add<ui::Label>("Earth curvature");
    gfx.add<ui::CheckBox>("", rset.earthCurvature).addItemListener([&renderer, &cfg](bool b) {
        renderer.setEarthCurvature(b);
        cfg.set("render", "earthCurvature", b ? "1" : "0");
    });
    gfx.add<ui::Label>("Sun shadows");
    gfx.add<ui::CheckBox>("", rset.shadows).addItemListener([&renderer, &cfg](bool b) {
        renderer.setShadows(b);
        cfg.set("render", "shadows", b ? "1" : "0");
    });
    gfx.add<ui::Label>("Ambient occlusion");
    gfx.add<ui::CheckBox>("", rset.ssao).addItemListener([&renderer, &cfg](bool b) {
        renderer.setSsao(b);
        cfg.set("render", "ssao", b ? "1" : "0");
    });
    gfx.add<ui::Label>("Bloom");
    auto& bl = gfx.add<ui::Slider>(0.0f, 2.0f, rset.bloom, 0.1f);
    bl.setValueFormatter([](f32 v) { return v <= 0.0f ? std::string("off") : std::format("{:.1f}", v); });
    bl.addChangeListener([&renderer, &cfg](f32 v) {
        renderer.setBloom(v);
        cfg.setNumber("render", "bloom", v);
    });
    gfx.add<ui::Label>("Colour grade");
    gfx.add<ui::CheckBox>("", rset.contrast > 0.0f || rset.saturation != 1.0f || rset.vignette > 0.0f).addItemListener([&renderer, &cfg, &rset](bool b) {
        renderer.setGrade(b ? (rset.saturation != 1.0f ? rset.saturation : 1.1f) : 1.0f, b ? (rset.contrast > 0.0f ? rset.contrast : 0.2f) : 0.0f,
                          b ? (rset.vignette > 0.0f ? rset.vignette : 0.12f) : 0.0f);
        cfg.set("render", "saturation", b ? "1.1" : "1");
        cfg.set("render", "contrast", b ? "0.2" : "0");
        cfg.set("render", "vignette", b ? "0.12" : "0");
    });
    gfx.add<ui::Label>("Field of view");
    auto& fov = gfx.add<ui::Slider>(30.0f, 100.0f, float(t_.fovDeg), 1.0f);
    fov.setValueFormatter([](f32 v) { return std::format("{:.0f} deg", v); });
    fov.addChangeListener([this](f32 v) {
        t_.fovDeg = v;
        t_.cfg.setNumber("display", "fov", v);
    });
    gfx.add<ui::Label>("Active");
    active_ = &gfx.add<ui::Label>(renderer.activeDescription());
    gfx.add<ui::Label>("DLSS");
    gfx.add<ui::Label>(renderer.dlssAvailable() ? std::format("available, frame gen up to {}x", renderer.frameGenMax() + 1)
                                                 : std::string("not available (FSR / TAA used instead)"));
    // --- simulation
    auto& simTab = tabs.addTab("Simulation");
    simTab.setLayout(std::make_unique<ui::FormLayout>(12, 6));
    simTab.add<ui::Label>("Time factor");
    auto& tf = simTab.add<ui::Slider>(1.0f, 10.0f, float(t_.timeFactor), 1.0f);
    tf.setValueFormatter([](f32 v) { return std::format("x{:.0f}", v); });
    tf.addChangeListener([this](f32 v) { t_.timeFactor = v; });
    auto flag = [&](const char* label, const char* text, bool& value, const char* key) {
        simTab.add<ui::Label>(label);
        simTab.add<ui::CheckBox>(text, value).addItemListener([this, &value, key](bool b) {
            value = b;
            t_.cfg.set("game", key, b ? "1" : "0");
        });
    };
    flag("Profiler", "Ctrl+X", t_.hud.profiler, "showProfiler");
    flag("Statistics", "", t_.hud.stats, "showStats");
    flag("Key help", "", t_.hud.help, "showHelp");
    // --- controls
    auto& ctl = tabs.addTab("Controls");
    ctl.setLayout(std::make_unique<ui::FormLayout>(12, 6));
    ctl.add<ui::Label>("Key file");
    ctl.add<ui::Label>(t_.controlsFile.empty() ? std::string("openBVE defaults") : asciiOnly(t_.controlsFile.filename().string()));
    ctl.add<ui::Label>("Mouse");
    auto& ms = ctl.add<ui::Slider>(0.5f, 10.0f, float(t_.mouseSensitivity * 1000.0), 0.5f);
    ms.setValueFormatter([](f32 v) { return std::format("{:.1f}", v); });
    ms.addChangeListener([this](f32 v) {
        t_.mouseSensitivity = v * 0.001;
        t_.cfg.setNumber("controls", "mouseSensitivity", t_.mouseSensitivity);
    });
    ctl.add<ui::Label>("");
    ctl.add<ui::Label>("Keys use the openBVE controls.cfg format");
    // --- buttons
    window_.content().add<ui::Button>("Save settings").addActionListener([this] {
        if (!t_.configFile.empty() && t_.cfg.save(t_.configFile)) t_.hud.message = "Settings saved";
    });
    window_.content().add<ui::Button>("Resume").addActionListener([this] { window_.close(); });
    window_.content().add<ui::Button>("Quit").addActionListener([this] { t_.window.requestClose(); });
    window_.close();
}

void SettingsWindow::toggle(f32 w, f32 h) {
    if (window_.visible()) return window_.close();
    window_.setVisible(true);
    window_.centre(w, h);
}

void SettingsWindow::place(f32 w, f32 h, bool open) {
    window_.pack();
    window_.centre(w, h);
    if (open) window_.setVisible(true), window_.centre(w, h);
}

void SettingsWindow::refresh() {
    if (active_ && active_->text() != t_.renderer.activeDescription()) active_->setText(t_.renderer.activeDescription());
}

} // namespace ots
