#include "phx/gpu/MemoryLedger.hpp"
#include "phx/profile/Profiler.hpp"
#include "phx/memory/Heap.h"
#include "game/Game.hpp"
#include "game/LoadingScreen.hpp"

#include "audio/SoundManager.hpp"
#include "game/Gamepad.hpp"
#include "cab/Cab.hpp"
#include "game/Autopilot.hpp"
#include "game/Camera.hpp"
#include "game/ControlDesk.hpp"
#include "game/DispatcherConsole.hpp"
#include "game/WorldBoard.hpp"
#include "ctc/CTCWeb.hpp"
#include "util/Platform.hpp"
#include "world/WorldSave.hpp"
#include "game/FrameBenchmark.hpp"
#include "phx/kernel/ThreadManager.hpp"
#include "game/ApproachAnnouncer.hpp"
#include "game/PlatformDoors.hpp"
#include "route/ExternalAssets.hpp"
#include "game/RuntimeServices.hpp"
#include "phx/abi/Diagnostics.h"
#include "phx/host/Host.hpp"
#include "game/Player.hpp"
#include "game/RadioLink.hpp"
#include "game/SettingsWindow.hpp"
#include "game/Setup.hpp"
#include "game/TaskThread.hpp"
#include "util/IOThread.hpp"
#include "game/TestHooks.hpp"
#include "net/Session.hpp"
#include "phx/core/Log.hpp"
#include "phx/platform/UIInput.hpp"
#include "phx/platform/Window.hpp"
#include "phx/ui/Compositor.hpp"
#include "phx/platform/UIHost.hpp"
#include "phx/ui/UI.hpp"
#include "render/HUD.hpp"
#include "render/ProfilerPanel.hpp"
#include "render/Renderer.hpp"
#include "route/NativeRoute.hpp"
#include "route/WorldRoute.hpp"
#include "util/Paths.hpp"
#include "util/Platform.hpp"
#include "util/JSON.hpp"
#include "world/WorldRun.hpp"
#include "world/WorldSession.hpp"
#include "rail/PathFinder.hpp"
#include "sim/World.hpp"
#include "util/Text.hpp"
#include "util/ThreadPool.hpp"

#include <GLFW/glfw3.h>

#include <array>
#include <chrono>
#include <format>
#include <fstream>
#include <mutex>
#include <atomic>
#include <set>
#include <thread>

