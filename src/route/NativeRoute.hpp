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
// Any of them by file name: a compiled world's drive (*.world.json, route/WorldRoute.hpp), a
// native route (*.route.json) or an openBVE route.
[[nodiscard]] Expected<LoadedRoute> loadAnyRoute(const std::filesystem::path& file, ObjectLibrary& lib, const RouteLoadOptions& opt = {});

} // namespace ots
