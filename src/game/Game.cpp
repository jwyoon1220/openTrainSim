#include "game/Game.hpp"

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
#include "game/Player.hpp"
#include "game/RadioLink.hpp"
#include "game/SettingsWindow.hpp"
#include "game/Setup.hpp"
#include "game/TestHooks.hpp"
#include "net/Session.hpp"
#include "phx/core/Log.hpp"
#include "phx/platform/UIInput.hpp"
#include "phx/platform/Window.hpp"
#include "phx/ui/UI.hpp"
#include "render/HUD.hpp"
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

Expected<std::unique_ptr<Content>> loadContent(const LaunchOptions& opt, const Config& cfg, ObjectLibrary& lib) {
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
    addTerrain(content->route.route, lib, cfg, opt);
    return content;
}

// The world runtime draws the Earth as it is (true 3D positions): no curvature drop in the shaders.
RenderSettings worldSettings(RenderSettings r, bool world) {
    if (world) r.earthCurvature = false;
    return r;
}

ui::Theme themeFrom(const Config& cfg) {
    ui::Theme t;
    t.textScale = float(cfg.getNumber("display", "uiScale", 2.0));
    return t;
}

// The keys of a binding held right now, with its modifiers.
bool held(const Controls& controls, const phx::Window& window, Command c) {
    const bool shift = window.keyDown(GLFW_KEY_LEFT_SHIFT) || window.keyDown(GLFW_KEY_RIGHT_SHIFT);
    const bool ctrl = window.keyDown(GLFW_KEY_LEFT_CONTROL) || window.keyDown(GLFW_KEY_RIGHT_CONTROL);
    const bool alt = window.keyDown(GLFW_KEY_LEFT_ALT) || window.keyDown(GLFW_KEY_RIGHT_ALT);
    const int mods = (shift ? 1 : 0) | (ctrl ? 2 : 0) | (alt ? 4 : 0);
    for (const KeyBinding& b : controls.bindings())
        if (b.command == c && b.glfwKey >= 0 && window.keyDown(b.glfwKey) && b.modifiers == mods) return true;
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
    CameraState camera(double dt);
    void hud(const CameraState& cam, Extent2D fb, double dt);
    // World mode saves (docs/world-compile.md "저장"): <user data>/saves/<world>.save.json.
    [[nodiscard]] std::filesystem::path savePath() const { return userDataDir() / "saves" / (opt_.route.stem().stem().string() + ".save.json"); }
    std::string saveWorld() {
        if (!world_) return "저장은 세계 모드에서만 됩니다";
        const std::filesystem::path f = savePath();
        std::error_code ec;
        std::filesystem::create_directories(f.parent_path(), ec);
        std::ofstream out(f, std::ios::binary);
        out << rail::writeSave(world::captureSave(*world_, sim_));
        if (!out) return std::format("저장 실패: {}", f.string());
        log::info("Saved {}", f.string());
        return std::format("저장함: {}", f.filename().string());
    }
    std::string loadWorldSave(const std::filesystem::path& f) {
        if (!world_) return "불러오기는 세계 모드에서만 됩니다";
        std::ifstream in(f, std::ios::binary);
        if (!in) return std::format("저장 없음: {}", f.string());
        const std::string text{std::istreambuf_iterator<char>(in), {}};
        auto save = rail::readSave(text);
        if (!save) return std::format("불러오기 실패: {}", save.error());
        auto done = world::applySave(*world_, *worldSession_, sim_, *save);
        if (!done) {
            log::warn("Load {}: {}", f.string(), done.error());
            return std::format("불러오기 거부: {}", done.error());
        }
        return *done;
    }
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
    std::unique_ptr<ControlDesk> desk_;
    ui::Theme theme_;
    ui::UI gui_;
    HUDOptions hudOpt_;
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
    std::vector<ui::Vertex> hudVertices_, uiVertices_;
    double hudAge_ = 1.0;   // seconds since the HUD was built (Game::hud: 30 Hz)
    Extent2D hudExtent_{};
};