namespace ots {
namespace {

namespace ui = phx::ui;

class ProfilerView final : public ui::Component {
public:
    explicit ProfilerView(ProfilerPanel& panel) : panel_(panel) {}
    void onMousePress(ui::MouseButton button, f32 x, f32 y) override {
        if (button == ui::MouseButton::Left) panel_.click(x, y, bounds()), repaint();
    }
protected:
    void paint(ui::Painter& painter) override { panel_.draw(painter, bounds()); }
private:
    ProfilerPanel& panel_;
};

// The system monitor's lines in a window of its own (moved, resized, closed like any other).
class MonitorView final : public ui::Component {
public:
    explicit MonitorView(const std::vector<std::string>& lines) : lines_(lines) {}
protected:
    void paint(ui::Painter& p) override {
        const ui::Rect b = bounds();
        p.pushClip(b);
        const f32 lh = p.lineHeight() + 6.0f;
        f32 y = b.y + 6.0f;
        for (const std::string& l : lines_) p.drawText(b.x + 10.0f, y, l, ui::rgba(170, 178, 190)), y += lh;
        p.popClip();
    }
private:
    const std::vector<std::string>& lines_;
};

// The route and the train a run is built on (their addresses must stay put: the simulation and
// the renderer keep references).
struct Content {
    LoadedRoute route;
    TrainDef train;
    std::filesystem::path trainFolder;
    std::unique_ptr<world::WorldRun> world; // the world runtime (--world-start, or a world file without "drive")
};

// A compiled world run directly: its railway, the player's start, an empty route for the parts of
// the game that still go by one (nothing to draw or judge on it).
Expected<std::unique_ptr<Content>> loadWorldContent(const LaunchOptions& opt, const Config& cfg, ObjectLibrary& lib) {
    const auto parsed = JSON::parseFile(opt.route);
    if (!parsed) return Unexpected(parsed.error());
    std::string start = opt.worldStart;
    if (start.empty()) start = (*parsed)["start"].string();
    if (start.empty()) return Unexpected(std::format("{}: no start (--world-start <facility address or edge position>, or \"start\" in the world file)", opt.route.string()));
    auto world = world::openWorld(opt.route, start, lib, userCacheDir() / "world");
    if (!world) return Unexpected(world.error());
    LoadedRoute route;
    route.route = world::emptyRoute(**world, opt.route);
    Route& r = route.route;
    if ((*parsed)["utcOffset"].isNumber()) r.utcOffset = parsed->num("utcOffset", 0.0);
    else if ((*parsed)["drive"]["utcOffset"].isNumber()) r.utcOffset = (*parsed)["drive"].num("utcOffset", 0.0);
    // the clock at the start (as the drive's): the timetabled AI trains are placed for it; --time wins
    if (const std::string t = parsed->str("startTime", (*parsed)["drive"].str("startTime")); !t.empty()) r.startTime = parseClock(t);
    // the terrain around it (<world>.terrain.json); the geoid's height there, if the file gives it
    const double geoid = (*parsed)["geoidHeight"].isNumber() ? parsed->num("geoidHeight", 0.0)
                         : (*parsed)["drive"]["geoidHeight"].isNumber() ? (*parsed)["drive"].num("geoidHeight", 0.0)
                                                                         : std::numeric_limits<double>::quiet_NaN();
    addWorldTerrain(**world, lib, cfg, opt, geoid);
    std::filesystem::path folder = opt.train;
    if (folder.empty()) {
        const std::string t = parsed->str("train", (*parsed)["drive"].str("train"));
        if (!t.empty()) folder = resolvePath(opt.route.parent_path(), t);
    }
    if (folder.empty()) return Unexpected("Train folder not given (--train <folder>, or \"train\" in the world file)");
    auto train = loadTrain(folder, lib);
    if (!train) return Unexpected(train.error());
    return std::unique_ptr<Content>(new Content{std::move(route), std::move(*train), folder, std::move(*world)});
}

Expected<std::unique_ptr<Content>> loadContent(const LaunchOptions& opt, const Config& cfg, ObjectLibrary& lib, ThreadPool& pool) {
    if (isWorldFile(opt.route)) {
        const auto parsed = JSON::parseFile(opt.route);
        if (!opt.worldStart.empty() || (parsed && !(*parsed)["drive"].isObject())) {
            log::info("Loading world {} (world runtime)", opt.route.string());
            return loadWorldContent(opt, cfg, lib);
        }
    }
    log::info("Loading route {}", opt.route.string());
    auto route = loadAnyRoute(opt.route, lib, RouteLoadOptions{.builtinTrack = cfg.getBool("render", "builtinTrack", false), .locale = opt.lang});
    if (!route) return Unexpected(route.error());
    const RouteLoadStats& rs = route->stats;
    log::info("Route: {:.1f} km, {} placements, {} objects, {} stations ({:.2f} s)", route->route.endPosition() / 1000.0, rs.placements, lib.size(),
              route->route.stations.size(), rs.parseSeconds);
    std::filesystem::path folder = opt.train;
    if (folder.empty()) folder = findTrainFolder(route->route.file, route->route.trainFolderHint, route->route.trainFolder);
    if (folder.empty()) return Unexpected(std::format("Train folder '{}' not found (use --train <folder>)", route->route.trainFolder));
    auto train = loadTrain(folder, lib);
    if (!train) return Unexpected(train.error());
    for (const auto& w : train->warnings) log::warn("{}", w);
    log::info("Train {}: {} cars, {:.0f} m, {:.0f} t, cab: {}", train->name, train->cars.size(), train->length(), train->totalMass() / 1000.0,
              train->cab != kNoObject ? "3D (panel.animated)" : (train->hasPanel2D ? "2D panel (not rendered yet)" : "none"));
    auto content = std::unique_ptr<Content>(new Content{std::move(*route), std::move(*train), folder});
    // the terrain once the route has its final address: tunnel linings and tiles are built later
    // on the loader threads from a reference to it
    addTerrain(content->route.route, lib, cfg, opt, &pool);
    return content;
}

// The world runtime draws the Earth as it is (true 3D positions): no curvature drop in the shaders.
RenderSettings worldSettings(RenderSettings r, bool world) {
    if (world) r.earthCurvature = false;
    return r;
}

// The UI on a thread of its own ([ui] thread = 1; OTS_UI_THREAD=1 / 0 wins): optional, for A/B.
bool uiThreaded(const Config& cfg) {
    if (const char* e = std::getenv("OTS_UI_THREAD")) return *e == '1';
    return cfg.getBool("ui", "thread", false);
}

ui::Theme themeFrom(const Config& cfg) {
    ui::Theme t;
    t.textScale = float(cfg.getNumber("display", "uiScale", 2.0));
    return t;
}

// The modifiers held right now (KeyBinding::modifiers: 1 Shift, 2 Ctrl, 4 Alt).
int heldModifiers(const phx::Window& window) {
    const bool shift = window.keyDown(GLFW_KEY_LEFT_SHIFT) || window.keyDown(GLFW_KEY_RIGHT_SHIFT);
    const bool ctrl = window.keyDown(GLFW_KEY_LEFT_CONTROL) || window.keyDown(GLFW_KEY_RIGHT_CONTROL);
    const bool alt = window.keyDown(GLFW_KEY_LEFT_ALT) || window.keyDown(GLFW_KEY_RIGHT_ALT);
    return (shift ? 1 : 0) | (ctrl ? 2 : 0) | (alt ? 4 : 0);
}

// The keys of a binding held right now, with its modifiers (`mods`: heldModifiers).
bool held(const Controls& controls, const phx::Window& window, Command c, int mods) {
    for (const KeyBinding& b : controls.bindings())
        if (b.command == c && b.glfwKey >= 0 && b.modifiers == mods && window.keyDown(b.glfwKey)) return true;
    return false;
}

// A run: everything it is made of, in the order it is built (and torn down in reverse).
class Game {
public:
    Game(const LaunchOptions& opt, Config& cfg, Content& content, ObjectLibrary& lib, ThreadPool& pool);
    // Why the run could not be set up (empty: it can run).
    [[nodiscard]] const std::string& error() const { return error_; }
    int run();

private:
    void loadInitial();
    void frame(long n);
    void events(InputFrame& in, Extent2D fb);
    void command(Command c, int key);
    void continuous(InputFrame& in, double dt);
    void simulate(double dt);
    void kickSimulation(double dt);
    CameraState camera(double dt);
    void hud(const CameraState& cam, Extent2D fb, double dt);
    // World mode saves (docs/world-compile.md "저장"): <user data>/saves/<world>.save.json.
    [[nodiscard]] std::filesystem::path savePath() const { return userDataDir() / "saves" / (opt_.route.stem().stem().string() + ".save.json"); }
    std::string saveWorld() {
        if (!world_) return "저장은 세계 모드에서만 됩니다";
        const std::filesystem::path f = savePath();
        // (captured here, written by the I/O thread: the frame does not wait on the disk)
        ioThread().post(nullptr, JobPriority::Critical, [f, text = rail::writeSave(world::captureSave(*world_, sim_))] {
            if (writeFileAtomic(f, text)) log::info("Saved {}", f.string());
            else log::error("Save failed: {}", f.string());
        });
        return std::format("저장함: {}", f.filename().string());
    }
    std::string loadWorldSave(const std::filesystem::path& f) {
        if (!world_) return "불러오기는 세계 모드에서만 됩니다";
        ioThread().flush(); // (a save just made may still be on its way to the disk)
        const auto read = readBinaryFile(f);
        if (!read) return std::format("저장 없음: {}", f.string());
        const std::string& text = *read;
        auto save = rail::readSave(text);
        if (!save) return std::format("불러오기 실패: {}", save.error());
        auto done = world::applySave(*world_, *worldSession_, sim_, *save);
        if (!done) {
            log::warn("Load {}: {}", f.string(), done.error());
            return std::format("불러오기 거부: {}", done.error());
        }
        return *done;
    }
    // The state other modules see through the runtime services (game/RuntimeServices).
    void publishSnapshot(long n) {
        runtime::Snapshot snap;
        const RenderStats& rs = renderer_.stats();
        PhxFrameStats& g = snap.graphics;
        g.frame = u64(n), g.cpuMs = rs.cpuMs, g.frameMs = hudOpt_.fps > 0.0f ? 1000.0 / hudOpt_.fps : 0.0;
        for (const f32 v : rs.gpuMs) g.gpuMs += v;
        g.drawCalls = rs.drawCalls, g.instances = rs.instances, g.width = renderer_.extent().width, g.height = renderer_.extent().height;
        g.vramBytes = rs.vramUsage, g.textureBytes = rs.textureBytes, g.geometryBytes = rs.vertexBytes + rs.indexBytes;
        g.texturesPending = u32(rs.texturesPending), g.meshesPending = u32(rs.meshesPending);
        snap.audio = sound_.status().empty() ? "no sound" : sound_.status();
        snap.network = session_ ? std::format("session, {} players", session_->roster.size()) : "offline";
        snap.players = session_ ? u32(session_->roster.size()) : 0;
        auto train = [](u32 id, const TrainSim& t, const std::string& name) {
            PhxTrainState s{};
            s.id = id, s.cars = u32(t.cars.size()), s.front = t.front, s.speed = t.speed, s.acceleration = t.acceleration;
            s.power = t.powerNotch, s.brake = t.brakeNotch;
            std::snprintf(s.name, sizeof s.name, "%s", name.c_str());
            return s;
        };
        snap.trains.push_back(train(0, *sim_.train, sim_.playerName.empty() ? "player" : sim_.playerName));
        for (std::size_t i = 0; i < sim_.traffic.size(); ++i)
            if (sim_.traffic[i].active()) snap.trains.push_back(train(u32(i + 1), sim_.traffic[i].train(), sim_.traffic[i].name()));
        snap.tick = sim_.tick;
        if (n % 30 == 0 || lastHash_ == 0) lastHash_ = sim_.stateHash(); // (not every frame: it walks the whole state)
        snap.stateHash = lastHash_;
        runtime::publish(std::move(snap));
    }
    // Counters in the kernel's registry (phxctl counters): frames and simulation steps.
    void countFrame() {
        if (const PhxKernelApi* k = phx::host::kernel(); k && k->diagnostics) {
            if (!framesCounter_) framesCounter_ = k->diagnostics->registerCounter(phxStr("opentrainsim.frames"), PHX_COUNTER, {});
            if (!ticksCounter_) ticksCounter_ = k->diagnostics->registerCounter(phxStr("opentrainsim.simulationTick"), PHX_GAUGE, {});
            k->diagnostics->add(framesCounter_, 1);
            k->diagnostics->set(ticksCounter_, i64(sim_.tick));
        }
    }
    // The runtime monitor panel: the kernel's diagnostics snapshot (what phxctl reads), twice a second.
    void updateMonitor(double dt) {
        const PhxKernelApi* k = phx::host::kernel();
        if (!monitor_ || !k || !k->diagnostics) return;
        if ((monitorAge_ += dt) < 0.5) return;
        monitorAge_ = 0.0;
        uint64_t n = 0;
        std::string text(256 * 1024, '\0');
        if (k->diagnostics->snapshotJson(text.data(), text.size(), &n) == PHX_E_BUFFER_TOO_SMALL) {
            text.resize(std::size_t(n) + 1);
            k->diagnostics->snapshotJson(text.data(), text.size(), &n);
        }
        text.resize(std::size_t(n));
        const auto j = JSON::parse(text);
        if (!j) return;
        std::vector<std::string>& r = hudOpt_.runtime;
        r.clear();
        const JSON& rt = (*j)["runtime"];
        r.push_back(std::format("PHX runtime  pid {}  up {:.0f} s  kernel ABI {}  port {}", rt.num("pid", 0), rt.num("uptime", 0), rt.str("kernelAbi"), rt.num("diagnosticsPort", 0)));
        std::string mods;
        for (const JSON& m : (*j)["modules"].items()) mods += std::format("{}{} ({})", mods.empty() ? "" : ", ", m.str("name"), m.str("state"));
        r.push_back("modules: " + mods);
        std::array<int, phx::jobs::kThreadRoles> roles{};
        for (const JSON& t : (*j)["threads"].items())
            for (u32 i = 0; i < roles.size(); ++i) roles[i] += t.str("role") == phx::jobs::threadRoleName(i);
        std::string counts;
        for (u32 i = 1; i < roles.size(); ++i)
            if (roles[i]) counts += std::format("{}{} {}", counts.empty() ? "" : ", ", phx::jobs::threadRoleName(i), roles[i]);
        r.push_back(std::format("threads {}: {}{}", (*j)["threads"].size(), counts, (*j)["oversubscribed"].boolean() ? "  (oversubscribed)" : ""));
        const JSON& sc = (*j)["scheduler"];
        std::string q;
        double executed = 0;
        for (const JSON& l : sc["levels"].items()) q += std::format(" {:.0f}", l.num("queued", 0)), executed += l.num("executed", 0);
        r.push_back(std::format("scheduler: running {:.0f}/{:.0f}, queued{}, done {:.0f}, deferred {:.0f}/{:.0f}", sc.num("running", 0), sc.num("workers", 0), q, executed,
                                sc.num("deferredByReservation", 0), sc.num("deferredByBudget", 0)));
        std::string objs;
        auto addObjects = [&](const JSON& list) {
            for (const JSON& t : list.items())
                if (t.num("created", 0) > 0) objs += std::format("{}{} {:.0f}{}", objs.empty() ? "" : ", ", t.str("name"), t.num("live", 0), t.num("staleAccesses", 0) > 0 ? std::format(" ({:.0f} stale)", t.num("staleAccesses", 0)) : "");
        };
        addObjects((*j)["objects"]);
        for (const auto& [name, sec] : (*j)["sections"].members()) addObjects(sec["objects"]);
        r.push_back("objects: " + objs);
        r.push_back(std::format("services {}  ipc ports {}  counters {}", (*j)["services"].size(), (*j)["ipc"].size(), (*j)["counters"].size()));
        ui_.run([this, lines = r](ui::UI& u) { // (on demand: only when the lines were made again)
            monitorLinesUi_ = lines;
            u.invalidateWindow(monitorWindow_);
        });
    }
    bool publishSnapshots_ = !(std::getenv("OTS_SNAPSHOT") && std::string_view(std::getenv("OTS_SNAPSHOT")) == "off"); // (off: ablation)
    bool monitor_ = false;
    // "fly:<side>,<height>,track": the spectator stands still and the camera follows the nearest AI
    // train, zooming in while it is far (openBVE's F3 track camera)
    bool trackCam_ = false, trackAimKnown_ = false;
    glm::dvec3 trackAim_{0.0};
    ProfilerPanel profilerPanel_; // the PHX profiler panel (docs/engine-kernel.md "프로파일러")
    double monitorAge_ = 0.0;
    u64 lastHash_ = 0;
    PhxCounterId framesCounter_ = 0, ticksCounter_ = 0;

    void say(std::string message) {
        if (!message.empty()) hudOpt_.message = std::move(message);
    }

