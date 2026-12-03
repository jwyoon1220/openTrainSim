// ots_check modes for compiled worlds (docs/railway-world-architecture-spec.md §15 C1–C5):
//   --compile <world.json | package...>  content packages → rail::RailSnapshot, macro–micro check,
//                                         cache, GeoJSON, schematic, route finding
//   --world-route <world.json> [out]      the world's "drive" as a native route (built and checked)
//   --world-selftest                      the spec's §16 cases on built-in packages
#include "CheckWorld.hpp"

#include "content/PackageSet.hpp"
#include "i18n/Catalog.hpp"
#include "phx/core/Log.hpp"
#include "rail/Cache.hpp"
#include "rail/Compiler.hpp"
#include "rail/Interlocking.hpp"
#include "rail/MacroRouting.hpp"
#include "rail/PathFinder.hpp"
#include "rail/Save.hpp"
#include "rail/Schematic.hpp"
#include "rail/Frame.hpp"
#include "bve/ObjectLibrary.hpp"
#include "route/NativeRoute.hpp"
#include "route/WorldRoute.hpp"
#include "terrain/Terrain.hpp"
#include "bve/Train.hpp"
#include "sim/Traffic.hpp"
#include "sim/World.hpp"
#include "world/WorldFollower.hpp"
#include "world/WorldSignals.hpp"
#include "world/WorldScene.hpp"
#include "util/JSON.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <numbers>

namespace ots::check {

using namespace ots::rail;
using content::Address;

namespace {

struct LoadedWorld {
    content::PackageSet set;
    content::MacroNetwork macro;
    content::Report report;
    CompileOptions options;
};

// A world file (*.world.json) or package paths, with extra "--select resource=package".
bool loadWorld(const std::vector<std::string>& inputs, const std::vector<std::string>& selects, LoadedWorld& w) {
    std::vector<std::unique_ptr<content::Source>> sources;
    std::vector<std::filesystem::path> paths;
    for (const std::string& in : inputs) {
        if (in.ends_with(".world.json")) {
            const auto cfg = content::loadWorld(in);
            if (!cfg) return phx::log::error("compile: {}", cfg.error()), false;
            paths.insert(paths.end(), cfg->packages.begin(), cfg->packages.end());
            w.options.select.insert(cfg->select.begin(), cfg->select.end());
            w.options.scenarios.insert(w.options.scenarios.end(), cfg->scenarios.begin(), cfg->scenarios.end());
        } else {
            paths.emplace_back(in);
        }
    }
    for (const std::string& s : selects) {
        const std::size_t eq = s.find('=');
        const auto r = content::parseAddress(s.substr(0, eq)), p = content::parseAddress(eq == std::string::npos ? "" : s.substr(eq + 1));
        if (!r || !p) return phx::log::error("compile: --select {}: <resource>=<package>", s), false;
        w.options.select[*r] = *p;
    }
    for (const auto& p : paths) {
        auto src = content::openSource(p);
        if (!src) return phx::log::error("compile: {}", src.error()), false;
        sources.push_back(std::move(*src));
    }
    w.set = content::loadPackageSet(std::move(sources));
    for (const std::string& p : w.set.problems) phx::log::error("compile: {}", p);
    content::readMacroNetwork(w.set, w.macro, w.report);
    content::validate(w.macro, w.report);
    // compiled worlds check traversals themselves (verifyMacro)
    std::erase_if(w.report.warnings, [](const std::string& s) { return s.ends_with("traversal not checked (needs the detailed track)"); });
    return w.set.problems.empty();
}

std::string geoJSON(const RailSnapshot& s, const i18n::Catalog& names) {
    std::string o = "{\"type\":\"FeatureCollection\",\"features\":[";
    bool first = true;
    auto feature = [&](const std::string& geom, const std::string& props) {
        o += std::format("{}\n{{\"type\":\"Feature\",\"geometry\":{},\"properties\":{{{}}}}}", first ? "" : ",", geom, props);
        first = false;
    };
    for (u32 e = 0; e < s.edges.size(); ++e) {
        const double len = s.topology.edge(EdgeHandle(e)).length;
        std::string pts;
        const int n = std::max(1, int(std::ceil(len / 10.0)));
        for (int i = 0; i <= n; ++i) {
            const Geodetic g = s.geodetic({EdgeHandle(e), len * i / n});
            pts += std::format("{}[{:.8f},{:.8f}]", i ? "," : "", g.lon, g.lat);
        }
        const Part& p = s.parts[s.edgePart[e]];
        feature(std::format("{{\"type\":\"LineString\",\"coordinates\":[{}]}}", pts),
                std::format("\"edge\":\"{}\",\"part\":\"{}\",\"name\":\"{}\",\"length\":{:.3f},\"electrification\":\"{}\"", s.edges[e].str(), p.id.str(),
                            names.name(p.id), len, s.attributes[e].electrification));
    }
    for (const SignalDef& sg : s.signals) {
        const Geodetic g = s.geodetic(sg.at);
        feature(std::format("{{\"type\":\"Point\",\"coordinates\":[{:.8f},{:.8f}]}}", g.lon, g.lat), std::format("\"signal\":\"{}\",\"kind\":\"{}\"", sg.id.str(), sg.kind));
    }
    return o + "\n]}\n";
}

// "<edge address>@<m>[:backward]"
std::optional<DirectedTrackPosition> positionOf(const RailSnapshot& s, std::string text) {
    Direction d = Direction::Forward;
    if (text.ends_with(":backward")) d = Direction::Backward, text.resize(text.size() - 9);
    const auto a = content::parseAddress(text);
    if (!a || a->subtype != "edge") return std::nullopt;
    const auto e = s.findEdge(*a);
    if (!e) return std::nullopt;
    return DirectedTrackPosition{{*e, a->offsetMm ? double(*a->offsetMm) / 1000.0 : 0.0}, d};
}

bool writeFile(const std::string& path, const std::string& text) {
    std::ofstream f{std::filesystem::path(path), std::ios::binary};
    f << text;
    return bool(f);
}

} // namespace

int compileCheck(std::span<const std::string_view> a) {
    std::vector<std::string> inputs, selects;
    std::optional<std::string> cacheDir, geojson, schematic, refName;
    std::vector<std::string> path;
    VehicleProfile vehicle;
    i18n::Catalog catalog;
    for (std::size_t i = 0; i < a.size(); ++i) {
        auto next = [&]() { return i + 1 < a.size() ? std::string(a[++i]) : std::string(); };
        if (a[i] == "--select") selects.push_back(next());
        else if (a[i] == "--cache") cacheDir = next();
        else if (a[i] == "--geojson") geojson = next();
        else if (a[i] == "--schematic") schematic = next();
        else if (a[i] == "--ref") refName = next();
        else if (a[i] == "--lang") catalog.select(next());
        else if (a[i] == "--path") path = {next(), next()};
        else if (a[i] == "--electric") vehicle.electric = true, vehicle.electrification.push_back(next());
        else if (a[i] == "--dual") vehicle.dualMode = true;
        else if (a[i] == "--gauge") vehicle.gauge = u16(std::atoi(next().c_str()));
        else if (a[i] == "--signalling") vehicle.signalling.push_back(next());
        else if (a[i] == "--one-cab") vehicle.reversible = false;
        else inputs.emplace_back(a[i]);
    }
    LoadedWorld w;
    if (!loadWorld(inputs, selects, w)) return 1;
    std::vector<std::string> langProblems;
    i18n::loadCatalog(w.set, catalog, langProblems);
    for (const std::string& p : langProblems) w.report.errors.push_back(p);
    for (const content::LoadedPackage& p : w.set.packages) phx::log::info("compile: package {} {}.{}.{}", p.manifest.id.str(), p.manifest.version[0], p.manifest.version[1], p.manifest.version[2]);

    bool fromCache = false;
    CompileResult r = cacheDir ? compileCached(w.set, w.macro, w.options, *cacheDir, &fromCache) : compile(w.set, w.macro, w.options);
    for (const std::string& x : r.report.warnings) w.report.warnings.push_back(x);
    for (const std::string& x : r.report.errors) w.report.errors.push_back(x);
    if (!r.snapshot) {
        for (const std::string& x : w.report.warnings) phx::log::warn("compile: {}", x);
        for (const std::string& x : w.report.errors) phx::log::error("compile: {}", x);
        phx::log::error("compile: failed with {} errors", w.report.errors.size());
        return 1;
    }
    const RailSnapshot& s = *r.snapshot;
    const MacroVerification mv = verifyMacro(s, w.macro, w.report);
    for (const std::string& x : w.report.warnings) phx::log::warn("compile: {}", x);
    for (const std::string& x : w.report.errors) phx::log::error("compile: {}", x);

    std::size_t joined = 0;
    for (const NamedPort& p : s.ports) joined += p.joined.valid();
    phx::log::info("compile: {} parts, {} nodes, {} edges ({:.0f} m), {} switches, {} ports ({} joined), {} signals, {} platforms, {} blocks, {} routes, {} LRS references{}",
                   s.parts.size(), s.topology.nodeCount(), s.topology.edgeCount(),
                   [&] {
                       double m = 0;
                       for (u32 e = 0; e < s.topology.edgeCount(); ++e) m += s.topology.edge(EdgeHandle(e)).length;
                       return m;
                   }(),
                   s.topology.switchCount(), s.ports.size(), joined / 2 * 2, s.signals.size(), s.platforms.size(), s.blocks.size(), s.routes.size(), s.lrs.size(),
                   fromCache ? " (from the cache)" : "");
    for (const Part& p : s.parts) {
        std::string comp;
        static constexpr const char* kLevel[] = {"none", "schematic", "approximate", "detailed"};
        for (std::size_t c = 0; c < kComponents.size(); ++c)
            if (p.completeness[c] != Completeness::None) comp += std::format(" {}={}", kComponents[c], kLevel[int(p.completeness[c])]);
        phx::log::info("compile: {} {} ({}): {} edges from {};{}", p.section ? "section" : "facility", catalog.name(p.id), p.id.str(), p.edgeCount, p.package.str(), comp);
    }
    for (const RouteDef& rt : s.routes) {
        std::string sw, cf;
        for (const SwitchCond& c : rt.switches) sw += std::format(" {}={}", s.switches[c.sw.index()].subname, c.state);
        for (const u32 c : rt.conflicts) cf += " " + s.routes[c].id.subname;
        phx::log::info("compile: route {}: {} → {}, {} edges, switches{}; conflicts{}", rt.id.str(), s.signals[rt.entry].id.subname,
                       rt.exit ? s.signals[*rt.exit].id.subname : std::string("(end)"), rt.path.size(), sw.empty() ? " -" : sw, cf.empty() ? " -" : cf);
    }
    for (std::size_t i = 0; i < w.macro.links.size(); ++i) {
        const auto& l = w.macro.links[i];
        phx::log::info("compile: link {}: {}{}", l.id.str(), name(mv.links[i]), std::isnan(mv.microLength[i]) ? std::string() : std::format(" (track {:.1f} m, lengthM {:.0f} m)", mv.microLength[i], l.lengthM.value_or(0.0)));
    }
    phx::log::info("compile: infraHash {} localeHash {} assetHash {} compiler {}", hex64(s.infraHash), hex64(localeHash(w.set)), hex64(assetHash(w.set)), hex64(compilerHash()));
    int failures = int(w.report.errors.size());
    if (cacheDir) {
        // the cache reads back to the same snapshot
        const std::string bytes = writeCache(s);
        const auto back = readCache(bytes);
        if (!back || writeCache(*back) != bytes) phx::log::error("compile: cache does not read back identically{}", back ? "" : ": " + back.error()), ++failures;
        else phx::log::info("compile: cache {} bytes, reads back identically", bytes.size());
    }
    if (geojson) {
        if (!writeFile(*geojson, geoJSON(s, catalog))) phx::log::error("compile: cannot write {}", *geojson), ++failures;
        else phx::log::info("compile: GeoJSON written to {}", *geojson);
    }
    if (schematic) {
        std::optional<u32> ref;
        if (refName) {
            const std::size_t slash = refName->find('/');
            const auto line = content::parseAddress(refName->substr(0, slash));
            if (line) ref = s.lrs.find(*line, slash == std::string::npos ? "main" : refName->substr(slash + 1));
            if (!ref) return phx::log::error("compile: no LRS reference {} (<line address>/<reference id>)", *refName), 1;
        }
        const Schematic l = layoutSchematic(s, ref);
        if (!writeFile(*schematic, schematicSVG(s, l))) phx::log::error("compile: cannot write {}", *schematic), ++failures;
        else phx::log::info("compile: schematic ({} lanes) written to {}", l.maxLane - l.minLane + 1, *schematic);
    }
    if (!path.empty()) {
        const auto from = positionOf(s, path[0]);
        const auto to = positionOf(s, path[1]);
        if (!from || !to) return phx::log::error("compile: --path <edge address>@<m>[:backward] <edge address>@<m>"), 1;
        const auto p = findPath(s, {*from, to->at, vehicle});
        if (!p) {
            phx::log::error("compile: {}", p.error());
            ++failures;
        } else {
            std::string steps, sw;
            for (const Step& st : p->steps) steps += std::format(" {}{}", s.edges[st.edge.index()].str(), st.dir == Direction::Forward ? "" : "(back)");
            for (const SwitchCond& c : p->switches) sw += std::format(" {}={}", s.switches[c.sw.index()].str(), c.state);
            phx::log::info("compile: path {:.1f} m, {} reversal(s):{}", p->length, p->reversals, steps);
            phx::log::info("compile: switches:{}", sw.empty() ? " -" : sw);
            for (const std::string& x : p->warnings) phx::log::warn("compile: path: {}", x);
        }
    }
    phx::log::info("compile: {} errors, {} warnings", failures, w.report.warnings.size());
    return failures ? 1 : 0;
}

// The drive of a world file as a native route: written out (if asked), then built.
int worldRoute(std::span<const std::string_view> a) {
    const std::filesystem::path file{std::string(a[0])};
    auto text = worldRouteJSON(file);
    if (!text) return phx::log::error("world-route: {}", text.error()), 1;
    for (const std::string& w : text->warnings) phx::log::warn("world-route: {}", w);
    if (a.size() > 1 && !writeFile(std::string(a[1]), text->json)) return phx::log::error("world-route: cannot write {}", a[1]), 1;
    ObjectLibrary lib;
    auto loaded = loadWorldRoute(file, lib);
    if (!loaded) return phx::log::error("world-route: {}", loaded.error()), 1;
    const Route& r = loaded->route;
    phx::log::info("world-route: {:.1f} m, {} blocks, {} stations, {} signals, {} speed limits, {} track edges, {} switches", r.endPosition(), r.blocks.size(),
                   r.stations.size(), r.sections.size(), r.limits.size(), r.network.edges.size(), r.network.switches.size());
    for (const Station& st : r.stations) phx::log::info("world-route: station {} at {:.1f} m (doors {})", st.shownName(), st.trackPos, st.doors);
    for (const Section& sc : r.sections) phx::log::info("world-route: signal {} at {:.1f} m", sc.name, sc.trackPos);
    for (const Route::InterlockingRoute& ir : r.interlocking) {
        std::string sw, cf;
        for (const auto& [k, rev] : ir.switches) sw += std::format(" {}{}", r.network.switches[k].name.empty() ? std::to_string(k) : std::format("{}@{:.0f}", k, r.network.nodes[r.network.switches[k].node].s), rev ? "R" : "N");
        for (const std::size_t c : ir.conflicts) cf += " " + r.interlocking[c].name;
        phx::log::info("world-route: interlocking route {}: entry {}, switches{}; conflicts{}", ir.name, ir.entry ? r.sections[*ir.entry].name : std::string("-"), sw.empty() ? " -" : sw,
                       cf.empty() ? " -" : cf);
    }
    return 0;
}

// ---------------------------------------------------------------------------------------------
namespace {

int fails = 0;
void expect(bool ok, std::string_view what) {
    if (!ok) ++fails;
    (ok ? phx::log::info("world-selftest: ok   {}", what) : phx::log::error("world-selftest: FAIL {}", what));
}
bool anyContains(const std::vector<std::string>& v, std::string_view s) {
    return std::ranges::any_of(v, [&](const std::string& x) { return x.find(s) != std::string::npos; });
}

constexpr const char* kUuid[] = {"00000000-0000-4000-8000-000000000001", "00000000-0000-4000-8000-000000000002", "00000000-0000-4000-8000-000000000003",
                                 "00000000-0000-4000-8000-000000000004"};

std::string manifest(std::string_view id, std::string_view type, std::string_view extra) {
    return std::format(R"({{ "format": "ots-package", "formatVersion": 1, "id": "{}", "version": "1.0.0", "type": "{}", "defaultLocale": "ko_kr" {} }})", id, type, extra);
}

// A test macro network: two stations 1113 m apart on the equator and the section between.
std::map<std::string, std::string> macroFiles(double lengthM = 1113.0) {
    return {{"manifest.json", manifest("zz.test.package.macro", "macro", R"(, "provides": ["zz.test.station.one", "zz.test.station.two", "zz.test.section.one_two", "zz.test.line.main"])")},
            {"macro.json", std::format(R"({{ "facilities": [
                {{ "id": "zz.test.station.one", "uuid": "{}", "position": {{ "lla": [0, 0, 0] }}, "accuracyM": 20 }},
                {{ "id": "zz.test.station.two", "uuid": "{}", "position": {{ "lla": [0, 0.01, 0] }}, "accuracyM": 20 }} ],
              "links": [ {{ "id": "zz.test.section.one_two", "uuid": "{}", "a": "zz.test.station.one", "b": "zz.test.station.two", "lengthM": {} }} ] }})",
                                       kUuid[0], kUuid[1], kUuid[2], lengthM)},
            {"lines.json", std::format(R"({{ "lines": [ {{ "id": "zz.test.line.main", "uuid": "{}", "kind": "main",
                "facilities": ["zz.test.station.one", "zz.test.station.two"], "references": [ {{ "id": "km", "unit": "m" }} ] }} ] }})",
                                       kUuid[3])}};
}

