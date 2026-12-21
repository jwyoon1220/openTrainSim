#include "game/Setup.hpp"

#include "cab/Cab.hpp"
#include "net/Session.hpp"
#include "route/WorldRoute.hpp"
#include "phx/core/Log.hpp"
#include "phx/ui/Font.hpp"
#include "sim/Traffic.hpp"
#include "terrain/Terrain.hpp"
#include "world/WorldRun.hpp"
#include "world/WorldTerrain.hpp"
#include "util/Paths.hpp"
#include "util/Platform.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <format>

namespace ots {

namespace {
// A content file given on the command line ("none" = off), else the one next to the route.
std::filesystem::path contentFile(const std::filesystem::path& given, const std::filesystem::path& route,
                                  std::filesystem::path (*besideRoute)(const std::filesystem::path&)) {
    if (given == "none") return {};
    return given.empty() ? besideRoute(route) : given;
}
} // namespace

RenderSettings renderSettingsFrom(const Config& cfg) {
    RenderSettings rset;
    { // anti-aliasing / upscaling (older configs: [display] msaa = N)
        const int msaa = cfg.getInt("display", "msaa", 4);
        rset.aa = msaa >= 8 ? AAMode::Msaa8 : msaa >= 4 ? AAMode::Msaa4 : msaa >= 2 ? AAMode::Msaa2 : AAMode::Off;
        rset.aa = parseAaMode(cfg.get("render", "aa")).value_or(rset.aa);
        rset.frameGen = u32(std::clamp(cfg.getInt("render", "frameGeneration", 0), 0, 3));
    }
    rset.vsync = cfg.getBool("display", "vsync", true);
    rset.validation = cfg.getBool("render", "validation", false);
    rset.viewDistance = float(cfg.getNumber("render", "viewDistance", 32000.0));
    rset.lodMinPixels = f32(std::max(0.0, cfg.getNumber("render", "lodMinPixels", 0.6)));
    rset.detailDistance = f32(std::max(100.0, cfg.getNumber("render", "detailDistance", 3000.0)));
    rset.earthCurvature = cfg.getBool("render", "earthCurvature", true);
    rset.uploadMBPerFrame = u32(cfg.getInt("render", "uploadMBPerFrame", 48));
    rset.streamBudgetMs = f32(std::max(0.0, cfg.getNumber("render", "streamBudgetMs", 2.0)));
    rset.textures.maxSize = u32(cfg.getInt("render", "textureMaxSize", 2048));
    rset.textures.compress = cfg.getBool("render", "textureCompression", true);
    rset.textures.diskCache = cfg.getBool("render", "textureDiskCache", true);
    rset.textures.streaming = cfg.getBool("render", "textureStreaming", true);
    // at least the current defaults: an older saved setting would starve the surveyed routes
    // (dozens of tracks with their own meshes), and a full heap stops the loading
    rset.geometry.vertexHeapMB = u32(std::max(cfg.getInt("render", "vertexHeapMB", 384), 384));
    rset.geometry.indexHeapMB = u32(std::max(cfg.getInt("render", "indexHeapMB", 96), 96));
    rset.geometry.keepSeconds = float(cfg.getNumber("render", "keepSeconds", 30.0));
    rset.shadows = cfg.getBool("render", "shadows", true);
    rset.shadowResolution = u32(std::clamp(cfg.getInt("render", "shadowResolution", 2048), 512, 4096));
    rset.shadowDistance = float(std::clamp(cfg.getNumber("render", "shadowDistance", 250.0), 20.0, 2000.0));
    rset.shadowStrength = float(std::clamp(cfg.getNumber("render", "shadowStrength", 1.0), 0.0, 1.0));
    rset.cabSunlight = cfg.getBool("render", "cabSunlight", true);
    rset.ssao = cfg.getBool("render", "ssao", true);
    rset.ssaoRadius = float(std::clamp(cfg.getNumber("render", "ssaoRadius", 1.2), 0.1, 10.0));
    rset.ssaoStrength = float(std::clamp(cfg.getNumber("render", "ssaoStrength", 1.0), 0.0, 4.0));
    rset.gi = cfg.getBool("render", "gi", true);
    rset.lampShadows = cfg.getBool("render", "lampShadows", true);
    rset.autoExposure = cfg.getBool("render", "autoExposure", true);
    rset.hemisphere = float(std::clamp(cfg.getNumber("render", "hemisphereLight", 1.0), 0.0, 1.0));
    rset.specular = float(std::clamp(cfg.getNumber("render", "specular", 0.15), 0.0, 2.0));
    rset.shaderReload = cfg.getBool("render", "shaderReload", false);
    rset.exposure = float(std::clamp(cfg.getNumber("render", "exposure", 1.0), 0.05, 20.0)); // × the eye's own adaptation
    // [weather]: a preset, then any value given on its own
    if (const std::string p = cfg.get("weather", "preset", ""); !p.empty() && !Weather::preset(p, rset.weather)) log::warn("[weather] preset '{}' unknown", p);
    rset.weather.cloudCover = float(std::clamp(cfg.getNumber("weather", "cloudCover", rset.weather.cloudCover), 0.0, 1.0));
    rset.weather.rain = float(std::clamp(cfg.getNumber("weather", "rain", rset.weather.rain), 0.0, 1.0));
    rset.weather.snow = float(std::clamp(cfg.getNumber("weather", "snow", rset.weather.snow), 0.0, 1.0));
    rset.weather.fog = float(std::clamp(cfg.getNumber("weather", "fog", rset.weather.fog), 0.0, 1.0));
    rset.weather.wind = float(std::clamp(cfg.getNumber("weather", "wind", rset.weather.wind), 0.0, 60.0));
    rset.weather.windDirection = float(cfg.getNumber("weather", "windDirection", rset.weather.windDirection));
    rset.bloom = float(std::clamp(cfg.getNumber("render", "bloom", 0.6), 0.0, 4.0));
    rset.saturation = float(std::clamp(cfg.getNumber("render", "saturation", 1.1), 0.0, 2.0));
    rset.contrast = float(std::clamp(cfg.getNumber("render", "contrast", 0.2), 0.0, 1.0));
    rset.vignette = float(std::clamp(cfg.getNumber("render", "vignette", 0.12), 0.0, 1.0));
    // physical sky (replaces openBVE background images): date, place, star maps
    SkySettings& sky = rset.sky;
    sky.enabled = cfg.getBool("sky", "enabled", true);
    const std::string date = cfg.get("sky", "date");
    if (date.empty() || !parseDate(date.c_str(), sky.date)) sky.date = today();
    sky.place.latitude = std::clamp(cfg.getNumber("sky", "latitude", 36.35), -90.0, 90.0);
    sky.place.longitude = cfg.getNumber("sky", "longitude", 127.38);
    sky.place.utcOffset = cfg.getNumber("sky", "utcOffset", 9.0);
    sky.place.northAzimuth = cfg.getNumber("sky", "northAzimuth", 0.0);
    sky.stars = float(std::clamp(cfg.getNumber("sky", "stars", 1.0), 0.0, 100.0));
    sky.milkyWay = float(std::clamp(cfg.getNumber("sky", "milkyWay", 1.0), 0.0, 100.0));
    // star maps: configured path, else data/sky next to the working or executable directory
    auto findSkyFile = [&](const char* key, const char* name) -> std::string {
        const std::string given = cfg.get("sky", key);
        if (!given.empty()) return given;
        for (const std::filesystem::path& dir : {std::filesystem::path("data/sky"), executableDir() / "data/sky", executableDir() / "../data/sky"})
            if (std::error_code ec; std::filesystem::exists(dir / name, ec)) return (dir / name).string();
        return {};
    };
    sky.starMap = findSkyFile("starMap", "starmap_2020_8k.exr");
    if (sky.starMap.empty()) sky.starMap = findSkyFile("starMap", "starmap_2020_4k.exr");
    sky.milkyWayMap = findSkyFile("milkyWayMap", "Gaia_EDR3_flux_cartesian_4k.png");
    if (sky.enabled)
        log::info("Sky: {:04}-{:02}-{:02}, {:.2f}N {:.2f}E UTC{:+g}, stars: {}, Milky Way: {}", sky.date.year, sky.date.month, sky.date.day, sky.place.latitude,
                  sky.place.longitude, sky.place.utcOffset, sky.starMap.empty() ? "none" : sky.starMap, sky.milkyWayMap.empty() ? "none" : sky.milkyWayMap);
    return rset;
}

RenderSettings withRoutePlace(RenderSettings rset, const Route& route) {
    // Size for the busiest window the train can reach, not the entire route.
    // Wide formations include multi-track portals, sidings and turnout geometry.
    if (route.blockLength > 0.0 && rset.viewDistance > 0.0f) {
        const auto wide = [](const RouteBlock& b) { return b.extentLeft + b.extentRight >= 9.0f; };
        std::size_t left = 0, count = 0, peak = 0;
        for (std::size_t i = 0; i < route.blocks.size(); ++i) {
            count += wide(route.blocks[i]);
            while (double(i - left) * route.blockLength > 2.0 * rset.viewDistance + 350.0)
                count -= wide(route.blocks[left++]);
            peak = std::max(peak, count);
        }
        rset.geometry.denseTrackMetres = f32(double(peak) * route.blockLength);
    }
    // a route that knows where it lies (a compiled world's drive): its sky is the one over it
    if (route.mapAnchors.empty()) return rset;
    rset.sky.place.latitude = route.mapAnchors.front().lat;
    rset.sky.place.longitude = route.mapAnchors.front().lon;
    if (!std::isnan(route.mapAzimuth)) rset.sky.place.northAzimuth = route.mapAzimuth;
    if (!std::isnan(route.utcOffset)) rset.sky.place.utcOffset = route.utcOffset;
    log::info("Sky: over the route at {:.4f}N {:.4f}E UTC{:+g}, track heading {:.1f}°", rset.sky.place.latitude, rset.sky.place.longitude, rset.sky.place.utcOffset,
              rset.sky.place.northAzimuth);
    return rset;
}

Controls loadControls(const Config& cfg, const std::filesystem::path& trainFolder, const std::filesystem::path& routeFile, std::filesystem::path& file) {
    Controls controls;
    controls.loadDefaults();
    file = cfg.get("controls", "file");
    if (file.empty()) file = Controls::findOpenBveControls();
    if (!file.empty()) {
        if (controls.loadFile(file)) log::info("Controls: {}", file.string());
        else log::warn("Controls file {} unreadable, using openBVE defaults", file.string());
    } else {
        log::info("Controls: openBVE defaults");
    }
    // route / train specific additions (e.g. extra safety-system keys) on top of the above
    for (const auto& f : Controls::findContentControls(trainFolder, routeFile))
        if (const int n = controls.mergeFile(f)) log::info("Controls: +{} bindings from {}", n, f.string());
    return controls;
}

void addTerrain(Route& route, ObjectLibrary& lib, const Config& cfg, const LaunchOptions& opt, ThreadPool* pool) {
    if (!cfg.getBool("terrain", "enabled", true)) return;
    const auto file = contentFile(opt.terrain, opt.route, findTerrainFile);
    if (file.empty()) return;
    const auto t0 = std::chrono::steady_clock::now();
    const auto settings = loadTerrainSettings(file, route);
    const auto built = settings ? buildTerrain(route, lib, *settings, file.parent_path(), pool) : Expected<TerrainStats>(Unexpected(settings.error()));
    if (!built) {
        log::error("Terrain {}: {}", pathString(file), built.error());
        return;
    }
    const TerrainStats& st = *built;
    log::info("Terrain: {} tiles, {} generated tunnels ({:.1f} km), route tunnels {:.1f} km, {} bridges, {} buildings in {} cells, DEM {} tiles ({} downloaded, {} missing), {:.1f} s",
              st.tiles, st.tunnels, st.tunnelLength / 1000.0, st.routeTunnelLength / 1000.0, st.bridges, st.buildings, st.buildingCells, st.demTiles, st.demDownloaded, st.demMissing,
              std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
}

void addWorldTerrain(world::WorldRun& run, ObjectLibrary& lib, const Config& cfg, const LaunchOptions& opt, double geoidHeight) {
    if (!cfg.getBool("terrain", "enabled", true)) return;
    const auto file = contentFile(opt.terrain, opt.route, findTerrainFile);
    if (file.empty()) return;
    // the settings without anchors: the world knows where it lies
    Route placed;
    placed.mapAnchors = {{0.0, run.startPlace.lat, run.startPlace.lon, 0.0}, {1.0, run.startPlace.lat, run.startPlace.lon, 0.0}};
    const auto settings = loadTerrainSettings(file, placed);
    if (!settings) return log::error("Terrain {}: {}", pathString(file), settings.error());
    const auto t0 = std::chrono::steady_clock::now();
    auto built = world::WorldTerrain::create(*run.track, lib, *settings, file.parent_path(), geoidHeight);
    if (!built) return log::error("Terrain {}: {}", pathString(file), built.error());
    run.terrain = std::move(*built);
    run.scene->setTerrain(run.terrain.get());
    log::info("Terrain (world): {:.1f} s", std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
}

void loadFonts(const Config& cfg) {
    if (const std::string font = cfg.get("display", "font", ""); !font.empty() && !phx::ui::fonts().addFace(font)) log::warn("UI font not readable: {}", font);
    phx::ui::fonts().addSystemFaces();
    if (!phx::ui::fonts().available()) log::warn("No TrueType font found: using the built-in bitmap font (ASCII only)");
}

const TrainDef* TrainFleet::get(const std::filesystem::path& folder) {
    if (folder.empty() || folder == playerFolder_) return &player_;
    if (const auto it = byFolder_.find(folder); it != byFolder_.end()) return it->second;
    auto loaded = loadTrain(folder, lib_);
    if (!loaded) {
        log::error("Traffic train {}: {}", pathString(folder), loaded.error());
        return byFolder_[folder] = nullptr;
    }
    TrainDef& def = defs_.emplace_back(std::move(*loaded));
    renderer_.pinTrafficTrain(def);
    return byFolder_[folder] = &def;
}

void addTraffic(Simulation& sim, TrainFleet& fleet, const Config& cfg, const LaunchOptions& opt) {
    sim.mesoDistance = std::max(0.0, cfg.getNumber("simulation", "mesoDistance", 2500.0));
    // a meso train's cars are posed (no physics) within the view distance; full physics only near,
    // where its motion is seen in detail (at most 2.5 km beyond 2 km of view)
    const double view = cfg.getNumber("render", "viewDistance", 32000.0);
    if (sim.mesoDistance > 0.0) sim.mesoDistance = std::max(sim.mesoDistance, std::min(view, 2000.0) + 500.0);
    sim.poseDistance = view + 500.0;
    if (!cfg.getBool("simulation", "traffic", true)) return;
    TrafficConfig tc;
    if (const auto file = contentFile(opt.traffic, opt.route, findTrafficFile); !file.empty()) {
        if (auto loaded = loadTrafficConfig(file)) {
            tc = std::move(*loaded);
            log::info("Traffic: {} ({} trains)", pathString(file), tc.trains.size());
        } else {
            log::error("Traffic {}: {}", pathString(file), loaded.error());
        }
    }
    if (tc.routeIntervals)
        for (std::size_t i = 0; i < sim.route.runIntervals.size(); ++i) {
            TrafficEntry e;
            e.options.interval = sim.route.runIntervals[i];
            e.options.name = std::format("RunInterval {}", i + 1);
            tc.trains.push_back(std::move(e));
        }
    for (const TrafficEntry& e : tc.trains)
        if (const TrainDef* def = fleet.get(e.trainFolder)) sim.addTraffic(*def, e.options); // else: logged, skipped
}

void setupTrainProtection(Simulation& sim, const Config& cfg, const LaunchOptions& opt, const std::filesystem::path& trainFolder) {
    // [simulation] safety = auto | builtin | plugin; auto: built-in when safety.json exists
    std::string mode = cfg.get("simulation", "safety", "auto");
    std::filesystem::path file = resolvePath(trainFolder, "safety.json");
    if (opt.safety == "none") mode = "plugin";
    else if (!opt.safety.empty()) mode = "builtin", file = opt.safety;
    if (mode == "builtin" || (mode == "auto" && !file.empty())) {
        auto config = file.empty() ? Expected<safety::SafetyConfig>(safety::defaultConfig()) : safety::loadConfig(file);
        if (!config) {
            log::error("{}: {}", file.string(), config.error());
            config = safety::defaultConfig();
        }
        sim.onboard = std::make_unique<safety::Onboard>(*config);
        std::string names;
        for (safety::System s : config->systems) names += std::string(names.empty() ? "" : " + ") + std::string(safety::label(s));
        sim.pluginStatus = "built-in " + names;
        log::info("Train protection: built-in {}", names);
    } else if (cfg.getBool("simulation", "plugins", true)) {
        if (sim.startPlugin(pluginHostPath())) log::info("Plugin: {}", sim.pluginStatus);
        else log::warn("Plugin: {}", sim.pluginStatus);
    } else {
        sim.pluginStatus = "plugins disabled ([simulation] plugins = false)";
    }
}

std::unique_ptr<Cab> loadCab(ObjectLibrary& lib, Simulation& sim, Renderer& renderer, const Config& cfg, const LaunchOptions& opt,
                             const std::filesystem::path& trainFolder) {
    std::filesystem::path file = opt.cab;
    if (file.empty() && cfg.getBool("simulation", "cab3d", true)) file = resolvePath(trainFolder, "cab.json");
    if (file.empty() || file == "none") return nullptr;
    auto loaded = Cab::load(file, lib, sim);
    if (!loaded) {
        log::error("Cab {}: {} (using the openBVE cab)", pathString(file), loaded.error());
        return nullptr;
    }
    renderer.setCab(loaded->get());
    log::info("Cab: {} ({}, {} elements)", (*loaded)->name(), pathString(file), (*loaded)->elementCount());
    return std::move(*loaded);
}

Expected<std::unique_ptr<net::SessionClient>> connectSession(const LaunchOptions& opt, TrainFleet& fleet) {
    if (opt.connect.empty()) return std::unique_ptr<net::SessionClient>();
    auto pin = net::parseInviteLink(opt.connect);
    if (!pin) return Unexpected("--connect: " + pin.error());
    if (!pin->fingerprint) log::warn("Multiplayer: no certificate fingerprint in the link: trusting the server on first use");
    if (pin->echConfigList.empty()) log::warn("Multiplayer: no ECH config in the link: the server name is visible on the network");
    const std::filesystem::path& ours = fleet.playerFolder();
    net::Hello hello;
    hello.name = opt.playerName;
    hello.role = opt.dispatcher ? net::Role::Dispatcher : net::Role::Driver;
    // a compiled world: its infraHash and drive (the file names its packages by local paths)
    if (isWorldFile(opt.route)) {
        const auto h = worldRouteHash(opt.route);
        if (!h) return Unexpected("Multiplayer: " + h.error());
        hello.routeHash = *h;
    } else {
        hello.routeHash = net::fileHash(opt.route);
    }
    hello.trainFolder = ours.filename().string();
    if (const char* pw = std::getenv("OTS_PASSWORD")) hello.password = pw; // not on the command line
    auto s = net::SessionClient::connect(*pin, std::move(hello));
    if (!s) return Unexpected("Multiplayer: " + s.error());
    net::SessionClient& session = **s;
    session.onLog = [](std::string_view m) { log::info("Multiplayer: {}", m); };
    session.trainFor = [&fleet, ours](const net::PlayerInfo& p) -> const TrainDef* {
        // a folder name next to ours, nothing else (never a path chosen by a peer)
        const std::string& n = p.trainFolder;
        const bool plain = !n.empty() && n != "." && n != ".." && n.find_first_of("/\\:") == std::string::npos;
        if (!plain || n == ours.filename().string()) return &fleet.player();
        const std::filesystem::path folder = ours.parent_path() / std::filesystem::path(std::u8string(n.begin(), n.end()));
        const TrainDef* d = std::filesystem::is_directory(folder) ? fleet.get(folder) : nullptr;
        return d ? d : &fleet.player(); // not installed here: drawn as ours
    };
    session.onRadio = [](const net::RadioText& r) { log::info("Radio from {}: {}", r.from, r.text); };
    log::info("Multiplayer: connecting to {}:{}", pin->host, pin->port);
    return std::move(*s);
}

} // namespace ots