    std::string error_;
    const LaunchOptions& opt_;
    Config& cfg_;
    Route& route_;
    const TrainDef& train_;
    std::filesystem::path controlsFile_;
    Controls controls_;
    Gamepad pad_;
    bool padOn_ = true;
    phx::Window window_;
    RenderSettings rset_;
    Renderer renderer_;
    TrainFleet fleet_; // outlives the simulation (TrainSim keeps a reference to its train type)
    Simulation sim_;
    std::unique_ptr<net::SessionClient> session_;
    std::unique_ptr<RadioLink> radio_;
    std::unique_ptr<Cab> cab_;
    SoundManager sound_;
    PlatformDoors platformDoors_; // screen doors beside the player's train (their opening, their sounds)
    // world turnouts: each switch's throw as drawn (0 its state 0 … 1 its state 1), following its
    // state at the point machine's pace (Simulation::kSwitchThrowSeconds)
    std::vector<f32> worldThrow_;
    ApproachAnnouncer announcer_;  // AI trains announced on the platform the listener stands on
    std::unique_ptr<ControlDesk> desk_;
    ui::Theme theme_;
    // the Window Manager and the DWM (docs/engine-kernel.md "창 시스템과 DWM", "UI 스레드"): inline on
    // this thread, or on the UI thread ([ui] thread, OTS_UI_THREAD)
    phx::UIHost ui_;
    // (the UI's: touched where the UI runs) what the HUD and the monitor windows paint
    std::shared_ptr<const HudModel> hudModelUi_;
    std::vector<std::string> monitorLinesUi_;
    // (game thread) when the HUD model and the profiler panel were last handed over
    double hudAge_ = 1.0, panelAge_ = 1.0;
    bool panelShown_ = false, monitorShown_ = false;
    u64 uiFrameTaken_ = 0; // the UI snapshot whose atlas rows the renderer has
    ui::Composition noComposition_; // (before the UI thread published anything)
    HWindow nativeWindow_{}, hudWindow_{}, profilerWindow_{}, monitorWindow_{};
    HUDOptions hudOpt_;
    u64 loadingFrames_ = 0;
    std::unique_ptr<SettingsWindow> settings_;
    std::unique_ptr<DispatcherConsole> console_;
    CameraRig rig_;
    std::unique_ptr<Player> player_;
    Autopilot autopilot_;
    FrameBenchmark bench_;
    TestHooks hooks_;
    double mouseSens_;