// A straight part: one edge `name` from x0 to x0 + length (east, map frame centred at 0°, 0°).
void straightPart(std::map<std::string, std::string>& f, std::string_view dir, std::string_view main, std::string_view id, std::string_view uuid, double x0,
                  double length, std::string_view ports, std::string_view attrs = R"({ "default": { "gauge": 1435, "electrification": "ac25k" } })",
                  std::string_view edge = "e1") {
    f[std::format("{}/{}", dir, main)] = std::format(R"({{ "id": "{}", "uuid": "{}", "frame": {{ "origin": [0, 0, 0] }} }})", id, uuid);
    f[std::format("{}/topology.json", dir)] = std::format(R"({{ "edges": [ {{ "id": "{}", "from": "a", "to": "b" }} ] }})", edge);
    f[std::format("{}/geometry.json", dir)] =
        std::format(R"({{ "edges": {{ "{}": {{ "start": [{}, 0, 0], "azimuth": 90, "horizontal": [ {{ "type": "straight", "length": {} }} ] }} }} }})", edge, x0, length);
    f[std::format("{}/ports.json", dir)] = std::string(ports);
    f[std::format("{}/attributes.json", dir)] = std::string(attrs);
}

constexpr const char* kImplements = R"(, "requires": [ { "id": "zz.test.package.macro", "version": ">=1.0.0" } ], "implements": [
    { "resource": "zz.test.station.one", "components": ["ports", "topology", "geometry", "attributes", "references", "signals"] },
    { "resource": "zz.test.station.two", "components": ["ports", "topology", "geometry", "attributes", "references"] },
    { "resource": "zz.test.section.one_two", "components": ["ports", "topology", "geometry", "attributes", "references"] } ])";

// The test detail: one [-200, 200], section [200, 913.195], two [913.195, 1313.195], joined.
std::map<std::string, std::string> detailFiles(double gap = 0.0, std::string_view twoAttrs = R"({ "default": { "gauge": 1435, "electrification": "ac25k" } })") {
    std::map<std::string, std::string> f{{"manifest.json", manifest("zz.test.package.detail", "infrastructure", kImplements)}};
    straightPart(f, "facilities/one", "facility.json", "zz.test.station.one", kUuid[0], -200, 400, R"({ "ports": [ { "name": "east", "at": "e1.end" } ] })");
    straightPart(f, "sections/one_two", "section.json", "zz.test.section.one_two", kUuid[2], 200 + gap, 713.195,
                 R"({ "ports": [ { "name": "west", "at": "e1.start" }, { "name": "east", "at": "e1.end" } ] })");
    straightPart(f, "facilities/two", "facility.json", "zz.test.station.two", kUuid[1], 913.195 + gap, 400, R"({ "ports": [ { "name": "west", "at": "e1.start" } ] })", twoAttrs);
    f["facilities/one/references.json"] = R"({ "references": [ { "line": "zz.test.line.main", "ref": "km", "intervals": [ { "edge": "e1", "c0": 0, "c1": 400 } ] } ] })";
    f["connections.json"] = R"({ "connections": [ { "a": "zz.test.station.one:port.east", "b": "zz.test.section.one_two:port.west" },
                                                  { "a": "zz.test.section.one_two:port.east", "b": "zz.test.station.two:port.west" } ] })";
    return f;
}

struct Built {
    content::PackageSet set;
    content::MacroNetwork macro;
    CompileResult result;
};
Built build(std::vector<std::map<std::string, std::string>> packages, CompileOptions opt = {}) {
    std::vector<std::unique_ptr<content::Source>> src;
    for (std::size_t i = 0; i < packages.size(); ++i) src.push_back(std::make_unique<content::MemorySource>(std::format("mem{}", i), std::move(packages[i])));
    Built b;
    b.set = content::loadPackageSet(std::move(src));
    content::Report r;
    content::readMacroNetwork(b.set, b.macro, r);
    b.result = compile(b.set, b.macro, opt);
    for (const std::string& p : b.set.problems) b.result.report.errors.push_back(p);
    return b;
}

// One node with edges radiating from (0, 0): each straight 100 m, "in" edges end at the centre,
// "out" edges start there. `extra`: topology fields (switches, transitions).
std::map<std::string, std::string> starPart(const std::vector<std::pair<std::string, double>>& in, const std::vector<std::pair<std::string, double>>& out,
                                            std::string_view extra) {
    std::map<std::string, std::string> f{{"manifest.json", manifest("zz.test.package.star", "infrastructure", R"(, "provides": ["zz.test.junction.star"])")}};
    f["facilities/star/facility.json"] = std::format(R"({{ "id": "zz.test.junction.star", "uuid": "{}", "frame": {{ "origin": [1, 1, 0] }} }})", kUuid[0]);
    std::string edges, geo;
    constexpr double kDeg = 3.14159265358979323846 / 180.0;
    for (const auto& [name, az] : in) {
        edges += std::format(R"({}{{ "id": "{}", "from": "{}_x", "to": "c" }})", edges.empty() ? "" : ",", name, name);
        geo += std::format(R"({}"{}": {{ "start": [{:.9f}, {:.9f}, 0], "azimuth": {}, "horizontal": [ {{ "type": "straight", "length": 100 }} ] }})", geo.empty() ? "" : ",", name,
                           -100 * std::sin(az * kDeg), -100 * std::cos(az * kDeg), az);
    }
    for (const auto& [name, az] : out) {
        edges += std::format(R"(,{{ "id": "{}", "from": "c", "to": "{}_x" }})", name, name);
        geo += std::format(R"(,"{}": {{ "start": [0, 0, 0], "azimuth": {}, "horizontal": [ {{ "type": "straight", "length": 100 }} ] }})", name, az);
    }
    f["facilities/star/topology.json"] = std::format(R"({{ "edges": [{}] {} }})", edges, extra);
    f["facilities/star/geometry.json"] = std::format(R"({{ "edges": {{ {} }} }})", geo);
    return f;
}

