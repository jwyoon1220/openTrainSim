#pragma once
// Building a run from the launch options and the config: render settings, controls, terrain,
// AI trains, train protection, the 3D cab, the multiplayer session, fonts.
#include "bve/Controls.hpp"
#include "game/Game.hpp"
#include "render/Renderer.hpp"
#include "util/Config.hpp"

#include <deque>
#include <filesystem>
#include <map>
#include <memory>

namespace ots {
class ThreadPool;
namespace world {
struct WorldRun;
}

namespace net {
class SessionClient;
}

RenderSettings renderSettingsFrom(const Config& cfg);
// The sky's place from the route when it knows where it lies (Route::mapAnchors).
RenderSettings withRoutePlace(RenderSettings rset, const Route& route);
// openBVE controls (the configured file, else the user's openBVE one, else defaults) plus the
// route's and train's additions. `file` is set to the file used (empty: defaults).
Controls loadControls(const Config& cfg, const std::filesystem::path& trainFolder, const std::filesystem::path& routeFile, std::filesystem::path& file);
// The DEM terrain for the route (<route>.terrain.json or --terrain).
void addTerrain(Route& route, ObjectLibrary& lib, const Config& cfg, const LaunchOptions& opt, ThreadPool* pool = nullptr);
// World mode: the terrain around the compiled railway (<world>.terrain.json), streamed with its scene.
// `geoidHeight`: NaN = estimated.
void addWorldTerrain(world::WorldRun& run, ObjectLibrary& lib, const Config& cfg, const LaunchOptions& opt, double geoidHeight);
// UI font: the configured file, then the system faces (Latin + Korean).
void loadFonts(const Config& cfg);

// Train types of the AI and remote trains: the player's, or others loaded once per folder
// (stable addresses: TrainSim keeps a reference).
class TrainFleet {
public:
    TrainFleet(ObjectLibrary& lib, Renderer& renderer, const TrainDef& player, std::filesystem::path playerFolder)
        : lib_(lib), renderer_(renderer), player_(player), playerFolder_(std::move(playerFolder)) {}
    const TrainDef* get(const std::filesystem::path& folder); // null: not loadable (logged)
    [[nodiscard]] const TrainDef& player() const { return player_; }
    [[nodiscard]] const std::filesystem::path& playerFolder() const { return playerFolder_; }

private:
    ObjectLibrary& lib_;
    Renderer& renderer_;
    const TrainDef& player_;
    std::filesystem::path playerFolder_;
    std::deque<TrainDef> defs_;
    std::map<std::filesystem::path, const TrainDef*> byFolder_;
};

// <route>.traffic.json and the route's Route.RunInterval trains (before Simulation::start()).
void addTraffic(Simulation& sim, TrainFleet& fleet, const Config& cfg, const LaunchOptions& opt);
// Built-in Korean devices (<train>/safety.json) or the openBVE plugin.
void setupTrainProtection(Simulation& sim, const Config& cfg, const LaunchOptions& opt, const std::filesystem::path& trainFolder);
// The 3D cab (cab.json), null: the openBVE cab.
std::unique_ptr<Cab> loadCab(ObjectLibrary& lib, Simulation& sim, Renderer& renderer, const Config& cfg, const LaunchOptions& opt,
                             const std::filesystem::path& trainFolder);
// --connect: joins the server. Null without --connect; an error when it fails.
Expected<std::unique_ptr<net::SessionClient>> connectSession(const LaunchOptions& opt, TrainFleet& fleet);

} // namespace ots