    // per frame
    std::array<bool, GLFW_KEY_LAST + 1> held_{};
    std::vector<std::vector<int>> securityHeld_ = std::vector<std::vector<int>>(GLFW_KEY_LAST + 1); // per key: plugin VirtualKeys pressed
    std::vector<Command> cmds_;
    double cursorX_ = -1.0, cursorY_ = -1.0; // framebuffer pixels
    CameraState lastCam_;                     // last frame's camera (mouse rays)
    bool haveCam_ = false, uiMouse_ = false, windowsPlaced_ = false;
    std::chrono::steady_clock::time_point last_ = std::chrono::steady_clock::now();
    double simAccumulator_ = 0.0; // fixed-step remainder (s)
    double fpsTime_ = 0.0, messageTimer_ = 0.0;
    int fpsFrames_ = 0;
    std::string lastMessage_;
    world::WorldRun* world_ = nullptr; // the world runtime (null: a route)
    std::unique_ptr<world::WorldSession> worldSession_;
    std::unique_ptr<WorldBoard> board_; // the world's CTC panel
    std::unique_ptr<TraceWriter> trace_; // --trace: the frames' stages and GPU passes
    std::unique_ptr<CTCWeb> ctcWeb_;    // the CTC in a browser ([ctc] webPort, --ctc-web)
    std::vector<ui::Vertex> hudVertices_; // the loading screen's
    double refreshAge_ = 1.0;             // seconds since the settings window was refreshed (30 Hz)
    int lastSteps_ = 0;                   // steps the simulation thread ran for this frame
    // (last: joined before anything they touch is torn down)
    TaskThread simThread_{phx::jobs::ThreadRole::Physics, "simulation"}; // the simulation's steps
    TaskThread renderThread_{phx::jobs::ThreadRole::Render, "render"};   // the renderer's record, submit, present
};

Game::Game(const LaunchOptions& opt, Config& cfg, Content& content, ObjectLibrary& lib, ThreadPool& pool)
    : opt_(opt), cfg_(cfg), route_(content.route.route), train_(content.train),
      controls_(loadControls(cfg, content.trainFolder, opt.route, controlsFile_)),
      window_(u32(cfg.getInt("display", "width", 1600)), u32(cfg.getInt("display", "height", 900)), "openTrainSim"),
      rset_(worldSettings(withRoutePlace(renderSettingsFrom(cfg), content.route.route), content.world != nullptr)),
      renderer_(window_, rset_, lib, pool), fleet_(lib, renderer_, content.train, content.trainFolder), sim_(route_, train_), theme_(themeFrom(cfg)), ui_(theme_, uiThreaded(cfg)),
      bench_(opt.maxFrames), hooks_(opt), mouseSens_(cfg.getNumber("controls", "mouseSensitivity", 0.003)) {
    window_.setTitle(std::format("openTrainSim — {} / {}", opt.route.filename().string(), train_.name));
    if (opt.fullscreen || cfg.getBool("display", "fullscreen", false)) window_.setFullscreen(true);
    else if (opt.maximized || cfg.getBool("display", "maximized", false)) window_.maximize();
    renderer_.pinTrain(train_);
    if (std::getenv("OTS_NO_HUD")) hudOpt_.visible = false; // screenshots to compare (tools/visual-regression.sh)
    if (std::getenv("OTS_MONITOR")) monitor_ = true, monitorAge_ = 1e9; // the runtime monitor from the start
    if (std::getenv("OTS_PROFILER_PANEL")) profilerPanel_.setOpen(true);
    padOn_ = cfg.getBool("input", "gamepadEnabled", true);
    { // the gamepad's mapping: [input] gamepad = <file>, else <user data>/gamepad.json, else built in
        std::filesystem::path f = cfg.get("input", "gamepad");
        if (f.empty() && std::filesystem::exists(userDataDir() / "gamepad.json")) f = userDataDir() / "gamepad.json";
        if (!f.empty())
            if (const std::string err = pad_.loadMapping(f); !err.empty()) log::warn("Gamepad mapping {}: {}", f.string(), err);
    }
    if (!opt.trace.empty()) {
        trace_ = std::make_unique<TraceWriter>(opt.trace);
        renderer_.profiler().setTrace(trace_.get());
        log::info("Trace: {} (written at the end; chrome://tracing, ui.perfetto.dev)", opt.trace.string());
    }
    if (!opt.weather.empty()) {
        Weather w;
        if (Weather::preset(opt.weather, w)) renderer_.setWeather(w);
        else log::warn("--weather {}: clear, cloudy, overcast, rain, storm, snow or fog", opt.weather);
    }

    // the simulation, its AI trains and the train protection
    addTraffic(sim_, fleet_, cfg, opt);
    if (opt.startTime) route_.startTime = opt.startTime; // before start(): AI trains are placed for this time
    if (content.world) { // the world runtime: the player's train on the compiled railway, its scene and signals
        world_ = content.world.get();
        world::WorldSignals* signals = world_->signals.get();
        // each signal's routes in the compiled order: a route object (진로표시기) bound to it reads
        // the set one's number
        auto routesFrom = std::make_shared<std::vector<std::vector<u32>>>(world_->snapshot->signals.size());
        for (u32 r = 0; r < world_->snapshot->routes.size(); ++r) (*routesFrom)[world_->snapshot->routes[r].entry].push_back(r);
        const rail::Interlocking* il = world_->interlocking.get();
        renderer_.setWorldScene(
            world_->scene.get(), [signals](u32 i) { return signals->extinguished(i) ? -1 : signals->aspect(i); } /* (−1: extinguished) */, [this](u32 i) { return platformDoors_.opening(i); },
            [routesFrom, il](u32 i) {
                if (i >= routesFrom->size()) return 0;
                const std::vector<u32>& rs = (*routesFrom)[i];
                for (std::size_t k = 0; k < rs.size(); ++k)
                    if (il->isSet(rs[k])) return int(k + 1);
                return 0;
            },
            // train information boards: the AI trains stopping at the platform next (WorldSession::board)
            [this](u32 platform) {
                BoardContent content;
                auto& rows = content.rows;
                if (worldSession_) {
                    const auto got = worldSession_->board(platform, sim_);
                    for (const world::WorldSession::BoardRow& r : got) rows.emplace_back(r.dest, r.kind, r.where, r.state, r.place);
                    const auto msg = worldSession_->boardMessage(platform, sim_, got);
                    content.mode = msg.mode, content.modeDest = msg.dest, content.modeKind = msg.kind, content.modeNext = msg.next;
                }
                // OTS_BOARD_TRACE: what each board shows, every 30 s of game time
                if (static const bool trace = std::getenv("OTS_BOARD_TRACE") != nullptr; trace) {
                    static std::map<u32, double> last;
                    if (auto& t = last[platform]; sim_.time - t >= 30.0 || t == 0.0) {
                        t = sim_.time;
                        std::string line;
                        static constexpr const char* kWhat[] = {"", "도착", "출발", "접근"};
                        for (const auto& [d, k, w, st, pl] : rows)
                            line += std::format(" | {}{} {} {}", d, k == 2 ? " 급행" : " 행", w == 1 ? std::string("당역") : w == 2 ? std::string("전역") : w == 3 ? std::string("전전역") : std::format("{}전역", w - 1),
                                                std::format("{}({}) {}", "", pl, kWhat[std::clamp(st, 0, 3)]));
                        if (content.mode) line += std::format(" || message {} {}{} next {}", content.mode, content.modeDest, content.modeKind == 2 ? " 급행" : "", content.modeNext);
                        log::info("board {} {}:{}", platform, world_->snapshot->platforms[platform].id.str(), line.empty() ? " (no train)" : line);
                    }
                }
                return content;
            },
            [this](u32 sw) { return sw < worldThrow_.size() ? double(worldThrow_[sw]) : 0.0; });
        worldThrow_.clear();
        for (const u8 st : world_->track->switches) worldThrow_.push_back(f32(std::min<u8>(st, 1)));
        worldSession_ = std::make_unique<world::WorldSession>(*world_);
        if (!opt.service.empty()) worldSession_->driveService(opt.service);
        worldSession_->attach(sim_);
        if (!worldSession_->serviceError().empty()) {
            error_ = worldSession_->serviceError();
            return;
        }
        // 운행 모드: the clock two minutes before the service leaves its first stop (--time wins)
        if (const world::WorldService* svc = worldSession_->service(); svc && svc->departure() && !opt.startTime) route_.startTime = *svc->departure() - 120.0;
        board_ = std::make_unique<WorldBoard>(ui_, sim_, *world_, [this](std::string m) { say(std::move(m)); });
    }
    if (!opt.service.empty() && !world_) {
        error_ = "--service: 운행 모드는 세계 모드에서만 됩니다 (세계 파일과 --world-start, 또는 \"start\"가 있는 세계 파일)";
        return;
    }
    sim_.start(opt.station);
    if (world_ && !opt.load.empty()) say(loadWorldSave(opt.load)); // continue a saved game
    hooks_.afterStart(sim_);
    setupTrainProtection(sim_, cfg, opt, content.trainFolder);
    sim_.timeFactor = opt.timeFactor > 0 ? opt.timeFactor : cfg.getNumber("game", "timeFactor", 1.0);

    // the world around it
    if (auto s = connectSession(opt, fleet_)) {
        session_ = std::move(*s);
    } else {
        error_ = s.error();
        return;
    }
    radio_ = RadioLink::create(route_, sim_, cfg, session_.get());
    if (radio_ && !radio_->trainNumber().empty()) sim_.playerName = radio_->trainNumber() + "열차"; // the CTC's name for it
    cab_ = loadCab(lib, sim_, renderer_, cfg, opt, content.trainFolder);
    sound_.start({.enabled = cfg.getBool("sound", "enabled", true) && (opt.maxFrames == 0 || std::getenv("OTS_SOUND")),
                  .voices = cfg.getInt("sound", "voices", 64),
                  .volume = cfg.getNumber("sound", "volume", 1.0),
                  .vvvf = !opt.vvvf.empty() ? opt.vvvf : std::filesystem::path(cfg.get("sound", "vvvf")),
                  .doppler = cfg.getNumber("sound", "doppler", 1.0),
                  .cabMuffle = cfg.getNumber("sound", "cabMuffle", 0.3),
                  .reverb = cfg.getBool("sound", "reverb", true),
                  .rail = {.enabled = cfg.getBool("sound", "railSynthesis", true),
                           .jointSpacing = cfg.getNumber("sound", "railJoints", 25.0),
                           .volume = cfg.getNumber("sound", "railVolume", 1.0)},
                  .ambience = cfg.getBool("sound", "ambience", true),
                  .ambienceVolume = cfg.getNumber("sound", "ambienceVolume", 1.0)},
                 sim_, &lib);
    loadFonts(cfg); // before the control centre: its labels are drawn with these faces
    // the control centre is laid out along a route (the world runtime has none to lay it along yet)
    if (!content.world) desk_ = ControlDesk::create(route_, lib, renderer_, cfg, opt.route);

    // UI
    hudOpt_.stats = cfg.getBool("game", "showStats", false);
    hudOpt_.profiler = cfg.getBool("game", "showProfiler", true);
    hudOpt_.frames = &renderer_.profiler();
    hudOpt_.help = cfg.getBool("game", "showHelp", true);
    rig_.fovDeg = cfg.getNumber("display", "fov", 55.0);
    // the Window System: the DWM first (it registers every window made from now on), then the
    // game's own layers — the HUD (GameUI) and the profiler panel (Overlay)
    ui::UI& gui = ui_.ui(); // (made here, before the UI thread starts)
    { // the host's operating-system window (made by the OSAL): the Base layer, where the renderer draws the scene
        gui.setNativeBackend({[this](HWindow, const ui::WindowDesc&) { return ui_.ui().windowValid(nativeWindow_) ? PHX_E_BUSY : PHX_OK; }, // (one: the game's)
                              [](HWindow) {}, // (the OSAL window lives as long as the game)
                              // (the OS window is the Supervisor's: a title set where the UI runs is handed over)
                              [this](HWindow, const std::string& title) { ui_.toSupervisor([this, title] { window_.setTitle(title); }); }});
        ui::WindowDesc d;
        d.role = ui::WindowRole::Native;
        d.title = "openTrainSim";
        d.flags = ui::WindowFlags::Visible | ui::WindowFlags::NoInput | ui::WindowFlags::FillScreen;
        nativeWindow_ = gui.createWindow(d);
    }
    {
        ui::WindowDesc d;
        d.role = ui::WindowRole::Overlay;
        d.flags = ui::WindowFlags::Visible | ui::WindowFlags::NoInput | ui::WindowFlags::FillScreen;
        d.title = "HUD";
        d.layer = ui::LayerType::GameUI;
        d.updateInterval = 1.0 / 30.0;
        d.paint = [this](std::vector<ui::Vertex>& out, const ui::Rect& b) { // (the model the game thread made)
            if (hudModelUi_) paintHud(out, *hudModelUi_, b.w, b.h, theme_);
        };
        hudWindow_ = gui.createWindow(d);
    }
    { // the runtime monitor: a window like the others, drawn again only when its lines change (2 Hz)
        ui::WindowDesc d;
        d.title = "System Monitor";
        d.x = 40; d.y = 380; d.width = 760; d.height = 300;
        d.flags = ui::WindowFlags::Closable | ui::WindowFlags::Movable | ui::WindowFlags::Resizable;
        monitorWindow_ = gui.createWindow(d);
        auto* window = gui.widgetWindow(monitorWindow_);
        window->content().setLayout(std::make_unique<ui::BorderLayout>());
        window->content().add<MonitorView>(monitorLinesUi_);
    }
    {
        ui::WindowDesc d;
        d.title = "PHX Task Manager";
        d.x = 40; d.y = 40; d.width = 1100; d.height = 650;
        d.flags = ui::WindowFlags::Closable | ui::WindowFlags::Movable | ui::WindowFlags::Resizable;
        d.updateInterval = 1.0 / 30.0;
        profilerWindow_ = gui.createWindow(d);
        auto* window = gui.widgetWindow(profilerWindow_);
        window->content().setLayout(std::make_unique<ui::BorderLayout>());
        window->content().add<ProfilerView>(profilerPanel_);
        window->addCloseListener([this] { profilerPanel_.setOpen(false); });
    }
    settings_ = std::make_unique<SettingsWindow>(
        ui_, SettingsTargets{renderer_, rset_, cfg, opt.configFile, controlsFile_, rig_.fovDeg, mouseSens_, sim_.timeFactor, hudOpt_, window_});
    if (opt.dispatcher && session_) console_ = std::make_unique<DispatcherConsole>(ui_, sim_, *session_);
    if (const char* e = std::getenv("OTS_UI_SURFACES"); e && *e == '1') // every widget window on the DWM's surface path (tests, A/B)
        for (const ui::WindowState* w : gui.stacking())
            if (w->widget) gui.setWindowFlags(w->handle, ui::WindowFlags::Surface);
    if (const int port = opt.ctcWeb.value_or(int(cfg.getNumber("ctc", "webPort", 0.0))); opt.ctcWeb || port > 0)
        ctcWeb_ = CTCWeb::start(cfg.get("ctc", "webBind", "127.0.0.1"), u16(std::clamp(port, 0, 65535)), sim_, world_, session_.get(), [this](std::string m) { say(std::move(m)); });

    // the player: in the cab, on foot beside the train (drivers online, native routes) or in
    // the control room (the dispatcher)
    const bool dispatcher = session_ ? session_->role() == net::Role::Dispatcher : opt.dispatcher;
    player_ = std::make_unique<Player>(sim_, desk_ ? &desk_->centre() : nullptr,
                                       PlayerRules{.walkable = isNativeRoute(opt.route) || isWorldFile(opt.route), .dispatcher = dispatcher, .online = session_ != nullptr});
    const bool walkable = player_->rules().walkable;
    if (opt.camera == "fly" || opt.camera.starts_with("fly:")) {
        // a spectator: the player's train off the railway, the camera flying free from above the
        // train's cab (WASD, the move up / down keys, Shift fast; the AI trains run on).
        // "fly:<side>,<height>": standing that far to the side of the track (m, + right) at that
        // height, looking across at it (a train going by)
        const CameraState c = rig_.pose(sim_, cab_.get(), 0.0);
        double side = 0.0, height = 0.0;
        // "fly:along,<side>,<height>": standing there looking down the track (platform furniture)
        if (opt.camera.starts_with("fly:along,") && std::sscanf(opt.camera.c_str() + 10, "%lf,%lf", &side, &height) == 2) {
            // (OTS_FLY_PITCH: the camera's pitch, radians; e.g. −1.4 looks almost straight down)
            const char* pitch = std::getenv("OTS_FLY_PITCH");
            player_->fly(c.position + c.X * side + glm::dvec3(0.0, height - 1.8, 0.0), std::atan2(c.Z.x, c.Z.z), pitch ? std::atof(pitch) : 0.04);
        } else if (opt.camera.starts_with("fly:") && std::sscanf(opt.camera.c_str() + 4, "%lf,%lf", &side, &height) == 2) {
            const glm::dvec3 look = side > 0.0 ? -c.X : c.X;
            player_->fly(c.position + c.X * side + glm::dvec3(0.0, height - 1.8, 0.0), std::atan2(look.x, look.z), -0.05);
            trackCam_ = opt.camera.ends_with(",track");
        } else {
            player_->fly(c.position + glm::dvec3(0.0, 15.0, 0.0) - c.Z * 30.0, std::atan2(c.Z.x, c.Z.z), -0.25);
        }
        sim_.setPlayerPresent(false);
        say("자유 시점: WASD 이동, 위·아래 이동 키, Shift 빠르게 (내 열차 없음)");
    } else if (rig_.applyLaunchOption(opt.camera) && !opt.camera.empty()) {
        // a train view asked for
    } else if (walkable && (opt.camera == "foot" || (opt.camera.empty() && ((session_ && !opt.dispatcher) || cfg.getBool("player", "startOnFoot", false))))) {
        player_->standBesideTrain(); // drivers walk up to their train and board it (E)
    } else if ((opt.camera == "ctc" || (opt.dispatcher && opt.camera.empty())) && desk_) {
        player_->enterControlRoom();
        hooks_.controlRoomEye(player_->controlRoomBody());
    }
}

void Game::loadInitial() {
    const auto t0 = std::chrono::steady_clock::now();
    std::size_t lastPending = ~std::size_t(0);
    double lastProgress = 0.0;
    for (int i = 0; i < 6000 && !window_.shouldClose(); ++i) {
        window_.pollEvents();
        const auto view = sim_.train->driverPose();
        const double trackPosition = sim_.train->routePosition(sim_.train->front);
        if (i == 0) renderer_.prefetch(route_, trackPosition, view.position);
        const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        // what is in view is enough: Ahead / Far / Idle keep streaming in the background
        if ((!renderer_.streaming(JobPriority::View) && i > 3) || elapsed > 60.0) break;
        // no progress for 5 s (e.g. the geometry heap is full): start with what there is
        const std::size_t pending = renderer_.stats().meshesPending + renderer_.stats().texturesPending;
        // The first statistics are zero until render() runs. Only a new low
        // counts as progress: repeated eviction and reloading can oscillate.
        if (i > 0 && pending < lastPending) lastPending = pending, lastProgress = elapsed;
        if (elapsed - lastProgress > 5.0) {
            log::warn("Loading: no progress for 5 s ({} objects, {} textures pending): starting anyway", renderer_.stats().meshesPending, renderer_.stats().texturesPending);
            break;
        }
        CameraState cam;
        cam.position = view.position, cam.X = view.X, cam.Y = view.Y, cam.Z = view.Z;
        cam.trackPosition = trackPosition;
        const Extent2D e = renderer_.extent();
        hudVertices_.clear();
        {
            using ui::rgba;
            const f32 w = f32(e.width), h = f32(e.height);
            ui::Painter p(hudVertices_, theme_, {0, 0, w, h});
            p.fillRect({0, 0, w, h}, rgba(24, 25, 29));
            const f32 left = 32.0f, right = std::max(left, w - 32.0f);
            p.drawText(left, 28.0f, "openTrainSim", rgba(235, 235, 235));
            p.drawText(left, 58.0f, "Loading resources", rgba(190, 190, 190));
            p.fillRect({left, 94.0f, right - left, 16.0f}, rgba(55, 55, 55));
            // The queue can grow while streaming, so use an activity indicator, not a false percentage.
            const f32 barWidth = std::min(120.0f, (right - left) * 0.25f);
            const f32 travel = std::max(0.0f, right - left - barWidth);
            const f32 phase = f32(std::fmod(elapsed * 0.5, 2.0));
            p.fillRect({left + travel * (phase <= 1.0f ? phase : 2.0f - phase), 94.0f, barWidth, 16.0f}, rgba(120, 180, 70));
            p.drawText(left, 132.0f, std::format("Objects pending: {}   Textures pending: {}", renderer_.stats().meshesPending, renderer_.stats().texturesPending), rgba(220, 220, 220));
            PhxHeapStats heap{};
            phxHeapStats(&heap);
            p.drawText(left, 160.0f, std::format("PHX heap: {:.1f} MiB active   {:.1f} MiB mapped   Tracking: {}", double(heap.active) / 1048576.0,
                                                 double(heap.mapped) / 1048576.0, heap.tracking == 2 ? "full" : heap.tracking == 1 ? "counters" : "off"), rgba(175, 175, 175));
        }
        renderer_.render(sim_, cam, ui::Composition::direct(hudVertices_, ++loadingFrames_), 1.0 / 60.0);
    }
    if (!opt_.video.empty()) renderer_.startVideo(opt_.video, opt_.videoFps);
    renderer_.limitStreaming(true); // from now on new resources spread over frames
    // the UI on its own thread from here (thread mode): the loading screen and the windows were made inline
    ui_.start([] { phx::kernel::ThreadManager::get().registerCurrent(phx::jobs::ThreadRole::UI, "ui"); });
    log::info("Initial streaming done in {:.2f} s ({} objects, {} textures left to the background)",
              std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(), renderer_.stats().meshesPending, renderer_.stats().texturesPending);
}

int Game::run() {
    loadInitial();
    last_ = std::chrono::steady_clock::now();
    // (the runtime may be asked to shut down: phxctl shutdown, another module)
    const PhxKernelApi* kernel = phx::host::kernel();
    for (long n = 0; !window_.shouldClose() && (opt_.maxFrames <= 0 || n < opt_.maxFrames) && !(kernel && kernel->shutdownRequested()); ++n) frame(n);
    simThread_.wait();
    renderThread_.wait();
    renderer_.finishSubmit();
    bench_.report(renderer_);
    ui_.stop(); // (its statistics are read below)
    { // the Window System / DWM over the run
        const phx::UIHostStats u = ui_.stats();
        log::info("UI: {}, {} snapshots, {} wakes, {:.3f} ms UI work per {}, latency (posted → published) mean {:.2f} ms max {:.2f} ms", u.threaded ? "own thread" : "inline",
                  u.publishes, u.wakes, u.buildMs, u.threaded ? "wake" : "frame", u.latencyMs, u.latencyMaxMs);
        const ui::CompositionStats& d = ui_.dwmStats();
        const u64 looked = d.rebuilds + d.cacheHits;
        log::info("DWM: {} windows ({} visible, {} surfaces, {} KiB), {} compositions, {} geometry builds, {} cache hits ({:.0f} %), "
                  "{} deferred, {} vertices, {} draw calls",
                  d.windows, d.visible, d.surfaces, d.surfaceBytes / 1024, d.compositions, d.rebuilds, d.cacheHits,
                  looked ? 100.0 * double(d.cacheHits) / double(looked) : 0.0, d.skipped, d.vertices, d.drawCalls);
    }
    // OTS_PROFILE_REPORT=<file>: the profiler's per-name statistics at exit (needs PHX_PROFILE=counters
    // or trace), one line each "name calls inclusiveNs exclusiveNs maxNs": compares builds stage by stage
    if (const char* f = std::getenv("OTS_PROFILE_REPORT"))
        if (std::FILE* fp = std::fopen(f, "w")) {
            for (const auto& st : phx::profile::stats())
                std::fprintf(fp, "%s %llu %llu %llu %llu\n", st.name.c_str(), (unsigned long long)st.calls, (unsigned long long)st.inclusiveNs,
                             (unsigned long long)st.exclusiveNs, (unsigned long long)st.maxNs);
            std::fclose(fp);
        }
    return 0;
}

// The game thread: input, the simulation's results, the camera, the UI and sound, while the
// render thread records, submits and presents the last frame; then (both threads joined) the
// renderer reads this frame's state, and the render and simulation threads are handed the next
// pieces. Between the kick and renderThread_.wait() nothing here touches the renderer but its
// settings (taken over at prepare()) and read-only queries.
void Game::frame(long n) {
    renderer_.profiler().beginFrame();
    window_.pollEvents();
    // commands other modules posted through the runtime services (phx.ui, phx.audio)
    for (const runtime::Command& c : runtime::drain()) {
        if (c.kind == runtime::Command::Kind::Message) say(c.text);
        else if (c.kind == runtime::Command::Kind::HudVisible) hudOpt_.visible = c.flag;
        else if (c.kind == runtime::Command::Kind::ToggleMute) say(sound_.toggleMute() ? "Sound muted" : "Sound on");
    }
    simThread_.wait(); // the steps kicked last frame (they ran while it was recorded and presented)
    renderer_.profiler().lap(CPUStage::Simulation);
    const auto now = std::chrono::steady_clock::now();
    const double dt = std::clamp(std::chrono::duration<double>(now - last_).count(), 0.0, 0.1);
    last_ = now;
    fpsTime_ += dt, ++fpsFrames_;
    if (fpsTime_ >= 0.5) hudOpt_.fps = f32(fpsFrames_ / fpsTime_), fpsTime_ = 0.0, fpsFrames_ = 0;

    // input
    InputFrame in = window_.drainInput();
    if (opt_.maxFrames > 0) in = {}; // scripted runs (smoke tests) ignore the desktop's input
    const Extent2D fb = renderer_.extent();
    ui_.setScreenSize(f32(fb.width), f32(fb.height));
    ui_.drainSupervisor(); // what the UI's listeners handed over
    if (console_) console_->update(dt);
    if (board_) board_->update(dt);
    if (ctcWeb_) ctcWeb_->poll();
    if (!windowsPlaced_) { // first frame: the fonts are measured by now
        settings_->place(f32(fb.width), f32(fb.height), std::getenv("OTS_OPEN_SETTINGS") != nullptr);
        if (console_) console_->show();
        if (board_ && std::getenv("OTS_OPEN_BOARD")) board_->toggle(); // scripted runs: the world's CTC panel open
        windowsPlaced_ = true;
    }
    if (haveCam_) hooks_.clicks(n, lastCam_, fb, sim_, cab_.get(), player_->place() == Place::ControlRoom ? desk_.get() : nullptr);
    events(in, fb);
    continuous(in, dt);
    if (opt_.autopilot) autopilot_.drive(sim_);
    renderer_.profiler().lap(CPUStage::Input);

    simulate(dt);

    const CameraState cam = camera(dt);
    hud(cam, fb, dt);
    renderer_.profiler().lap(CPUStage::Hud);
    if (cab_) {
        for (const CabSoundRequest& r : cab_->sounds) sound_.playOnCar(r.file, sim_.train->driverCarIndex(), r.position, r.pitch, r.volume);
        cab_->sounds.clear();
    }
    {
        const world::WorldService* svc = worldSession_ ? worldSession_->service() : nullptr;
        platformDoors_.update(sim_, world_, sound_, svc && svc->commuter());
    }
    static const char* heldThrow = std::getenv("OTS_SWITCH_THROW"); // (tests: every throw held there, as for the native routes)
    if (world_ && heldThrow) std::ranges::fill(worldThrow_, std::clamp(f32(std::atof(heldThrow)), 0.0f, 1.0f));
    if (world_ && !heldThrow) // the turnouts' blades and movable noses follow their switches
        for (std::size_t i = 0; i < worldThrow_.size() && i < world_->track->switches.size(); ++i) {
            const f32 target = f32(std::min<u8>(world_->track->switches[i], 1)), step = f32(dt / Simulation::kSwitchThrowSeconds);
            worldThrow_[i] = worldThrow_[i] < target ? std::min(target, worldThrow_[i] + step) : std::max(target, worldThrow_[i] - step);
        }
    // 당역통과 안내방송: an AI train about to run through a station, at that platform: the
    // world's operator's recording (world.json "operator.passingAnnouncement"; none: silent)
    if (worldSession_ && world_)
        for (const world::WorldSession::Passing& p : worldSession_->passings(sim_)) {
            const std::filesystem::path& file = p.direction > 0 ? world_->config.rules.passingUp : world_->config.rules.passingDown;
            if (file.empty() || !fileExists(file)) continue;
            const rail::PlatformDef& pf = world_->snapshot->platforms[p.platform];
            sound_.playAt(file, world_->track->engineAt({pf.edge, 0.5 * (pf.from + pf.to)}) + glm::dvec3(0.0, 4.0, 0.0), 1.0, 60.0);
            log::info("Announce passing at {} ({}): {}", pf.id.str(), p.direction > 0 ? "상행" : "하행", pathString(file.filename()));
        }
    announcer_.update(sim_, sound_, cam.position);
    sound_.setWeather(renderer_.weather().wind, renderer_.weather().rain, renderer_.weather().snow, renderer_.settings().sky.date.month);
    sound_.update(sim_, dt, {cam.position, cam.X, cam.Y, cam.Z, cam.interior});
    renderer_.profiler().lap(CPUStage::Sound);
    if (sound_.available() && opt_.maxFrames > 0 && (n % 300) == 0)
        log::info("{} @{:.0f} m {:.0f} km/h", sound_.status(), sim_.train->front, sim_.train->speed * 3.6);
    // the last frame off the render thread; the renderer reads this frame's state; then the
    // simulation steps and the frame is recorded, submitted and presented on their threads
    renderThread_.wait();
    renderer_.finishSubmit();
    renderer_.profiler().lap(CPUStage::Wait);
    hooks_.beforeFrame(n, renderer_);
    // the UI: its snapshot (thread mode: with the atlas rows the renderer has not had), else the DWM's output
    std::shared_ptr<const phx::UIFrame> uiFrame;
    const ui::Composition* composition = &noComposition_;
    const ui::AtlasRows* atlasRows = nullptr;
    if (ui_.threaded()) {
        if ((uiFrame = ui_.frame())) {
            composition = &uiFrame->composition;
            if (uiFrame->sequence != uiFrameTaken_) atlasRows = &uiFrame->atlas, uiFrameTaken_ = uiFrame->sequence;
        }
    } else {
        composition = &ui_.inlineComposition();
    }
    const bool drawn = renderer_.prepare(sim_, cam, *composition, dt, atlasRows);
    bench_.frameDone(n, renderer_, sim_);
    // (the services' snapshot at 20 Hz: with a timetable's thousand trains, every frame was a
    // thousand train records made for nobody)
    if (publishSnapshots_ && n % 3 == 0) publishSnapshot(n);
    countFrame();
    kickSimulation(dt);
    if (drawn) renderThread_.kick([this] { renderer_.submit(); });
    updateMonitor(dt);
}

// Window events: the UI first, then the mouse on the cab or the control panel, then the keys.
void Game::events(InputFrame& in, Extent2D fb) {
    uiMouse_ = false;
    const bool pointerFree = haveCam_ && !window_.cursorCaptured();
    const bool cabMouse = cab_ && player_->inTrain() && rig_.view == TrainView::Interior && pointerFree;
    const bool deskMouse = desk_ && player_->place() == Place::ControlRoom && pointerFree;
    bool cabScrolled = false;
    for (const InputEvent& e : in.events) {
        if (ui_.input(e)) { // (the UI takes it: the game does not use it)
            uiMouse_ |= e.type != InputEvent::Type::Key;
            if (e.type == InputEvent::Type::Key) continue;
        }
        if (e.type == InputEvent::Type::Move || e.type == InputEvent::Type::Button) cursorX_ = e.x, cursorY_ = e.y;
        const bool onWorld = !uiMouse_ && !ui_.wantsMouse();
        if (cab_) {
            if (cabMouse && onWorld) {
                glm::dvec3 o, d;
                pixelRay(lastCam_, sim_.train->driverFrame(), cursorX_, cursorY_, fb, o, d);
                if (e.type == InputEvent::Type::Button) e.down ? void(cab_->press(e.code, o, d)) : cab_->release(e.code);
                else if (e.type == InputEvent::Type::Scroll && e.y != 0.0) cabScrolled |= cab_->scroll(o, d, e.y);
            } else if (e.type == InputEvent::Type::Button && !e.down) {
                cab_->release(e.code);
            }
        }
        if (desk_) {
            if (deskMouse && onWorld && e.type == InputEvent::Type::Button && e.code == 0 && e.down) desk_->press(lastCam_, cursorX_, cursorY_, fb);
            else if (e.type == InputEvent::Type::Button && !e.down) desk_->release();
        }
        if (profilerPanel_.typing()) { // the panel's name filter takes the keyboard while it is typed
            if (e.type == InputEvent::Type::Char) ui_.run([this, c = unsigned(e.code)](ui::UI&) { profilerPanel_.typeChar(c); });
            else if (e.type == InputEvent::Type::Key && e.down) ui_.run([this, k = e.code](ui::UI&) { profilerPanel_.typingKey(k); });
            if (e.type == InputEvent::Type::Key && e.code >= 0 && e.code <= GLFW_KEY_LAST) held_[std::size_t(e.code)] = e.down;
            continue;
        }
        if (e.type != InputEvent::Type::Key || e.code < 0 || e.code > GLFW_KEY_LAST) continue;
        const bool wasHeld = held_[std::size_t(e.code)];
        held_[std::size_t(e.code)] = e.down;
        if (!e.down) { // safety-system keys report their release to the plugin
            for (int vk : securityHeld_[std::size_t(e.code)]) sim_.pluginKey(vk, false);
            securityHeld_[std::size_t(e.code)].clear();
            continue;
        }
        if (wasHeld) continue; // edge-triggered like openBVE
        if (profilerPanel_.open() && (e.mods & GLFW_MOD_ALT) && ProfilerPanel::isKey(e.code)) { // the panel's keys (Alt+…), where the panel lives
            ui_.run([this, k = e.code](ui::UI& u) {
                profilerPanel_.key(k);
                profilerPanel_.update(0.0), u.invalidateWindow(profilerWindow_);
            });
            continue;
        }
        cmds_.clear();
        controls_.commandsFor(e.code, e.mods, cmds_);
        for (Command c : cmds_) command(c, e.code);
    }
    // pointing at something: hover feedback; holding a control: the mouse moves it, not the view
    if (cab_) {
        if (cabMouse && cursorX_ >= 0) {
            glm::dvec3 o, d;
            pixelRay(lastCam_, sim_.train->driverFrame(), cursorX_, cursorY_, fb, o, d);
            cab_->hover(o, d);
        } else {
            cab_->hover(glm::dvec3(0.0), glm::dvec3(0.0, 0.0, 1e-9));
        }
        if (cab_->capturing()) cab_->drag(in.mouseDx, in.mouseDy), in.mouseDx = in.mouseDy = 0.0;
        if (cabScrolled) in.scroll = 0.0;
    }
    if (desk_) {
        desk_->hover(deskMouse && cursorX_ >= 0 ? &lastCam_ : nullptr, cursorX_, cursorY_, fb);
        if (desk_->capturing()) in.mouseDx = in.mouseDy = 0.0; // a button held: no looking around
    }
}

// One command from a key press.
void Game::command(Command c, int key) {
    // not in the train: no driving and no train views
    if (!player_->inTrain() && (int(c) < int(Command::MenuActivate) || c == Command::SwitchToggle || c == Command::ChangeEnds)) return;
    if (const int vk = securityKey(c); vk >= 0) {
        sim_.pluginKey(vk, true);
        securityHeld_[std::size_t(key)].push_back(vk);
        return;
    }
    TrainSim& t = *sim_.train;
    switch (c) {
    case Command::CameraInterior: rig_.switchTo(TrainView::Interior, t); break;
    case Command::CameraExterior: rig_.switchTo(TrainView::Exterior, t); break;
    case Command::CameraTrack: rig_.switchTo(TrainView::Track, t); break;
    case Command::CameraFlyby: rig_.switchTo(TrainView::Free, t); break;
    case Command::CameraReset: rig_.resetHead(cfg_.getNumber("display", "fov", 55.0)); break;
    case Command::PlayerInteract: say(player_->interact()); break;
    case Command::CameraControlCenter:
        if (board_) board_->toggle(); // the world runtime: its CTC panel
        else say(player_->toggleControlRoom());
        break;
    case Command::GameSave: say(saveWorld()); break;
    case Command::GameLoad: say(loadWorldSave(savePath())); break;
    case Command::ChangeEnds:
        if (t.changeEnds()) {
            rig_.yaw = rig_.pitch = 0.0;
            say(t.heading > 0 ? "운전실 교대: 정방향 운전실" : "운전실 교대: 반대편 운전실");
        } else {
            say("운전실 교대는 정차 중, 역전기 중립에서만 됩니다");
        }
        break;
    case Command::MiscPause: sim_.paused = !sim_.paused; break;
    case Command::RadioCall:
        if (console_) console_->toggle(); // the dispatcher has no train to call from
        else if (radio_) radio_->call();
        break;
    case Command::RadioOption1:
    case Command::RadioOption2:
        if (radio_) radio_->reply(c == Command::RadioOption1 ? 0 : 1);
        break;
    case Command::RadioPtt: break; // held: RadioLink::update
    case Command::SwitchToggle:
        if (world_) { // the world runtime: the compiled railway's next facing switch
            const TrainSim& t = *sim_.train;
            if (const auto sw = world_->signals->switchAhead(*world_->player, t.lead(), t.heading)) {
                say(std::format("{} ({:.0f} m)", world_->control->throwSwitch(sw->sw), sw->distance)); // not while locked
            } else {
                say("No switch ahead");
            }
            break;
        }
        if (const auto sw = sim_.switchAhead()) {
            const TrackSwitch& s = route_.network.switches[sw->index];
            const bool reverse = sim_.switchPositions[sw->index] == 0;
            if (sim_.setSwitch(sw->index, reverse)) {
                if (session_) session_->sendSwitch(u32(sw->index), reverse);
                say(std::format("Switch {} ({:.0f} m): {}", s.name, sw->distance, reverse ? "reverse" : "normal"));
            } else {
                say(std::format("Switch {} is locked (train on it)", s.name));
            }
        } else {
            say("No switch ahead");
        }
        break;
    case Command::MiscQuit: window_.requestClose(); break;
    case Command::MiscFullscreen: window_.setFullscreen(!window_.fullscreen()); break;
    case Command::MiscFps: // profiler → + statistics → + runtime monitor (under phxboot) → PHX profiler panel → off → profiler
        if (profilerPanel_.open()) {
            ui_.run([this](ui::UI&) { profilerPanel_.setOpen(false); });
            hudOpt_.profiler = hudOpt_.stats = monitor_ = false, hudOpt_.runtime.clear();
            break;
        }
        if (!hudOpt_.profiler) hudOpt_.profiler = true, hudOpt_.stats = false, monitor_ = false;
        else if (!hudOpt_.stats) hudOpt_.stats = true;
        else if (!monitor_ && phx::host::kernel()) monitor_ = true, monitorAge_ = 1e9;
        else ui_.run([this](ui::UI&) { profilerPanel_.setOpen(true); }), monitor_ = false, hudOpt_.runtime.clear();
        break;
    case Command::MiscBackface:
        renderer_.toggleBackfaceCulling();
        say(renderer_.backfaceCulling() ? "Backface culling on" : "Backface culling off");
        break;
    case Command::MiscInterface: hudOpt_.visible = !hudOpt_.visible; break;
    case Command::MiscTimeFactor:
        sim_.timeFactor = sim_.timeFactor >= 5.0 ? 1.0 : 5.0;
        say(std::format("Time x{:g}", sim_.timeFactor));
        break;
    case Command::MenuActivate: settings_->toggle(f32(renderer_.extent().width), f32(renderer_.extent().height)); break;
    case Command::HornPrimary: t.hornPrimary = true, sim_.hornBlow(1); break;
    case Command::HornSecondary: t.hornSecondary = true, sim_.hornBlow(2); break;
    case Command::HornMusic: sim_.hornBlow(3), sound_.hornMusic(); break;
    case Command::MiscMute: say(sound_.toggleMute() ? "Sound muted" : "Sound on"); break;
    default: t.command(c); break;
    }
}

// Held keys and the mouse: horns, the cab, the view, walking.
void Game::continuous(InputFrame& in, double dt) {
    const Gamepad::Frame& pad = padOn_ ? pad_.poll(dt) : Gamepad::Frame{};
    for (Command c : pad.released)
        if (const int vk = securityKey(c); vk >= 0) sim_.pluginKey(vk, false);
    for (Command c : pad.pressed) {
        if (const int vk = securityKey(c); vk >= 0) sim_.pluginKey(vk, true); // released with the button
        else command(c, -1);
    }
    const int mods = heldModifiers(window_);
    auto down = [&](Command c) { return held(controls_, window_, c, mods) || (pad.connected && pad_.held(c)); };
    if (!down(Command::HornPrimary)) sim_.train->hornPrimary = false;
    if (!down(Command::HornSecondary)) sim_.train->hornSecondary = false;
    if (cab_) {
        cab_->update(sim_.paused ? 0.0 : dt);
        for (CabMessage& m : cab_->messages) sim_.messages.push_back({std::move(m.text), 0, m.seconds, sim_.time + m.seconds});
        cab_->messages.clear();
    }
    LookInput look;
    if (!uiMouse_ && !ui_.wantsMouse()) look.yaw = in.mouseDx * mouseSens_, look.pitch = -in.mouseDy * mouseSens_, look.scroll = in.scroll;
    const double rot = 1.2 * dt;
    look.yaw += pad.look.x * pad_.lookSpeed * dt, look.pitch += pad.look.y * pad_.lookSpeed * dt;
    if (down(Command::CameraRotateLeft)) look.yaw -= rot;
    if (down(Command::CameraRotateRight)) look.yaw += rot;
    if (down(Command::CameraRotateUp)) look.pitch += rot;
    if (down(Command::CameraRotateDown)) look.pitch -= rot;
    if (down(Command::CameraZoomIn)) rig_.fovDeg = std::max(20.0, rig_.fovDeg - 30.0 * dt);
    if (down(Command::CameraZoomOut)) rig_.fovDeg = std::min(110.0, rig_.fovDeg + 30.0 * dt);
    glm::dvec3& m = look.move;
    if (down(Command::CameraMoveForward)) m.z += 1;
    if (down(Command::CameraMoveBackward)) m.z -= 1;
    if (down(Command::CameraMoveLeft)) m.x -= 1;
    if (down(Command::CameraMoveRight)) m.x += 1;
    if (down(Command::CameraMoveUp)) m.y += 1;
    if (down(Command::CameraMoveDown)) m.y -= 1;
    m.x += pad.move.x, m.z += pad.move.y;
    if (player_->inTrain()) {
        rig_.steer(look, dt);
        return;
    }
    if (!ui_.wantsKeyboard()) { // on foot: WASD as well
        if (window_.keyDown(GLFW_KEY_W)) m.z += 1;
        if (window_.keyDown(GLFW_KEY_S)) m.z -= 1;
        if (window_.keyDown(GLFW_KEY_A)) m.x -= 1;
        if (window_.keyDown(GLFW_KEY_D)) m.x += 1;
    }
    if (look.scroll != 0.0) rig_.fovDeg = std::clamp(rig_.fovDeg - look.scroll * 3.0, 20.0, 110.0);
    player_->steer(look, window_.keyDown(GLFW_KEY_LEFT_SHIFT) || window_.keyDown(GLFW_KEY_RIGHT_SHIFT), dt);
}

// The steps the last frame kicked are done: drawn interpolated between the last two; the
// network, the radio, the CTC.
void Game::simulate(double dt) {
    PHX_PROFILE_SCOPE("Game::simulate");
    { PHX_PROFILE_SCOPE("game.sessionPoll"); if (session_) session_->poll(sim_); }
    if (!sim_.paused) {
        { PHX_PROFILE_SCOPE("game.interpolate"); sim_.interpolate(simAccumulator_ / Simulation::kStep); }
        if (session_ && lastSteps_) session_->sendState(sim_);
    }
    lastSteps_ = 0;
    { PHX_PROFILE_SCOPE("game.radio"); if (radio_) radio_->update(dt, held(controls_, window_, Command::RadioPtt, heldModifiers(window_)), sound_); }
    { PHX_PROFILE_SCOPE("game.desk"); if (desk_) say(desk_->update(sim_, session_.get(), dt, radio_ ? radio_->trainNumber() : std::string())); }
    sim_.events.clear();
}

// Fixed 60 Hz steps for this frame's time, on the simulation thread (at most 8: fallen behind,
// the rest is dropped). Waited for at the start of the next frame.
void Game::kickSimulation(double dt) {
    if (sim_.paused) return;
    simAccumulator_ += dt;
    int steps = 0;
    while (simAccumulator_ >= Simulation::kStep && steps < 8) simAccumulator_ -= Simulation::kStep, ++steps;
    if (steps == 8) simAccumulator_ = std::min(simAccumulator_, Simulation::kStep);
    lastSteps_ = steps;
    if (!steps) return;
    simThread_.kick([this, steps] {
        PHX_PROFILE_SCOPE("Simulation::steps");
        for (int i = 0; i < steps; ++i) sim_.step();
        if (worldSession_) worldSession_->afterStep(sim_);
    });
}

CameraState Game::camera(double dt) {
    CameraState cam = player_->inTrain() ? rig_.pose(sim_, cab_.get(), dt) : player_->pose(rig_.fovDeg);
    if (trackCam_ && !player_->inTrain()) {
        // the track camera: the nearest AI train's first car while it comes, then still where it
        // passed (the train goes by and out of the view)
        const TrafficTrain* near = nullptr;
        double best = 2000.0;
        for (const TrafficTrain& tt : sim_.traffic)
            for (const CarPose& p : tt.train().cars)
                if (const double d = glm::length(p.position - cam.position); d < best) best = d, near = &tt;
        if (near && near->train().cars.size() >= 2) {
            const auto& cars = near->train().cars;
            const bool forward = near->train().speed >= 0.0;
            const CarPose& lead = forward ? cars.front() : cars.back();
            const CarPose& tail = forward ? cars.back() : cars.front();
            const glm::dvec3 dir = glm::normalize(lead.position - tail.position); // (the way it goes)
            const double sLead = glm::dot(lead.position - cam.position, dir), sTail = glm::dot(tail.position - cam.position, dir);
            const glm::dvec3 up(0.0, 1.8, 0.0);
            glm::dvec3 target;
            (void)sTail;
            if (sLead < 0.0) target = lead.position + up;                          // coming
            else target = lead.position - dir * sLead + up;                        // gone by: still
            const double k = trackAimKnown_ ? 1.0 - std::exp(-dt / 0.08) : 1.0;
            trackAim_ += (target - trackAim_) * k, trackAimKnown_ = true;
            const double d = glm::length(trackAim_ - cam.position);
            basisFrom(glm::normalize(trackAim_ - cam.position), glm::dvec3(0, 1, 0), cam);
            cam.fovY = float(std::clamp(2.0 * std::atan(18.0 / std::max(d, 1.0)), glm::radians(4.0), glm::radians(rig_.fovDeg))); // (a car or so fills the view)
        }
    }
    lastCam_ = cam, haveCam_ = true;
    sim_.cameraMode = cam.interior ? 0 : 1;
    sim_.cameraPosition = cam.position, sim_.cameraKnown = true;
    return cam;
}

void Game::hud(const CameraState&, Extent2D fb, double dt) {
    if (hudOpt_.message != lastMessage_) lastMessage_ = hudOpt_.message, messageTimer_ = 2.0;
    if (messageTimer_ > 0 && (messageTimer_ -= dt) <= 0) hudOpt_.message.clear(), lastMessage_.clear();
    const Place place = player_->place();
    hudOpt_.cameraName = place == Place::Train ? trainViewName(rig_.view) : place == Place::Foot ? "foot" : "ctc";
    HUDOptions h = hudOpt_;
    h.audio = sound_.status();
    if (world::WorldService* svc = worldSession_ ? worldSession_->service() : nullptr) { // 운행 모드
        for (std::string& e : svc->takeEvents()) say(std::move(e));
        h.serviceLines = svc->hudLines(sim_);
    }
    if (h.message.empty() && sim_.paused) h.message = "PAUSED";
    h.driving = place == Place::Train;
    const bool pointerFree = !window_.cursorCaptured();
    if (place == Place::Foot) {
        h.helpText = "W/A/S/D 걷기  Shift 달리기  드래그 둘러보기  E 상호작용  Esc 설정";
        if (h.message.empty()) h.message = player_->prompt();
    } else if (place == Place::ControlRoom) {
        const PlayerRules& r = player_->rules();
        h.helpText = r.online && r.dispatcher ? "W/A/S/D 걷기  드래그 둘러보기  클릭 제어반·표시반 조작  Esc 설정"
                     : r.walkable            ? "W/A/S/D 걷기  드래그 둘러보기  클릭 제어반·표시반 조작  E 밖으로  F7 이전 위치"
                                             : "W/A/S/D 걷기  드래그 둘러보기  클릭 제어반·표시반 조작  E/F7 운전실로";
        if (desk_) {
            if (h.message.empty()) h.message = desk_->centre().status(sim_);
            if (pointerFree) h.tooltip = desk_->centre().tooltip(), h.tooltipX = f32(cursorX_), h.tooltipY = f32(cursorY_);
        }
    } else if (cab_ && cab_->hovered() >= 0 && rig_.view == TrainView::Interior && pointerFree) {
        h.tooltip = cab_->view(std::size_t(cab_->hovered())).tooltip;
        h.tooltipX = f32(cursorX_), h.tooltipY = f32(cursorY_);
    }
    // The HUD and the profiler panel are windows of their own (Overlay role: painted, no input),
    // rebuilt at 30 Hz at most; the HUD every frame while a tooltip follows the mouse. The widget
    // windows are rebuilt only when they themselves changed; the DWM composes whatever did.
    // The HUD, the profiler panel and the monitor are windows of their own (Overlay role: painted,
    // no input). The HUD's model is made here (it reads the simulation) at 30 Hz, every frame while
    // a tooltip follows the mouse, and painted where the UI runs; the widget windows are rebuilt
    // only when they themselves changed; the DWM composes whatever did.
    PHX_PROFILE_SCOPE("WindowManager::Update");
    const bool follow = !h.tooltip.empty();
    hudAge_ += dt, panelAge_ += dt;
    if (hudAge_ >= 1.0 / 30.0 || follow) {
        hudAge_ = 0.0;
        auto model = std::make_shared<const HudModel>(makeHudModel(sim_, renderer_.stats(), h));
        ui_.run([this, model = std::move(model), follow](ui::UI& u) {
            hudModelUi_ = model;
            u.setWindowUpdateInterval(hudWindow_, follow ? 0.0 : 1.0 / 30.0);
            u.invalidateWindow(hudWindow_);
        });
    }
    // the panel: shown while open, its data taken and painted again at 30 Hz (it pulls at its own pace)
    if (const bool open = profilerPanel_.open(); open != panelShown_ || (open && panelAge_ >= 1.0 / 30.0)) {
        panelShown_ = open;
        ui_.run([this, open, age = panelAge_](ui::UI& u) {
            if (!open) return void(u.hideWindow(profilerWindow_));
            profilerPanel_.update(age);
            u.showWindow(profilerWindow_);
            u.invalidateWindow(profilerWindow_);
        });
        panelAge_ = 0.0;
    }
    if (const bool shown = monitor_ && !hudOpt_.runtime.empty(); shown != monitorShown_) {
        monitorShown_ = shown;
        ui_.run([this, shown](ui::UI& u) {
            u.setWindowFlags(monitorWindow_, shown ? ui::WindowFlags::Visible : ui::WindowFlags::None, shown ? ui::WindowFlags::None : ui::WindowFlags::Visible);
        });
    }
    if ((refreshAge_ += dt) >= 1.0 / 30.0) refreshAge_ = 0.0, settings_->refresh();
    (void)fb;
    ui_.update(dt); // (inline: the DWM composes now; thread: the UI thread does)
}

} // namespace

// --cook: every object of the route and the train (animated ones' states too) parsed, packed,
// simplified, and every texture they use decoded, mip-mapped and compressed, into the disk caches,
// on all workers and without a window. The next runs only read them.
int cookContent(const Route& route, const TrainDef& train, ObjectLibrary& lib, ThreadPool& pool, const RenderSettings& rs) {
    const auto t0 = std::chrono::steady_clock::now();
    std::vector<ObjectId> ids;
    for (const Placement& p : route.placements) ids.push_back(p.object);
    for (const CarDef& c : train.cars) ids.push_back(c.exterior);
    ids.push_back(train.cab);
    for (std::size_t i = 0; i < ids.size(); ++i) { // LOD / detail objects, animated objects' states
        if (ids[i] == kNoObject) continue;
        const ObjectRecord& r = lib[ids[i]];
        if (r.lod != kNoObject) ids.push_back(r.lod);
        if (r.detail != kNoObject) ids.push_back(r.detail);
        if (r.kind == ObjectKind::Animated && lib.load(ids[i]) && r.anim)
            for (const AnimatedPart& part : r.anim->parts)
                for (const ObjectId s : part.states)
                    if (s != kNoObject) ids.push_back(s);
    }
    std::ranges::sort(ids);
    ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
    std::erase(ids, kNoObject);
    std::atomic<std::size_t> meshes = 0, textures = 0;
    std::mutex seenMutex;
    std::set<std::string> seen;
    for (const ObjectId id : ids)
        pool.submit([&, id] {
            std::vector<Material> mats;
            if (!MeshCache::cook(lib, id, mats)) return;
            ++meshes;
            for (const Material& m : mats) {
                if (m.texture.empty()) continue;
                const std::string key = std::format("{}|{}{}{}{}", m.texture, int(m.colorKey), m.keyR, m.keyG, m.keyB);
                {
                    std::lock_guard lock(seenMutex);
                    if (!seen.insert(key).second) continue;
                }
                if (TextureCache::cook(m.texture, m.colorKey, m.keyR, m.keyG, m.keyB, rs.textures)) ++textures;
            }
        }, JobPriority::View);
    pool.waitIdle();
    log::info("Cooked {} meshes and {} textures of {} objects in {:.1f} s (disk caches under {})", meshes.load(), textures.load(), ids.size(),
              std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(), userCacheDir().string());
    return 0;
}

int runGame(const LaunchOptions& opt, Config& cfg) {
    setDefaultCodepage(cfg.get("content", "codepage", "CP949"));
    phx::kernel::ThreadManager::get().registerCurrent(phx::jobs::ThreadRole::Supervisor, "main"); // (window, game loop, rendering)
    phx::log::setThreadRegistrar([] { phx::kernel::ThreadManager::get().registerCurrent(phx::jobs::ThreadRole::Logging, "log"); });
    const unsigned hw = std::max(2u, std::thread::hardware_concurrency());
    // GPU memory budgets by use ([memory] gpu.<use> = MB, 0: none): over one, a warning (MemoryLedger)
    for (std::size_t u = 0; u < std::size_t(phx::gpu::GpuUse::Count); ++u)
        if (const int mb = cfg.getInt("memory", std::string("gpu.") + phx::gpu::gpuUseName(phx::gpu::GpuUse(u)), 0); mb > 0)
            phx::gpu::setBudget(phx::gpu::GpuUse(u), u64(mb) << 20);
    const int workers = cfg.getInt("render", "workers", 0);
    ThreadPool pool(workers > 0 ? static_cast<unsigned>(workers) : phx::jobs::defaultWorkerCount(hw));
    ObjectLibrary lib;
    std::optional<Expected<std::unique_ptr<Content>>> loaded;
    auto load = [&] { loaded.emplace(loadContent(opt, cfg, lib, pool)); };
    if (opt.cook || opt.maxFrames > 0) load(); // headless cooking and scripted runs need no extra window
    else withLoadingScreen(load);
    auto& content = *loaded;
    if (!content) return log::error("{}", content.error()), 1;
    if (opt.cook) return cookContent((*content)->route.route, (*content)->train, lib, pool, renderSettingsFrom(cfg));
    Game game(opt, cfg, **content, lib, pool);
    if (!game.error().empty()) return log::error("{}", game.error()), 1;
    const int rc = game.run();
    runtime::end(); // the services stop answering with this run's state
    return rc;
}

} // namespace ots
