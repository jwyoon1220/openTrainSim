#pragma once
// Compiled object pack (.otsassets; docs/world-compile.md "컴파일된 모델"): a package's assets/
// models compiled once, with the world, into one binary file, so the runtime reads them without
// parsing text.
//
//  * Static objects (openBVE CSV, B3D, X): the built mesh itself — each part's material and its
//    vertices and indices (16-bit where they fit), bounds. Loading is copying arrays.
//  * Animated objects (.animated): the parts, their state objects (package paths, compiled in
//    the same pack) and every function as bytecode (FunctionScript's instructions: op, argument
//    count, variable, constant), so no expression is parsed at run time.
//  * Paths inside (textures, states) are package-relative; the reader resolves them against the
//    package's directory. Textures stay image files (the texture cache compresses them).
//
// File: "OTSA", version, entry count, a string pool, then the entries (path, kind, bytes). The
// same input gives the same bytes (entries in path order).
#include "bve/Object.hpp"
#include "util/Expected.hpp"

#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace ots {

class ObjectLibrary;

inline constexpr unsigned kAssetPackVersion = 1;

struct AssetPackStats {
    std::size_t objects = 0, animated = 0, failed = 0;
    std::size_t sourceBytes = 0, packBytes = 0;
    std::vector<std::string> problems;
};

// Compiles every model under `root`/assets/ (CSV, B3D, X, animated) into pack bytes.
[[nodiscard]] std::string buildAssetPack(const std::filesystem::path& root, AssetPackStats& stats);

// The compiled pack of the package at `root` (a directory holding assets/), made when the world is
// compiled: `root`/assets.otsassets if the package ships one (used as it is), else one in
// `cacheDir` named by a hash of the asset files' paths, sizes and times, built and written there
// when missing. With `intoPackage` it is (re)built into `root`/assets.otsassets instead — a
// package can then be shipped with it. None: no models under assets/.
class AssetPack;
struct AssetPackRequest {
    std::filesystem::path root, cacheDir;
    bool intoPackage = false;
};
Expected<std::shared_ptr<AssetPack>> ensureAssetPack(const AssetPackRequest& req, AssetPackStats* stats = nullptr);

class AssetPack {
public:
    // `root`: the package directory the pack's paths are relative to.
    static Expected<std::shared_ptr<AssetPack>> open(std::string bytes, std::filesystem::path root);
    static Expected<std::shared_ptr<AssetPack>> openFile(const std::filesystem::path& file, std::filesystem::path root);
    [[nodiscard]] const std::filesystem::path& root() const { return root_; }
    [[nodiscard]] std::size_t size() const { return entries_.size(); }
    // The entry for an absolute path under root (none: not in this pack).
    [[nodiscard]] bool has(const std::filesystem::path& path) const;
    Expected<StaticMesh> mesh(const std::filesystem::path& path) const;
    // State objects are interned into `lib` by their absolute paths (and load from this pack too).
    Expected<AnimatedDef> animated(const std::filesystem::path& path, ObjectLibrary& lib) const;

private:
    struct Entry {
        u8 kind = 0; // 0 static, 1 animated
        std::size_t offset = 0, size = 0;
    };
    [[nodiscard]] const Entry* find(const std::filesystem::path& path) const;
    std::string bytes_;
    std::filesystem::path root_;
    std::vector<std::string> strings_;
    std::unordered_map<std::string, Entry> entries_; // package path → entry
};

} // namespace ots
