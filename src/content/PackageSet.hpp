#pragma once
// A set of content packages ready to compile (docs/railway-world-architecture-spec.md §5, §6.1):
// each package's source opened (a directory or a .otspkg archive), its manifest read, and the
// set put in load order (resolvePackages). Also the world settings (world.json) that name the
// packages and choose among alternative implementations (§5.4), and an in-memory source for
// built-in content and tests.
//
// world.json: { "format": "ots-world", "formatVersion": 1,
//               "packages": [ "relative/or/absolute/dir", "x.otspkg" ],
//               "select": { "<resource>": "<package id>" }, "scenarios": [ "<package id>" ] }
#include "content/Macro.hpp"
#include "content/Package.hpp"
#include "content/Source.hpp"

#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace ots::content {

// Files held in memory (built-in content, tests). Paths are checked like a directory's.
class MemorySource final : public Source {
public:
    explicit MemorySource(std::string name, std::map<std::string, std::string> files = {}) : name_(std::move(name)), files_(std::move(files)) {}
    void put(std::string path, std::string text) { files_[std::move(path)] = std::move(text); }
    [[nodiscard]] Expected<std::vector<std::string>> list() const override;
    [[nodiscard]] Expected<std::string> read(std::string_view path) const override;
    [[nodiscard]] std::string describe() const override { return name_; }

private:
    std::string name_;
    std::map<std::string, std::string> files_;
};

// Opens a directory, or a .otspkg archive (by its extension).
Expected<std::unique_ptr<Source>> openSource(const std::filesystem::path& path);

struct LoadedPackage {
    Manifest manifest;
    std::unique_ptr<Source> source;
    std::vector<std::string> files; // sorted
};

struct PackageSet {
    std::vector<LoadedPackage> packages; // in load order
    std::vector<std::string> problems;   // packages left out (bad manifest, missing requirement …)
    [[nodiscard]] const LoadedPackage* find(const Address& id) const;
};

// Reads the manifests of `sources` and orders them; packages that cannot load are reported in
// `problems` and left out.
[[nodiscard]] PackageSet loadPackageSet(std::vector<std::unique_ptr<Source>> sources);

// Every package's macro.json and lines.json, in load order.
void readMacroNetwork(const PackageSet& set, MacroNetwork& net, Report& report);

// A file of a package parsed as JSON (comments and trailing commas allowed); `where` names it.
Expected<JSON> readJSON(const Source& src, std::string_view path);

struct WorldConfig {
    std::vector<std::filesystem::path> packages; // resolved against the world file's directory
    std::map<Address, Address> select;          // resource → the package implementing it
    std::vector<Address> scenarios;
};
Expected<WorldConfig> parseWorld(const JSON& j, const std::filesystem::path& base);
Expected<WorldConfig> loadWorld(const std::filesystem::path& file);

} // namespace ots::content
