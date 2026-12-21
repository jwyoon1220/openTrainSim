#pragma once
// A set of content packages ready to compile (docs/railway-world-architecture-spec.md §5, §6.1):
// each package's source opened (a directory or a .otspkg archive), its manifest read, and the
// set put in load order (resolvePackages). Also the world settings (world.json) that name the
// packages and choose among alternative implementations (§5.4), and an in-memory source for
// built-in content and tests.
//
// world.json: { "format": "ots-world", "formatVersion": 1,
//               "packages": [ "relative/or/absolute/dir", "x.otspkg" ],
//               "select": { "<resource>": "<package id>" }, "scenarios": [ "<package id>" ],
//               "operator": { … OperatorRules (docs/world-compile.md "운영 규칙") } }
#include "content/Macro.hpp"
#include "content/Package.hpp"
#include "content/Source.hpp"

#include <array>
#include <filesystem>
#include <limits>
#include <map>
#include <memory>
#include <optional>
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

// How the world's railway is run: its operator's rules and sounds (world.json "operator"; route
// content, not the game's: another country's world brings its own). Without it, neutral defaults.
struct OperatorRules {
    // the AI drivers' speed at each signal aspect (0 stop … 4 clear), m/s; infinity: the line's
    // (the default: Korean 5-aspect ATS representative speeds, 정지 0 · 경계 25 · 주의 45 · 감속 65 · 진행)
    std::array<double, 5> aspectSpeed{0.0, 25.0 / 3.6, 45.0 / 3.6, 65.0 / 3.6, std::numeric_limits<double>::infinity()};
    // Optional overrides by aspect count and semantic aspect number.
    std::array<std::array<std::optional<double>, 5>, 6> aspectSpeedByKinds{};
    [[nodiscard]] double speedFor(int kinds, int aspect) const {
        if (aspect < 0 || aspect >= 5) return 0.0;
        if (kinds >= 2 && kinds <= 5 && aspectSpeedByKinds[kinds][aspect]) return *aspectSpeedByKinds[kinds][aspect];
        return aspectSpeed[aspect];
    }
    // a train held at an entry signal no route of its way leads from: the dispatcher lets it pass
    // after `permitWait` s, then it runs `permitDistance` m at `permitSpeed` m/s (운전 허가)
    double permitWait = 20.0, permitDistance = 600.0, permitSpeed = 25.0 / 3.6;
    // platform screen doors: their recordings (empty: the game's synthesised door and chime)
    std::filesystem::path screenDoorOpen, screenDoorClose, screenDoorChime;
    // a commuter train (전철) closing its doors: the announcement in its cars (empty: none)
    std::filesystem::path doorChime;
    // a train about to run through a station: the platform's announcement, by direction (empty: none)
    std::filesystem::path passingUp, passingDown;
};

struct WorldConfig {
    std::vector<std::filesystem::path> packages; // resolved against the world file's directory
    OperatorRules rules;
    std::map<Address, Address> select;          // resource → the package implementing it
    std::vector<Address> scenarios;
};
Expected<WorldConfig> parseWorld(const JSON& j, const std::filesystem::path& base);
Expected<WorldConfig> loadWorld(const std::filesystem::path& file);

} // namespace ots::content
