#pragma once
// Opening a compiled world to run it directly (the world runtime; docs/world-compile.md "세계
// 모드"): the world compiled through the cache, the start of the player's train, the shared track
// state (switches, anchor), the player's follower and the partitioned scene.
#include "world/WorldControl.hpp"
#include "world/WorldFollower.hpp"
#include "world/WorldScene.hpp"
#include "world/WorldSignals.hpp"
#include "world/WorldTerrain.hpp"

#include "i18n/Catalog.hpp"
#include "rail/Save.hpp"
#include "util/Expected.hpp"

#include <filesystem>
#include <memory>
#include <string_view>

namespace ots::world {

struct WorldRun {
    std::unique_ptr<rail::RailSnapshot> snapshot;
    std::unique_ptr<WorldTrack> track;
    std::unique_ptr<WorldFollower> player;
    std::unique_ptr<WorldScene> scene;
    std::unique_ptr<WorldSignals> signals;
    std::unique_ptr<rail::Interlocking> interlocking; // routes set from the CTC
    std::unique_ptr<WorldControl> control;
    std::unique_ptr<WorldTerrain> terrain; // null: none (game/Setup addWorldTerrain)
    rail::DirectedTrackPosition start; // the player's front
    rail::Geodetic startPlace;         // where it is on the map (sky, anchor)
    // for saves (world/WorldSave): the world file's settings, the packages with their versions,
    // their migrations
    content::WorldConfig config;
    std::vector<std::pair<content::Address, content::Version>> packages;
    rail::Migrations migrations;
    // display names (the packages' language files) and each line reference's origin (lines.json
    // "references[].origin"), for the kilometre post on the HUD
    i18n::Catalog catalog;
    std::map<std::pair<content::Address, std::string>, content::Address> referenceOrigins;
};

// `start`: a facility address (its first platform: the front 10 m before its far end, facing
// along the edge), or an edge position "<facility>:edge.<name>@<m>[:backward]". `cacheDir` empty:
// compile without the cache.
[[nodiscard]] Expected<std::unique_ptr<WorldRun>> openWorld(const std::filesystem::path& worldFile, std::string_view start, ObjectLibrary& lib,
                                                            const std::filesystem::path& cacheDir = {});

} // namespace ots::world