Game::Game(const LaunchOptions& opt, Config& cfg, Content& content, ObjectLibrary& lib, ThreadPool& pool)
    : opt_(opt), cfg_(cfg), route_(content.route.route), train_(content.train),
      controls_(loadControls(cfg, content.trainFolder, opt.route, controlsFile_)),
      window_(u32(cfg.getInt("display", "width", 1600)), u32(cfg.getInt("display", "height", 900)), "openTrainSim"),
      rset_(worldSettings(withRoutePlace(renderSettingsFrom(cfg), content.route.route), content.world != nullptr)),
      renderer_(window_, rset_, lib, pool), fleet_(lib, renderer_, content.train, content.trainFolder), sim_(route_, train_), theme_(themeFrom(cfg)), gui_(theme_),
      bench_(opt.maxFrames), hooks_(opt), mouseSens_(cfg.getNumber("controls", "mouseSensitivity", 0.003)) {
    window_.setTitle(std::format("openTrainSim — {} / {}", opt.route.filename().string(), train_.name));
    if (opt.fullscreen || cfg.getBool("display", "fullscreen", false)) window_.setFullscreen(true);
    else if (opt.maximized || cfg.getBool("display", "maximized", false)) window_.maximize();
    renderer_.pinTrain(train_);
    if (std::getenv("OTS_NO_HUD")) hudOpt_.visible = false; // screenshots to compare (tools/visual-regression.sh)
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
        renderer_.setWorldScene(world_->scene.get(), [signals](u32 i) { return signals->aspect(i); });
        worldSession_ = std::make_unique<world::WorldSession>(*world_);
        worldSession_->attach(sim_);
        board_ = std::make_unique<WorldBoard>(gui_, sim_, *world_, [this](std::string m) { say(std::move(m)); });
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
                  .reverb = cfg.getBool("sound", "reverb", true)},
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
    settings_ = std::make_unique<SettingsWindow>(
        gui_, SettingsTargets{renderer_, rset_, cfg, opt.configFile, controlsFile_, rig_.fovDeg, mouseSens_, sim_.timeFactor, hudOpt_, window_});
    if (opt.dispatcher && session_) console_ = std::make_unique<DispatcherConsole>(gui_, sim_, *session_);
    if (const int port = opt.ctcWeb.value_or(int(cfg.getNumber("ctc", "webPort", 0.0))); opt.ctcWeb || port > 0)
        ctcWeb_ = CTCWeb::start(cfg.get("ctc", "webBind", "127.0.0.1"), u16(std::clamp(port, 0, 65535)), sim_, world_, session_.get(), [this](std::string m) { say(std::move(m)); });

    // the player: in the cab, on foot beside the train (drivers online, native routes) or in
    // the control room (the dispatcher)
    const bool dispatcher = session_ ? session_->role() == net::Role::Dispatcher : opt.dispatcher;
    player_ = std::make_unique<Player>(sim_, desk_ ? &desk_->centre() : nullptr,
                                       PlayerRules{.walkable = isNativeRoute(opt.route) || isWorldFile(opt.route), .dispatcher = dispatcher, .online = session_ != nullptr});
    const bool walkable = player_->rules().walkable;
    if (rig_.applyLaunchOption(opt.camera) && !opt.camera.empty()) {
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
        renderer_.prefetch(route_, sim_.train->routePosition(sim_.train->front));
        const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        // what is in view is enough: Ahead / Far / Idle keep streaming in the background
        if ((!renderer_.streaming(JobPriority::View) && i > 3) || elapsed > 60.0) break;
        // no progress for 5 s (e.g. the geometry heap is full): start with what there is
        const std::size_t pending = renderer_.stats().meshesPending + renderer_.stats().texturesPending;
        if (pending < lastPending) lastPending = pending, lastProgress = elapsed;
        if (elapsed - lastProgress > 5.0) {
            log::warn("Loading: no progress for 5 s ({} objects, {} textures pending): starting anyway", renderer_.stats().meshesPending, renderer_.stats().texturesPending);
            break;
        }
        CameraState cam;
        const auto view = sim_.train->driverPose();
        cam.position = view.position, cam.X = view.X, cam.Y = view.Y, cam.Z = view.Z;
        cam.trackPosition = sim_.train->routePosition(sim_.train->front);
        HUDOptions lo;
        lo.visible = false;
        lo.message = std::format("Loading... {} objects, {} textures", renderer_.stats().meshesPending, renderer_.stats().texturesPending);
        const Extent2D e = renderer_.extent();
        hudVertices_.clear();
        buildHud(hudVertices_, sim_, renderer_.stats(), lo, f32(e.width), f32(e.height), theme_);
        renderer_.render(sim_, cam, hudVertices_, 1.0 / 60.0);
    }
    log::info("Initial streaming done in {:.2f} s ({} objects, {} textures left to the background)",
              std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(), renderer_.stats().meshesPending, renderer_.stats().texturesPending);
}

