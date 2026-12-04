#include "world/WorldRun.hpp"

#include "content/PackageSet.hpp"
#include "phx/core/Log.hpp"
#include "rail/Cache.hpp"
#include "rail/Compiler.hpp"

#include <format>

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
    run->player = std::make_unique<WorldFollower>(*run->track);
    run->player->startAt(run->start);
    run->scene = std::make_unique<WorldScene>(*run->track, lib);
    run->signals = std::make_unique<WorldSignals>(*run->track);
    run->interlocking = std::make_unique<rail::Interlocking>(s);
    run->track->interlocking = run->interlocking.get();
    run->control = std::make_unique<WorldControl>(*run->track, *run->signals, *run->interlocking);
    phx::log::info("World: {} parts, {} edges, {} signals, {} platforms; start {} {:.1f} m ({:.5f}N {:.5f}E)", s.parts.size(), s.edges.size(), s.signals.size(),
                   s.platforms.size(), s.edges[run->start.at.edge.index()].str(), run->start.at.offset, run->startPlace.lat, run->startPlace.lon);
    return run;
}

} // namespace ots::world
