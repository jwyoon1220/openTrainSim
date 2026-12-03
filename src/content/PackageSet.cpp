#include "content/PackageSet.hpp"

#include "content/Zip.hpp"

#include <algorithm>
#include <format>

namespace ots::content {

Expected<std::vector<std::string>> MemorySource::list() const {
    std::vector<std::string> out;
    for (const auto& [path, text] : files_)
        if (isPackagePath(path)) out.push_back(path);
    return out; // std::map: already sorted by bytes
}

Expected<std::string> MemorySource::read(std::string_view path) const {
    if (!isPackagePath(path)) return Unexpected(std::format("{}: '{}' is not a package path", name_, path));
    const auto it = files_.find(std::string(path));
    if (it == files_.end()) return Unexpected(std::format("{}: no file '{}'", name_, path));
    return it->second;
}

Expected<std::unique_ptr<Source>> openSource(const std::filesystem::path& path) {
    if (path.extension() == ".otspkg") {
        auto z = ZipSource::open(path);
        if (!z) return Unexpected(z.error());
        return std::unique_ptr<Source>(std::move(*z));
    }
    std::error_code ec;
    if (!std::filesystem::is_directory(path, ec)) return Unexpected(std::format("{}: not a package directory or .otspkg", path.string()));
    return std::unique_ptr<Source>(std::make_unique<DirSource>(path));
}

Expected<JSON> readJSON(const Source& src, std::string_view path) {
    const auto text = src.read(path);
    if (!text) return Unexpected(text.error());
    auto j = JSON::parse(*text);
    if (!j) return Unexpected(std::format("{}/{}: {}", src.describe(), path, j.error()));
    return j;
}

const LoadedPackage* PackageSet::find(const Address& id) const {
    for (const LoadedPackage& p : packages)
        if (p.manifest.id == id) return &p;
    return nullptr;
}

PackageSet loadPackageSet(std::vector<std::unique_ptr<Source>> sources) {
    PackageSet set;
    std::vector<Manifest> manifests;
    std::vector<std::unique_ptr<Source>> kept;
    for (auto& src : sources) {
        const auto j = readJSON(*src, "manifest.json");
        auto m = j ? parseManifest(*j) : Expected<Manifest>(Unexpected(j.error()));
        if (!m) {
            set.problems.push_back(std::format("{}: {}", src->describe(), m.error()));
            continue;
        }
        manifests.push_back(std::move(*m));
        kept.push_back(std::move(src));
    }
    const Resolution res = resolvePackages(manifests);
    set.problems.insert(set.problems.end(), res.problems.begin(), res.problems.end());
    for (const std::size_t i : res.order) {
        auto files = kept[i]->list();
        if (!files) {
            set.problems.push_back(files.error());
            continue;
        }
        set.packages.push_back({std::move(manifests[i]), std::move(kept[i]), std::move(*files)});
    }
    return set;
}

void readMacroNetwork(const PackageSet& set, MacroNetwork& net, Report& report) {
    for (const LoadedPackage& p : set.packages)
        for (const auto& [file, read] : {std::pair{"macro.json", &readMacro}, std::pair{"lines.json", &readLines}}) {
            if (!std::ranges::binary_search(p.files, std::string(file))) continue;
            const auto j = readJSON(*p.source, file);
            if (!j) report.errors.push_back(j.error());
            else read(*j, std::format("{}/{}", p.source->describe(), file), net, report);
        }
}

Expected<WorldConfig> parseWorld(const JSON& j, const std::filesystem::path& base) {
    if (j.str("format") != "ots-world") return Unexpected(std::string("format is not \"ots-world\""));
    if (j.num("formatVersion", 0) != 1) return Unexpected(std::format("formatVersion {} (this build reads 1)", j.num("formatVersion", 0)));
    WorldConfig w;
    for (const JSON& p : j["packages"].items()) {
        if (!p.isString() || p.string().empty()) return Unexpected(std::string("packages: a list of paths"));
        const std::filesystem::path path(p.string());
        w.packages.push_back(path.is_absolute() ? path : base / path);
    }
    for (const auto& [key, v] : j["select"].members()) {
        const auto r = parseAddress(key);
        const auto pkg = parseAddress(v.string());
        if (!r || r->detailed() || r->offsetMm) return Unexpected(std::format("select: '{}' is not a resource address", key));
        if (!pkg || pkg->type != "package" || pkg->detailed()) return Unexpected(std::format("select: {}: '{}' is not a package address", key, v.string()));
        w.select[*r] = *pkg;
    }
    for (const JSON& s : j["scenarios"].items()) {
        const auto a = parseAddress(s.string());
        if (!a || a->type != "package") return Unexpected(std::format("scenarios: '{}' is not a package address", s.string()));
        w.scenarios.push_back(*a);
    }
    return w;
}

Expected<WorldConfig> loadWorld(const std::filesystem::path& file) {
    auto j = JSON::parseFile(file);
    if (!j) return Unexpected(std::format("{}: {}", file.string(), j.error()));
    auto w = parseWorld(*j, file.parent_path());
    if (!w) return Unexpected(std::format("{}: {}", file.string(), w.error()));
    return w;
}

} // namespace ots::content
