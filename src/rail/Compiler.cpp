#include "rail/Compiler.hpp"

#include "rail/Cache.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <numeric>
#include <set>
#include <unordered_map>

namespace ots::rail {

using content::LoadedPackage;
using content::Report;

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kDeg = kPi / 180.0;

struct LocalPort {
    u32 edge = 0;
    EdgeEnd end = EdgeEnd::Start;
    [[nodiscard]] u32 index() const { return edge * 2 + (end == EdgeEnd::End ? 1 : 0); }
};

// One facility or section detail directory of one package.
struct DetailDir {
    const LoadedPackage* pkg = nullptr;
    std::string dir; // facilities/<d>/ or sections/<d>/
    bool section = false;
    Address id;
    JSON main;
    enum class Role : u8 { Owner, Implements, Extends } role = Role::Owner;
    std::vector<std::string> present; // component names with a file
    [[nodiscard]] bool has(std::string_view c) const { return std::ranges::find(present, c) != present.end(); }
    [[nodiscard]] std::string where(std::string_view file) const { return std::format("{}/{}{}", pkg->source->describe(), dir, file); }
};

// A part being compiled: names local to it, resolved to its own indices.
struct PartBuild {
    Address id;
    std::string uuid;
    const DetailDir* impl = nullptr;
    std::map<std::string, const DetailDir*> from; // component → the directory that supplies it
    PartFrame frame;
    std::array<Completeness, kComponents.size()> completeness{};

    std::vector<std::string> nodes;
    std::map<std::string, u32, std::less<>> nodeIdx;
    struct Edge {
        std::string name;
        u32 from = 0, to = 0;
        std::optional<EdgeGeometry> geo;
        EdgeAttributes attr;
        double length = 0.0;
        bool disabled = false; // a scenario closed it: no way on or off it (the track stays)
    };
    std::vector<Edge> edges;
    std::map<std::string, u32, std::less<>> edgeIdx;
    struct Switch {
        std::string name;
        u8 states = 2;
        bool used = false;
    };
    std::vector<Switch> switches;
    std::map<std::string, u32, std::less<>> switchIdx;
    struct Transition {
        LocalPort from, to;
        std::vector<std::pair<u32, u8>> conds;
    };
    std::vector<Transition> transitions;
    struct Port {
        std::string name;
        LocalPort at;
    };
    std::vector<Port> ports;
    struct Signal {
        std::string name;
        u32 edge = 0;
        double offset = 0.0;
        Direction facing = Direction::Forward;
        std::string kind;
        u8 aspects = 2;
        std::string track;
        bool used = false;
    };
    std::vector<Signal> signals;
    std::map<std::string, u32, std::less<>> signalIdx;
    struct Platform {
        std::string name;
        u32 edge = 0;
        double from = 0.0, to = 0.0;
        i8 side = 0;
        bool screenDoors = false;
        u32 number = 0;
    };
    std::vector<Platform> platforms;
    struct Sign {
        std::string name;
        u32 edge = 0;
        double offset = 0.0;
        Direction facing = Direction::Forward;
        std::string kind, text;
    };
    std::vector<Sign> signs;
    struct Object {
        std::string name, file, signal, platform;
        u32 edge = 0;
        double offset = 0.0, x = 0.0, y = 0.0, yaw = 0.0, to = 0.0, every = 0.0;
        Direction facing = Direction::Forward;
    };
    std::vector<Object> objects;
    struct Neutral {
        std::string name;
        u32 edge = 0;
        double from = 0.0, to = 0.0;
    };
    std::vector<Neutral> neutrals;
    struct Block {
        std::string name;
        std::vector<u32> edges;
    };
    std::vector<Block> blocks;
    struct Route {
        std::string name;
        u32 entry = 0;
        std::optional<u32> exit;
        std::vector<u32> path;
        std::vector<std::pair<u32, u8>> switches;
    };
    std::vector<Route> routes;
    struct Interval {
        u32 edge = 0;
        std::optional<double> lo, hi;
        double c0 = 0.0, c1 = 0.0;
        std::string track;
    };
    struct Equation {
        u32 edge = 0;
        double offset = 0.0, before = 0.0, after = 0.0;
    };
    struct Reference {
        Address line;
        std::string ref;
        std::vector<Interval> intervals;
        std::vector<Equation> equations;
        std::string where;
    };
    std::vector<Reference> references;

    u32 edgeBase = 0, nodeBase = 0, switchBase = 0, signalBase = 0;
    bool section = false;
};

class Compiler {
public:
    Compiler(const content::PackageSet& set, const content::MacroNetwork& macro, const CompileOptions& opt, Report& r)
        : set_(set), macro_(macro), opt_(opt), r_(r) {}
    std::optional<RailSnapshot> run();

private:
    void error(std::string s) { r_.errors.push_back(std::move(s)); }
    void warn(std::string s) { r_.warnings.push_back(std::move(s)); }
    void scan();
    void select();
    bool buildPart(PartBuild& p);
    std::optional<JSON> component(const PartBuild& p, std::string_view c, std::string& where);
    std::optional<LocalPort> localPort(const PartBuild& p, std::string_view ref, const std::string& where);
    std::optional<u32> localEdge(const PartBuild& p, const JSON& v, const std::string& where, std::string_view what);
    void readTopology(PartBuild& p);
    void readGeometry(PartBuild& p);
    void readAttributes(PartBuild& p);
    void readPorts(PartBuild& p);
    void readObjects(PartBuild& p);
    void connect(RailSnapshot& s, std::vector<u32>& parent);
    void routes(RailSnapshot& s);
    void checkWays(const RailSnapshot& s);
    void references(RailSnapshot& s);
    void overlaps(const RailSnapshot& s);
    void applyScenarios();

