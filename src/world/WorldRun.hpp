#pragma once
// Opening a compiled world to run it directly (the world runtime; docs/world-compile.md "세계
// 모드"): the world compiled through the cache, the start of the player's train, the shared track
// state (switches, anchor), the player's follower and the partitioned scene.
#include "world/WorldFollower.hpp"
#include "world/WorldScene.hpp"
#include "world/WorldSignals.hpp"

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
    rail::DirectedTrackPosition start; // the player's front
    rail::Geodetic startPlace;         // where it is on the map (sky, anchor)
};

// `start`: a facility address (its first platform: the front 10 m before its far end, facing
// along the edge), or an edge position "<facility>:edge.<name>@<m>[:backward]". `cacheDir` empty:
// compile without the cache.
[[nodiscard]] Expected<std::unique_ptr<WorldRun>> openWorld(const std::filesystem::path& worldFile, std::string_view start, ObjectLibrary& lib,
                                                            const std::filesystem::path& cacheDir = {});

} // namespace ots::world
