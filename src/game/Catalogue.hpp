#pragma once
// Content catalogue for the main menu: the routes and trains found under the data folders
// (openBVE layout: <data>/Railway/Route/*.csv|*.rw, <data>/Train/<name>/train.dat, and
// openTrainSim's own *.route.json and compiled worlds' *.world.json anywhere).
#include <filesystem>
#include <string>
#include <vector>

namespace ots {

class Config;

struct RouteEntry {
    std::filesystem::path file;
    std::string name;        // file name without extension
    std::string comment;     // Route.Comment
    std::filesystem::path image; // Route.Image (empty: none)
    std::string trainHint;   // Train.Folder
    bool native = false;     // *.route.json (or a compiled world's drive)
    bool world = false;      // *.world.json with a "drive" (route/WorldRoute.hpp)
};

struct TrainEntry {
    std::filesystem::path folder;
    std::string name;        // folder name
    std::string description; // first line of train.txt
    std::filesystem::path image; // train.png
};

struct Catalogue {
    std::vector<std::filesystem::path> roots;
    std::vector<RouteEntry> routes;
    std::vector<TrainEntry> trains;
};

// [content] dataDir, else data/ next to the executable, its parent, or the working directory.
std::vector<std::filesystem::path> dataRoots(const Config& cfg);
Catalogue scanContent(const std::vector<std::filesystem::path>& roots);
// Route header only (comment, image, train folder); false: not a route file (e.g. an object CSV).
bool readRouteHeader(const std::filesystem::path& file, RouteEntry& out);

} // namespace ots