void compilerTests() {
    // a valid world
    Built ok = build({macroFiles(), detailFiles()});
    expect(ok.result.snapshot.has_value(), "test world compiles");
    if (!ok.result.snapshot) {
        for (const std::string& e : ok.result.report.errors) phx::log::error("  {}", e);
        return;
    }
    const RailSnapshot& s = *ok.result.snapshot;
    expect(s.topology.edgeCount() == 3 && s.topology.nodeCount() == 4, "joined ports merge nodes (3 edges, 4 nodes)");
    const auto n = s.topology.next(*s.findEdge(*content::parseAddress("zz.test.station.one:edge.e1")), Direction::Forward, {});
    expect(n.status == Topology::NextStatus::Ok && s.edges[n.step.edge.index()].str() == "zz.test.section.one_two:edge.e1", "a train runs across a boundary port");
    expect(s.lrs.size() == 1 && s.lrs.positionsAt(0, 100).size() == 1, "LRS interval from references.json");

    // determinism and the cache
    Built again = build({macroFiles(), detailFiles()});
    const std::string bytes = writeCache(s);
    expect(again.result.snapshot && writeCache(*again.result.snapshot) == bytes, "same input → byte-identical cache");
    const auto back = readCache(bytes);
    expect(back && writeCache(*back) == bytes && back->infraHash == s.infraHash, "cache reads back to the same snapshot");
    std::string bad = bytes;
    bad[bad.find("zz.test.station.one:edge.e1") + 3] ^= 0x01; // in the string table
    expect(!readCache(bad), "a changed byte is refused (hash)");
    expect(!readCache(std::string_view(bytes).substr(0, bytes.size() / 2)), "a truncated cache is refused");
    expect(!readCache("OTSCACHE" + std::string(64, '\0')), "a bad header is refused");

    // §6.4: a localization package changes the locale hash only
    auto lang = std::map<std::string, std::string>{{"manifest.json", manifest("zz.test.package.lang_en", "localization", "")},
                                                   {"lang/en_us.json", R"({ "zz.test.station.one": "One" })"}};
    Built loc = build({macroFiles(), detailFiles(), lang});
    expect(loc.result.snapshot && loc.result.snapshot->infraHash == s.infraHash && localeHash(loc.set) != localeHash(ok.set),
           "a localization package: infraHash unchanged, localeHash changed");
    expect(inputHash(loc.set, {}) == inputHash(ok.set, {}), "a localization package keeps the cache key");

    // §7.3 boundary ports
    Built gap = build({macroFiles(), detailFiles(1.0)});
    expect(!gap.result.snapshot && anyContains(gap.result.report.errors, "apart horizontally"), "ports 1 m apart: error");
    Built gauge = build({macroFiles(), detailFiles(0.0, R"({ "default": { "gauge": 1520, "electrification": "ac25k" } })")});
    expect(!gauge.result.snapshot && anyContains(gauge.result.report.errors, "no common gauge"), "1435 meets 1520: error");
    Built elec = build({macroFiles(), detailFiles(0.0, R"({ "default": { "gauge": 1435, "electrification": "dc1500" } })")});
    expect(elec.result.snapshot && anyContains(elec.result.report.warnings, "electrification 'ac25k' meets 'dc1500'"), "other electrification: warning");
    Built oneWay = build({macroFiles(), detailFiles(0.0, R"({ "default": { "gauge": 1435, "electrification": "ac25k", "direction": "backward" } })")});
    expect(!oneWay.result.snapshot && anyContains(oneWay.result.report.errors, "allowed directions"), "one-way against the join: error");
    {
        auto d = detailFiles();
        d["sections/one_two/geometry.json"] =
            R"({ "edges": { "e1": { "start": [200, 0, 0], "azimuth": 90.5, "horizontal": [ { "type": "straight", "length": 713.195 } ] } } })";
        Built bent = build({macroFiles(), d});
        expect(!bent.result.snapshot && anyContains(bent.result.report.errors, "the tracks meet at"), "a 0.5° kink at a join: error");
    }

    // §5.2 checks
    {
        auto d = detailFiles();
        d["facilities/one/topology.json"] = R"({ "edges": [ { "id": "e1", "from": "a", "to": "b" }, { "id": "e1", "from": "b", "to": "c" } ] })";
        expect(anyContains(build({macroFiles(), d}).result.report.errors, "edge 'e1' twice"), "a duplicate name: error");
    }
    {
        auto d = detailFiles();
        d["facilities/one/topology.json"] = R"({ "edges": [ { "id": "e1", "from": "a", "to": "b" }, { "id": "e2", "from": "x", "to": "y" } ] })";
        expect(anyContains(build({macroFiles(), d}).result.report.errors, "edge 'e2' has no"), "an edge without geometry: error");
    }
    {
        auto d = detailFiles();
        d["facilities/one/signals.json"] = R"({ "signals": [ { "id": "s1", "edge": "e1", "offset": 450 }, { "id": "s2", "edge": "e9", "offset": 5 } ] })";
        const Built b = build({macroFiles(), d});
        expect(anyContains(b.result.report.errors, "offset 450.000 is off") && anyContains(b.result.report.errors, "no edge 'e9'"),
               "an offset off its edge and an undefined reference: errors");
    }
    {
        auto d = detailFiles();
        d["facilities/one/blocks.json"] = "{}";
        expect(anyContains(build({macroFiles(), d}).result.report.errors, "does not declare the component 'blocks'"), "a component the manifest does not declare: error");
    }
    {
        auto d = detailFiles();
        d["facilities/one/facility.json"] = std::format(R"({{ "id": "zz.test.station.one", "uuid": "{}", "frame": {{ "origin": [0, 0, 0] }} }})", kUuid[3]);
        expect(anyContains(build({macroFiles(), d}).result.report.errors, "is not the canonical"), "an implementation with another UUID: error");
    }

    // §5.4 alternative implementations
    auto alt = std::map<std::string, std::string>{{"manifest.json", manifest("zz.test.package.alt", "infrastructure", R"(, "implements": [
        { "resource": "zz.test.station.two", "components": ["ports", "topology", "geometry", "attributes"] } ])")}};
    straightPart(alt, "facilities/two", "facility.json", "zz.test.station.two", kUuid[1], 913.195, 300, R"({ "ports": [ { "name": "west", "at": "e1.start" } ] })");
    Built two = build({macroFiles(), detailFiles(), alt});
    expect(!two.result.snapshot && anyContains(two.result.report.errors, "2 implementations"), "two implementations, no selection: error");
    CompileOptions pick;
    pick.select[*content::parseAddress("zz.test.station.two")] = *content::parseAddress("zz.test.package.alt");
    Built chosen = build({macroFiles(), detailFiles(), alt}, pick);
    expect(chosen.result.snapshot && std::abs(chosen.result.snapshot->topology.edge(EdgeHandle(2)).length - 300.0) < 1e-6 &&
               chosen.result.snapshot->infraHash != s.infraHash,
           "the selected implementation is compiled (and changes infraHash)");
    auto altPorts = alt;
    altPorts["facilities/two/ports.json"] = R"({ "ports": [ { "name": "west_1", "at": "e1.start" } ] })";
    Built mism = build({macroFiles(), detailFiles(), altPorts}, pick);
    expect(!mism.result.snapshot && anyContains(mism.result.report.errors, "other boundary ports"), "an implementation with other port names: error");
    auto ext = std::map<std::string, std::string>{
        {"manifest.json", manifest("zz.test.package.signals", "signaling", R"(, "extends": [ { "resource": "zz.test.station.two", "components": ["signals"] },
                                                                                             { "resource": "zz.test.station.one", "components": ["signals"] } ])")},
        {"facilities/two/facility.json", R"({ "id": "zz.test.station.two" })"},
        {"facilities/two/signals.json", R"({ "signals": [ { "id": "s1", "edge": "e1", "offset": 10, "facing": "backward" } ] })"}};
    Built extended = build({macroFiles(), detailFiles(), ext});
    expect(extended.result.snapshot && extended.result.snapshot->signals.size() == 1 && extended.result.snapshot->signals[0].id.str() == "zz.test.station.two:signal.s1",
           "a package extends a facility with signals");
    {
        auto e2 = ext;
        auto d3 = detailFiles();
        e2["facilities/one/facility.json"] = R"({ "id": "zz.test.station.one" })";
        e2["facilities/one/signals.json"] = R"({ "signals": [] })";
        d3["facilities/one/signals.json"] = R"({ "signals": [] })";
        expect(anyContains(build({macroFiles(), d3, e2}).result.report.errors, "component 'signals' from both"), "one component from two packages: error");
    }

    // C2: macro–micro
    {
        content::Report rep;
        const MacroVerification v = verifyMacro(s, ok.macro, rep);
        expect(v.links.size() == 1 && v.links[0] == LinkValidation::Confirmed && std::abs(v.microLength[0] - 1113.195) < 0.5, "a link the track confirms");
        const auto rt = v.graph.route(0, 1, true);
        expect(rt && !rt->estimated && rt->facilities.size() == 2, "the routing graph routes over confirmed links");
        Built off = build({macroFiles(2000.0), detailFiles()});
        content::Report rep2;
        const MacroVerification v2 = verifyMacro(*off.result.snapshot, off.macro, rep2);
        expect(v2.links[0] == LinkValidation::Mismatch && anyContains(rep2.errors, "lengthM is 2000"), "a lengthM the track contradicts: mismatch");
        Built macroOnly = build({macroFiles()});
        content::Report rep3;
        const MacroVerification v3 = verifyMacro(*macroOnly.result.snapshot, macroOnly.macro, rep3);
        const auto est = v3.graph.route(0, 1, false);
        expect(v3.links[0] == LinkValidation::Unverified && est && est->estimated && !v3.graph.route(0, 1, true),
               "without detail: unverified, an estimated route only (no train route)");
    }
}

void transitionTests() {
    // a double slip: four edges at one node, each way out of a port chosen by its own switch
    const auto slip = starPart({{"a", 90}, {"b", 95}}, {{"c", 90}, {"d", 95}}, R"(,
        "switches": [ { "id": "s1" }, { "id": "s2" }, { "id": "s3" }, { "id": "s4" } ],
        "transitions": [
          { "from": "a.end", "to": "c.start", "when": { "s1": 0 } }, { "from": "a.end", "to": "d.start", "when": { "s1": 1 } },
          { "from": "b.end", "to": "d.start", "when": { "s2": 0 } }, { "from": "b.end", "to": "c.start", "when": { "s2": 1 } },
          { "from": "c.start", "to": "a.end", "when": { "s3": 0 } }, { "from": "c.start", "to": "b.end", "when": { "s3": 1 } },
          { "from": "d.start", "to": "b.end", "when": { "s4": 0 } }, { "from": "d.start", "to": "a.end", "when": { "s4": 1 } } ])");
    Built b = build({slip});
    expect(b.result.snapshot.has_value(), "a double slip compiles");
    if (b.result.snapshot) {
        const RailSnapshot& s = *b.result.snapshot;
        bool all = true;
        for (u8 s1 = 0; s1 < 2; ++s1)
            for (u8 s2 = 0; s2 < 2; ++s2) {
                const std::vector<u8> st{s1, s2, 0, 0};
                const auto fa = s.topology.next(EdgeHandle(0), Direction::Forward, st), fb = s.topology.next(EdgeHandle(1), Direction::Forward, st);
                all = all && fa.step.edge.index() == (s1 ? 3u : 2u) && fb.step.edge.index() == (s2 ? 2u : 3u);
            }
        expect(all, "double slip: the four switch states give the four ways");
        expect(anyContains(b.result.report.warnings, "bends 5.00°"), "a slip that bends: a warning");
    }
    // two ways active at once: refused
    const auto twice = starPart({{"a", 90}}, {{"c", 90}, {"d", 95}}, R"(,
        "switches": [ { "id": "s1" } ],
        "transitions": [ { "from": "a.end", "to": "c.start" }, { "from": "a.end", "to": "d.start", "when": { "s1": 1 } } ])");
    expect(anyContains(build({twice}).result.report.errors, "transitions active at once"), "two ways out at once: error");
    // a node of six ports: a three-way switch beside a plain crossing track
    const auto six = starPart({{"p", 90}, {"q", 92}}, {{"x", 88}, {"y", 90}, {"z", 92}, {"r", 94}}, R"(,
        "switches": [ { "id": "t", "states": 3 } ],
        "transitions": [
          { "from": "p.end", "to": "x.start", "when": { "t": 0 } }, { "from": "p.end", "to": "y.start", "when": { "t": 1 } },
          { "from": "p.end", "to": "z.start", "when": { "t": 2 } }, { "from": "q.end", "to": "r.start" },
          { "from": "x.start", "to": "p.end" }, { "from": "y.start", "to": "p.end" }, { "from": "z.start", "to": "p.end" }, { "from": "r.start", "to": "q.end" } ])");
    Built s6 = build({six});
    bool ok6 = s6.result.snapshot.has_value();
    if (ok6) {
        const RailSnapshot& s = *s6.result.snapshot;
        for (u8 t = 0; t < 3; ++t) ok6 = ok6 && s.topology.next(EdgeHandle(0), Direction::Forward, std::vector<u8>{t}).step.edge.index() == 2u + t;
        ok6 = ok6 && s.topology.next(EdgeHandle(1), Direction::Forward, std::vector<u8>{1}).step.edge.index() == 5u;
        ok6 = ok6 && s.topology.next(EdgeHandle(3), Direction::Backward, std::vector<u8>{0}).step.edge.index() == 0u;
    }
    expect(ok6, "a six-port node: every state and way");
    const auto unused = starPart({{"a", 90}}, {{"c", 90}}, R"(, "switches": [ { "id": "s1" } ])");
    expect(anyContains(build({unused}).result.report.warnings, "switch 's1' is not used"), "an unused switch: warning");
    const auto badState = starPart({{"a", 90}}, {{"c", 90}, {"d", 95}}, R"(,
        "switches": [ { "id": "s1" } ],
        "transitions": [ { "from": "a.end", "to": "c.start", "when": { "s1": 0 } }, { "from": "a.end", "to": "d.start", "when": { "s1": 2 } } ])");
    expect(anyContains(build({badState}).result.report.errors, "switch 's1' has no state 2"), "a transition on a state the switch lacks: error");
}

void exampleTests(const std::filesystem::path& examples) {
    auto load = [&](const char* select) {
        LoadedWorld w;
        std::vector<std::string> sel;
        if (select) sel.emplace_back(std::string("zz.example.station.bravo=") + select);
        std::vector<std::string> in;
        for (const char* p : {"ExampleMacro", "ExampleMacroEast", "ExampleDetail", "ExampleDetailAlt"}) in.push_back((examples / p).string());
        loadWorld(in, sel, w);
        return w;
    };
    LoadedWorld w = load("zz.example.package.detail");
    CompileResult r = compile(w.set, w.macro, w.options);
    expect(r.snapshot.has_value(), "example world compiles (bravo: zz.example.package.detail)");
    if (!r.snapshot) {
        for (const std::string& e : r.report.errors) phx::log::error("  {}", e);
        return;
    }
    const RailSnapshot& s = *r.snapshot;
    auto edge = [&](std::string_view a) { return *s.findEdge(*content::parseAddress(a)); };
    content::Report rep;
    const MacroVerification mv = verifyMacro(s, w.macro, rep);
    expect(mv.links[0] == LinkValidation::Confirmed && rep.errors.empty(), "example: alpha–bravo confirmed by the track, lines' traversal checked");

    // interlocking
    Interlocking il(s);
    std::vector<u8> states(s.switches.size(), 0);
    std::vector<u8> occupied(s.edges.size(), 0);
    auto route = [&](std::string_view n) { return *s.findRoute(*content::parseAddress(std::string("zz.example.station.alpha:route.") + std::string(n))); };
    auto sw = [&](std::string_view n) { return *s.findSwitch(*content::parseAddress(std::string("zz.example.station.alpha:switch.") + std::string(n))); };
    const u32 home = *s.findSignal(*content::parseAddress("zz.example.station.alpha:signal.home"));
    expect(il.request(route("arr2"), states, occupied) == Interlocking::Result::Set && states[sw("w2").index()] == 1 && il.proceed(home), "route arr2 sets w2 reverse, home clears");
    expect(il.request(route("dep1"), states, occupied) == Interlocking::Result::Conflict, "a conflicting route is refused");
    expect(!il.throwSwitch(sw("w2"), 0, states), "a locked switch cannot be thrown");
    il.release(route("arr2"));
    expect(!il.proceed(home) && il.throwSwitch(sw("w2"), 0, states), "released: the signal returns to stop, the switch is free");
    occupied[edge("zz.example.station.alpha:edge.e2").index()] = 1;
    expect(il.request(route("arr1"), states, occupied) == Interlocking::Result::Occupied, "an occupied route is refused");
    occupied.assign(s.edges.size(), 0);
    expect(il.request(route("arr1"), states, occupied) == Interlocking::Result::Set && il.request(route("shunt1"), states, occupied) == Interlocking::Result::Conflict,
           "arr1 set; shunt1 shares e2");

    // LRS (§16): both tracks at one chainage, a track filter, a hint, an equation
    const u32 ref = *s.lrs.find(*content::parseAddress("zz.example.line.main"), "main");
    const auto both = s.lrs.positionsAt(ref, 0.4);
    expect(both.size() == 2, "chainage 0.400 km: two positions (tracks 1 and 2)");
    expect(s.lrs.positionsAt(ref, 0.4, "2").size() == 1 && s.lrs.positionsAt(ref, 0.4, "2")[0].edge == edge("zz.example.station.alpha:edge.e4"), "track filter picks track 2");
    const auto near = s.lrs.positionsAt(ref, 0.4, {}, TrackPosition{edge("zz.example.station.alpha:edge.e4"), 20.0});
    expect(near.size() == 1 && near[0].edge == edge("zz.example.station.alpha:edge.e4"), "a near hint picks the closest");
    const auto eq = s.lrs.chainagesAt(ref, {edge("zz.example.station.bravo:edge.e6"), 50.0});
    expect(eq.size() == 2 && std::abs(eq[0].chainage - 6.316) < 1e-9 && std::abs(eq[1].chainage - 6.416) < 1e-9, "an equation: the point has both chainages");
    expect(s.lrs.positionsAt(ref, 6.35).empty() && s.lrs.positionsAt(ref, 6.42).size() == 1, "inside the equation's gap: no position");

    // route finding (§7.4) on the alternative bravo
    LoadedWorld wa = load("zz.example.package.detail_alt");
    CompileResult ra = compile(wa.set, wa.macro, wa.options);
    expect(ra.snapshot.has_value(), "example world compiles (bravo: zz.example.package.detail_alt)");
    if (!ra.snapshot) return;
    const RailSnapshot& t = *ra.snapshot;
    auto at = [&](std::string_view a, double off) { return TrackPosition{*t.findEdge(*content::parseAddress(a)), off}; };
    VehicleProfile emu;
    emu.electric = true, emu.electrification = {"ac25k"}, emu.signalling = {"ats"}, emu.axleLoad = 16;
    VehicleProfile diesel;
    diesel.signalling = {"ats"}, diesel.axleLoad = 20;
    const DirectedTrackPosition start{at("zz.example.station.alpha:edge.e2", 100), Direction::Forward};
    const TrackPosition loop = at("zz.example.station.bravo:edge.e4", 100);
    const auto pe = findPath(t, {start, loop, emu});
    expect(!pe && pe.error().find("not electrified") != std::string::npos, "an EMU is refused onto an unelectrified loop");
    const auto pd = findPath(t, {start, loop, diesel});
    expect(pd && pd->reversals == 0 && !pd->switches.empty() && pd->switches.back().state == 1, "a diesel finds the loop (switch reverse)");
    VehicleProfile broad = diesel;
    broad.gauge = 1520;
    expect(!findPath(t, {start, loop, broad}), "a 1520 mm vehicle is refused on 1435 mm track");
    const DirectedTrackPosition westbound{at("zz.example.station.bravo:edge.e2", 500), Direction::Backward};
    const auto rev = findPath(t, {westbound, loop, diesel});
    expect(rev && rev->reversals == 1, "the one-way loop entered against its direction: only by reversing");
    VehicleProfile oneCab = diesel;
    oneCab.reversible = false;
    expect(!findPath(t, {westbound, loop, oneCab}), "a vehicle with one cab does not reverse: no path");
    VehicleProfile heavy = diesel;
    heavy.axleLoad = 25;
    expect(!findPath(t, {start, loop, heavy}), "a 25 t axle load is refused on 22 t track");
    VehicleProfile tall = diesel;
    tall.height = 4.5;
    const auto pt = findPath(t, {start, loop, tall});
    expect(pt && anyContains(pt->warnings, "height limit unknown"), "an unknown limit: allowed with a warning");
    tall.strict = true;
    expect(!findPath(t, {start, loop, tall}), "an unknown limit in strict mode: refused");
    VehicleProfile atp = diesel;
    atp.signalling = {"atp"};
    expect(!findPath(t, {start, loop, atp}), "signalling the vehicle does not carry: refused");

    // schematic: the main line on one lane, the loops beside it
    const Schematic l = layoutSchematic(s, ref);
    expect(l.edges[edge("zz.example.station.alpha:edge.e2").index()].lane == l.edges[edge("zz.example.section.alpha_bravo:edge.e1").index()].lane &&
               l.edges[edge("zz.example.station.alpha:edge.e4").index()].lane != l.edges[edge("zz.example.station.alpha:edge.e2").index()].lane,
           "schematic: main line on one lane, the loop on another");
}

// Scenarios (spec §12): a speed restriction, a closed track, a replaced alignment; the later of
// two scenarios wins a field with a warning; a moved end and a package of another type are refused.
void scenarioTests() {
    auto scenario = [](std::string_view id, std::string_view changes) {
        return std::map<std::string, std::string>{{"manifest.json", manifest(id, "scenario", "")}, {"scenario.json", std::format(R"({{ "changes": [ {} ] }})", changes)}};
    };
    auto opts = [](std::vector<std::string_view> ids) {
        CompileOptions o;
        for (const auto id : ids) o.scenarios.push_back(*content::parseAddress(id));
        return o;
    };
    const auto slow = scenario("zz.test.package.slow", R"({ "op": "attributes", "target": "zz.test.section.one_two:edge.e1", "set": { "maxSpeedKmh": 30 } })");
    const auto slower = scenario("zz.test.package.slower", R"({ "op": "attributes", "target": "zz.test.section.one_two", "set": { "maxSpeedKmh": 15 } })");
    {
        Built b = build({macroFiles(), detailFiles(), slow}, opts({"zz.test.package.slow"}));
        const RailSnapshot* s = b.result.snapshot ? &*b.result.snapshot : nullptr;
        const auto e = s ? s->findEdge(*content::parseAddress("zz.test.section.one_two:edge.e1")) : std::nullopt;
        expect(e && std::abs(s->attributes[e->index()].maxSpeed * 3.6 - 30.0) < 1e-9, "scenario: a speed restriction on an edge");
    }
    {
        Built b = build({macroFiles(), detailFiles(), slow, slower}, opts({"zz.test.package.slow", "zz.test.package.slower"}));
        const RailSnapshot* s = b.result.snapshot ? &*b.result.snapshot : nullptr;
        const auto e = s ? s->findEdge(*content::parseAddress("zz.test.section.one_two:edge.e1")) : std::nullopt;
        expect(e && std::abs(s->attributes[e->index()].maxSpeed * 3.6 - 15.0) < 1e-9, "scenario: the later of two wins a field");
        // (the two targets differ, an edge and its part: no clash warning between them)
        Built c = build({macroFiles(), detailFiles(), slow, scenario("zz.test.package.slow2", R"({ "op": "attributes", "target": "zz.test.section.one_two:edge.e1", "set": { "maxSpeedKmh": 20 } })")},
                        opts({"zz.test.package.slow", "zz.test.package.slow2"}));
        expect(anyContains(c.result.report.warnings, "this later one wins"), "scenario: two changing one field of one target: a warning");
    }
    {
        Built b = build({macroFiles(), detailFiles(), scenario("zz.test.package.closed", R"({ "op": "disable", "target": "zz.test.section.one_two:edge.e1" })")},
                        opts({"zz.test.package.closed"}));
        const RailSnapshot* s = b.result.snapshot ? &*b.result.snapshot : nullptr;
        bool closed = false;
        if (s) {
            const auto one = s->findEdge(*content::parseAddress("zz.test.station.one:edge.e1"));
            const auto two = s->findEdge(*content::parseAddress("zz.test.station.two:edge.e1"));
            closed = one && two && !findPath(*s, {{{*one, 100.0}, Direction::Forward}, {*two, 100.0}, {}});
        }
        expect(closed, "scenario: a closed section: no way through it");
    }
    {
        // the same straight written again (ends unchanged): accepted; moved 2 m north: refused
        const auto same = scenario("zz.test.package.realign",
                                   R"({ "op": "geometry", "target": "zz.test.section.one_two:edge.e1", "geometry": { "start": [200, 0, 0], "azimuth": 90, "horizontal": [ { "type": "arc", "length": 713.195, "radius": 1e9 } ] } })");
        expect(build({macroFiles(), detailFiles(), same}, opts({"zz.test.package.realign"})).result.snapshot.has_value(), "scenario: an alignment replaced");
        const auto moved = scenario("zz.test.package.moved",
                                    R"({ "op": "geometry", "target": "zz.test.section.one_two:edge.e1", "geometry": { "start": [200, 2, 0], "azimuth": 90, "horizontal": [ { "type": "straight", "length": 713.195 } ] } })");
        Built b = build({macroFiles(), detailFiles(), moved}, opts({"zz.test.package.moved"}));
        expect(!b.result.snapshot && anyContains(b.result.report.errors, "an end moves"), "scenario: an alignment that moves an end is refused");
    }
    {
        Built b = build({macroFiles(), detailFiles()}, opts({"zz.test.package.detail"}));
        expect(!b.result.snapshot && anyContains(b.result.report.errors, "not \"scenario\""), "scenario: a package of another type is refused");
    }
}

void saveTests() {
    Built v1 = build({macroFiles(), detailFiles()});
    if (!v1.result.snapshot) return expect(false, "save: v1 compiles");
    const RailSnapshot& s1 = *v1.result.snapshot;
    SaveData save;
    save.infraHash = s1.infraHash;
    save.packages = {{*content::parseAddress("zz.test.package.detail"), {1, 0, 0}}};
    save.trains = {{"T1", *content::parseAddress("zz.test.section.one_two:edge.e1"), 600.0, Direction::Backward}};
    const std::string text = writeSave(save);
    const auto read = readSave(text);
    expect(read && writeSave(*read) == text, "a save writes and reads back");
    std::vector<std::string> problems;
    const auto same = resolveSave(save, s1, loadMigrations(v1.set, problems));
    expect(same && !same->migrated && same->trains[0].at.at.offset == 600.0, "same world: resolves directly");
    // v2 splits the section's edge at 500 m into e1 and e2
    auto d = detailFiles();
    d["sections/one_two/topology.json"] = R"({ "edges": [ { "id": "e1", "from": "a", "to": "m" }, { "id": "e2", "from": "m", "to": "b" } ] })";
    d["sections/one_two/geometry.json"] = R"({ "edges": { "e1": { "start": [200, 0, 0], "azimuth": 90, "horizontal": [ { "type": "straight", "length": 500 } ] },
                                                          "e2": { "horizontal": [ { "type": "straight", "length": 213.195 } ] } } })";
    d["sections/one_two/ports.json"] = R"({ "ports": [ { "name": "west", "at": "e1.start" }, { "name": "east", "at": "e2.end" } ] })";
    Built v2 = build({macroFiles(), d});
    if (!v2.result.snapshot) return expect(false, "save: v2 compiles");
    const RailSnapshot& s2 = *v2.result.snapshot;
    // the old e1 still exists (shorter): a train at 600 m is off it
    const auto refused = resolveSave(save, s2, loadMigrations(v2.set, problems));
    expect(!refused && refused.error().find("off zz.test.section.one_two:edge.e1") != std::string::npos, "an edge split without migrations: load refused");
    d["migrations.json"] = R"({ "migrations": [ { "from": "zz.test.section.one_two:edge.e1",
        "split": [ { "to": "zz.test.section.one_two:edge.e1", "at": 0 }, { "to": "zz.test.section.one_two:edge.e2", "at": 500 } ] } ] })";
    Built v3 = build({macroFiles(), d});
    const auto moved = resolveSave(save, *v3.result.snapshot, loadMigrations(v3.set, problems));
    expect(moved && moved->migrated && v3.result.snapshot->edges[moved->trains[0].at.at.edge.index()].str() == "zz.test.section.one_two:edge.e2" &&
               std::abs(moved->trains[0].at.at.offset - 100.0) < 1e-9 && moved->trains[0].at.dir == Direction::Backward,
           "with migrations: the train is on the new edge, 100 m in");
    // a removed edge with no migration
    auto gone = detailFiles();
    gone["sections/one_two/topology.json"] = R"({ "edges": [ { "id": "main", "from": "a", "to": "b" } ] })";
    gone["sections/one_two/geometry.json"] = R"({ "edges": { "main": { "start": [200, 0, 0], "azimuth": 90, "horizontal": [ { "type": "straight", "length": 713.195 } ] } } })";
    gone["sections/one_two/ports.json"] = R"({ "ports": [ { "name": "west", "at": "main.start" }, { "name": "east", "at": "main.end" } ] })";
    Built v4 = build({macroFiles(), gone});
    const auto lost = resolveSave(save, *v4.result.snapshot, loadMigrations(v4.set, problems));
    expect(!lost && lost.error().find("no migration maps it") != std::string::npos, "a removed edge without a migration: load refused");
    const auto keys = unmigratedKeys(s1, *v4.result.snapshot, {});
    expect(keys.size() == 1 && keys[0] == "zz.test.section.one_two:edge.e1", "the compiler lists keys that disappear without a migration");
    expect(problems.empty(), "migration files read");
}

} // namespace