int Game::run() {
    loadInitial();
    last_ = std::chrono::steady_clock::now();
    for (long n = 0; !window_.shouldClose() && (opt_.maxFrames <= 0 || n < opt_.maxFrames); ++n) frame(n);
    bench_.report(renderer_);
    return 0;
}

void Game::frame(long n) {
    hooks_.beforeFrame(n, renderer_);
    renderer_.profiler().beginFrame();
    renderer_.pace(); // vsync: idle here, before input, rather than in the swapchain after it
    renderer_.profiler().lap(CPUStage::Pace);
    window_.pollEvents();
    const auto now = std::chrono::steady_clock::now();
    const double dt = std::clamp(std::chrono::duration<double>(now - last_).count(), 0.0, 0.1);
    last_ = now;
    fpsTime_ += dt, ++fpsFrames_;
    if (fpsTime_ >= 0.5) hudOpt_.fps = f32(fpsFrames_ / fpsTime_), fpsTime_ = 0.0, fpsFrames_ = 0;

    // input
    InputFrame in = window_.drainInput();
    if (opt_.maxFrames > 0) in = {}; // scripted runs (smoke tests) ignore the desktop's input
    const Extent2D fb = renderer_.extent();
    gui_.setScreenSize(f32(fb.width), f32(fb.height));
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
    renderer_.profiler().lap(CPUStage::Simulation);

    const CameraState cam = camera(dt);
    hud(cam, fb, dt);
    renderer_.profiler().lap(CPUStage::Hud);
    if (cab_) {
        for (const CabSoundRequest& r : cab_->sounds) sound_.playOnCar(r.file, sim_.train->driverCarIndex(), r.position, r.pitch, r.volume);
        cab_->sounds.clear();
    }
    sound_.update(sim_, dt, {cam.position, cam.X, cam.Y, cam.Z, cam.interior});
    renderer_.profiler().lap(CPUStage::Sound);
    if (sound_.available() && opt_.maxFrames > 0 && (n % 300) == 0)
        log::info("{} @{:.0f} m {:.0f} km/h", sound_.status(), sim_.train->front, sim_.train->speed * 3.6);
    renderer_.render(sim_, cam, hudVertices_, dt);
    bench_.frameDone(n, renderer_, sim_);
}

