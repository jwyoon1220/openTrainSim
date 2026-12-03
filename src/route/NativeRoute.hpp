#pragma once
// openTrainSim's own route format (<name>.route.json): the line described as data —
// alignment, grades, stations, block signals, speed limits, train-protection zones — and
// built into the same Route the openBVE parser produces, with procedural track, signals and
// platforms (no external objects needed). Format: docs/route-format.md.
#include "bve/Route.hpp"
#include "util/JSON.hpp"

namespace ots {

[[nodiscard]] bool isNativeRoute(const std::filesystem::path& file);
[[nodiscard]] Expected<LoadedRoute> loadNativeRoute(const std::filesystem::path& file, ObjectLibrary& lib, const RouteLoadOptions& opt = {});
// The same from parsed JSON; `file` names it (messages, relative paths such as "packages").
[[nodiscard]] Expected<LoadedRoute> buildNativeRoute(const JSON& j, const std::filesystem::path& file, ObjectLibrary& lib, const RouteLoadOptions& opt = {});
// The native route's meshes, for others that draw the same things (the world runtime): the Korean
// colour-light signal head for an aspect (0 R … 4 G; faces −z, mast at the origin) and one 10 m
// piece of side platform (its edge at x 0, extending to `side`).
StaticMesh nativeSignalMesh(int aspect);
StaticMesh nativePlatformPiece(int side, double height, double width, bool canopy);

// Any of them by file name: a compiled world's drive (*.world.json, route/WorldRoute.hpp), a
// native route (*.route.json) or an openBVE route.
[[nodiscard]] Expected<LoadedRoute> loadAnyRoute(const std::filesystem::path& file, ObjectLibrary& lib, const RouteLoadOptions& opt = {});

} // namespace ots