// A world's drive as a native route (route/WorldRoute.hpp): the built route's rail 0 follows the
// compiled track — straight, the S-curves into a loop track, and a run against the edges'
// direction. Blocks turn by the exact heading change, but each is one arc (openBVE geometry): a
// curve starting inside a block leaves an offset of up to L²·Δk/8 (0.26 m for 25 m and R 300),
// which does not grow along the line.
void worldRouteTests(const std::filesystem::path& examples) {
    std::error_code ec;
    const std::filesystem::path dir = std::filesystem::temp_directory_path(ec) / "ots-world-route-test";
    std::filesystem::create_directories(dir, ec);
    const std::filesystem::path root = std::filesystem::absolute(examples);
    auto world = [&](std::string_view from, std::string_view to, std::string_view extra = "") {
        std::string pk;
        for (const char* p : {"ExampleMacro", "ExampleMacroEast", "ExampleDetail", "ExampleDetailAlt"}) pk += std::format("{}\"{}\"", pk.empty() ? "" : ", ", (root / p).generic_string());
        const std::filesystem::path f = dir / "Test.world.json";
        writeFile(f.string(), std::format(R"({{"format": "ots-world", "formatVersion": 1, "packages": [{}], "select": {{"zz.example.station.bravo": "zz.example.package.detail"}},
            "drive": {{"from": "{}", "to": "{}" {}}}}})", pk, from, to, extra));
        return f;
    };
    // largest horizontal and vertical difference between the route's rail 0 and the compiled track
    auto compare = [&](const std::filesystem::path& f, std::string_view what, double tolH, double tolV) -> std::optional<Route> {
        auto text = worldRouteJSON(f);
        if (!text) return expect(false, std::format("{}: {}", what, text.error())), std::nullopt;
        auto j = JSON::parse(text->json);
        ObjectLibrary lib;
        auto loaded = j ? buildNativeRoute(*j, f, lib) : Expected<LoadedRoute>(Unexpected(j.error()));
        if (!loaded) return expect(false, std::format("{}: {}", what, loaded.error())), std::nullopt;
        const Route& r = loaded->route;
        const ENUFrame enu(text->trace.front().second);
        const glm::dvec3 d0 = enu.fromECEF(toECEF(text->trace[1].second));
        const double az = std::atan2(d0.x, d0.y); // the start direction on the map
        const glm::dvec2 fwd(std::sin(az), std::cos(az)), right(std::cos(az), -std::sin(az));
        const glm::dvec3 p0 = r.poseAt(0.0).position;
        double dh = 0.0, dv = 0.0;
        for (const auto& [at, g] : text->trace) {
            const glm::dvec3 e = enu.fromECEF(toECEF(g));
            const glm::dvec3 p = r.poseAt(at).position - p0;
            dh = std::max(dh, glm::length(glm::dvec2(p.x, p.z) - glm::dvec2(glm::dot(glm::dvec2(e), right), glm::dot(glm::dvec2(e), fwd))));
            dv = std::max(dv, std::abs(p.y - (g.height - text->trace.front().second.height)));
        }
        expect(dh < tolH && dv < tolV, std::format("{}: {:.0f} m, rail 0 within {:.3f} m across, {:.3f} m in height of the compiled track", what, text->trace.back().first, dh, dv));
        return std::move(loaded->route);
    };
    if (const auto r = compare(world("zz.example.station.alpha:edge.e1@10", "zz.example.station.bravo:edge.e6@90"), "drive alpha → bravo", 0.05, 0.05)) {
        expect(r->stations.size() == 1 && r->stations[0].shownName() == "알파" && r->stations[0].doors == -1, "drive: alpha's platform is a station on the left, named from the catalog");
        expect(std::ranges::any_of(r->sections, [](const Section& sc) { return sc.name == "알파 출발" && sc.departureStation == 0u; }), "drive: alpha's starting signal holds the train");
        expect(r->limits.size() == 3 && std::abs(r->speedLimitAt(1000.0) * 3.6 - 150.0) < 1e-6, "drive: speed limits from the edge attributes");
        expect(r->safetyZones.size() == 1 && r->safetyZones[0].system == "ats", "drive: train protection from the edge attributes");
        // the loop tracks of both stations beside rail 0, each left and joined by two turnouts
        const TrackNetwork& net = r->network;
        int joined = 0;
        for (const TrackSwitch& sw : net.switches)
            for (const u32 opt : sw.options) {
                const TrackEdge& lead = net.edges[opt];
                if (!lead.connecting()) continue;
                const u32 far = std::abs(lead.offsetAt(lead.s0)) < 1e-3 ? lead.node1 : lead.node0;
                for (const u32 e : net.nodes[far].minus.size() + net.nodes[far].plus.size() ? std::vector<u32>(net.nodes[far].minus.begin(), net.nodes[far].minus.end()) : std::vector<u32>{})
                    if (!net.edges[e].connecting() && std::abs(net.edges[e].offsetAt(0.5 * (net.edges[e].s0 + net.edges[e].s1)) + 4.5) < 0.05) ++joined;
                for (const u32 e : net.nodes[far].plus)
                    if (!net.edges[e].connecting() && std::abs(net.edges[e].offsetAt(0.5 * (net.edges[e].s0 + net.edges[e].s1)) + 4.5) < 0.05) ++joined;
            }
        expect(net.switches.size() == 4 && joined == 4, std::format("drive: the stations' loop tracks lie 4.5 m left, joined to rail 0 by 4 turnouts ({} switches, {} joins)", net.switches.size(), joined));
    }
    compare(world("zz.example.station.alpha:edge.e1@10", "zz.example.station.alpha:edge.e4@40"), "drive into alpha's loop track (S-curves)", 0.5, 0.05);
    compare(world("zz.example.station.bravo:edge.e1@90:backward", "zz.example.station.alpha:edge.e3@20"), "drive against the edges' direction", 0.5, 0.05);
    expect(!worldRouteJSON(world("zz.example.station.alpha:edge.e1@10", "zz.example.station.alpha:edge.e9@1")), "drive: an unknown edge is refused");
    {
        // a branch line (지선) leaving station one's main track: R 300 30° to the left, then 600 m
        // straight with a platform; it becomes a native line from the switch, its end where the
        // world has it, the platform a station on it
        std::map<std::string, std::string> detail = detailFiles();
        for (auto it = detail.begin(); it != detail.end();) it = it->first.starts_with("facilities/one/") ? detail.erase(it) : std::next(it);
        detail["manifest.json"] = manifest("zz.test.package.detail", "infrastructure", R"(, "requires": [ { "id": "zz.test.package.macro", "version": ">=1.0.0" } ], "implements": [
            { "resource": "zz.test.station.one", "components": ["ports", "topology", "geometry", "attributes", "platforms"] },
            { "resource": "zz.test.station.two", "components": ["ports", "topology", "geometry", "attributes", "references"] },
            { "resource": "zz.test.section.one_two", "components": ["ports", "topology", "geometry", "attributes", "references"] } ])");
        detail["facilities/one/facility.json"] = std::format(R"({{ "id": "zz.test.station.one", "uuid": "{}", "frame": {{ "origin": [0, 0, 0] }} }})", kUuid[0]);
        detail["facilities/one/ports.json"] = R"({ "ports": [ { "name": "east", "at": "m2.end" } ] })";
        detail["facilities/one/attributes.json"] = R"({ "default": { "gauge": 1435, "electrification": "ac25k" }, "edges": { "b1": { "maxSpeedKmh": 45 }, "b2": { "maxSpeedKmh": 45 } } })";
        detail["facilities/one/topology.json"] = R"({ "edges": [ { "id": "m1", "from": "a", "to": "b" }, { "id": "m2", "from": "b", "to": "c" },
            { "id": "b1", "from": "b", "to": "d" }, { "id": "b2", "from": "d", "to": "e" } ],
          "switches": [ { "id": "w1", "toe": "m1.end", "normal": "m2.start", "reverse": "b1.start" } ] })";
        const double arc = 300.0 * std::numbers::pi / 6.0;
        detail["facilities/one/geometry.json"] = std::format(R"({{ "edges": {{
            "m1": {{ "start": [-200, 0, 0], "azimuth": 90, "horizontal": [ {{ "type": "straight", "length": 100 }} ] }},
            "m2": {{ "start": [-100, 0, 0], "azimuth": 90, "horizontal": [ {{ "type": "straight", "length": 300 }} ] }},
            "b1": {{ "start": [-100, 0, 0], "azimuth": 90, "horizontal": [ {{ "type": "arc", "length": {}, "radius": -300 }} ] }},
            "b2": {{ "start": [50, {}, 0], "azimuth": 60, "horizontal": [ {{ "type": "straight", "length": 600 }} ] }} }} }})",
                                                             arc, 300.0 * (1.0 - std::cos(std::numbers::pi / 6.0)));
        detail["facilities/one/platforms.json"] = R"({ "platforms": [ { "id": "p1", "edge": "b2", "from": 300, "to": 500, "side": "right" } ] })";
        const std::filesystem::path pk = dir / "branch";
        for (const auto& [name, files] : {std::pair{"macro", macroFiles()}, std::pair{"detail", detail}})
            for (const auto& [path, text] : files) {
                std::filesystem::create_directories((pk / name / path).parent_path(), ec);
                writeFile((pk / name / path).string(), text);
            }
        const std::filesystem::path f = dir / "Branch.world.json";
        writeFile(f.string(), std::format(R"({{"format": "ots-world", "formatVersion": 1, "packages": ["{}", "{}"],
            "drive": {{"from": "zz.test.station.one:edge.m1@10", "to": "zz.test.station.two:edge.e1@100"}}}})", (pk / "macro").generic_string(), (pk / "detail").generic_string()));
        ObjectLibrary lib;
        auto loaded = loadWorldRoute(f, lib);
        if (!loaded) {
            expect(false, std::format("branch line: {}", loaded.error()));
        } else {
            const Route& rt = loaded->route;
            // the branch's end: from the switch (x −100) 300·sin 30° east and 300·(1 − cos 30°) north,
            // then 600 m at 30° from east; the route starts at x −190 heading east (z), +x south
            const double ex = -100.0 + 150.0 + 600.0 * std::cos(std::numbers::pi / 6.0), ey = 300.0 * (1.0 - std::cos(std::numbers::pi / 6.0)) + 300.0;
            const glm::dvec3 end = rt.branches.empty() ? glm::dvec3(0.0) : rt.branches[0].poseAt(rt.branches[0].length).position - rt.poseAt(0.0).position;
            const double miss = glm::length(glm::dvec2(end.z, end.x) - glm::dvec2(ex + 190.0, -ey));
            const bool sw = std::ranges::any_of(rt.network.switches, [&](const TrackSwitch& w) { return std::abs(rt.network.nodes[w.node].s - 90.0) < 0.5; });
            expect(rt.branches.size() == 1 && std::abs(rt.branches[0].length - (arc + 600.0)) < 0.5 && miss < 1.0 && sw && rt.branchStations.size() == 1 &&
                       std::abs(rt.branches[0].speedLimit * 3.6 - 45.0) < 1e-6,
                   std::format("branch line: a native line from the switch at 90 m, its end {:.2f} m from the world's, a station on it, 45 km/h", miss));
        }
    }
    {
        // the session key (Hello::routeHash): the same world through other paths → the same key,
        // another drive → another
        const auto h1 = worldRouteJSON(world("zz.example.station.alpha:edge.e1@10", "zz.example.station.bravo:edge.e6@90"));
        std::filesystem::create_directory_symlink(root, dir / "elsewhere", ec);
        std::string pk;
        for (const char* p : {"ExampleMacro", "ExampleMacroEast", "ExampleDetail", "ExampleDetailAlt"}) pk += std::format("{}\"{}\"", pk.empty() ? "" : ", ", (dir / "elsewhere" / p).generic_string());
        const std::filesystem::path f2 = dir / "Elsewhere.world.json";
        writeFile(f2.string(), std::format(R"({{"format": "ots-world", "formatVersion": 1, "packages": [{}], "select": {{"zz.example.station.bravo": "zz.example.package.detail"}},
            "drive": {{"from": "zz.example.station.alpha:edge.e1@10", "to": "zz.example.station.bravo:edge.e6@90", "name": "다른 이름"}}}})", pk));
        const auto h2 = worldRouteJSON(f2);
        const auto h3 = worldRouteJSON(world("zz.example.station.alpha:edge.e1@10", "zz.example.station.bravo:edge.e6@80"));
        expect(h1 && h2 && h3 && h1->hash == h2->hash && h1->hash != h3->hash && h1->json != h2->json,
               "drive: the session key follows infraHash and the drive, not the package paths or the name");
    }
    {
        // the route knows where it lies: terrain anchors without writing any
        ObjectLibrary lib;
        auto r = loadWorldRoute(world("zz.example.station.alpha:edge.e1@10", "zz.example.station.bravo:edge.e6@90"), lib);
        const std::filesystem::path tf = dir / "Test.terrain.json";
        writeFile(tf.string(), R"({ "width": 500 })");
        const auto ts = r ? loadTerrainSettings(tf, r->route) : Expected<TerrainSettings>(Unexpected(r.error()));
        const bool ok = ts && r->route.mapAnchors.size() == 27 && ts->anchors.size() == 27 && std::abs(ts->anchors.back().track - 6346.0275) < 1e-3 &&
                        std::abs(ts->anchors.front().lat - 0.01) < 1e-6 && findTerrainFile(dir / "Test.world.json") == tf;
        expect(ok, std::format("drive: terrain anchors from the world every 250 m ({}), Test.world.json → Test.terrain.json", r ? r->route.mapAnchors.size() : 0));
        {
            // with the geoid's height there the anchors carry rail altitudes (ellipsoidal height − N)
            ObjectLibrary lib2;
            const auto rg = loadWorldRoute(world("zz.example.station.alpha:edge.e1@10", "zz.example.station.bravo:edge.e6@90", ", \"geoidHeight\": 25"), lib2);
            const auto tg = rg ? loadTerrainSettings(tf, rg->route) : Expected<TerrainSettings>(Unexpected(rg.error()));
            expect(tg && ts && !tg->anchors.empty() && std::isnan(ts->anchors.front().elevation) &&
                       std::abs(tg->anchors.front().elevation - (rg->route.mapAnchors.front().height - 25.0)) < 1e-9,
                   "drive: with \"geoidHeight\" the terrain anchors are rail altitudes (h − N)");
        }
        // the stations' interlocking routes on the built route: alpha's five (bravo's implementation
        // has none); dep1 starts at alpha's starting signal with both switches normal, dep2 (its
        // entry on the loop track) needs the trailing switch at 490 m reverse; conflicts kept
        if (r) {
            const Route& rt = r->route;
            auto find = [&](std::string_view n) {
                const auto it = std::ranges::find(rt.interlocking, n, &Route::InterlockingRoute::name);
                return it == rt.interlocking.end() ? nullptr : &*it;
            };
            const auto *dep1 = find("알파 dep1"), *dep2 = find("알파 dep2");
            auto at = [&](std::size_t k) { return rt.network.nodes[rt.network.switches[k].node].s; };
            const bool good = rt.interlocking.size() == 5 && dep1 && dep2 && dep1->entry && rt.sections[*dep1->entry].name == "알파 출발" && dep1->switches.size() == 2 &&
                              !dep1->switches[0].second && !dep1->switches[1].second && !dep2->entry && dep2->switches.size() == 1 && dep2->switches[0].second &&
                              std::abs(at(dep2->switches[0].first) - 490.0) < 0.5 &&
                              std::ranges::find(dep2->conflicts, std::size_t(dep1 - rt.interlocking.data())) != dep2->conflicts.end() &&
                              // its track from the signal on: rail 0 480 → 790 m (the platform behind the signal not in it)
                              !dep1->path.empty() && std::ranges::all_of(dep1->path, [](const auto& p) { return std::get<0>(p) == 0; }) &&
                              std::abs(std::get<1>(dep1->path.front()) - 480.0) < 0.5 && std::abs(std::get<2>(dep1->path.back()) - 790.0) < 0.5 &&
                              std::ranges::any_of(dep2->path, [](const auto& p) { return std::get<0>(p) != 0; }); // dep2 starts on the loop track
            expect(good, std::format("drive: the interlocking routes on the built route ({}), dep1 from 알파 출발 over 480–790 m, dep2 from the loop throws 490 m reverse, they conflict",
                                     rt.interlocking.size()));
        }
    }
    {
        // double track in station one: the second track 4.5 m left (north), a crossover to it
        // (two R 300 arcs) leaving the main track at x = −100
        std::map<std::string, std::string> detail = detailFiles();
        for (auto it = detail.begin(); it != detail.end();) it = it->first.starts_with("facilities/one/") ? detail.erase(it) : std::next(it);
        detail["manifest.json"] = manifest("zz.test.package.detail", "infrastructure", R"(, "requires": [ { "id": "zz.test.package.macro", "version": ">=1.0.0" } ], "implements": [
            { "resource": "zz.test.station.one", "components": ["ports", "topology", "geometry", "attributes"] },
            { "resource": "zz.test.station.two", "components": ["ports", "topology", "geometry", "attributes", "references"] },
            { "resource": "zz.test.section.one_two", "components": ["ports", "topology", "geometry", "attributes", "references"] } ])");
        detail["facilities/one/facility.json"] = std::format(R"({{ "id": "zz.test.station.one", "uuid": "{}", "frame": {{ "origin": [0, 0, 0] }} }})", kUuid[0]);
        detail["facilities/one/ports.json"] = R"({ "ports": [ { "name": "east", "at": "m2.end" } ] })";
        detail["facilities/one/attributes.json"] = R"({ "default": { "gauge": 1435, "electrification": "ac25k" } })";
        detail["facilities/one/topology.json"] = R"({ "edges": [ { "id": "m1", "from": "a", "to": "b" }, { "id": "m2", "from": "b", "to": "c" },
            { "id": "t1", "from": "d", "to": "e" }, { "id": "t2", "from": "e", "to": "f" }, { "id": "x", "from": "b", "to": "e" } ],
          "switches": [ { "id": "w1", "toe": "m1.end", "normal": "m2.start", "reverse": "x.start" },
                        { "id": "w2", "toe": "t2.start", "normal": "t1.end", "reverse": "x.end" } ] })";
        const double arc = 36.765349, dx = 2.0 * 300.0 * std::sin(arc / 300.0); // the crossover's length along the tracks
        detail["facilities/one/geometry.json"] = std::format(R"({{ "edges": {{
            "m1": {{ "start": [-200, 0, 0], "azimuth": 90, "horizontal": [ {{ "type": "straight", "length": 100 }} ] }},
            "m2": {{ "start": [-100, 0, 0], "azimuth": 90, "horizontal": [ {{ "type": "straight", "length": 300 }} ] }},
            "t1": {{ "start": [-150, 4.5, 0], "azimuth": 90, "horizontal": [ {{ "type": "straight", "length": {} }} ] }},
            "t2": {{ "start": [{}, 4.5, 0], "azimuth": 90, "horizontal": [ {{ "type": "straight", "length": {} }} ] }},
            "x": {{ "start": [-100, 0, 0], "azimuth": 90, "horizontal": [ {{ "type": "arc", "length": {}, "radius": -300 }}, {{ "type": "arc", "length": {}, "radius": 300 }} ] }} }} }})",
                                                             50.0 + dx, -100.0 + dx, 300.0 - dx, arc, arc);
        const std::filesystem::path pk = dir / "double";
        for (const auto& [name, files] : {std::pair{"macro", macroFiles()}, std::pair{"detail", detail}})
            for (const auto& [path, text] : files) {
                std::filesystem::create_directories((pk / name / path).parent_path(), ec);
                writeFile((pk / name / path).string(), text);
            }
        const std::filesystem::path f = dir / "Double.world.json";
        writeFile(f.string(), std::format(R"({{"format": "ots-world", "formatVersion": 1, "packages": ["{}", "{}"],
            "drive": {{"from": "zz.test.station.one:edge.m1@10", "to": "zz.test.station.two:edge.e1@100"}}}})", (pk / "macro").generic_string(), (pk / "detail").generic_string()));
        auto text = worldRouteJSON(f);
        auto j = text ? JSON::parse(text->json) : Expected<JSON>(Unexpected(text.error()));
        ObjectLibrary lib;
        auto loaded = j ? buildNativeRoute(*j, f, lib) : Expected<LoadedRoute>(Unexpected(j.error()));
        if (!loaded) {
            expect(false, std::format("drive on double track: {}", loaded.error()));
        } else {
            const TrackNetwork& net = loaded->route.network;
            bool parallel = false, crossover = false;
            for (const TrackEdge& e : net.edges) {
                if (!e.connecting() && e.path && std::abs(e.offsetAt(0.5 * (e.s0 + e.s1)) + 4.5) < 0.01) parallel = true;
                if (e.connecting() && std::abs(e.s0 - 90.0) < 0.01 && std::abs(e.path->from) < 1e-3 && std::abs(e.path->to + 4.5) < 1e-3) crossover = true;
            }
            expect(parallel && crossover && net.switches.size() == 2,
                   std::format("drive on double track: the second track 4.5 m left and a crossover to it from 90 m ({} switches)", net.switches.size()));
        }
    }
    {
        // the same with a second crossover from the left track back to the main from the same
        // place: a scissors crossover (their leads cross in the middle)
        // (two R 300 arcs) leaving the main track at x = −100
        std::map<std::string, std::string> detail = detailFiles();
        for (auto it = detail.begin(); it != detail.end();) it = it->first.starts_with("facilities/one/") ? detail.erase(it) : std::next(it);
        detail["manifest.json"] = manifest("zz.test.package.detail", "infrastructure", R"(, "requires": [ { "id": "zz.test.package.macro", "version": ">=1.0.0" } ], "implements": [
            { "resource": "zz.test.station.one", "components": ["ports", "topology", "geometry", "attributes"] },
            { "resource": "zz.test.station.two", "components": ["ports", "topology", "geometry", "attributes", "references"] },
            { "resource": "zz.test.section.one_two", "components": ["ports", "topology", "geometry", "attributes", "references"] } ])");
        detail["facilities/one/facility.json"] = std::format(R"({{ "id": "zz.test.station.one", "uuid": "{}", "frame": {{ "origin": [0, 0, 0] }} }})", kUuid[0]);
        detail["facilities/one/ports.json"] = R"({ "ports": [ { "name": "east", "at": "m3.end" } ] })";
        detail["facilities/one/attributes.json"] = R"({ "default": { "gauge": 1435, "electrification": "ac25k" } })";
        detail["facilities/one/topology.json"] = R"({ "edges": [ { "id": "m1", "from": "a", "to": "b" }, { "id": "m2", "from": "b", "to": "g" }, { "id": "m3", "from": "g", "to": "c" },
            { "id": "t0", "from": "d", "to": "h" }, { "id": "t1", "from": "h", "to": "e" }, { "id": "t2", "from": "e", "to": "f" },
            { "id": "x", "from": "b", "to": "e" }, { "id": "y", "from": "h", "to": "g" } ],
          "switches": [ { "id": "w1", "toe": "m1.end", "normal": "m2.start", "reverse": "x.start" },
                        { "id": "w2", "toe": "t2.start", "normal": "t1.end", "reverse": "x.end" },
                        { "id": "w3", "toe": "t0.end", "normal": "t1.start", "reverse": "y.start" },
                        { "id": "w4", "toe": "m3.start", "normal": "m2.end", "reverse": "y.end" } ] })";
        const double arc = 36.765349, dx = 2.0 * 300.0 * std::sin(arc / 300.0); // the crossover's length along the tracks
        detail["facilities/one/geometry.json"] = std::format(R"({{ "edges": {{
            "m1": {{ "start": [-200, 0, 0], "azimuth": 90, "horizontal": [ {{ "type": "straight", "length": 100 }} ] }},
            "m2": {{ "start": [-100, 0, 0], "azimuth": 90, "horizontal": [ {{ "type": "straight", "length": {} }} ] }},
            "m3": {{ "start": [{}, 0, 0], "azimuth": 90, "horizontal": [ {{ "type": "straight", "length": {} }} ] }},
            "t0": {{ "start": [-150, 4.5, 0], "azimuth": 90, "horizontal": [ {{ "type": "straight", "length": 50 }} ] }},
            "t1": {{ "start": [-100, 4.5, 0], "azimuth": 90, "horizontal": [ {{ "type": "straight", "length": {} }} ] }},
            "t2": {{ "start": [{}, 4.5, 0], "azimuth": 90, "horizontal": [ {{ "type": "straight", "length": {} }} ] }},
            "x": {{ "start": [-100, 0, 0], "azimuth": 90, "horizontal": [ {{ "type": "arc", "length": {}, "radius": -300 }}, {{ "type": "arc", "length": {}, "radius": 300 }} ] }},
            "y": {{ "start": [-100, 4.5, 0], "azimuth": 90, "horizontal": [ {{ "type": "arc", "length": {}, "radius": 300 }}, {{ "type": "arc", "length": {}, "radius": -300 }} ] }} }} }})",
                                                             dx, -100.0 + dx, 300.0 - dx, dx, -100.0 + dx, 300.0 - dx, arc, arc, arc, arc);
        const std::filesystem::path pk = dir / "scissors";
        for (const auto& [name, files] : {std::pair{"macro", macroFiles()}, std::pair{"detail", detail}})
            for (const auto& [path, text] : files) {
                std::filesystem::create_directories((pk / name / path).parent_path(), ec);
                writeFile((pk / name / path).string(), text);
            }
        const std::filesystem::path f = dir / "Scissors.world.json";
        writeFile(f.string(), std::format(R"({{"format": "ots-world", "formatVersion": 1, "packages": ["{}", "{}"],
            "drive": {{"from": "zz.test.station.one:edge.m1@10", "to": "zz.test.station.two:edge.e1@100"}}}})", (pk / "macro").generic_string(), (pk / "detail").generic_string()));
        auto text = worldRouteJSON(f);
        auto j = text ? JSON::parse(text->json) : Expected<JSON>(Unexpected(text.error()));
        ObjectLibrary lib;
        auto loaded = j ? buildNativeRoute(*j, f, lib) : Expected<LoadedRoute>(Unexpected(j.error()));
        if (!loaded) {
            expect(false, std::format("drive on double track: {}", loaded.error()));
        } else {
            const TrackNetwork& net = loaded->route.network;
            int leads = 0;
            for (const TrackEdge& e : net.edges)
                if (e.connecting() && std::abs(e.s0 - 90.0) < 0.01 && std::abs(std::abs(e.path->to - e.path->from) - 4.5) < 1e-3) ++leads;
            expect(leads == 2 && net.switches.size() == 4 && text->json.find("\"scissors\"") != std::string::npos,
                   std::format("drive on double track: two crossovers the other way about from 90 m are a scissors ({} leads, {} switches)", leads, net.switches.size()));
        }
    }
    {
        const std::filesystem::path f = dir / "NoDrive.world.json";
        writeFile(f.string(), R"({"format": "ots-world", "formatVersion": 1, "packages": []})");
        expect(!worldRouteJSON(f), "drive: a world without \"drive\" has nothing to run");
    }
    std::filesystem::remove_all(dir, ec);
}