// Window events: the UI first, then the mouse on the cab or the control panel, then the keys.
void Game::events(InputFrame& in, Extent2D fb) {
    uiMouse_ = false;
    const bool pointerFree = haveCam_ && !window_.cursorCaptured();
    const bool cabMouse = cab_ && player_->inTrain() && rig_.view == TrainView::Interior && pointerFree;
    const bool deskMouse = desk_ && player_->place() == Place::ControlRoom && pointerFree;
    bool cabScrolled = false;
    for (const InputEvent& e : in.events) {
        if (gui_.anyWindowVisible() && feedUi(gui_, e)) {
            uiMouse_ |= e.type != InputEvent::Type::Key;
            if (e.type == InputEvent::Type::Key) continue;
        }
        if (e.type == InputEvent::Type::Move || e.type == InputEvent::Type::Button) cursorX_ = e.x, cursorY_ = e.y;
        const bool onWorld = !uiMouse_ && !gui_.wantsMouse();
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
        if (e.type != InputEvent::Type::Key || e.code < 0 || e.code > GLFW_KEY_LAST) continue;
        const bool wasHeld = held_[std::size_t(e.code)];
        held_[std::size_t(e.code)] = e.down;
        if (!e.down) { // safety-system keys report their release to the plugin
            for (int vk : securityHeld_[std::size_t(e.code)]) sim_.pluginKey(vk, false);
            securityHeld_[std::size_t(e.code)].clear();
            continue;
        }
        if (wasHeld) continue; // edge-triggered like openBVE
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
    case Command::MiscFps: // profiler → profiler + statistics → off → profiler
        if (!hudOpt_.profiler) hudOpt_.profiler = true, hudOpt_.stats = false;
        else if (!hudOpt_.stats) hudOpt_.stats = true;
        else hudOpt_.profiler = hudOpt_.stats = false;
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
    auto down = [&](Command c) { return held(controls_, window_, c) || (pad.connected && pad_.held(c)); };
    if (!down(Command::HornPrimary)) sim_.train->hornPrimary = false;
    if (!down(Command::HornSecondary)) sim_.train->hornSecondary = false;
    if (cab_) {
        cab_->update(sim_.paused ? 0.0 : dt);
        for (CabMessage& m : cab_->messages) sim_.messages.push_back({std::move(m.text), 0, m.seconds, sim_.time + m.seconds});
        cab_->messages.clear();
    }
    LookInput look;
    if (!uiMouse_ && !gui_.wantsMouse()) look.yaw = in.mouseDx * mouseSens_, look.pitch = -in.mouseDy * mouseSens_, look.scroll = in.scroll;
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
    if (!gui_.wantsKeyboard()) { // on foot: WASD as well
        if (window_.keyDown(GLFW_KEY_W)) m.z += 1;
        if (window_.keyDown(GLFW_KEY_S)) m.z -= 1;
        if (window_.keyDown(GLFW_KEY_A)) m.x -= 1;
        if (window_.keyDown(GLFW_KEY_D)) m.x += 1;
    }
    if (look.scroll != 0.0) rig_.fovDeg = std::clamp(rig_.fovDeg - look.scroll * 3.0, 20.0, 110.0);
    player_->steer(look, window_.keyDown(GLFW_KEY_LEFT_SHIFT) || window_.keyDown(GLFW_KEY_RIGHT_SHIFT), dt);
}

// Fixed 60 Hz steps (drawn interpolated between the last two), the network, the radio, the CTC.
void Game::simulate(double dt) {
    if (session_) session_->poll(sim_);
    if (!sim_.paused) {
        simAccumulator_ += dt;
        int steps = 0;
        while (simAccumulator_ >= Simulation::kStep && steps < 8) sim_.step(), simAccumulator_ -= Simulation::kStep, ++steps;
        if (worldSession_) worldSession_->afterStep(sim_);
        if (steps == 8) simAccumulator_ = std::min(simAccumulator_, Simulation::kStep); // fell behind: drop time
        sim_.interpolate(simAccumulator_ / Simulation::kStep);
        if (session_ && steps) session_->sendState(sim_);
    }
    if (radio_) radio_->update(dt, held(controls_, window_, Command::RadioPtt), sound_);
    if (desk_) say(desk_->update(sim_, session_.get(), dt, radio_ ? radio_->trainNumber() : std::string()));
    sim_.events.clear();
}

CameraState Game::camera(double dt) {
    const CameraState cam = player_->inTrain() ? rig_.pose(sim_, cab_.get(), dt) : player_->pose(rig_.fovDeg);
    lastCam_ = cam, haveCam_ = true;
    sim_.cameraMode = cam.interior ? 0 : 1;
    sim_.cameraPosition = cam.position;
    return cam;
}

void Game::hud(const CameraState&, Extent2D fb, double dt) {
    if (hudOpt_.message != lastMessage_) lastMessage_ = hudOpt_.message, messageTimer_ = 2.0;
    if (messageTimer_ > 0 && (messageTimer_ -= dt) <= 0) hudOpt_.message.clear(), lastMessage_.clear();
    const Place place = player_->place();
    hudOpt_.cameraName = place == Place::Train ? trainViewName(rig_.view) : place == Place::Foot ? "foot" : "ctc";
    HUDOptions h = hudOpt_;
    h.audio = sound_.status();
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
    // the HUD's text and gauges at 30 Hz (its vertices are reused in between); every frame while
    // something follows the mouse (a window, a tooltip) or the window size changed
    hudAge_ += dt;
    const bool interactive = gui_.anyWindowVisible() || !h.tooltip.empty();
    if (!interactive && hudAge_ < 1.0 / 30.0 && fb == hudExtent_ && !hudVertices_.empty()) return;
    hudAge_ = 0.0, hudExtent_ = fb;
    hudVertices_.clear();
    buildHud(hudVertices_, sim_, renderer_.stats(), h, f32(fb.width), f32(fb.height), theme_);
    settings_->refresh();
    if (gui_.anyWindowVisible()) {
        gui_.build(uiVertices_);
        hudVertices_.insert(hudVertices_.end(), uiVertices_.begin(), uiVertices_.end());
    }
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
    const unsigned hw = std::max(2u, std::thread::hardware_concurrency());
    const int workers = cfg.getInt("render", "workers", 0);
    ThreadPool pool(workers > 0 ? static_cast<unsigned>(workers) : std::max(1u, hw - 2));
    ObjectLibrary lib;
    auto content = loadContent(opt, cfg, lib);
    if (!content) return log::error("{}", content.error()), 1;
    if (opt.cook) return cookContent((*content)->route.route, (*content)->train, lib, pool, renderSettingsFrom(cfg));
    Game game(opt, cfg, **content, lib, pool);
    if (!game.error().empty()) return log::error("{}", game.error()), 1;
    return game.run();
}

} // namespace ots