    const content::PackageSet& set_;
    const content::MacroNetwork& macro_;
    const CompileOptions& opt_;
    Report& r_;
    std::map<Address, std::vector<DetailDir>> dirs_;
    std::vector<PartBuild> parts_;
};

std::optional<Completeness> completenessOf(std::string_view s) {
    if (s == "none") return Completeness::None;
    if (s == "schematic") return Completeness::Schematic;
    if (s == "approximate") return Completeness::Approximate;
    if (s == "detailed") return Completeness::Detailed;
    return std::nullopt;
}

void Compiler::scan() {
    for (const LoadedPackage& p : set_.packages) {
        const content::Manifest& m = p.manifest;
        for (const std::string& f : p.files) {
            const bool fac = f.starts_with("facilities/") && f.ends_with("/facility.json");
            const bool sec = f.starts_with("sections/") && f.ends_with("/section.json");
            if (!fac && !sec) continue;
            const std::string dir = f.substr(0, f.rfind('/') + 1);
            if (std::ranges::count(dir, '/') != 2) continue;
            DetailDir d;
            d.pkg = &p, d.dir = dir, d.section = sec;
            const auto j = content::readJSON(*p.source, f);
            if (!j) {
                error(j.error());
                continue;
            }
            d.main = *j;
            const auto id = content::parseAddress(j->str("id"));
            if (!id || id->detailed() || id->offsetMm) {
                error(std::format("{}: id '{}' is not a resource address", d.where(sec ? "section.json" : "facility.json"), j->str("id")));
                continue;
            }
            d.id = *id;
            if (sec != (id->type == "section"))
                error(std::format("{}: {} is {} (facilities/ holds facilities, sections/ sections)", d.where(""), id->str(), sec ? "not a section" : "a section"));
            // which role the package has for it, and the components it may supply
            std::optional<std::vector<std::string>> allowed;
            if (std::ranges::find(m.provides, d.id) != m.provides.end()) d.role = DetailDir::Role::Owner;
            else if (const auto it = std::ranges::find_if(m.implements, [&](const auto& c) { return c.resource == d.id; }); it != m.implements.end())
                d.role = DetailDir::Role::Implements, allowed = it->components;
            else if (const auto e = std::ranges::find_if(m.extends, [&](const auto& c) { return c.resource == d.id; }); e != m.extends.end())
                d.role = DetailDir::Role::Extends, allowed = e->components;
            else {
                error(std::format("{}: {} has detail for {} but neither provides, implements nor extends it (manifest.json)", d.where(""), m.id.str(), d.id.str()));
                continue;
            }
            // the directory's own files: a sorted range of p.files
            for (auto g = std::ranges::lower_bound(p.files, dir); g != p.files.end() && g->starts_with(dir); ++g) {
                const std::string name = g->substr(dir.size());
                if (name.find('/') != std::string::npos) continue;
                if (name == "facility.json" || name == "section.json") continue;
                const auto c = std::ranges::find_if(kComponents, [&](const char* k) { return name == std::string(k) + ".json"; });
                if (c == kComponents.end()) {
                    warn(std::format("{}: not a component file (ignored)", d.where(name)));
                    continue;
                }
                if (allowed && std::ranges::find(*allowed, *c) == allowed->end())
                    error(std::format("{}: {} does not declare the component '{}' of {} in its manifest", d.where(name), m.id.str(), *c, d.id.str()));
                d.present.emplace_back(*c);
            }
            dirs_[d.id].push_back(std::move(d));
        }
    }
}

void Compiler::select() {
    std::set<Address> selectUsed;
    for (auto& [id, list] : dirs_) {
        std::vector<const DetailDir*> impls;
        for (const DetailDir& d : list)
            if (d.role != DetailDir::Role::Extends && d.has("topology")) impls.push_back(&d);
        if (impls.empty()) {
            const bool onlyExt = std::ranges::all_of(list, [](const DetailDir& d) { return d.role == DetailDir::Role::Extends; });
            if (onlyExt) error(std::format("{}: extended by {}, but no package implements its topology", id.str(), list.front().pkg->manifest.id.str()));
            else warn(std::format("{}: detail without a topology (not compiled)", id.str()));
            continue;
        }
        const DetailDir* chosen = impls.front();
        const auto sel = opt_.select.find(id);
        if (sel != opt_.select.end()) {
            selectUsed.insert(id);
            const auto it = std::ranges::find_if(impls, [&](const DetailDir* d) { return d->pkg->manifest.id == sel->second; });
            if (it == impls.end()) {
                error(std::format("{}: the world selects {}, which does not implement it", id.str(), sel->second.str()));
                continue;
            }
            chosen = *it;
        } else if (impls.size() > 1) {
            std::string names;
            for (const DetailDir* d : impls) names += " " + d->pkg->manifest.id.str();
            error(std::format("{}: {} implementations ({}) and no selection in the world settings (\"select\")", id.str(), impls.size(), names.substr(1)));
            continue;
        }
        // every implementation keeps one boundary-port name set (§5.4)
        auto portNames = [&](const DetailDir& d) {
            std::set<std::string> out;
            if (!d.has("ports")) return out;
            const auto j = content::readJSON(*d.pkg->source, d.dir + "ports.json");
            if (j)
                for (const JSON& p : (*j)["ports"].items()) out.insert(p.str("name"));
            return out;
        };
        if (impls.size() > 1) {
            const std::set<std::string> want = portNames(*chosen);
            for (const DetailDir* d : impls)
                if (d != chosen && portNames(*d) != want)
                    error(std::format("{}: {} has other boundary ports than {} (alternative implementations keep the port names)", id.str(),
                                      d->pkg->manifest.id.str(), chosen->pkg->manifest.id.str()));
        }
        PartBuild p;
        p.id = id, p.impl = chosen, p.section = chosen->section;
        for (const std::string& c : chosen->present) p.from[c] = chosen;
        for (const DetailDir& d : list) {
            if (&d == chosen || d.role == DetailDir::Role::Implements || (d.role == DetailDir::Role::Owner && d.has("topology"))) continue;
            for (const std::string& c : d.present) {
                if (const auto it = p.from.find(c); it != p.from.end()) {
                    error(std::format("{}: component '{}' from both {} and {}", id.str(), c, it->second->pkg->manifest.id.str(), d.pkg->manifest.id.str()));
                    continue;
                }
                p.from[c] = &d;
            }
        }
        parts_.push_back(std::move(p));
    }
    for (const auto& [r, pkg] : opt_.select)
        if (!selectUsed.contains(r)) error(std::format("select: {} has no implementation to choose from ({})", r.str(), pkg.str()));
}

std::optional<JSON> Compiler::component(const PartBuild& p, std::string_view c, std::string& where) {
    const auto it = p.from.find(std::string(c));
    if (it == p.from.end()) return std::nullopt;
    where = it->second->where(std::string(c) + ".json");
    auto j = content::readJSON(*it->second->pkg->source, it->second->dir + std::string(c) + ".json");
    if (!j) {
        error(j.error());
        return std::nullopt;
    }
    return *j;
}

std::optional<LocalPort> Compiler::localPort(const PartBuild& p, std::string_view ref, const std::string& where) {
    const std::size_t dot = ref.rfind('.');
    const std::string_view edge = ref.substr(0, dot), end = dot == std::string_view::npos ? std::string_view() : ref.substr(dot + 1);
    const auto it = p.edgeIdx.find(edge);
    if (dot == std::string_view::npos || (end != "start" && end != "end") || it == p.edgeIdx.end()) {
        error(std::format("{}: '{}' is not an edge end (<edge>.start or <edge>.end)", where, ref));
        return std::nullopt;
    }
    return LocalPort{it->second, end == "end" ? EdgeEnd::End : EdgeEnd::Start};
}

std::optional<u32> Compiler::localEdge(const PartBuild& p, const JSON& v, const std::string& where, std::string_view what) {
    const auto it = p.edgeIdx.find(v.string());
    if (it == p.edgeIdx.end()) {
        error(std::format("{}: {}: no edge '{}'", where, what, v.string()));
        return std::nullopt;
    }
    return it->second;
}

void Compiler::readTopology(PartBuild& p) {
    std::string where;
    const auto j = component(p, "topology", where);
    if (!j) return;
    auto node = [&](const std::string& n) -> std::optional<u32> {
        if (!content::isIdentifier(n, true)) {
            error(std::format("{}: node '{}' is not a name (lowercase letters, digits, _)", where, n));
            return std::nullopt;
        }
        const auto [it, added] = p.nodeIdx.try_emplace(n, u32(p.nodes.size()));
        if (added) p.nodes.push_back(n);
        return it->second;
    };
    for (const JSON& n : (*j)["nodes"].items())
        if (p.nodeIdx.contains(n.string())) error(std::format("{}: node '{}' twice", where, n.string()));
        else node(n.string());
    for (const JSON& e : (*j)["edges"].items()) {
        const std::string name = e.str("id");
        if (!content::isIdentifier(name, true)) {
            error(std::format("{}: edge id '{}' is not a name", where, name));
            continue;
        }
        if (p.edgeIdx.contains(name)) {
            error(std::format("{}: edge '{}' twice", where, name));
            continue;
        }
        const auto a = node(e.str("from")), b = node(e.str("to"));
        if (!a || !b) continue;
        p.edgeIdx[name] = u32(p.edges.size());
        p.edges.push_back({name, *a, *b, std::nullopt, {}, 0.0});
    }
    auto addSwitch = [&](const std::string& name, int states) -> std::optional<u32> {
        if (!content::isIdentifier(name, true)) return error(std::format("{}: switch id '{}' is not a name", where, name)), std::nullopt;
        if (p.switchIdx.contains(name)) return error(std::format("{}: switch '{}' twice", where, name)), std::nullopt;
        if (states < 2 || states > 255) return error(std::format("{}: switch '{}': {} states (2–255)", where, name, states)), std::nullopt;
        p.switchIdx[name] = u32(p.switches.size());
        p.switches.push_back({name, u8(states), false});
        return u32(p.switches.size() - 1);
    };
    for (const JSON& s : (*j)["switches"].items()) {
        const auto sw = addSwitch(s.str("id"), int(s.num("states", 2)));
        if (!sw || !s.has("toe")) continue;
        // its grade (번수, optional): the frog angle 1 : grade; the editor draws the lead from it
        if (s.has("grade") && (s.num("grade", 0.0) < 6.0 || s.num("grade", 0.0) > 40.0))
            warn(std::format("{}: switch '{}': grade {} (6–40)", where, s.str("id"), s.num("grade", 0.0)));
        // turnout shorthand: facing moves need the state, trailing moves do not
        const auto toe = localPort(p, s.str("toe"), where), normal = localPort(p, s.str("normal"), where), reverse = localPort(p, s.str("reverse"), where);
        if (!toe || !normal || !reverse) continue;
        if (p.switches[*sw].states != 2) error(std::format("{}: switch '{}': a turnout has 2 states", where, s.str("id")));
        p.transitions.push_back({*toe, *normal, {{*sw, 0}}});
        p.transitions.push_back({*toe, *reverse, {{*sw, 1}}});
        p.transitions.push_back({*normal, *toe, {}});
        p.transitions.push_back({*reverse, *toe, {}});
        p.switches[*sw].used = true;
    }
    for (const JSON& t : (*j)["transitions"].items()) {
        const auto a = localPort(p, t.str("from"), where), b = localPort(p, t.str("to"), where);
        if (!a || !b) continue;
        PartBuild::Transition x{*a, *b, {}};
        bool ok = true;
        for (const auto& [sw, state] : t["when"].members()) {
            const auto it = p.switchIdx.find(sw);
            if (it == p.switchIdx.end()) {
                error(std::format("{}: transition {} → {}: no switch '{}'", where, t.str("from"), t.str("to"), sw));
                ok = false;
                continue;
            }
            const double v = state.number(-1);
            if (!(v >= 0 && v < p.switches[it->second].states) || v != std::floor(v)) {
                error(std::format("{}: transition {} → {}: switch '{}' has no state {:g}", where, t.str("from"), t.str("to"), sw, v));
                ok = false;
                continue;
            }
            x.conds.push_back({it->second, u8(v)});
            p.switches[it->second].used = true;
        }
        if (ok) p.transitions.push_back(std::move(x));
    }
    for (const PartBuild::Switch& s : p.switches)
        if (!s.used) warn(std::format("{}: switch '{}' is not used by any transition", where, s.name));
    std::vector<bool> nodeUsed(p.nodes.size(), false);
    for (const PartBuild::Edge& e : p.edges) nodeUsed[e.from] = nodeUsed[e.to] = true;
    for (u32 n = 0; n < p.nodes.size(); ++n)
        if (!nodeUsed[n]) warn(std::format("{}: node '{}' has no edge", where, p.nodes[n]));
}

// One horizontal element: { "type": straight | arc | clothoid, "length", "radius" (arc),
// "radius0", "radius1" (clothoid; 0 = straight) }; radius > 0 turns right.
std::optional<HorizontalElement> horizontalOf(const JSON& h, std::string& why) {
    const std::string type = h.str("type");
    const double len = h.num("length", -1.0);
    if (!(len > 0.0)) return why = "length must be > 0", std::nullopt;
    auto k = [](double r) { return r == 0.0 ? 0.0 : 1.0 / r; };
    if (type == "straight") return HorizontalElement{HorizontalElement::Kind::Straight, len, 0.0, 0.0};
    if (type == "arc") {
        const double r = h.num("radius", 0.0);
        if (r == 0.0) return why = "an arc needs a radius", std::nullopt;
        return HorizontalElement{HorizontalElement::Kind::Arc, len, k(r), k(r)};
    }
    if (type == "clothoid") return HorizontalElement{HorizontalElement::Kind::Clothoid, len, k(h.num("radius0", 0.0)), k(h.num("radius1", 0.0))};
    return why = std::format("type '{}' (straight, arc or clothoid)", type), std::nullopt;
}

void Compiler::readGeometry(PartBuild& p) {
    std::string where;
    const auto j = component(p, "geometry", where);
    if (!j) {
        if (!p.edges.empty()) error(std::format("{}: no geometry.json (every topology edge needs an alignment)", p.impl->where("")));
        return;
    }
    // Written edges in order: a start may be left out and taken from an edge already placed
    // that ends or starts at its from-node (the toe of a turnout, the joint of two edges).
    std::vector<std::optional<std::pair<glm::dvec3, double>>> endAt(p.nodes.size()); // node → position, azimuth arriving
    std::vector<std::optional<std::pair<glm::dvec3, double>>> startAt(p.nodes.size()); // node → position, azimuth leaving
    for (const auto& [name, g] : (*j)["edges"].members()) {
        const auto it = p.edgeIdx.find(name);
        if (it == p.edgeIdx.end()) {
            error(std::format("{}: geometry for '{}', which is not an edge of the topology", where, name));
            continue;
        }
        PartBuild::Edge& e = p.edges[it->second];
        if (e.geo) {
            error(std::format("{}: edge '{}' twice", where, name));
            continue;
        }
        EdgeGeometry geo;
        if (g.has("start")) {
            const JSON& s = g["start"];
            geo.start = {s[0].number(), s[1].number(), s[2].number()};
        } else if (endAt[e.from]) {
            geo.start = endAt[e.from]->first, geo.azimuth = endAt[e.from]->second;
        } else if (startAt[e.from]) {
            geo.start = startAt[e.from]->first, geo.azimuth = startAt[e.from]->second;
        } else {
            error(std::format("{}: edge '{}' has no start, and no edge written before it meets node '{}'", where, name, p.nodes[e.from]));
            continue;
        }
        if (g.has("azimuth") || g.has("start")) geo.azimuth = g.num("azimuth", 0.0) * kDeg;
        bool ok = true;
        for (const JSON& h : g["horizontal"].items()) {
            std::string why;
            if (const auto x = horizontalOf(h, why)) geo.horizontal.push_back(*x);
            else error(std::format("{}: edge '{}': {}", where, name, why)), ok = false;
        }
        if (geo.horizontal.empty()) error(std::format("{}: edge '{}': no horizontal elements", where, name)), ok = false;
        for (const JSON& v : g["vertical"].items()) {
            VerticalElement x;
            x.length = v.num("length", 0.0);
            x.grade0 = v.num("permille0", v.num("permille", 0.0)) / 1000.0;
            x.grade1 = v.num("permille1", v.num("permille", 0.0)) / 1000.0;
            if (!(x.length > 0.0)) error(std::format("{}: edge '{}': a vertical element needs a length > 0", where, name)), ok = false;
            geo.vertical.push_back(x);
        }
        for (const JSON& c : g["cant"].items()) geo.cant.emplace_back(c[0].number(), c[1].number() / 1000.0); // [x m, cant mm]
        if (!ok) continue;
        const Alignment a = geo.alignment();
        e.length = a.length();
        const AlignmentPoint p0 = a.at(0.0), p1 = a.at(a.length());
        if (!startAt[e.from]) startAt[e.from] = {{glm::dvec3(p0.en, p0.height), p0.azimuth}};
        if (!endAt[e.to]) endAt[e.to] = {{glm::dvec3(p1.en, p1.height), p1.azimuth}};
        e.geo = std::move(geo);
    }
    for (const PartBuild::Edge& e : p.edges)
        if (!e.geo) error(std::format("{}: edge '{}' has no geometry", where, e.name));
    if (!r_.ok()) return;
    // the edge ends at a node meet (5 cm), and a train runs straight through its transitions
    std::vector<AlignmentPoint> ends(p.edges.size() * 2); // LocalPort::index()
    for (u32 e = 0; e < p.edges.size(); ++e) {
        const Alignment a = p.edges[e].geo->alignment();
        ends[e * 2] = a.at(0.0), ends[e * 2 + 1] = a.at(a.length());
    }
    auto at = [&](LocalPort lp) -> const AlignmentPoint& { return ends[lp.index()]; };
    std::vector<std::optional<u32>> firstEnd(p.nodes.size()); // the first edge end met at each node
    for (u32 e = 0; e < p.edges.size(); ++e)
        for (const EdgeEnd end : {EdgeEnd::Start, EdgeEnd::End}) {
            const LocalPort lp{e, end};
            const u32 n = end == EdgeEnd::Start ? p.edges[e].from : p.edges[e].to;
            if (!firstEnd[n]) {
                firstEnd[n] = lp.index();
                continue;
            }
            const AlignmentPoint& q = at(lp);
            const AlignmentPoint& f = ends[*firstEnd[n]];
            const double d = glm::length(q.en - f.en), dh = std::abs(q.height - f.height);
            if (d > kPortDistanceM || dh > kPortHeightM)
                error(std::format("{}: edge '{}' {} is {:.3f} m (height {:.3f} m) from the other edges at node '{}'", where, p.edges[e].name,
                                  end == EdgeEnd::Start ? "start" : "end", d, dh, p.nodes[n]));
        }
    for (const PartBuild::Transition& t : p.transitions) {
        // arriving through `from`: moving forward if it is an edge end; leaving through `to`: forward if a start
        const double in = at(t.from).azimuth + (t.from.end == EdgeEnd::End ? 0.0 : kPi);
        const double out = at(t.to).azimuth + (t.to.end == EdgeEnd::Start ? 0.0 : kPi);
        const double diff = std::abs(std::remainder(out - in, 2.0 * kPi)) / kDeg;
        if (diff > kPortAngleDeg)
            warn(std::format("{}: {}.{} → {}.{} bends {:.2f}°", where, p.edges[t.from.edge].name, t.from.end == EdgeEnd::End ? "end" : "start",
                             p.edges[t.to.edge].name, t.to.end == EdgeEnd::End ? "end" : "start", diff));
    }
}

bool attributesOf(const JSON& j, EdgeAttributes& a, std::string& why) {
    if (j.has("gauge")) {
        const JSON& g = j["gauge"];
        if (g.isArray()) a.gauges = {u16(g[0].number()), u16(g[1].number())};
        else a.gauges = {u16(g.number()), 0};
    }
    if (j.has("electrification")) a.electrification = j.str("electrification");
    if (j.has("signalling")) a.signalling = j.str("signalling");
    if (j.has("direction")) {
        const std::string d = j.str("direction");
        if (d == "both") a.allowed = AllowedDirection::Both;
        else if (d == "forward") a.allowed = AllowedDirection::Forward;
        else if (d == "backward") a.allowed = AllowedDirection::Backward;
        else return why = std::format("direction '{}' (both, forward or backward)", d), false;
    }
    if (j.has("maxSpeedKmh")) a.maxSpeed = j.num("maxSpeedKmh", 0.0) / 3.6;
    if (j.has("axleLoadT")) a.axleLoad = j.num("axleLoadT", 0.0);
    if (j.has("maxHeightM")) a.maxHeight = j.num("maxHeightM", 0.0);
    if (j.has("maxWidthM")) a.maxWidth = j.num("maxWidthM", 0.0);
    if (j.has("track")) {
        const double n = j.num("track", 0.0);
        if (n < 1.0 || n != std::floor(n)) return why = std::format("track {} (1, 2, …)", n), false;
        a.track = u32(n);
    }
    if (j.has("main")) a.main = j.flag("main", false);
    return true;
}

void Compiler::readAttributes(PartBuild& p) {
    std::string where;
    const auto j = component(p, "attributes", where);
    if (!j) return;
    EdgeAttributes def;
    std::string why;
    if (!attributesOf((*j)["default"], def, why)) error(std::format("{}: default: {}", where, why));
    for (PartBuild::Edge& e : p.edges) e.attr = def;
    for (const auto& [name, v] : (*j)["edges"].members()) {
        const auto it = p.edgeIdx.find(name);
        if (it == p.edgeIdx.end()) error(std::format("{}: attributes for '{}', which is not an edge", where, name));
        else if (!attributesOf(v, p.edges[it->second].attr, why)) error(std::format("{}: {}: {}", where, name, why));
    }
}

void Compiler::readPorts(PartBuild& p) {
    std::string where;
    const auto j = component(p, "ports", where);
    if (!j) return;
    std::vector<int> ends(p.nodes.size(), 0); // edge ends per node
    for (const PartBuild::Edge& e : p.edges) ++ends[e.from], ++ends[e.to];
    for (const JSON& x : (*j)["ports"].items()) {
        const std::string name = x.str("name");
        if (!content::isIdentifier(name, true)) {
            error(std::format("{}: port name '{}' is not a name", where, name));
            continue;
        }
        if (std::ranges::any_of(p.ports, [&](const PartBuild::Port& o) { return o.name == name; })) {
            error(std::format("{}: port '{}' twice", where, name));
            continue;
        }
        const auto at = localPort(p, x.str("at"), where);
        if (!at) continue;
        // a boundary: the only edge end at its node, with no way through written
        const u32 node = at->end == EdgeEnd::Start ? p.edges[at->edge].from : p.edges[at->edge].to;
        if (ends[node] != 1)
            error(std::format("{}: port '{}' at {}: its node '{}' has {} edge ends (a boundary port is the only one)", where, name, x.str("at"), p.nodes[node], ends[node]));
        p.ports.push_back({name, *at});
    }
}

void Compiler::readObjects(PartBuild& p) {
    std::string where;
    auto offsetOk = [&](u32 e, double off, std::string_view what) {
        if (off < -1e-9 || off > p.edges[e].length + 1e-9) {
            error(std::format("{}: {}: offset {:.3f} is off edge '{}' (0–{:.3f} m)", where, what, off, p.edges[e].name, p.edges[e].length));
            return false;
        }
        return true;
    };
    if (const auto j = component(p, "signals", where)) {
        for (const JSON& s : (*j)["signals"].items()) {
            PartBuild::Signal x;
            x.name = s.str("id");
            if (!content::isIdentifier(x.name, true) || p.signalIdx.contains(x.name)) {
                error(std::format("{}: signal id '{}' is not a name or is used twice", where, x.name));
                continue;
            }
            const auto e = localEdge(p, s["edge"], where, x.name);
            if (!e) continue;
            x.edge = *e, x.offset = s.num("offset", 0.0);
            const std::string f = s.str("facing", "forward");
            if (f != "forward" && f != "backward") error(std::format("{}: {}: facing '{}' (forward or backward)", where, x.name, f));
            x.facing = f == "backward" ? Direction::Backward : Direction::Forward;
            x.kind = s.str("kind", "block");
            x.aspects = u8(std::clamp(int(s.num("aspects", 2)), 2, 9));
            x.track = s.str("track", "");
            if (x.track.size() > 3 || !std::ranges::all_of(x.track, [](char ch) { return ch >= '0' && ch <= '9'; }))
                error(std::format("{}: {}: track '{}' (up to 3 digits)", where, x.name, x.track)), x.track.clear();
            if (!offsetOk(x.edge, x.offset, x.name)) continue;
            p.signalIdx[x.name] = u32(p.signals.size());
            p.signals.push_back(std::move(x));
        }
    }
    if (const auto j = component(p, "platforms", where)) {
        std::set<std::string> seen;
        for (const JSON& s : (*j)["platforms"].items()) {
            PartBuild::Platform x;
            x.name = s.str("id");
            if (!content::isIdentifier(x.name, true) || !seen.insert(x.name).second) {
                error(std::format("{}: platform id '{}' is not a name or is used twice", where, x.name));
                continue;
            }
            const auto e = localEdge(p, s["edge"], where, x.name);
            if (!e) continue;
            x.edge = *e, x.from = s.num("from", 0.0), x.to = s.num("to", p.edges[*e].length);
            const std::string side = s.str("side", "both");
            x.side = side == "left" ? -1 : side == "right" ? 1 : 0;
            x.screenDoors = s.flag("screenDoors", false);
            if (s.has("number")) {
                const double n = s.num("number", 0.0);
                if (n < 1.0 || n != std::floor(n)) error(std::format("{}: {}: number {} (1, 2, …)", where, x.name, n));
                else x.number = u32(n);
            }
            if (side != "left" && side != "right" && side != "both") error(std::format("{}: {}: side '{}' (left, right or both)", where, x.name, side));
            if (x.from >= x.to) error(std::format("{}: {}: from {:.3f} is not before to {:.3f}", where, x.name, x.from, x.to));
            if (offsetOk(x.edge, x.from, x.name) && offsetOk(x.edge, x.to, x.name)) p.platforms.push_back(std::move(x));
        }
    }
    if (const auto j = component(p, "signs", where)) {
        std::set<std::string> seen;
        static const std::set<std::string, std::less<>> kinds{"neutral_warning", "neutral_off", "neutral_start", "neutral_on", "stop", "speed", "buffer"};
        for (const JSON& s : (*j)["signs"].items()) {
            PartBuild::Sign x;
            x.name = s.str("id");
            if (!content::isIdentifier(x.name, true) || !seen.insert(x.name).second) {
                error(std::format("{}: sign id '{}' is not a name or is used twice", where, x.name));
                continue;
            }
            const auto e = localEdge(p, s["edge"], where, x.name);
            if (!e) continue;
            x.edge = *e, x.offset = s.num("offset", 0.0), x.kind = s.str("kind"), x.text = s.str("text", "");
            const std::string f = s.str("facing", "forward");
            if (f != "forward" && f != "backward") error(std::format("{}: {}: facing '{}' (forward or backward)", where, x.name, f));
            x.facing = f == "backward" ? Direction::Backward : Direction::Forward;
            if (!kinds.contains(x.kind)) warn(std::format("{}: {}: sign kind '{}' is not drawn", where, x.name, x.kind));
            if (offsetOk(x.edge, x.offset, x.name)) p.signs.push_back(std::move(x));
        }
        for (const JSON& s : (*j)["neutralSections"].items()) {
            PartBuild::Neutral x;
            x.name = s.str("id");
            if (!content::isIdentifier(x.name, true) || !seen.insert(x.name).second) {
                error(std::format("{}: neutral section id '{}' is not a name or is used twice", where, x.name));
                continue;
            }
            const auto e = localEdge(p, s["edge"], where, x.name);
            if (!e) continue;
            x.edge = *e, x.from = s.num("from", 0.0), x.to = s.num("to", 0.0);
            if (x.from >= x.to) error(std::format("{}: {}: from {:.3f} is not before to {:.3f}", where, x.name, x.from, x.to));
            if (offsetOk(x.edge, x.from, x.name) && offsetOk(x.edge, x.to, x.name)) p.neutrals.push_back(std::move(x));
        }
    }
    if (const auto j = component(p, "objects", where)) {
        std::set<std::string> seen;
        std::set<std::string, std::less<>> platformNames;
        for (const PartBuild::Platform& x : p.platforms) platformNames.insert(x.name);
        for (const JSON& s : (*j)["objects"].items()) {
            PartBuild::Object x;
            x.name = s.str("id");
            if (!content::isIdentifier(x.name, true) || !seen.insert(x.name).second) {
                error(std::format("{}: object id '{}' is not a name or is used twice", where, x.name));
                continue;
            }
            const auto e = localEdge(p, s["edge"], where, x.name);
            if (!e) continue;
            x.edge = *e, x.offset = s.num("offset", 0.0), x.x = s.num("x", 0.0), x.y = s.num("y", 0.0), x.yaw = s.num("yaw", 0.0);
            x.every = s.num("every", 0.0), x.to = s.num("to", x.offset);
            x.file = s.str("file"), x.signal = s.str("signal", ""), x.platform = s.str("platform", "");
            const std::string f = s.str("facing", "forward");
            if (f != "forward" && f != "backward") error(std::format("{}: {}: facing '{}' (forward or backward)", where, x.name, f));
            x.facing = f == "backward" ? Direction::Backward : Direction::Forward;
            if (!content::isPackagePath(x.file) || !x.file.starts_with("assets/")) {
                error(std::format("{}: {}: file '{}' is not a package path under assets/", where, x.name, x.file));
                continue;
            }
            if (!x.signal.empty() && !p.signalIdx.contains(x.signal)) error(std::format("{}: {}: no signal '{}' here", where, x.name, x.signal)), x.signal.clear();
            if (!x.platform.empty() && !platformNames.contains(x.platform)) error(std::format("{}: {}: no platform '{}' here", where, x.name, x.platform)), x.platform.clear();
            if (x.every < 0.0 || (x.every > 0.0 && x.to < x.offset)) error(std::format("{}: {}: every {:.3f} to {:.3f}", where, x.name, x.every, x.to));
            if (offsetOk(x.edge, x.offset, x.name) && offsetOk(x.edge, x.to, x.name)) p.objects.push_back(std::move(x));
        }
    }
    if (const auto j = component(p, "blocks", where)) {
        std::set<std::string> seen;
        std::vector<int> owner(p.edges.size(), -1);
        for (const JSON& s : (*j)["blocks"].items()) {
            PartBuild::Block b;
            b.name = s.str("id");
            if (!content::isIdentifier(b.name, true) || !seen.insert(b.name).second) {
                error(std::format("{}: block id '{}' is not a name or is used twice", where, b.name));
                continue;
            }
            for (const JSON& e : s["edges"].items())
                if (const auto x = localEdge(p, e, where, b.name)) {
                    if (owner[*x] >= 0) error(std::format("{}: edge '{}' in blocks {} and {}", where, p.edges[*x].name, p.blocks[std::size_t(owner[*x])].name, b.name));
                    owner[*x] = int(p.blocks.size());
                    b.edges.push_back(*x);
                }
            if (b.edges.empty()) error(std::format("{}: block '{}' has no edges", where, b.name));
            p.blocks.push_back(std::move(b));
        }
        for (u32 e = 0; e < p.edges.size(); ++e)
            if (owner[e] < 0) warn(std::format("{}: edge '{}' is in no block", where, p.edges[e].name));
    }
    if (const auto j = component(p, "interlocking", where)) {
        std::set<std::string> seen;
        for (const JSON& s : (*j)["routes"].items()) {
            PartBuild::Route rt;
            rt.name = s.str("id");
            if (!content::isIdentifier(rt.name, true) || !seen.insert(rt.name).second) {
                error(std::format("{}: route id '{}' is not a name or is used twice", where, rt.name));
                continue;
            }
            auto signal = [&](const std::string& n) -> std::optional<u32> {
                const auto it = p.signalIdx.find(n);
                if (it == p.signalIdx.end()) return error(std::format("{}: route '{}': no signal '{}'", where, rt.name, n)), std::nullopt;
                p.signals[it->second].used = true;
                return it->second;
            };
            const auto entry = signal(s.str("entry"));
            bool ok = entry.has_value();
            if (s.has("exit")) {
                rt.exit = signal(s.str("exit"));
                ok = ok && rt.exit;
            }
            for (const JSON& e : s["path"].items())
                if (const auto x = localEdge(p, e, where, rt.name)) rt.path.push_back(*x);
                else ok = false;
            if (rt.path.empty()) error(std::format("{}: route '{}' has no path", where, rt.name)), ok = false;
            for (const auto& [sw, state] : s["switches"].members()) {
                const auto it = p.switchIdx.find(sw);
                const double v = state.number(-1);
                if (it == p.switchIdx.end()) error(std::format("{}: route '{}': no switch '{}'", where, rt.name, sw)), ok = false;
                else if (!(v >= 0 && v < p.switches[it->second].states) || v != std::floor(v))
                    error(std::format("{}: route '{}': switch '{}' has no state {:g}", where, rt.name, sw, v)), ok = false;
                else rt.switches.push_back({it->second, u8(v)});
            }
            if (!ok) continue;
            rt.entry = *entry;
            p.routes.push_back(std::move(rt));
        }
        for (const PartBuild::Signal& s : p.signals)
            if (!s.used && s.kind != "block" && s.kind != "distant" && s.kind != "passing" && s.kind != "repeating") warn(std::format("{}: signal '{}' starts or ends no route", where, s.name)); // (a block signal may be automatic, a distant, passing or repeating signal has no route: it follows a main signal)
    }
    if (const auto j = component(p, "references", where)) {
        for (const JSON& s : (*j)["references"].items()) {
            PartBuild::Reference ref;
            ref.where = where;
            const auto line = content::parseAddress(s.str("line"));
            if (!line || line->type != "line" || line->detailed()) {
                error(std::format("{}: '{}' is not a line address", where, s.str("line")));
                continue;
            }
            ref.line = *line, ref.ref = s.str("ref");
            for (const JSON& v : s["intervals"].items()) {
                const auto e = localEdge(p, v["edge"], where, "interval");
                if (!e) continue;
                PartBuild::Interval x{*e, std::nullopt, std::nullopt, v.num("c0", 0.0), v.num("c1", 0.0), v.str("track")};
                if (v.has("lo")) x.lo = v.num("lo", 0.0);
                if (v.has("hi")) x.hi = v.num("hi", 0.0);
                const double lo = x.lo.value_or(0.0), hi = x.hi.value_or(p.edges[*e].length);
                if (!(lo < hi) || !offsetOk(*e, lo, "interval lo") || !offsetOk(*e, hi, "interval hi")) continue;
                if (x.c0 == x.c1) error(std::format("{}: interval on '{}': c0 = c1", where, p.edges[*e].name));
                ref.intervals.push_back(std::move(x));
            }
            for (const JSON& v : s["equations"].items()) {
                const auto e = localEdge(p, v["edge"], where, "equation");
                if (!e || !offsetOk(*e, v.num("offset", 0.0), "equation")) continue;
                ref.equations.push_back({*e, v.num("offset", 0.0), v.num("before", 0.0), v.num("after", 0.0)});
            }
            p.references.push_back(std::move(ref));
        }
    }
}

bool Compiler::buildPart(PartBuild& p) {
    const std::size_t errors = r_.errors.size();
    const DetailDir& d = *p.impl;
    const std::string mainWhere = d.where(d.section ? "section.json" : "facility.json");
    // identity: the canonical UUID (macro network) and the implementation's must agree
    std::string canonical;
    for (const content::Facility& f : macro_.facilities)
        if (f.id == p.id) canonical = f.uuid;
    for (const content::MacroLink& l : macro_.links)
        if (l.id == p.id) canonical = l.uuid;
    p.uuid = d.main.str("uuid");
    if (!p.uuid.empty() && !content::isUuid(p.uuid)) error(std::format("{}: uuid '{}' is not a UUID", mainWhere, p.uuid));
    if (!canonical.empty() && !p.uuid.empty() && canonical != p.uuid)
        error(std::format("{}: uuid {} is not the canonical {} of {} (an implementation keeps the resource's identity)", mainWhere, p.uuid, canonical, p.id.str()));
    if (p.uuid.empty()) p.uuid = canonical;
    if (p.uuid.empty()) error(std::format("{}: no uuid, and {} is not in the macro network", mainWhere, p.id.str()));
    const JSON& o = d.main["frame"]["origin"];
    if (o.size() < 2) error(std::format("{}: frame.origin [lat, lon, h] is missing", mainWhere));
    p.frame.origin = {o[0].number(), o[1].number(), o[2].number()};
    if (std::abs(p.frame.origin.lat) > 85.0 || std::abs(p.frame.origin.lon) > 180.0) error(std::format("{}: frame origin out of range", mainWhere));
    // completeness: declared, else "approximate" for a component with a file; none without one (§5.2)
    for (std::size_t c = 0; c < kComponents.size(); ++c) {
        const bool has = p.from.contains(kComponents[c]);
        const JSON& v = d.main["completeness"][kComponents[c]];
        p.completeness[c] = has ? Completeness::Approximate : Completeness::None;
        if (v.isNull()) continue;
        const auto x = completenessOf(v.string());
        if (!x) error(std::format("{}: completeness.{} '{}' (none, schematic, approximate or detailed)", mainWhere, kComponents[c], v.string()));
        else if (!has && *x != Completeness::None) warn(std::format("{}: completeness.{} is {} but there is no {}.json", mainWhere, kComponents[c], v.string(), kComponents[c]));
        else p.completeness[c] = *x;
    }
    readTopology(p);
    if (r_.errors.size() != errors) return false;
    readGeometry(p);
    readAttributes(p);
    readPorts(p);
    if (r_.errors.size() != errors) return false;
    readObjects(p);
    return r_.errors.size() == errors;
}

std::size_t findRoot(std::vector<u32>& parent, std::size_t x) {
    while (parent[x] != x) x = parent[x] = parent[parent[x]];
    return x;
}

void Compiler::connect(RailSnapshot& s, std::vector<u32>& parent) {
    for (const LoadedPackage& pkg : set_.packages) {
        if (!std::ranges::binary_search(pkg.files, std::string("connections.json"))) continue;
        const std::string where = pkg.source->describe() + "/connections.json";
        const auto j = content::readJSON(*pkg.source, "connections.json");
        if (!j) {
            error(j.error());
            continue;
        }
        for (const JSON& c : (*j)["connections"].items()) {
            const auto a = content::parseAddress(c.str("a")), b = content::parseAddress(c.str("b"));
            if (!a || !b || a->subtype != "port" || b->subtype != "port") {
                error(std::format("{}: '{}' – '{}': two port addresses (…:port.<name>)", where, c.str("a"), c.str("b")));
                continue;
            }
            const auto ia = s.findPort(*a), ib = s.findPort(*b);
            if (!ia || !ib) {
                error(std::format("{}: no compiled port {}", where, (!ia ? *a : *b).str()));
                continue;
            }
            NamedPort& pa = s.ports[*ia];
            NamedPort& pb = s.ports[*ib];
            if (pa.joined.valid() || pb.joined.valid()) {
                error(std::format("{}: {} is connected twice", where, (pa.joined.valid() ? pa : pb).id.str()));
                continue;
            }
            if (s.edgePart[pa.port.index() / 2] == s.edgePart[pb.port.index() / 2]) {
                error(std::format("{}: {} and {} are ports of one part (join inside a part with its topology)", where, a->str(), b->str()));
                continue;
            }
            // §7.3: the two ends meet, facing each other, with a common gauge and matching directions
            const EdgeHandle ea(pa.port.index() / 2), eb(pb.port.index() / 2);
            const bool aEnd = pa.port.index() % 2, bEnd = pb.port.index() % 2;
            const TrackPosition qa{ea, aEnd ? s.topology.edge(ea).length : 0.0}, qb{eb, bEnd ? s.topology.edge(eb).length : 0.0};
            const Geodetic ga = s.geodetic(qa);
            const ENUFrame local(ga);
            const glm::dvec3 d = local.fromECEF(s.ecef(qb));
            const glm::dvec3 ta = s.tangent(qa) * (aEnd ? 1.0 : -1.0), tb = s.tangent(qb) * (bEnd ? 1.0 : -1.0); // outward
            const double angle = std::acos(std::clamp(glm::dot(ta, -tb), -1.0, 1.0)) / kDeg;
            const std::string pair = std::format("{} – {}", a->str(), b->str());
            if (std::hypot(d.x, d.y) > kPortDistanceM || std::abs(d.z) > kPortHeightM)
                error(std::format("{}: {}: {:.3f} m apart horizontally, {:.3f} m vertically (at most {} m)", where, pair, std::hypot(d.x, d.y), d.z, kPortDistanceM));
            if (angle > kPortAngleDeg) error(std::format("{}: {}: the tracks meet at {:.3f}° (at most {}°)", where, pair, angle, kPortAngleDeg));
            const EdgeAttributes& xa = s.attributes[ea.index()];
            const EdgeAttributes& xb = s.attributes[eb.index()];
            auto gauges = [](const EdgeAttributes& x) {
                std::set<u16> g;
                for (const u16 v : x.gauges)
                    if (v) g.insert(v);
                return g;
            };
            const auto g1 = gauges(xa), g2 = gauges(xb);
            if (!g1.empty() && !g2.empty() && std::ranges::none_of(g1, [&](u16 v) { return g2.contains(v); }))
                error(std::format("{}: {}: no common gauge", where, pair));
            // directions: a train leaving a through its port enters b through its port
            auto outward = [](const EdgeAttributes& x, bool end) { return x.allowed == AllowedDirection::Both || (x.allowed == AllowedDirection::Forward) == end; };
            auto inward = [](const EdgeAttributes& x, bool end) { return x.allowed == AllowedDirection::Both || (x.allowed == AllowedDirection::Forward) != end; };
            if (outward(xa, aEnd) != inward(xb, bEnd) || inward(xa, aEnd) != outward(xb, bEnd))
                error(std::format("{}: {}: the allowed directions do not continue across the join", where, pair));
            if (xa.electrification != xb.electrification) warn(std::format("{}: {}: electrification '{}' meets '{}'", where, pair, xa.electrification, xb.electrification));
            if (xa.signalling != xb.signalling) warn(std::format("{}: {}: signalling '{}' meets '{}'", where, pair, xa.signalling, xb.signalling));
            pa.joined = pb.port, pb.joined = pa.port;
            const u32 na = s.topology.port(pa.port).node.index(), nb = s.topology.port(pb.port).node.index();
            parent[findRoot(parent, na)] = u32(findRoot(parent, nb));
        }
    }
    for (const NamedPort& p : s.ports)
        if (!p.joined.valid()) warn(std::format("{}: open boundary port (a buffer stop until connected)", p.id.str()));
}

// The joined railway against its one-way edges (warnings): a transition no train can make either
// way (it would run a one-way edge against its direction, e.g. two tracks that only touch at a
// node paired up the wrong way), and a one-way edge whose every way on is closed to it that way
// (the line stops dead where it should go on).
void Compiler::checkWays(const RailSnapshot& s) {
    const Topology& t = s.topology;
    auto allowed = [&](EdgeHandle e, Direction d) {
        const AllowedDirection a = s.attributes[e.index()].allowed;
        return a == AllowedDirection::Both || (a == AllowedDirection::Forward) == (d == Direction::Forward);
    };
    // through a transition: arriving through `from` runs that edge towards that end; leaving
    // through `to` runs the next edge away from it
    auto arriving = [](const Topology::Port& p) { return p.end == EdgeEnd::End ? Direction::Forward : Direction::Backward; };
    auto leaving = [](const Topology::Port& p) { return p.end == EdgeEnd::Start ? Direction::Forward : Direction::Backward; };
    auto usable = [&](PortHandle from, PortHandle to) {
        const Topology::Port &a = t.port(from), &b = t.port(to);
        return allowed(a.edge, arriving(a)) && allowed(b.edge, leaving(b));
    };
    auto name = [&](PortHandle p) { return std::format("{}.{}", s.edges[t.port(p).edge.index()].str(), t.port(p).end == EdgeEnd::End ? "end" : "start"); };
    for (u32 e = 0; e < s.edges.size(); ++e)
        for (const EdgeEnd end : {EdgeEnd::Start, EdgeEnd::End}) {
            const PortHandle from = Topology::Builder::port(EdgeHandle(e), end);
            const auto ts = t.transitionsFrom(from);
            for (const Topology::Transition& x : ts)
                if (x.from.index() < x.to.index() && !usable(x.from, x.to) && !usable(x.to, x.from))
                    warn(std::format("{} → {}: no train can run this way in either direction (a one-way edge against its direction: tracks paired the wrong way?)",
                                     name(x.from), name(x.to)));
            // a one-way edge run its way, arriving here: somewhere to go, but nowhere it may
            const Topology::Port& pt = t.port(from);
            if (s.attributes[e].allowed == AllowedDirection::Both || !allowed(pt.edge, arriving(pt)) || ts.empty()) continue;
            if (std::ranges::none_of(ts, [&](const Topology::Transition& x) { return usable(x.from, x.to); }))
                warn(std::format("{}: the one-way track stops here: every way on runs against a one-way edge", name(from)));
        }
}

void Compiler::routes(RailSnapshot& s) {
    for (const PartBuild& p : parts_)
        for (const PartBuild::Route& r : p.routes) {
            const Address id{p.id.country, p.id.ns, p.id.type, p.id.name, "route", r.name, std::nullopt};
            RouteDef def;
            def.id = id;
            def.entry = p.signalBase + r.entry;
            if (r.exit) def.exit = p.signalBase + *r.exit;
            const SignalDef& entry = s.signals[def.entry];
            const EdgeHandle first(p.edgeBase + r.path.front());
            if (entry.at.edge != first) {
                error(std::format("{}: route '{}': its entry signal is not on its first edge", id.str(), r.name));
                continue;
            }
            // walk the path: each next edge through a transition of the node; its conditions set the switches
            Step at{first, entry.facing};
            def.path.push_back(at);
            bool ok = true;
            for (std::size_t k = 1; k < r.path.size() && ok; ++k) {
                const EdgeHandle want(p.edgeBase + r.path[k]);
                const Topology::Transition* pick = nullptr;
                for (const Topology::Transition& t : s.topology.transitionsFrom(Topology::exitPort(at.edge, at.dir)))
                    if (s.topology.port(t.to).edge == want) pick = &t;
                if (!pick) {
                    error(std::format("{}: route '{}': no way from {} onto {}", id.str(), r.name, s.edges[at.edge.index()].str(), s.edges[want.index()].str()));
                    ok = false;
                    break;
                }
                // the switches of the move, and of the same move made the other way: a route
                // also sets and locks the points it runs through trailing
                std::vector<SwitchCond> need(s.topology.conditions(*pick).begin(), s.topology.conditions(*pick).end());
                for (const Topology::Transition& back : s.topology.transitionsFrom(pick->to))
                    if (back.to == pick->from) need.insert(need.end(), s.topology.conditions(back).begin(), s.topology.conditions(back).end());
                for (const SwitchCond& c : need) {
                    const auto it = std::ranges::find_if(def.switches, [&](const SwitchCond& x) { return x.sw == c.sw; });
                    if (it == def.switches.end()) def.switches.push_back(c);
                    else if (it->state != c.state) error(std::format("{}: route '{}' needs switch {} in two states", id.str(), r.name, s.switches[c.sw.index()].str())), ok = false;
                }
                const Topology::Port& to = s.topology.port(pick->to);
                at = {to.edge, to.end == EdgeEnd::Start ? Direction::Forward : Direction::Backward};
                def.path.push_back(at);
            }
            if (!ok) continue;
            for (const auto& [sw, state] : r.switches) {
                const SwitchHandle h(p.switchBase + sw);
                const auto it = std::ranges::find_if(def.switches, [&](const SwitchCond& x) { return x.sw == h; });
                if (it == def.switches.end()) def.switches.push_back({h, state}); // flank protection: set, not run through
                else if (it->state != state)
                    error(std::format("{}: route '{}': switch '{}' written {} but the path needs {}", id.str(), r.name, p.switches[sw].name, state, it->state)), ok = false;
            }
            if (def.exit) {
                const SignalDef& exit = s.signals[*def.exit];
                if (exit.at.edge != def.path.back().edge || exit.facing != def.path.back().dir)
                    error(std::format("{}: route '{}': its exit signal is not on its last edge facing the route", id.str(), r.name)), ok = false;
            }
            std::ranges::sort(def.switches, {}, [](const SwitchCond& c) { return c.sw; });
            if (ok) s.routes.push_back(std::move(def));
        }
}

void Compiler::references(RailSnapshot& s) {
    // every reference a line declares, then the intervals the parts give it
    for (const content::RailwayLine& l : macro_.lines)
        for (const content::RailwayLine::Reference& ref : l.references) s.lrs.addReference(l.id, ref.id, ref.unit);
    std::vector<std::tuple<u32, const PartBuild*, const PartBuild::Reference*>> eqs;
    for (const PartBuild& p : parts_)
        for (const PartBuild::Reference& ref : p.references) {
            const auto r = s.lrs.find(ref.line, ref.ref);
            if (!r) {
                error(std::format("{}: line {} has no reference '{}' (lines.json references)", ref.where, ref.line.str(), ref.ref));
                continue;
            }
            for (const PartBuild::Interval& v : ref.intervals) {
                const EdgeHandle e(p.edgeBase + v.edge);
                s.lrs.addInterval(*r, {e, v.lo.value_or(0.0), v.hi.value_or(s.topology.edge(e).length), v.c0, v.c1, v.track});
            }
            eqs.emplace_back(*r, &p, &ref);
        }
    s.lrs.seal();
    for (const auto& [r, p, ref] : eqs)
        for (const PartBuild::Equation& q : ref->equations) {
            const TrackPosition at{EdgeHandle(p->edgeBase + q.edge), q.offset};
            s.lrs.addEquation(r, {at, q.before, q.after});
            const auto cs = s.lrs.chainagesAt(r, at);
            auto has = [&](double c) { return std::ranges::any_of(cs, [&](const ChainageAt& x) { return std::abs(x.chainage - c) < 1e-6; }); };
            if (!has(q.before) || !has(q.after))
                error(std::format("{}: equation at {}@{:.3f}: the intervals there do not end at {} and start at {}", ref->where, p->edges[q.edge].name, q.offset, q.before, q.after));
        }
}

// Two different facilities' tracks in one place (§5.4: not alternatives, but overlapping): a
// warning. A coarse grid (about 100 m) finds the edges that come near another part's track;
// only those are sampled finely (about 1 m cells, every 2 m). A crossing (a level crossing, a
// flyover: other heights) touches a cell or two; overlapping track shares a run of them.
void Compiler::overlaps(const RailSnapshot& s) {
    constexpr double kFine = 1e-5, kCoarse = 1e-3; // degrees
    constexpr double kEnds = 5.0;                  // joined parts meet at their ends: left out
    constexpr double kHeight = 3.0;                // m: a flyover is not an overlap
    constexpr u32 kMinHits = 3;                    // shared fine cells (≈ 6 m of track)
    auto cell = [](double lat, double lon, double size) {
        return (u64(u32(i32(std::floor(lat / size)))) << 32) | u64(u32(i32(std::floor(lon / size))));
    };
    auto samples = [&](u32 e, double step, auto&& f) {
        const double len = s.topology.edge(EdgeHandle(e)).length;
        for (double off = kEnds; off < len - kEnds; off += step) f(s.geodetic({EdgeHandle(e), off}));
    };
    std::unordered_map<u64, std::vector<u32>> coarse; // cell → parts with track there
    for (u32 e = 0; e < s.edges.size(); ++e)
        samples(e, 20.0, [&](const Geodetic& g) {
            std::vector<u32>& parts = coarse[cell(g.lat, g.lon, kCoarse)];
            if (std::ranges::find(parts, s.edgePart[e]) == parts.end()) parts.push_back(s.edgePart[e]);
        });
    auto nearOther = [&](u32 e) {
        bool found = false;
        samples(e, 20.0, [&](const Geodetic& g) {
            for (int dl = -1; dl <= 1 && !found; ++dl)
                for (int dn = -1; dn <= 1 && !found; ++dn)
                    if (const auto it = coarse.find(cell(g.lat + dl * kCoarse, g.lon + dn * kCoarse, kCoarse)); it != coarse.end())
                        found = std::ranges::any_of(it->second, [&](u32 p) { return p != s.edgePart[e]; });
        });
        return found;
    };
    struct Owner {
        u32 part;
        double height;
    };
    std::unordered_map<u64, Owner> fine;
    std::map<std::pair<u32, u32>, std::pair<u32, Geodetic>> hits; // part pair → shared cells, the first place
    for (u32 e = 0; e < s.edges.size(); ++e) {
        if (!nearOther(e)) continue;
        const u32 part = s.edgePart[e];
        samples(e, 2.0, [&](const Geodetic& g) {
            const auto [it, added] = fine.try_emplace(cell(g.lat, g.lon, kFine), Owner{part, g.height});
            if (added || it->second.part == part || std::abs(it->second.height - g.height) > kHeight) return;
            auto& h = hits[{std::min(it->second.part, part), std::max(it->second.part, part)}];
            if (h.first++ == 0) h.second = g;
        });
    }
    for (const auto& [key, h] : hits)
        if (h.first >= kMinHits)
            warn(std::format("{} and {}: tracks in the same place (at {:.6f}, {:.6f})", s.parts[key.first].id.str(), s.parts[key.second].id.str(), h.second.lat, h.second.lon));
}

// Scenarios (spec §12): packages of type "scenario" whose scenario.json lists changes, applied in
// the world's order after every part is read. Each change names a target by its address (an
// edge, or a part: all its edges):
//   { "op": "attributes", "target": …, "set": { attributes.json fields } }   e.g. a speed restriction
//   { "op": "disable", "target": … }                                         the track stays, no way on it
//   { "op": "geometry", "target": <edge>, "geometry": { geometry.json edge, with "start" } }
// A later scenario changing the same field of the same target wins, with a warning.
void Compiler::applyScenarios() {
    std::map<std::string, std::string> changedBy; // "op target field" → the scenario that set it
    for (const Address& sc : opt_.scenarios) {
        const auto pkg = std::ranges::find_if(set_.packages, [&](const LoadedPackage& p) { return p.manifest.id == sc; });
        if (pkg == set_.packages.end()) {
            error(std::format("scenario {}: no such package in the world", sc.str()));
            continue;
        }
        if (pkg->manifest.type != "scenario") {
            error(std::format("scenario {}: the package's type is '{}', not \"scenario\"", sc.str(), pkg->manifest.type));
            continue;
        }
        const std::string where = pkg->source->describe() + "/scenario.json";
        const auto j = content::readJSON(*pkg->source, "scenario.json");
        if (!j) {
            error(j.error());
            continue;
        }
        for (const JSON& c : (*j)["changes"].items()) {
            const std::string op = c.str("op");
            const auto target = content::parseAddress(c.str("target"));
            if (!target || (target->detailed() && target->subtype != "edge")) {
                error(std::format("{}: '{}': the target is a part or an edge address", where, c.str("target")));
                continue;
            }
            const auto part = std::ranges::find(parts_, target->primary(), &PartBuild::id);
            if (part == parts_.end()) {
                error(std::format("{}: {} is not a compiled facility or section", where, target->primary().str()));
                continue;
            }
            std::vector<PartBuild::Edge*> edges;
            if (target->detailed()) {
                const auto it = part->edgeIdx.find(target->subname);
                if (it == part->edgeIdx.end()) {
                    error(std::format("{}: {} has no edge '{}'", where, part->id.str(), target->subname));
                    continue;
                }
                edges.push_back(&part->edges[it->second]);
            } else {
                for (PartBuild::Edge& e : part->edges) edges.push_back(&e);
            }
            auto claim = [&](std::string_view field) {
                const std::string key = std::format("{} {} {}", op, target->str(), field);
                if (const auto it = changedBy.find(key); it != changedBy.end() && it->second != sc.str())
                    warn(std::format("{}: {} {} was changed by {} too: this later one wins", where, target->str(), field, it->second));
                changedBy[key] = sc.str();
            };
            if (op == "attributes") {
                for (const auto& [field, v] : c["set"].members()) claim(field);
                for (PartBuild::Edge* e : edges) {
                    std::string why;
                    if (!attributesOf(c["set"], e->attr, why)) error(std::format("{}: {}: {}", where, target->str(), why));
                }
            } else if (op == "disable") {
                claim("disabled");
                for (PartBuild::Edge* e : edges) e->disabled = true;
            } else if (op == "geometry") {
                if (edges.size() != 1) {
                    error(std::format("{}: geometry: {} is not an edge", where, target->str()));
                    continue;
                }
                claim("geometry");
                const JSON& g = c["geometry"];
                if (!g.has("start")) {
                    error(std::format("{}: geometry of {}: give its \"start\" and \"azimuth\"", where, target->str()));
                    continue;
                }
                EdgeGeometry geo = *edges[0]->geo;
                geo.start = {g["start"][0].number(), g["start"][1].number(), g["start"][2].number()};
                geo.azimuth = g.num("azimuth", 0.0) * kDeg;
                geo.horizontal.clear(), geo.vertical.clear(), geo.cant.clear();
                for (const JSON& h : g["horizontal"].items()) {
                    std::string why;
                    if (const auto x = horizontalOf(h, why)) geo.horizontal.push_back(*x);
                    else error(std::format("{}: geometry of {}: {}", where, target->str(), why));
                }
                for (const JSON& v : g["vertical"].items())
                    geo.vertical.push_back({v.num("length", 0.0), v.num("permille0", v.num("permille", 0.0)) / 1000.0, v.num("permille1", v.num("permille", 0.0)) / 1000.0});
                for (const JSON& x : g["cant"].items()) geo.cant.emplace_back(x[0].number(), x[1].number() / 1000.0);
                if (geo.horizontal.empty()) {
                    error(std::format("{}: geometry of {}: no horizontal elements", where, target->str()));
                    continue;
                }
                // its ends must stay where the track it joins has them (5 cm)
                const Alignment was = edges[0]->geo->alignment(), now = geo.alignment();
                for (const auto& [a, b] : {std::pair{was.at(0.0), now.at(0.0)}, std::pair{was.at(was.length()), now.at(now.length())}})
                    if (glm::length(a.en - b.en) > kPortDistanceM || std::abs(a.height - b.height) > kPortHeightM)
                        error(std::format("{}: geometry of {}: an end moves {:.3f} m (the edges it meets stay)", where, target->str(), glm::length(a.en - b.en)));
                edges[0]->geo = std::move(geo);
                edges[0]->length = now.length();
            } else {
                error(std::format("{}: op '{}' (attributes, disable, geometry; add, lines and names are not compiled yet)", where, op));
            }
        }
    }
}

std::optional<RailSnapshot> Compiler::run() {
    scan();
    select();
    bool ok = r_.ok();
    for (PartBuild& p : parts_) ok = buildPart(p) && ok;
    if (!ok) return std::nullopt;
    applyScenarios();
    if (!r_.ok()) return std::nullopt;

    RailSnapshot s;
    std::vector<u32> parent;
    Topology::Builder b;
    for (u32 pi = 0; pi < parts_.size(); ++pi) {
        PartBuild& p = parts_[pi];
        p.edgeBase = u32(s.edges.size()), p.nodeBase = u32(parent.size()), p.switchBase = u32(s.switches.size()), p.signalBase = u32(s.signals.size());
        auto sub = [&](std::string type, const std::string& name) { return Address{p.id.country, p.id.ns, p.id.type, p.id.name, std::move(type), name, std::nullopt}; };
        Part part{p.id, p.uuid, p.impl->pkg->manifest.id, p.section, u32(s.frames.size()), p.edgeBase, u32(p.edges.size()), p.completeness};
        s.frames.push_back(p.frame);
        for (const std::string& n : p.nodes) parent.push_back(u32(parent.size())), s.nodes.push_back(sub("node", n));
        for (const PartBuild::Edge& e : p.edges) {
            s.edges.push_back(sub("edge", e.name));
            EdgeGeometry g = *e.geo;
            g.frame = part.frame;
            s.geometry.push_back(std::move(g));
            s.attributes.push_back(e.attr);
            s.edgePart.push_back(pi);
        }
        for (const PartBuild::Switch& w : p.switches) s.switches.push_back(sub("switch", w.name));
        for (const PartBuild::Port& x : p.ports) s.ports.push_back({sub("port", x.name), Topology::Builder::port(EdgeHandle(p.edgeBase + x.at.edge), x.at.end), {}});
        const u32 platformBase = u32(s.platforms.size());
        for (const PartBuild::Signal& x : p.signals)
            s.signals.push_back({sub("signal", x.name), {EdgeHandle(p.edgeBase + x.edge), x.offset}, x.facing, x.kind, x.aspects, x.track});
        for (const PartBuild::Sign& x : p.signs) s.signs.push_back({sub("sign", x.name), {EdgeHandle(p.edgeBase + x.edge), x.offset}, x.facing, x.kind, x.text});
        for (const PartBuild::Neutral& x : p.neutrals) s.neutralSections.push_back({sub("neutral", x.name), EdgeHandle(p.edgeBase + x.edge), x.from, x.to});
        for (const PartBuild::Platform& x : p.platforms) s.platforms.push_back({sub("platform", x.name), EdgeHandle(p.edgeBase + x.edge), x.from, x.to, x.side, pi, x.screenDoors, x.number});
        for (const PartBuild::Object& x : p.objects) {
            ObjectDef d{sub("object", x.name), {EdgeHandle(p.edgeBase + x.edge), x.offset}, x.facing, x.x, x.y, x.yaw, x.to, x.every, x.file, pi};
            if (!x.signal.empty()) d.signal = p.signalBase + p.signalIdx.at(x.signal);
            for (u32 k = 0; k < p.platforms.size(); ++k)
                if (!x.platform.empty() && p.platforms[k].name == x.platform) d.platform = platformBase + k;
            s.objects.push_back(std::move(d));
        }
        for (const PartBuild::Block& x : p.blocks) {
            BlockDef d{sub("block", x.name), {}};
            for (const u32 e : x.edges) d.edges.emplace_back(p.edgeBase + e);
            s.blocks.push_back(std::move(d));
        }
        s.parts.push_back(part);
    }
    // a provisional topology (no transitions, unmerged nodes) for geometry queries while joining
    {
        Topology::Builder pre;
        for (std::size_t n = 0; n < parent.size(); ++n) pre.addNode();
        for (const PartBuild& p : parts_)
            for (const PartBuild::Edge& e : p.edges) pre.addEdge(NodeHandle(p.nodeBase + e.from), NodeHandle(p.nodeBase + e.to), e.length);
        auto t = pre.build();
        if (!t) return error(t.error()), std::nullopt;
        s.topology = std::move(*t);
        s.finish();
    }
    connect(s, parent);
    // nodes after joining, numbered by first appearance
    std::vector<u32> nodeOf(parent.size(), Handle<void>::kInvalid), rootIndex(parent.size(), Handle<void>::kInvalid);
    std::vector<Address> nodeNames;
    for (std::size_t n = 0; n < parent.size(); ++n) {
        const std::size_t root = findRoot(parent, n);
        if (rootIndex[root] == Handle<void>::kInvalid) rootIndex[root] = u32(nodeNames.size()), nodeNames.push_back(s.nodes[n]);
        nodeOf[n] = rootIndex[root];
    }
    s.nodes = std::move(nodeNames);
    for (std::size_t n = 0; n < s.nodes.size(); ++n) b.addNode();
    for (const PartBuild& p : parts_) {
        for (const PartBuild::Edge& e : p.edges) b.addEdge(NodeHandle(nodeOf[p.nodeBase + e.from]), NodeHandle(nodeOf[p.nodeBase + e.to]), e.length);
        for (const PartBuild::Switch& w : p.switches) b.addSwitch(w.states);
    }
    // transitions: written ones, and straight through a node of two edge ends without any
    std::vector<std::vector<PortHandle>> portsAt(s.nodes.size());
    std::vector<bool> written(s.nodes.size(), false);
    for (const PartBuild& p : parts_)
        for (u32 e = 0; e < p.edges.size(); ++e) {
            portsAt[nodeOf[p.nodeBase + p.edges[e].from]].push_back(Topology::Builder::port(EdgeHandle(p.edgeBase + e), EdgeEnd::Start));
            portsAt[nodeOf[p.nodeBase + p.edges[e].to]].push_back(Topology::Builder::port(EdgeHandle(p.edgeBase + e), EdgeEnd::End));
        }
    for (const PartBuild& p : parts_)
        for (const PartBuild::Transition& t : p.transitions) {
            std::vector<SwitchCond> conds;
            for (const auto& [sw, state] : t.conds) conds.push_back({SwitchHandle(p.switchBase + sw), state});
            const PortHandle from(p.edgeBase * 2 + t.from.index()), to(p.edgeBase * 2 + t.to.index());
            const u32 node = nodeOf[p.nodeBase + (t.from.end == EdgeEnd::Start ? p.edges[t.from.edge].from : p.edges[t.from.edge].to)];
            written[node] = true;
            if (p.edges[t.from.edge].disabled || p.edges[t.to.edge].disabled) continue; // closed by a scenario
            b.addTransition(from, to, conds);
        }
    std::vector<bool> closed(s.edges.size(), false);
    for (const PartBuild& p : parts_)
        for (u32 e = 0; e < p.edges.size(); ++e) closed[p.edgeBase + e] = p.edges[e].disabled;
    for (std::size_t n = 0; n < s.nodes.size(); ++n)
        if (!written[n] && portsAt[n].size() == 2 && (closed[portsAt[n][0].index() / 2] || closed[portsAt[n][1].index() / 2])) {
            continue; // a closed edge (scenario): its ends are buffer stops
        } else if (!written[n] && portsAt[n].size() == 2) {
            b.addTransition(portsAt[n][0], portsAt[n][1]);
            b.addTransition(portsAt[n][1], portsAt[n][0]);
        } else if (!written[n] && portsAt[n].size() > 2) {
            error(std::format("{}: {} edge ends meet and no transitions are written (switches or transitions in topology.json)", s.nodes[n].str(), portsAt[n].size()));
        }
    if (!r_.ok()) return std::nullopt;
    auto t = b.build();
    if (!t) return error(t.error()), std::nullopt;
    s.topology = std::move(*t);
    checkWays(s);
    routes(s);
    references(s);
    if (!r_.ok()) return std::nullopt;
    s.finish();
    overlaps(s);
    s.infraHash = infraHash(s);
    return s;
}

} // namespace

CompileResult compile(const content::PackageSet& packages, const content::MacroNetwork& macro, const CompileOptions& options) {
    CompileResult out;
    Compiler c(packages, macro, options, out.report);
    out.snapshot = c.run();
    if (!out.report.ok()) out.snapshot.reset();
    return out;
}

} // namespace ots::rail