// AI trains on a compiled world's single track with a passing loop (examples/world/Overtake).
//  * overtaking: the stopping train waits on Naru's loop while the fast one passes on the main,
//    then rejoins once the main is clear — asked for ("sidings") or on its own (a faster train
//    of its way close behind);
//  * crossing (교행): an up and a down train meet at Naru; the one that comes first takes the
//    loop, the other passes on the main, both reach their terminals, never face to face on the
//    same track.
void worldTrafficTests(const std::filesystem::path& examples) {
    ObjectLibrary lib;
    const auto r = loadWorldRoute(examples / "Overtake" / "Overtake.world.json", lib);
    const auto def = loadTrain(examples.parent_path() / "trains" / "test-emu", lib);
    const auto overtake = loadTrafficConfig(examples / "Overtake" / "Overtake.traffic.json");
    const auto crossing = loadTrafficConfig(examples / "Overtake" / "Crossing.traffic.json");
    if (!r || !def || !overtake || overtake->trains.size() != 2 || !crossing || crossing->trains.size() != 2) return expect(false, "traffic: the Overtake example loads");
    struct Outcome {
        bool sided = false, overtaken = false, rejoined = false, met = false, done = false;
        int sidedTrain = -1;
    };
    auto run = [&](const TrafficConfig& tc, bool sidings) {
        Simulation sim(r->route, *def);
        for (const TrafficEntry& e : tc.trains) {
            TrafficOptions o = e.options;
            if (!sidings) o.sidings.clear();
            sim.addTraffic(*def, o);
        }
        sim.start();
        sim.setPlayerPresent(false); // the AI trains alone
        Outcome out;
        for (double t = 0.0; t < 16 * 60.0; t += 1.0 / 30.0) {
            sim.update(1.0 / 30.0);
            const TrafficTrain &a = sim.traffic[0], &b = sim.traffic[1];
            // the one that stepped aside back on the main (the other may have left the route)
            if (out.overtaken && out.sidedTrain >= 0 && sim.traffic[std::size_t(out.sidedTrain)].active() && sim.lineOf(sim.traffic[std::size_t(out.sidedTrain)].train()) == 0)
                out.rejoined = true;
            if (!a.active() || !b.active()) continue;
            const bool aSide = sim.lineOf(a.train()) != 0, bSide = sim.lineOf(b.train()) != 0;
            if (aSide && out.sidedTrain < 0) out.sidedTrain = 0;
            if (bSide && out.sidedTrain < 0) out.sidedTrain = 1;
            out.sided |= aSide || bSide;
            if (b.direction() == a.direction() && b.train().front > a.train().front + 50.0) out.overtaken = out.overtaken || out.sided;
            if (b.direction() != a.direction() && b.train().lead() < a.train().lead()) out.overtaken = out.overtaken || out.sided; // passed each other
            const auto [alo, ahi] = a.train().routeExtent();
            const auto [blo, bhi] = b.train().routeExtent();
            out.met |= !aSide && !bSide && std::max(alo, blo) < std::min(ahi, bhi); // both on the main, overlapping
        }
        out.done = sim.traffic[0].state() == TrafficTrain::State::Done && sim.traffic[1].state() == TrafficTrain::State::Done;
        return out;
    };
    const Outcome asked = run(*overtake, true), own = run(*overtake, false), cross = run(*crossing, true);
    expect(asked.sided && asked.overtaken && asked.rejoined && !asked.met && asked.sidedTrain == 0,
           "traffic: the stopping train waits on Naru's loop (\"sidings\"), the fast one passes, it rejoins the main");
    expect(own.sided && own.overtaken && !own.met && own.sidedTrain == 0, "traffic: without \"sidings\" it steps aside on its own (a faster train close behind)");
    expect(cross.sided && cross.overtaken && cross.rejoined && !cross.met && cross.done,
           "traffic: up and down trains cross at Naru (one in the loop, one on the main) and both reach their terminals");
    // three trains on the single track: two up, one down; Naru holds two at a time, so the
    // stretches are granted with room for each at the place ahead; all three reach their terminals
    {
        Simulation sim(r->route, *def);
        for (const TrafficEntry& e : crossing->trains) sim.addTraffic(*def, e.options);
        TrafficOptions third = crossing->trains[0].options;
        third.name = "상행 2", third.departure = *third.departure + 150.0;
        sim.addTraffic(*def, third);
        sim.start();
        sim.setPlayerPresent(false);
        bool faced = false;
        for (double t = 0.0; t < 25 * 60.0; t += 1.0 / 30.0) {
            sim.update(1.0 / 30.0);
            for (std::size_t i = 0; i < 3; ++i)
                for (std::size_t j = i + 1; j < 3; ++j) {
                    const TrafficTrain &a = sim.traffic[i], &b = sim.traffic[j];
                    if (!a.active() || !b.active() || a.direction() == b.direction()) continue;
                    if (sim.lineOf(a.train()) != 0 || sim.lineOf(b.train()) != 0) continue;
                    const auto [alo, ahi] = a.train().routeExtent();
                    const auto [blo, bhi] = b.train().routeExtent();
                    faced |= std::max(alo, blo) < std::min(ahi, bhi);
                }
        }
        const bool done = std::ranges::all_of(sim.traffic, [](const TrafficTrain& t) { return t.state() == TrafficTrain::State::Done; });
        expect(done && !faced, "traffic: two up trains and a down train on the single track all reach their terminals, never face to face");
    }
    // meso simulation: with every train far from the player (it is not on the track) the
    // crossing still works, and the trains arrive within a fifth of their full-model times
    {
        auto finish = [&](double meso) {
            Simulation sim(r->route, *def);
            sim.mesoDistance = meso;
            for (const TrafficEntry& e : crossing->trains) sim.addTraffic(*def, e.options);
            sim.start();
            sim.setPlayerPresent(false);
            std::array<double, 2> done{-1.0, -1.0};
            bool faced = false;
            for (double t = 0.0; t < 20 * 60.0; t += 1.0 / 30.0) {
                sim.update(1.0 / 30.0);
                for (std::size_t i = 0; i < 2; ++i)
                    if (done[i] < 0.0 && sim.traffic[i].state() == TrafficTrain::State::Done) done[i] = t;
                const TrafficTrain &a = sim.traffic[0], &b = sim.traffic[1];
                if (a.active() && b.active() && sim.lineOf(a.train()) == 0 && sim.lineOf(b.train()) == 0) {
                    const auto [alo, ahi] = a.train().routeExtent();
                    const auto [blo, bhi] = b.train().routeExtent();
                    faced |= std::max(alo, blo) < std::min(ahi, bhi);
                }
            }
            return std::pair{done, faced};
        };
        const auto [full, fullFaced] = finish(0.0);
        const auto [meso, mesoFaced] = finish(1.0);
        bool close = true;
        for (std::size_t i = 0; i < 2; ++i) close = close && full[i] > 0.0 && meso[i] > 0.0 && std::abs(meso[i] - full[i]) < 0.2 * full[i];
        expect(close && !fullFaced && !mesoFaced, std::format("traffic: meso simulation crosses too, arriving at {:.0f} / {:.0f} s (full model {:.0f} / {:.0f} s)", meso[0], meso[1],
                                                              full[0], full[1]));
    }
    // double track (examples/world/DoubleTrack): the down train runs on the down line beside the
    // main (its edges only allow the down way), so both run through without waiting
    {
        ObjectLibrary lib2;
        const auto dr = loadWorldRoute(examples / "DoubleTrack" / "DoubleTrack.world.json", lib2);
        const auto dc = loadTrafficConfig(examples / "DoubleTrack" / "DoubleTrack.traffic.json");
        if (!dr || !dc || dc->trains.size() != 2) return expect(false, "traffic: the DoubleTrack example loads");
        Simulation sim(dr->route, *def);
        for (const TrafficEntry& e : dc->trains) sim.addTraffic(*def, e.options);
        sim.start();
        sim.setPlayerPresent(false);
        bool ownLine = false, stoppedBetween = false;
        for (double t = 0.0; t < 8 * 60.0; t += 1.0 / 30.0) {
            sim.update(1.0 / 30.0);
            const TrafficTrain& down = sim.traffic[1];
            if (!down.active()) continue;
            const std::size_t l = sim.lineOf(down.train());
            ownLine |= l != 0 && dr->route.signalLines[l].dir < 0;
            const double at = down.train().routePosition(down.train().lead());
            stoppedBetween |= std::abs(down.train().speed) < 0.1 && at > 800.0 && at < 3200.0 && sim.traffic[0].active();
        }
        const bool done = std::ranges::all_of(sim.traffic, [](const TrafficTrain& t) { return t.state() == TrafficTrain::State::Done; });
        expect(ownLine && done && !stoppedBetween, "traffic: on a double track the down train keeps to the down line and neither waits for the other");
    }
}

