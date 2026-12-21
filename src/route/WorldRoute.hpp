#pragma once
// Driving a compiled world (docs/world-compile.md "세계 달리기"): a world file (<name>.world.json)
// with a "drive" section names two track positions; the world is compiled (through the cache),
// the path between them found (rail::findPath), and the path written as a native route
// (<name>.route.json, docs/route-format.md) — its horizontal and vertical elements, speed
// limits, train protection, stations (the facilities' platforms along it), signals, and the
// tracks beside it (sidings, loops, a second track: surveyed tracks with native turnouts and
// crossovers where they join) — which is then built like any native route. The game, AI, CTC
// and HUD run it as rail 0; the turnouts can be thrown to run onto the tracks beside it.
//
// Not carried over: tracks that leave the path's side (beyond 60 m, or more than 30° off its
// direction: branch lines, crossing lines), and the heights of the tracks beside it.
#include "bve/Route.hpp"
#include "rail/Frame.hpp"

#include <string>
#include <string_view>
#include <optional>
#include <tuple>
#include <utility>
#include <vector>

namespace ots {

[[nodiscard]] bool isWorldFile(const std::filesystem::path& file);

struct WorldRouteText {
    std::string json;                  // the native route
    std::vector<std::string> warnings; // compile and path warnings
    // The path on the map: (route position, geodetic) every 25 m and at its end, and its start
    // direction (degrees from north: the route's +z).
    std::vector<std::pair<double, rail::Geodetic>> trace;
    double startAzimuth = 0.0;
    // The line rail 0 runs along and its chainage, from where it changes (Route::chainageSpans)
    std::vector<ChainageSpan> chainage;
    // The world's interlocking routes as the native route will have them: switches by the
    // position of their toe (track position, offset of the track there), the entry signal by
    // its position on rail 0 (loadWorldRoute matches them to the built route).
    struct RouteLink {
        std::string name;
        std::optional<double> entry;                          // rail 0 position of the entry signal
        std::vector<std::tuple<double, double, bool>> switches; // (at, offset, reverse)
        std::vector<std::size_t> conflicts;                   // indices into routes
        std::vector<std::tuple<std::string, double, double>> path; // (track name, from, to) from the entry signal on
    };
    std::vector<RouteLink> routes;
    // What a multiplayer session must agree on (Hello::routeHash): the compiled world's
    // infraHash, the drive (from, to, vehicle) and this converter's version — not file paths.
    u64 hash = 0;
};

// The native route for a world file's "drive"; `cacheDir` empty: compile without the cache.
// `locale` names the signals (empty: the drive's "locale", else ko_kr).
[[nodiscard]] Expected<WorldRouteText> worldRouteJSON(const std::filesystem::path& worldFile, const std::filesystem::path& cacheDir = {}, std::string_view locale = {});

// Builds it (loadAnyRoute uses this for *.world.json), caching in the user cache directory.
// Route::mapAnchors gets the path on the map every 250 m (terrain anchors, the sky's place),
// Route::mapAzimuth its start direction.
[[nodiscard]] Expected<LoadedRoute> loadWorldRoute(const std::filesystem::path& worldFile, ObjectLibrary& lib, const RouteLoadOptions& opt = {});

// WorldRouteText::hash of a world file (compiles it through the user cache); a world without
// "drive" (run directly, the world runtime): from its infraHash alone.
[[nodiscard]] Expected<u64> worldRouteHash(const std::filesystem::path& worldFile);

} // namespace ots
