#include "world/WorldRun.hpp"

#include "bve/AssetPack.hpp"
#include "content/PackageSet.hpp"
#include "phx/core/Log.hpp"
#include "rail/Cache.hpp"
#include "rail/Compiler.hpp"

#include <algorithm>
#include <format>
#include <fstream>
#include <map>

namespace ots::world {

using rail::Direction;

Expected<std::unique_ptr<WorldRun>> openWorld(const std::filesystem::path& worldFile, std::string_view startText, ObjectLibrary& lib, const std::filesystem::path& cacheDir) {
    auto cfg = content::loadWorld(worldFile);
    if (!cfg) return Unexpected(cfg.error());
    std::vector<std::unique_ptr<content::Source>> sources;
    for (const auto& p : cfg->packages) {
        auto src = content::openSource(p);
        if (!src) return Unexpected(std::format("{}: {}", worldFile.string(), src.error()));
        sources.push_back(std::move(*src));
    }
    const content::PackageSet set = content::loadPackageSet(std::move(sources));
    if (!set.problems.empty()) return Unexpected(std::format("{}: {}", worldFile.string(), set.problems.front()));
    content::MacroNetwork macro;
    content::Report report;
    content::readMacroNetwork(set, macro, report);
    const rail::CompileOptions options{cfg->select, cfg->scenarios};
    // through the cache: opened lazily (the skeleton resident, each part's geometry read when needed)
    rail::CompileResult r = cacheDir.empty() ? rail::compile(set, macro, options) : rail::compileCachedLazy(set, macro, options, cacheDir);
    if (!r.snapshot) {
        std::string why;
        for (const std::string& e : r.report.errors) why += "\n  " + e;
        return Unexpected(std::format("{}: the world does not compile ({} errors):{}", worldFile.string(), r.report.errors.size(), why));
    }
    for (const std::string& w : r.report.warnings) phx::log::warn("{}: {}", worldFile.filename().string(), w);
    auto run = std::make_unique<WorldRun>();
    run->config = *cfg;
    for (const content::LoadedPackage& p : set.packages) run->packages.emplace_back(p.manifest.id, p.manifest.version);
    std::vector<std::string> problems;
    run->migrations = rail::loadMigrations(set, problems);
    i18n::loadCatalog(set, run->catalog, problems);
    for (const content::RailwayLine& l : macro.lines)
        for (const content::RailwayLine::Reference& k : l.references)
            if (k.origin) run->referenceOrigins[{l.id, k.id}] = *k.origin;
    for (const std::string& p : problems) phx::log::warn("{}: {}", worldFile.filename().string(), p);
    run->snapshot = std::make_unique<rail::RailSnapshot>(std::move(*r.snapshot));
    const rail::RailSnapshot& s = *run->snapshot;

    // the start
    std::string text(startText);
    Direction dir = Direction::Forward;
    if (text.ends_with(":backward")) dir = Direction::Backward, text.resize(text.size() - 9);
    const auto a = content::parseAddress(text);
    if (!a) return Unexpected(std::format("start '{}': {}", startText, a.error()));
    if (a->subtype == "edge") {
        const auto e = s.findEdge(*a);
        if (!e) return Unexpected(std::format("start: no edge {}", a->str()));
        const double len = s.topology.edge(*e).length;
        run->start = {{*e, std::clamp(a->offsetMm ? double(*a->offsetMm) / 1000.0 : 0.0, 0.0, len)}, dir};
    } else {
        const auto part = s.findPart(a->primary());
        if (!part) return Unexpected(std::format("start: {} is not a compiled facility or section", a->primary().str()));
        const auto pf = std::ranges::find(s.platforms, *part, &rail::PlatformDef::part);
        if (pf != s.platforms.end()) {
            const double len = s.topology.edge(pf->edge).length;
            run->start = {{pf->edge, std::clamp(pf->to - 10.0, 0.0, len)}, Direction::Forward};
        } else {
            if (s.parts[*part].edgeCount == 0) return Unexpected(std::format("start: {} has no track", a->primary().str()));
            run->start = {{rail::EdgeHandle(s.parts[*part].firstEdge), 10.0}, Direction::Forward};
        }
    }
    run->startPlace = s.geodetic(run->start.at);
    run->track = std::make_unique<WorldTrack>(s, run->startPlace);
    run->track->rules = run->config.rules; // (the world's operator: signal speeds, 운전 허가)
    run->player = std::make_unique<WorldFollower>(*run->track);
    run->player->startAt(run->start);
    run->scene = std::make_unique<WorldScene>(*run->track, lib);
    // the route objects' models: a directory package's files as they are, an archive's assets/
    // copied out into the cache once; each package's models compiled into one pack (bve/AssetPack:
    // shipped with the package, or built into the cache with the world) and read from there
    {
        std::map<std::string, std::filesystem::path> roots;
        const std::filesystem::path cache = cacheDir.empty() ? std::filesystem::temp_directory_path() / "ots-world" : cacheDir;
        for (const content::LoadedPackage& p : set.packages) {
            if (std::ranges::none_of(p.files, [](const std::string& f) { return f.starts_with("assets/") || f == "assets.otsassets"; })) continue;
            std::filesystem::path dir;
            if (const auto d = p.source->directory()) dir = *d;
            else {
                dir = cache / "assets" / std::format("{}@{}.{}.{}", p.manifest.id.str(), p.manifest.version[0], p.manifest.version[1], p.manifest.version[2]);
                bool ok = true;
                for (const std::string& f : p.files) {
                    if ((!f.starts_with("assets/") && f != "assets.otsassets") || std::filesystem::exists(dir / f)) continue;
                    const auto bytes = p.source->read(f);
                    std::error_code ec;
                    std::filesystem::create_directories((dir / f).parent_path(), ec);
                    std::ofstream out(dir / f, std::ios::binary);
                    if (!bytes || !out.write(bytes->data(), std::streamsize(bytes->size()))) ok = false;
                }
                if (!ok) phx::log::warn("{}: cannot copy the assets of {} to {}", worldFile.filename().string(), p.manifest.id.str(), dir.string());
            }
            roots[p.manifest.id.str()] = dir;
            AssetPackStats stats;
            if (auto pack = ensureAssetPack({dir, cache}, &stats); !pack)
                phx::log::warn("{}: {}: models not compiled ({}); read from their files", worldFile.filename().string(), p.manifest.id.str(), pack.error());
            else if (*pack) {
                if (stats.objects > 0)
                    phx::log::info("{}: compiled {} models of {} ({} KB → {} KB)", worldFile.filename().string(), stats.objects, p.manifest.id.str(), stats.sourceBytes / 1024,
                                   stats.packBytes / 1024);
                lib.addPack(*pack);
            }
        }
        run->scene->setAssetRoots(std::move(roots));
    }
    run->signals = std::make_unique<WorldSignals>(*run->track);
    run->interlocking = std::make_unique<rail::Interlocking>(s);
    run->track->interlocking = run->interlocking.get();
    run->control = std::make_unique<WorldControl>(*run->track, *run->signals, *run->interlocking);
    phx::log::info("World: {} parts, {} edges, {} signals, {} platforms; start {} {:.1f} m ({:.5f}N {:.5f}E)", s.parts.size(), s.edges.size(), s.signals.size(),
                   s.platforms.size(), s.edges[run->start.at.edge.index()].str(), run->start.at.offset, run->startPlace.lat, run->startPlace.lon);
    return run;
}

} // namespace ots::world