// The world runtime's train (world/WorldFollower): a TrainSim on the compiled railway itself.
// It runs the edges the path finder would (switches normal), into the loop with the first switch
// reverse, its cars sit on the alignments (1 mm), and it stops at the buffer of an open port.
void worldRuntimeTests(const std::filesystem::path& examples) {
    LoadedWorld w;
    if (!loadWorld({(examples / "ExampleWorld.world.json").string()}, {}, w)) return expect(false, "world runtime: the example world loads");
    CompileResult r = compile(w.set, w.macro, w.options);
    if (!r.snapshot) return expect(false, "world runtime: the example world compiles");
    const RailSnapshot& s = *r.snapshot;
    ObjectLibrary lib;
    const auto def = loadTrain(examples.parent_path() / "trains" / "test-emu", lib);
    if (!def) return expect(false, "world runtime: the test train loads");
    const auto e1 = *s.findEdge(*content::parseAddress("zz.example.station.alpha:edge.e1"));
    static const Route noRoute{};
    auto run = [&](bool loop, double seconds, std::vector<u32>& edges, double& worst, bool& buffer) {
        world::WorldTrack track(s, s.geodetic({e1, 0.0}));
        if (loop) track.switches[s.findSwitch(*content::parseAddress("zz.example.station.alpha:switch.w1"))->index()] = 1;
        world::WorldFollower f(track);
        TrainSim t(*def, noRoute);
        t.useFollower(&f);
        f.startAt({{e1, 100.0}, Direction::Forward});
        t.placeAt(1000.0);
        t.reverser = 1, t.brakeNotch = 0, t.powerNotch = t.maxPower();
        edges.clear(), worst = 0.0, buffer = false;
        for (double x = 0.0; x < seconds; x += 1.0 / 60.0) {
            if (loop && std::abs(t.speed) > 12.0) t.powerNotch = 0; // keep it slow through the turnout
            t.update(1.0 / 60.0);
            const u32 e = f.at(t.front).at.edge.index();
            if (edges.empty() || edges.back() != e) edges.push_back(e);
            const glm::dvec3 want = track.engineAt(f.at(t.front).at);
            worst = std::max(worst, glm::length(t.trackPose(t.front).position - want));
            buffer = buffer || t.atBufferStop;
        }
        return t.speed;
    };
    std::vector<u32> edges;
    double worst = 0.0;
    bool buffer = false;
    run(false, 400.0, edges, worst, buffer);
    const auto path = findPath(s, {{{e1, 100.0}, Direction::Forward}, {*s.findEdge(*content::parseAddress("zz.example.station.bravo:edge.e6")), 50.0}, {.signalling = {"ats"}}});
    std::vector<u32> want;
    if (path)
        for (const Step& st : path->steps) want.push_back(st.edge.index());
    expect(path && edges.size() >= want.size() && std::equal(want.begin(), want.end(), edges.begin()) && worst < 1e-3 && buffer,
           std::format("world runtime: a train runs the path finder's edges ({} of {}), on the alignment within {:.4f} m, to the buffer stop", edges.size(), want.size(), worst));
    run(true, 60.0, edges, worst, buffer);
    const auto e3 = s.findEdge(*content::parseAddress("zz.example.station.alpha:edge.e3"));
    expect(e3 && std::ranges::find(edges, e3->index()) != edges.end(), "world runtime: with alpha's w1 reverse it runs into the loop (e3)");
    {
        // partitions stream around the camera: none 50 km away, alpha's near it (with its track,
        // platforms and signal heads), bravo's not yet; all dropped again far away
        world::WorldTrack track(s, s.geodetic({e1, 0.0}));
        ObjectLibrary slib;
        world::WorldScene scene(track, slib);
        const glm::dvec3 atAlpha = track.engineAt({e1, 200.0}), far = atAlpha + glm::dvec3(50000.0, 0.0, 0.0);
        scene.update(far, 1500.0, 3000.0);
        const std::size_t none = scene.loadedParts();
        scene.update(atAlpha, 1500.0, 3000.0);
        const std::size_t near = scene.loadedParts();
        std::size_t placements = 0, heads = 0;
        scene.forEach([&](const world::ScenePlacement& p) { ++placements, heads += p.signal.has_value(); });
        scene.update(far, 1500.0, 3000.0);
        expect(none == 0 && near >= 1 && near < scene.partCount() && heads == 4 && placements > 40 && scene.loadedParts() == 0,
               std::format("world runtime: partitions stream — {} far, {} of {} near alpha ({} placements, {} signal heads), {} after leaving", none, near, scene.partCount(),
                           placements, heads, scene.loadedParts()));
    }
    {
        // signalling: a train waits at alpha's platform (e2, front at 170 m) behind dep1 (190 m)
        world::WorldTrack track(s, s.geodetic({e1, 0.0}));
        world::WorldFollower f(track);
        TrainSim t(*def, noRoute);
        t.useFollower(&f);
        f.startAt({{*s.findEdge(*content::parseAddress("zz.example.station.alpha:edge.e2")), 170.0}, Direction::Forward});
        t.placeAt(1000.0);
        world::WorldSignals sig(track);
        sig.update({{&f, t.rear(), t.front}});
        auto signal = [&](std::string_view n) { return *s.findSignal(*content::parseAddress(std::format("zz.example.station.alpha:signal.{}", n))); };
        const int dep1 = sig.aspect(signal("dep1")), homeMain = sig.aspect(signal("home"));
        track.switches[s.findSwitch(*content::parseAddress("zz.example.station.alpha:switch.w2"))->index()] = 1;
        sig.update({{&f, t.rear(), t.front}});
        const int homeLoop = sig.aspect(signal("home")), dep1Off = sig.aspect(signal("dep1"));
        const auto ahead = sig.ahead(f, t.lead(), t.heading);
        expect(dep1 == 4 && homeMain == 0 && homeLoop == 4 && dep1Off == 0 && ahead && ahead->signal == signal("dep1") && std::abs(ahead->distance - 20.0) < 0.5,
               std::format("world runtime: signals — dep1 {} (its route lies), home {} (its route into the occupied platform), {} into the free loop, dep1 {} with w2 reverse; ahead {} m",
                           dep1, homeMain, homeLoop, dep1Off, ahead ? ahead->distance : -1.0));
    }
}

int worldSelftest(std::span<const std::string_view> a) {
    fails = 0;
    const std::filesystem::path examples = a.empty() ? std::filesystem::path("examples/world") : std::filesystem::path(a[0]);
    compilerTests();
    transitionTests();
    exampleTests(examples);
    saveTests();
    scenarioTests();
    worldRouteTests(examples);
    worldTrafficTests(examples);
    worldRuntimeTests(examples);
    phx::log::info("world-selftest: {}", fails ? std::format("{} FAILED", fails) : std::string("all passed"));
    return fails ? 1 : 0;
}

} // namespace ots::check
