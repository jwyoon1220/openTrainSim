#pragma once
// Content package manifests and their load order (docs/railway-world-architecture-spec.md §5.3).
//
//   { "format": "ots-package", "formatVersion": 1, "id": "kr.national.package.guro_infra",
//     "version": "1.0.0", "type": "infrastructure", "defaultLocale": "ko_kr",
//     "provides": ["kr.national.station.guro"],
//     "extends": [{ "resource": "kr.national.station.seoul", "components": ["platforms"] }],
//     "implements": [{ "resource": "…", "components": [ … ] }],
//     "requires": [{ "id": "kr.national.package.korea_macro", "version": ">=1.0.0 <2.0.0" }],
//     "schema": { "topology": 1 } }
#include "content/Address.hpp"
#include "util/JSON.hpp"

#include <array>
#include <map>
#include <string>
#include <vector>

namespace ots::content {

using Version = std::array<int, 3>; // major.minor.patch

Expected<Version> parseVersion(std::string_view text);

// A version range: every term must hold ("=1.2.0", ">=1.0.0 <2.0.0").
struct VersionRange {
    enum class Op : unsigned char { Eq, Ge, Lt };
    std::vector<std::pair<Op, Version>> terms;
    [[nodiscard]] bool contains(const Version& v) const;
};
Expected<VersionRange> parseVersionRange(std::string_view text);

struct Manifest {
    Address id; // a `package` resource
    Version version{};
    std::string type; // world, macro, infrastructure, signaling, terrain, scenery, localization, rolling_stock, scenario
    std::string defaultLocale;
    std::vector<Address> provides;
    struct Components {
        Address resource;
        std::vector<std::string> components;
    };
    std::vector<Components> extends, implements;
    struct Requirement {
        Address id;
        VersionRange range;
    };
    std::vector<Requirement> requires_;
    std::map<std::string, int> schema;
};

// Checks the manifest's fields (format, version, address kinds, known package type).
Expected<Manifest> parseManifest(const JSON& j);

// The packages to load, in order: every package after the ones it requires, ties broken by
// package address (the same set loads the same way everywhere). A package whose requirement is
// missing, out of range or in a cycle is left out with every package that depends on it, and
// reported; nothing is loaded partly. Two packages with one id, or two providing one resource,
// are reported and both left out.
struct Resolution {
    std::vector<std::size_t> order; // indices into the manifests
    std::vector<std::string> problems;
};
[[nodiscard]] Resolution resolvePackages(const std::vector<Manifest>& manifests);

} // namespace ots::content
