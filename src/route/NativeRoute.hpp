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
// 입환신호기 (shunting signal): a dwarf beside the track (faces −z, its post at the origin), two
// white lamps of three lit: level for stop, at 45° for proceed (등열식).
StaticMesh nativeShuntSignalMesh(bool proceed);
// 선번호표지: the track number plate under a starting signal's head (digits only, signalMesh's frame).
StaticMesh nativeTrackNumberMesh(const std::string& digits);
// 표지: a trackside sign by kind (neutral_warning, neutral_off, neutral_on, stop, speed with its
// km/h as text, buffer), facing −z; signs other than the buffer stop stand on a post at the origin.
StaticMesh nativeSignMesh(const std::string& kind, const std::string& text);
StaticMesh nativePlatformPiece(int side, double height, double width, bool canopy);
// 승강장 조명주: a lamp post standing on the platform (origin at its foot), its arm reaching
// kPlatformLampArm m towards the track (−side × right) to a lamp head that glows warm white;
// the light itself is the renderer's (a lamp at nativePlatformLampHead).
StaticMesh nativePlatformLamp(int side);
inline constexpr double kPlatformLampHeight = 4.2, kPlatformLampArm = 1.0;
// 거리표: a km post (`major`, the whole km) or a metre post (the hundreds digit), white with black
// digits on both faces; the post at the origin, plate square to the track.
[[nodiscard]] StaticMesh nativeKmPostMesh(int number, bool major);
struct KmPost {
    double km;  // its chainage
    bool major; // a km post, else a metre post (every 200 m)
    int number; // what it shows: the km, or the hundreds digit (2 4 6 8)
};
// The posts within a chainage range (either order), ascending.
[[nodiscard]] std::vector<KmPost> kmPostsBetween(double fromKm, double toKm);
// Its mesh as a procedural object (one per number).
[[nodiscard]] ObjectId kmPostObject(ObjectLibrary& lib, const KmPost& p);

// Any of them by file name: a compiled world's drive (*.world.json, route/WorldRoute.hpp), a
// native route (*.route.json) or an openBVE route.
[[nodiscard]] Expected<LoadedRoute> loadAnyRoute(const std::filesystem::path& file, ObjectLibrary& lib, const RouteLoadOptions& opt = {});

} // namespace ots
