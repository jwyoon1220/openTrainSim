// ots_osm_import: OpenStreetMap extract → macroscopic railway package (docs/osm-import.md, spec D23).
//
//   ots_osm_import <osm.json>… --out <dir> --country <cc> --ns <ns> --package <name>
//                  [--version 0.1.0] [--railways rail,narrow_gauge] [--service] [--snap 200] [--merge 500]
//                  [--locale ko_kr] [--previous <dir>] [--fresh]
//
// Reads Overpass JSON extracts (`out geom` or `out body` with the nodes) and writes a macro
// package: manifest.json, macro.json, lines.json, lang/<locale>.json, lang/en_us.json and
// provenance.json.
//   • facilities: nodes (or ways, at their centre) tagged railway=station|halt|junction|yard, kept
//     when an included track runs within --snap metres and no track of a railway system left out
//     (subway, tram …) is clearly nearer; nodes of one name within --merge metres become one
//     facility; attached to every track near it;
//   • links: the shortest track distance from each facility to the next ones, not through
//     another facility (a known connection, not a statement that trains run there); a link past
//     a wide station whose halves are links too is dropped;
//   • lines: route=railway relations, else the track ways' names; the facilities in order along
//     the line (its longest chain of links), connections where two lines share a facility.
// Identity is not derived from OSM IDs (spec §4.2): new resources get a random UUID and a name;
// provenance.json maps each resource to its OSM objects, and a re-import (the output directory's
// own provenance.json, or --previous) reuses those names and UUIDs. Generated data is
// "unverified"; heights are unknown (0).
#include "content/Address.hpp"
#include "content/Macro.hpp"
#include "util/JSON.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <optional>
#include <queue>
#include <random>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

using namespace ots;
namespace fs = std::filesystem;
using u32 = std::uint32_t;
constexpr u32 kNone = 0xFFFFFFFFu;
constexpr double kDegM = 111320.0; // metres per degree of latitude (snapping only)

using Tags = std::map<std::string, std::string>;

std::string tag(const Tags& t, const std::string& k) {
    const auto it = t.find(k);
    return it == t.end() ? std::string() : it->second;
}

Tags tagsOf(const JSON& e) {
    Tags t;
    for (const auto& [k, v] : e["tags"].members()) t[k] = v.isString() ? v.string() : std::format("{:g}", v.number());
    return t;
}

std::vector<std::string> split(const std::string& s, char sep) {
    std::vector<std::string> out;
    std::string cur;
    auto flush = [&] {
        while (!cur.empty() && cur.front() == ' ') cur.erase(cur.begin());
        while (!cur.empty() && cur.back() == ' ') cur.pop_back();
        if (!cur.empty()) out.push_back(cur);
        cur.clear();
    };
    for (const char c : s) {
        if (c == sep) flush();
        else cur += c;
    }
    flush();
    return out;
}

std::string escape(std::string_view s) {
    std::string out;
    for (const char c : s) {
        if (c == '"' || c == '\\') out += '\\', out += c;
        else if (static_cast<unsigned char>(c) < 0x20) out += std::format("\\u{:04x}", int(c));
        else out += c;
    }
    return out;
}

// An address name from free text: lowercase ASCII letters, digits and '_'.
std::string slug(const std::string& s) {
    std::string out;
    for (const char c : s) {
        const unsigned char u = static_cast<unsigned char>(c);
        if (u < 0x80 && std::isalnum(u)) out += char(std::tolower(u));
        else if (!out.empty() && out.back() != '_') out += '_';
    }
    while (!out.empty() && out.back() == '_') out.pop_back();
    if (!out.empty() && !(out[0] >= 'a' && out[0] <= 'z')) out = "x" + out;
    if (out.size() > 48) out.resize(48);
    while (!out.empty() && out.back() == '_') out.pop_back();
    return out;
}

std::string randomUuid(std::mt19937_64& rng) {
    const std::uint64_t a = rng(), b = rng();
    const std::uint64_t hi = (a & 0xFFFFFFFFFFFF0FFFull) | 0x0000000000004000ull; // version 4
    const std::uint64_t lo = (b & 0x3FFFFFFFFFFFFFFFull) | 0x8000000000000000ull; // variant 10
    return std::format("{:08x}-{:04x}-{:04x}-{:04x}-{:012x}", hi >> 32, (hi >> 16) & 0xFFFF, hi & 0xFFFF, lo >> 48, lo & 0xFFFFFFFFFFFFull);
}

// ---------------------------------------------------------------- input

struct OsmNode {
    double lat = 0.0, lon = 0.0;
    Tags tags;
};
struct OsmWay {
    long long id = 0;
    Tags tags;
    std::vector<long long> refs;     // node ids (0: unknown)
    std::vector<double> lat, lon;
};
struct OsmRelation {
    long long id = 0;
    Tags tags;
    std::vector<long long> ways; // member ways
};

struct Osm {
    std::map<long long, OsmNode> nodes;
    std::map<long long, OsmWay> ways;
    std::map<long long, OsmRelation> relations;
    std::string timestamp;
};

bool load(const fs::path& file, Osm& osm, std::string& error) {
    const auto parsed = JSON::parseFile(file);
    if (!parsed) return error = std::format("{}: {}", file.string(), parsed.error()), false;
    if (const std::string t = (*parsed)["osm3s"].str("timestamp_osm_base"); !t.empty() && t > osm.timestamp) osm.timestamp = t;
    for (const JSON& e : (*parsed)["elements"].items()) {
        const std::string type = e.str("type");
        const long long id = static_cast<long long>(e.num("id", 0.0));
        if (type == "node") {
            OsmNode& n = osm.nodes[id];
            n.lat = e.num("lat", 0.0), n.lon = e.num("lon", 0.0);
            for (auto& [k, v] : tagsOf(e)) n.tags[k] = v;
        } else if (type == "way") {
            OsmWay w;
            w.id = id, w.tags = tagsOf(e);
            for (const JSON& r : e["nodes"].items()) w.refs.push_back(static_cast<long long>(r.number()));
            for (const JSON& p : e["geometry"].items()) w.lat.push_back(p.num("lat", 0.0)), w.lon.push_back(p.num("lon", 0.0));
            if (e.has("center")) w.tags["@center"] = std::format("{:.8f} {:.8f}", e["center"].num("lat", 0.0), e["center"].num("lon", 0.0));
            auto& slot = osm.ways[id];
            if (slot.lat.size() < w.lat.size() || slot.refs.size() < w.refs.size() || slot.id == 0) slot = std::move(w);
        } else if (type == "relation") {
            OsmRelation r;
            r.id = id, r.tags = tagsOf(e);
            for (const JSON& m : e["members"].items())
                if (m.str("type") == "way") r.ways.push_back(static_cast<long long>(m.num("ref", 0.0)));
            osm.relations[id] = std::move(r);
        }
    }
    return true;
}

// ---------------------------------------------------------------- options

struct Options {
    std::vector<fs::path> inputs;
    fs::path out, previous;
    std::string country, ns, package, version = "0.1.0", locale = "ko_kr";
    std::set<std::string> railways{"rail", "narrow_gauge"};
    bool service = false, fresh = false;
    double snap = 200.0, merge = 500.0;
    std::vector<std::pair<std::string, std::string>> references; // --reference line=id
};

// ---------------------------------------------------------------- provenance

struct Previous {
    std::map<std::string, std::pair<std::string, std::string>> byKey; // sources (sorted, '|') → (address, uuid)
    std::map<std::string, std::vector<std::string>> keysOfSource;      // one source → the keys of the entries naming it
};

std::string keyOf(std::vector<std::string> from) {
    std::ranges::sort(from);
    std::string k;
    for (const auto& f : from) k += (k.empty() ? "" : "|") + f;
    return k;
}

bool loadPrevious(const fs::path& dir, Previous& prev, std::string& error) {
    const fs::path file = dir / "provenance.json";
    if (!fs::exists(file)) return true;
    const auto j = JSON::parseFile(file);
    if (!j) return error = std::format("{}: {}", file.string(), j.error()), false;
    for (const JSON& e : (*j)["entries"].items()) {
        std::vector<std::string> from;
        for (const JSON& f : e["from"].items()) from.push_back(f.string());
        if (from.empty() || e.str("id").empty() || !content::isUuid(e.str("uuid"))) continue;
        prev.byKey[keyOf(from)] = {e.str("id"), e.str("uuid")};
        for (const auto& f : from) prev.keysOfSource[f].push_back(keyOf(from));
    }
    return true;
}

// ---------------------------------------------------------------- the track graph

struct Arc {
    u32 to;
    double length;
    u32 way; // index into Graph::ways
};

struct Graph {
    std::vector<std::vector<Arc>> adj;
    std::vector<u32> facilityOf; // per vertex: facility index or kNone
    std::vector<long long> ways; // way index → OSM way id
    u32 add(u32 facility = kNone) {
        adj.emplace_back(), facilityOf.push_back(facility);
        return u32(adj.size() - 1);
    }
    void link(u32 a, u32 b, double len, u32 way) {
        adj[a].push_back({b, len, way}), adj[b].push_back({a, len, way});
    }
};

struct Point {
    double lat, lon;
};

// Track segments by cell (about 500 m), for the tracks near a point.
class SegmentGrid {
public:
    explicit SegmentGrid(const std::vector<std::vector<Point>>& ways) : ways_(ways) {
        for (u32 w = 0; w < ways.size(); ++w)
            for (u32 i = 0; i + 1 < ways[w].size(); ++i) {
                const auto [a0, b0] = cell(std::min(ways[w][i].lat, ways[w][i + 1].lat), std::min(ways[w][i].lon, ways[w][i + 1].lon));
                const auto [a1, b1] = cell(std::max(ways[w][i].lat, ways[w][i + 1].lat), std::max(ways[w][i].lon, ways[w][i + 1].lon));
                for (long long a = a0; a <= a1; ++a)
                    for (long long b = b0; b <= b1; ++b) cells_[{a, b}].push_back({w, i});
            }
    }
    // Every segment in the cells within `radius` of the point: fn(way, segment, t, distance).
    template <class Fn> void near(double lat, double lon, double radius, Fn&& fn) const {
        const double mLon = kDegM * std::cos(lat * 3.14159265358979323846 / 180.0);
        const long long rLat = std::llround(std::ceil(radius / kDegM / kCell)), rLon = std::llround(std::ceil(radius / std::max(mLon, 1.0) / kCell));
        const auto [c0, c1] = cell(lat, lon);
        for (long long a = c0 - rLat; a <= c0 + rLat; ++a)
            for (long long b = c1 - rLon; b <= c1 + rLon; ++b) {
                const auto it = cells_.find({a, b});
                if (it == cells_.end()) continue;
                for (const auto [w, i] : it->second) {
                    const Point &p = ways_[w][i], &q = ways_[w][i + 1];
                    const double px = (p.lon - lon) * mLon, py = (p.lat - lat) * kDegM;
                    const double dx = (q.lon - p.lon) * mLon, dy = (q.lat - p.lat) * kDegM;
                    const double len2 = dx * dx + dy * dy;
                    const double t = len2 > 0.0 ? std::clamp(-(px * dx + py * dy) / len2, 0.0, 1.0) : 0.0;
                    fn(w, i, t, std::hypot(px + dx * t, py + dy * t));
                }
            }
    }

private:
    static constexpr double kCell = 0.005; // degrees
    static std::pair<long long, long long> cell(double lat, double lon) {
        return {std::llround(std::floor(lat / kCell)), std::llround(std::floor(lon / kCell))};
    }
    const std::vector<std::vector<Point>>& ways_;
    std::map<std::pair<long long, long long>, std::vector<std::pair<u32, u32>>> cells_;
};

struct Snap {
    double distance = 0.0; // from the point to the track (m)
    u32 segment = 0;
    double t = 0.0; // along the segment
    double bound = 0.0; // distance from the facility's position to the track point, at most (merged)
};

struct FacilityIn {
    std::string source; // "node/123" or "way/456": the first of `sources`
    long long osmId = 0;
    std::string type;   // station, junction, yard
    double lat = 0.0, lon = 0.0;
    Tags tags;
    std::string existence = "existing";
    std::vector<std::string> sources; // the OSM objects it was made from (several nodes of one station)
    std::map<u32, Snap> near;         // included way → its closest point
    double nearest = 0.0;
    double accuracy = 0.0;
    std::vector<u32> vertices; // attachment points on the track
    std::string address, uuid;
};

struct LineIn {
    std::string source; // "relation/123" or "way-name/경부선"
    Tags tags;          // name, name:en, …
    std::set<u32> ways; // way indices
    std::map<std::string, double> usage;
    std::string address, uuid, kind = "main", parent;
    std::vector<u32> facilities;
    std::vector<std::pair<std::string, u32>> connections; // (line address, facility index)
};

struct LinkOut {
    u32 a, b; // facility indices, a's address < b's
    double length;
    std::map<u32, double> lineLength; // line index → metres of the path on its ways
    std::string address, uuid;
};

std::string existenceOf(const Tags& t) {
    if (tag(t, "railway") == "construction" || tag(t, "construction") == "yes" || !tag(t, "construction:railway").empty()) return "under_construction";
    if (tag(t, "railway") == "proposed" || !tag(t, "proposed:railway").empty()) return "planned";
    return "existing";
}

int run(const Options& o) {
    Osm osm;
    for (const fs::path& f : o.inputs) {
        std::string err;
        if (!load(f, osm, err)) return std::fprintf(stderr, "%s\n", err.c_str()), 1;
    }
    Previous prev;
    {
        std::string err;
        if (!o.fresh && !loadPrevious(o.out, prev, err)) return std::fprintf(stderr, "%s\n", err.c_str()), 1;
        if (!o.previous.empty() && !loadPrevious(o.previous, prev, err)) return std::fprintf(stderr, "%s\n", err.c_str()), 1;
    }

    // ---- included track ways, with their points; other railway systems (for telling stations apart)
    auto pointsOf = [&](const OsmWay& w, std::vector<Point>& p, std::vector<long long>& r) {
        p.clear(), r.clear();
        if (w.lat.size() >= 2) {
            for (std::size_t i = 0; i < w.lat.size(); ++i) p.push_back({w.lat[i], w.lon[i]});
            r = w.refs.size() == w.lat.size() ? w.refs : std::vector<long long>(w.lat.size(), 0);
            return true;
        }
        for (const long long n : w.refs)
            if (const auto it = osm.nodes.find(n); it != osm.nodes.end()) p.push_back({it->second.lat, it->second.lon}), r.push_back(n);
        return p.size() == w.refs.size() && p.size() >= 2; // else incomplete
    };
    static const std::set<std::string> kSystems{"rail", "narrow_gauge", "light_rail", "subway", "tram", "monorail", "funicular"};
    Graph g;
    std::vector<std::vector<Point>> pts, otherPts; // per included way; other systems' ways
    std::vector<std::vector<long long>> refs;
    std::map<long long, u32> wayIndex;
    for (const auto& [id, w] : osm.ways) {
        const std::string railway = tag(w.tags, "railway");
        std::vector<Point> p;
        std::vector<long long> r;
        if (!o.railways.contains(railway)) {
            if (kSystems.contains(railway) && pointsOf(w, p, r)) otherPts.push_back(std::move(p));
            continue;
        }
        const std::string service = tag(w.tags, "service");
        if (!o.service && (service == "yard" || service == "siding" || service == "spur")) continue;
        if (!pointsOf(w, p, r)) continue;
        wayIndex[id] = u32(g.ways.size());
        g.ways.push_back(id), pts.push_back(std::move(p)), refs.push_back(std::move(r));
    }
    if (g.ways.empty()) return std::fprintf(stderr, "no track ways (railway=%s) in the input\n", o.railways.begin()->c_str()), 1;

    // ---- facilities
    std::vector<FacilityIn> fac;
    auto facilityType = [](const Tags& t) -> std::string {
        const std::string r = tag(t, "railway");
        if (r == "station" || r == "halt") return "station";
        if (r == "junction") return "junction";
        if (r == "yard") return "yard";
        return {};
    };
    for (const auto& [id, n] : osm.nodes)
        if (const std::string type = facilityType(n.tags); !type.empty())
            fac.push_back({std::format("node/{}", id), id, type, n.lat, n.lon, n.tags, existenceOf(n.tags)});
    for (const auto& [id, w] : osm.ways) {
        const std::string type = facilityType(w.tags);
        if (type.empty()) continue;
        double lat = 0.0, lon = 0.0;
        if (const std::string c = tag(w.tags, "@center"); !c.empty()) std::sscanf(c.c_str(), "%lf %lf", &lat, &lon);
        else if (!w.lat.empty()) {
            for (std::size_t i = 0; i < w.lat.size(); ++i) lat += w.lat[i], lon += w.lon[i];
            lat /= double(w.lat.size()), lon /= double(w.lat.size());
        } else continue;
        fac.push_back({std::format("way/{}", id), id, type, lat, lon, w.tags, existenceOf(w.tags)});
    }

    // ---- snap: grids of track segments (the included track; other railway systems)
    SegmentGrid track(pts), other(otherPts);
    std::size_t far = 0, otherSystem = 0;
    {
        std::vector<FacilityIn> kept;
        for (FacilityIn& f : fac) {
            f.nearest = o.snap + 1.0;
            track.near(f.lat, f.lon, o.snap, [&](u32 w, u32 seg, double t, double d) {
                if (d > o.snap) return;
                auto [slot, fresh] = f.near.try_emplace(w, Snap{d, seg, t, d});
                if (!fresh && d < slot->second.distance) slot->second = {d, seg, t, d};
                f.nearest = std::min(f.nearest, d);
            });
            if (f.nearest > o.snap) {
                ++far;
                continue;
            }
            double nearestOther = o.snap + 1.0;
            other.near(f.lat, f.lon, o.snap, [&](u32, u32, double, double d) { nearestOther = std::min(nearestOther, d); });
            if (nearestOther + 20.0 < f.nearest) { // a station of a system left out (a subway station beside the main line)
                ++otherSystem;
                continue;
            }
            f.sources = {f.source};
            kept.push_back(std::move(f));
        }
        fac = std::move(kept);
    }
    // one station is often several nodes (one per operator or line): the same name and type within
    // --merge metres become one facility
    std::size_t merged = 0;
    {
        std::vector<u32> root(fac.size());
        for (u32 i = 0; i < fac.size(); ++i) root[i] = i;
        auto find = [&](u32 i) {
            while (root[i] != i) i = root[i] = root[root[i]];
            return i;
        };
        std::map<std::pair<std::string, std::string>, std::vector<u32>> byName;
        for (u32 i = 0; i < fac.size(); ++i)
            if (const std::string n = tag(fac[i].tags, "name"); !n.empty()) byName[{fac[i].type, n}].push_back(i);
        for (const auto& [key, group] : byName)
            for (std::size_t a = 0; a < group.size(); ++a)
                for (std::size_t b = a + 1; b < group.size(); ++b)
                    if (content::geodesicDistance(fac[group[a]].lat, fac[group[a]].lon, fac[group[b]].lat, fac[group[b]].lon) <= o.merge)
                        root[find(group[b])] = find(group[a]);
        std::map<u32, std::vector<u32>> members;
        for (u32 i = 0; i < fac.size(); ++i) members[find(i)].push_back(i);
        std::vector<FacilityIn> out;
        for (auto& [r, m] : members) {
            std::ranges::sort(m, [&](u32 a, u32 b) { return fac[a].source < fac[b].source; });
            // its names and kind from the first member with an English name
            u32 base = m.front();
            for (const u32 i : m)
                if (!tag(fac[i].tags, "name:en").empty()) {
                    base = i;
                    break;
                }
            FacilityIn f = fac[base];
            f.sources.clear(), f.near.clear();
            f.lat = f.lon = 0.0;
            for (const u32 i : m) f.lat += fac[i].lat / double(m.size()), f.lon += fac[i].lon / double(m.size());
            f.nearest = o.snap + 1.0;
            for (const u32 i : m) {
                f.sources.push_back(fac[i].source);
                if (fac[i].existence == "existing") f.existence = "existing";
                const double off = content::geodesicDistance(f.lat, f.lon, fac[i].lat, fac[i].lon);
                for (const auto& [w, sn] : fac[i].near) {
                    Snap x = sn;
                    x.bound = off + sn.distance;
                    auto [slot, fresh] = f.near.try_emplace(w, x);
                    if (!fresh && sn.distance < slot->second.distance) slot->second = x;
                }
                f.nearest = std::min(f.nearest, fac[i].nearest);
            }
            f.source = f.sources.front();
            merged += m.size() - 1;
            out.push_back(std::move(f));
        }
        fac = std::move(out);
    }
    // attach each facility to every track near it (all tracks of a station), not only the nearest
    struct Attach {
        u32 facility;
        double t;
    };
    std::map<std::pair<u32, u32>, std::vector<Attach>> attachments; // (way, segment) → points on it
    for (u32 i = 0; i < fac.size(); ++i) {
        double bound = 0.0;
        for (const auto& [w, sn] : fac[i].near)
            if (sn.distance <= std::min(o.snap, fac[i].nearest + 40.0)) {
                attachments[{w, sn.segment}].push_back({i, sn.t});
                bound = std::max(bound, sn.bound);
            }
        // the position stands for the facility's tracks within this (a link's length is measured
        // between the points on the track)
        fac[i].accuracy = std::ceil(bound) + 10.0;
    }
    if (fac.size() < 2) return std::fprintf(stderr, "%zu facilities near the included track (need two)\n", fac.size()), 1;

    // ---- the graph: track vertices (by OSM node id, else by position) and the attachment points
    std::map<long long, u32> byNode;
    std::map<std::pair<long long, long long>, u32> byPos;
    auto vertexAt = [&](long long ref, const Point& p) {
        if (ref != 0) {
            const auto [it, fresh] = byNode.try_emplace(ref, 0);
            if (fresh) it->second = g.add();
            return it->second;
        }
        const auto [it, fresh] = byPos.try_emplace({std::llround(p.lat * 1e7), std::llround(p.lon * 1e7)}, 0);
        if (fresh) it->second = g.add();
        return it->second;
    };
    for (u32 w = 0; w < pts.size(); ++w) {
        u32 prev = vertexAt(refs[w][0], pts[w][0]);
        for (u32 i = 0; i + 1 < pts[w].size(); ++i) {
            const double len = content::geodesicDistance(pts[w][i].lat, pts[w][i].lon, pts[w][i + 1].lat, pts[w][i + 1].lon);
            const u32 next = vertexAt(refs[w][i + 1], pts[w][i + 1]);
            double t0 = 0.0;
            if (const auto it = attachments.find({w, i}); it != attachments.end()) {
                std::vector<Attach> on = it->second;
                std::ranges::sort(on, [](const Attach& a, const Attach& b) { return a.t != b.t ? a.t < b.t : a.facility < b.facility; });
                for (const Attach& a : on) {
                    const u32 v = g.add(a.facility);
                    fac[a.facility].vertices.push_back(v);
                    g.link(prev, v, (a.t - t0) * len, w);
                    prev = v, t0 = a.t;
                }
            }
            g.link(prev, next, (1.0 - t0) * len, w);
            prev = next;
        }
    }

    // ---- lines: route=railway relations, else the ways' names
    std::vector<LineIn> lines;
    std::map<u32, std::vector<u32>> linesOfWay;
    {
        std::map<std::string, u32> byName;
        std::set<u32> inRelation;
        for (const auto& [id, r] : osm.relations) {
            if (tag(r.tags, "type") != "route" || tag(r.tags, "route") != "railway") continue;
            LineIn l{std::format("relation/{}", id), r.tags};
            for (const long long w : r.ways)
                if (const auto it = wayIndex.find(w); it != wayIndex.end()) l.ways.insert(it->second), inRelation.insert(it->second);
            if (!l.ways.empty()) lines.push_back(std::move(l));
        }
        for (u32 w = 0; w < g.ways.size(); ++w) {
            if (inRelation.contains(w)) continue;
            const Tags& t = osm.ways.at(g.ways[w]).tags;
            const auto names = split(tag(t, "name"), ';');
            const auto en = split(tag(t, "name:en"), ';');
            for (std::size_t k = 0; k < names.size(); ++k) {
                const auto [it, fresh] = byName.try_emplace(names[k], u32(lines.size()));
                if (fresh) {
                    Tags lt{{"name", names[k]}};
                    if (en.size() == names.size()) lt["name:en"] = en[k];
                    lines.push_back({"way-name/" + names[k], lt});
                }
                LineIn& l = lines[it->second];
                if (!l.tags.contains("name:en") && en.size() == names.size()) l.tags["name:en"] = en[k];
                l.ways.insert(w);
            }
        }
        for (u32 i = 0; i < lines.size(); ++i)
            for (const u32 w : lines[i].ways) {
                linesOfWay[w].push_back(i);
                const std::string usage = tag(osm.ways.at(g.ways[w]).tags, "usage");
                lines[i].usage[usage.empty() ? "?" : usage] += 1.0;
            }
    }

    // ---- links: from each facility, the nearest facilities along the track not through another
    std::map<std::pair<u32, u32>, LinkOut> links;
    for (u32 src = 0; src < fac.size(); ++src) {
        std::unordered_map<u32, double> dist;
        std::unordered_map<u32, std::pair<u32, u32>> from; // vertex → (previous vertex, arc way)
        using Item = std::pair<double, u32>;
        std::priority_queue<Item, std::vector<Item>, std::greater<>> open;
        for (const u32 v : fac[src].vertices) dist[v] = 0.0, open.push({0.0, v});
        std::map<u32, std::pair<double, u32>> reached; // facility → (distance, its vertex)
        while (!open.empty()) {
            const auto [d, v] = open.top();
            open.pop();
            if (d > dist[v]) continue;
            const u32 f = g.facilityOf[v];
            if (f != kNone && f != src) {
                if (!reached.contains(f)) reached[f] = {d, v};
                continue; // a facility ends the search this way
            }
            for (const Arc& a : g.adj[v]) {
                const double nd = d + a.length;
                const auto it = dist.find(a.to);
                if (it != dist.end() && it->second <= nd) continue;
                dist[a.to] = nd, from[a.to] = {v, a.way};
                open.push({nd, a.to});
            }
        }
        for (const auto& [f, dv] : reached) {
            std::map<u32, double> onWay;
            for (u32 v = dv.second; g.facilityOf[v] != src;) {
                const auto [p, w] = from.at(v);
                const auto& arcs = g.adj[p];
                const auto arc = std::ranges::find_if(arcs, [&](const Arc& a) { return a.to == v && a.way == w; });
                onWay[w] += arc != arcs.end() ? arc->length : 0.0;
                v = p;
            }
            std::map<u32, double> onLine;
            for (const auto& [w, len] : onWay)
                if (const auto it = linesOfWay.find(w); it != linesOfWay.end())
                    for (const u32 l : it->second) onLine[l] += len;
            const std::pair key{std::min(src, f), std::max(src, f)};
            const auto it = links.find(key);
            if (it == links.end() || dv.first < it->second.length) links[key] = {key.first, key.second, dv.first, onLine};
        }
    }

    // a link that runs past a facility whose tracks it did not touch (a wide station: only its
    // nearest tracks are attached) has both halves as links of their own, about as long: drop it,
    // longest first. A line bypassing a station keeps its link (one half is missing).
    std::size_t bypasses = 0;
    {
        std::map<u32, std::map<u32, double>> adj;
        for (const auto& [key, k] : links) adj[k.a][k.b] = k.length, adj[k.b][k.a] = k.length;
        std::vector<std::pair<u32, u32>> byLength;
        for (const auto& [key, k] : links) byLength.push_back(key);
        std::ranges::sort(byLength, [&](const auto& x, const auto& y) { return links.at(x).length != links.at(y).length ? links.at(x).length > links.at(y).length : x < y; });
        for (const auto& key : byLength) {
            const auto [a, b] = key;
            const double len = adj[a][b];
            bool through = false;
            for (const auto& [c, ac] : adj[a]) {
                if (c == b) continue;
                const auto cb = adj[c].find(b);
                if (cb != adj[c].end() && ac + cb->second <= 1.01 * len + 2.0 * fac[c].accuracy) {
                    through = true;
                    break;
                }
            }
            if (!through) continue;
            adj[a].erase(b), adj[b].erase(a), links.erase(key);
            ++bypasses;
        }
    }

    // ---- names and UUIDs: reused from the provenance, else made
    std::mt19937_64 rng(std::random_device{}() ^ (std::uint64_t(std::random_device{}()) << 32));
    std::set<std::string> taken;
    std::size_t reused = 0, made = 0;
    const std::string prefix = o.country + "." + o.ns + ".";
    // the entry with exactly these sources, else one sharing a source (a station that gained or
    // lost a node keeps its name)
    auto reuse = [&](const std::vector<std::string>& from, const std::string& type, std::string& address, std::string& uuid) {
        std::vector<std::string> keys{keyOf(from)};
        for (const std::string& f : from)
            if (const auto it = prev.keysOfSource.find(f); it != prev.keysOfSource.end()) keys.insert(keys.end(), it->second.begin(), it->second.end());
        for (const std::string& key : keys) {
            const auto it = prev.byKey.find(key);
            if (it == prev.byKey.end()) continue;
            const auto a = content::parseAddress(it->second.first);
            if (!a || a->type != type || it->second.first.rfind(prefix, 0) != 0 || taken.contains(it->second.first)) continue;
            address = it->second.first, uuid = it->second.second;
            taken.insert(address), ++reused;
            return true;
        }
        return false;
    };
    auto fresh = [&](const std::string& type, std::string base, std::string& address, std::string& uuid) {
        if (base.empty()) base = "unnamed";
        for (int n = 1;; ++n) {
            const std::string a = prefix + type + "." + (n == 1 ? base : std::format("{}_{}", base, n));
            if (taken.insert(a).second) {
                address = a, uuid = randomUuid(rng), ++made;
                return;
            }
        }
    };
    auto display = [&](const Tags& t, bool english) {
        if (english) return tag(t, "name:en");
        const std::string lang = o.locale.substr(0, o.locale.find('_'));
        const std::string local = tag(t, "name:" + lang);
        return local.empty() ? tag(t, "name") : local;
    };
    // facilities in OSM order (sources sorted), reused names first so a fresh one never takes them
    std::vector<u32> order(fac.size());
    for (u32 i = 0; i < fac.size(); ++i) order[i] = i;
    std::ranges::sort(order, [&](u32 a, u32 b) { return fac[a].source < fac[b].source; });
    std::vector<bool> done(fac.size(), false);
    for (const u32 i : order) done[i] = reuse(fac[i].sources, fac[i].type, fac[i].address, fac[i].uuid);
    for (const u32 i : order) {
        if (done[i]) continue;
        std::string base = slug(tag(fac[i].tags, "name:en"));
        if (base.empty()) base = slug(tag(fac[i].tags, "name:ko-Latn"));
        if (base.empty()) base = std::format("n{}", fac[i].osmId);
        fresh(fac[i].type, base, fac[i].address, fac[i].uuid);
    }

    // lines: the links mostly on their ways, then the longest chain of them
    std::vector<LineIn> keptLines;
    for (u32 li = 0; li < lines.size(); ++li) {
        LineIn& l = lines[li];
        std::map<u32, std::vector<std::pair<u32, double>>> adj; // facility graph of the line
        for (const auto& [key, k] : links)
            if (const auto it = k.lineLength.find(li); it != k.lineLength.end() && it->second >= 0.5 * k.length)
                adj[k.a].push_back({k.b, k.length}), adj[k.b].push_back({k.a, k.length});
        if (adj.empty()) continue;
        auto farthest = [&](u32 start, std::map<u32, u32>& parent) {
            std::map<u32, double> d{{start, 0.0}};
            using Item = std::pair<double, u32>;
            std::priority_queue<Item, std::vector<Item>, std::greater<>> q;
            q.push({0.0, start});
            parent.clear();
            while (!q.empty()) {
                const auto [dd, v] = q.top();
                q.pop();
                if (dd > d[v]) continue;
                for (const auto& [w, len] : adj[v])
                    if (!d.contains(w) || d[w] > dd + len) d[w] = dd + len, parent[w] = v, q.push({dd + len, w});
            }
            u32 best = start;
            for (const auto& [v, dv] : d)
                if (dv > d[best] || (dv == d[best] && fac[v].address < fac[best].address)) best = v;
            return std::pair{best, d.size()};
        };
        // the largest component (most facilities), from its smallest address
        std::set<u32> seen;
        u32 start = kNone;
        std::size_t size = 0;
        for (const auto& [v, e] : adj) {
            if (seen.contains(v)) continue;
            std::map<u32, u32> p;
            const auto [far, n] = farthest(v, p);
            seen.insert(v);
            for (const auto& [w, pv] : p) seen.insert(w);
            if (n > size) size = n, start = v;
        }
        std::map<u32, u32> parent;
        const u32 end0 = farthest(start, parent).first;
        const u32 end1 = farthest(end0, parent).first;
        std::vector<u32> chain{end1};
        for (u32 v = end1; v != end0;) v = parent.at(v), chain.push_back(v);
        if (fac[chain.front()].address > fac[chain.back()].address) std::ranges::reverse(chain);
        l.facilities = chain;
        const double branch = l.usage.contains("branch") ? l.usage.at("branch") : 0.0, main = l.usage.contains("main") ? l.usage.at("main") : 0.0;
        l.kind = branch > main ? "branch" : "main";
        if (l.facilities.size() >= 2) keptLines.push_back(std::move(l));
    }
    lines = std::move(keptLines);
    std::ranges::sort(lines, [](const LineIn& a, const LineIn& b) { return a.source < b.source; });
    for (LineIn& l : lines) reuse({l.source}, "line", l.address, l.uuid);
    for (LineIn& l : lines) {
        if (!l.address.empty()) continue;
        std::string base = slug(tag(l.tags, "name:en"));
        if (base.ends_with("_line") && base.size() > 5) base.resize(base.size() - 5);
        if (base.empty()) base = l.source.starts_with("relation/") ? "r" + l.source.substr(9) : "unnamed";
        fresh("line", base, l.address, l.uuid);
    }
    // parents and connections (by address, so the output does not depend on the line order)
    for (LineIn& l : lines) {
        for (const LineIn& m : lines) {
            if (&m == &l) continue;
            for (const u32 f : l.facilities)
                if (std::ranges::find(m.facilities, f) != m.facilities.end()) l.connections.push_back({m.address, f});
        }
        std::ranges::sort(l.connections, [&](const auto& a, const auto& b) { return a.first != b.first ? a.first < b.first : fac[a.second].address < fac[b.second].address; });
        if (l.kind != "branch") continue;
        // the main line at one of its ends
        for (const u32 end : {l.facilities.front(), l.facilities.back()})
            for (const auto& [line, f] : l.connections)
                if (f == end && l.parent.empty())
                    if (const auto m = std::ranges::find(lines, line, &LineIn::address); m != lines.end() && m->kind == "main") l.parent = line;
    }

    // sections
    std::vector<LinkOut*> sections;
    for (auto& [key, k] : links) {
        if (fac[k.a].address > fac[k.b].address) std::swap(k.a, k.b);
        sections.push_back(&k);
    }
    std::ranges::sort(sections, [&](const LinkOut* x, const LinkOut* y) { return keyOf({fac[x->a].source, fac[x->b].source}) < keyOf({fac[y->a].source, fac[y->b].source}); });
    for (LinkOut* k : sections) reuse({fac[k->a].source, fac[k->b].source}, "section", k->address, k->uuid);
    for (LinkOut* k : sections) {
        if (!k->address.empty()) continue;
        auto nameOf = [&](u32 f) { return fac[f].address.substr(fac[f].address.rfind('.') + 1); };
        std::string base = nameOf(k->a) + "_" + nameOf(k->b);
        if (base.size() > 56) base.resize(56);
        while (base.ends_with("_")) base.pop_back();
        fresh("section", base, k->address, k->uuid);
    }
    std::ranges::sort(sections, [](const LinkOut* x, const LinkOut* y) { return x->address < y->address; });

    // ---- write
    std::error_code ec;
    fs::create_directories(o.out / "lang", ec);
    auto write = [&](const fs::path& file, const std::string& text) {
        std::ofstream out(o.out / file, std::ios::binary | std::ios::trunc);
        out << text;
        return bool(out);
    };
    const std::string notice = std::format("// {}: ots_osm_import가 OpenStreetMap 자료로 만든 파일입니다. © OpenStreetMap contributors, ODbL 1.0 "
                                           "(https://www.openstreetmap.org/copyright). 검증되지 않은 자료입니다.{}\n",
                                           o.package, osm.timestamp.empty() ? "" : std::format(" 자료 시점 {}.", osm.timestamp));
    std::vector<u32> facOrder(fac.size());
    for (u32 i = 0; i < fac.size(); ++i) facOrder[i] = i;
    std::ranges::sort(facOrder, [&](u32 a, u32 b) { return fac[a].address < fac[b].address; });

    std::string macro = notice + "{\n  \"facilities\": [";
    for (std::size_t n = 0; n < facOrder.size(); ++n) {
        const FacilityIn& f = fac[facOrder[n]];
        macro += std::format("{}\n    {{ \"id\": \"{}\", \"uuid\": \"{}\", \"position\": {{ \"lla\": [{:.7f}, {:.7f}, 0.0] }}, \"accuracyM\": {:.0f}, "
                             "\"existence\": \"{}\", \"verification\": \"unverified\" }}",
                             n ? "," : "", f.address, f.uuid, f.lat, f.lon, f.accuracy, f.existence);
    }
    macro += "\n  ],\n  \"links\": [";
    for (std::size_t n = 0; n < sections.size(); ++n) {
        const LinkOut& k = *sections[n];
        macro += std::format("{}\n    {{ \"id\": \"{}\", \"uuid\": \"{}\", \"a\": \"{}\", \"b\": \"{}\", \"lengthM\": {:.1f}, \"verification\": \"unverified\" }}",
                             n ? "," : "", k.address, k.uuid, fac[k.a].address, fac[k.b].address, std::max(k.length, 0.1));
    }
    macro += "\n  ]\n}\n";

    std::vector<const LineIn*> lineOrder;
    for (const LineIn& l : lines) lineOrder.push_back(&l);
    std::ranges::sort(lineOrder, [](const LineIn* a, const LineIn* b) { return a->address < b->address; });
    std::string linesText = notice + "{\n  \"lines\": [";
    for (std::size_t n = 0; n < lineOrder.size(); ++n) {
        const LineIn& l = *lineOrder[n];
        std::string members, conns;
        for (const u32 f : l.facilities) members += std::format("{}\"{}\"", members.empty() ? "" : ", ", fac[f].address);
        for (const auto& [line, f] : l.connections)
            conns += std::format("{}\n        {{ \"line\": \"{}\", \"facility\": \"{}\" }}", conns.empty() ? "" : ",", line, fac[f].address);
        // --reference <line>=<id>: the line declares a linear reference (km) for detailed packages
        std::string refs;
        for (const auto& [line, id] : o.references)
            if (line == l.address) refs += std::format("{}{{ \"id\": \"{}\", \"unit\": \"km\" }}", refs.empty() ? "" : ", ", id);
        linesText += std::format("{}\n    {{\n      \"id\": \"{}\",\n      \"uuid\": \"{}\",\n      \"kind\": \"{}\",{}\n      \"facilities\": [{}]{}{}\n    }}", n ? "," : "",
                                 l.address, l.uuid, l.kind, l.parent.empty() ? "" : std::format("\n      \"parent\": \"{}\",", l.parent), members,
                                 conns.empty() ? "" : std::format(",\n      \"connections\": [{}\n      ]", conns),
                                 refs.empty() ? "" : std::format(",\n      \"references\": [{}]", refs));
    }
    linesText += "\n  ]\n}\n";

    // display names
    std::map<std::string, std::string> local, english;
    for (const FacilityIn& f : fac) {
        if (const std::string s = display(f.tags, false); !s.empty()) local[f.address] = s;
        if (const std::string s = display(f.tags, true); !s.empty()) english[f.address] = s;
    }
    for (const LineIn& l : lines) {
        if (const std::string s = display(l.tags, false); !s.empty()) local[l.address] = s;
        if (const std::string s = display(l.tags, true); !s.empty()) english[l.address] = s;
    }
    for (const LinkOut* k : sections) {
        if (local.contains(fac[k->a].address) && local.contains(fac[k->b].address)) local[k->address] = local[fac[k->a].address] + "–" + local[fac[k->b].address];
        if (english.contains(fac[k->a].address) && english.contains(fac[k->b].address))
            english[k->address] = english[fac[k->a].address] + "–" + english[fac[k->b].address];
    }
    auto langFile = [](const std::map<std::string, std::string>& names) {
        std::string s = "{";
        bool first = true;
        for (const auto& [k, v] : names) s += std::format("{}\n  \"{}\": \"{}\"", first ? "" : ",", k, escape(v)), first = false;
        return s + "\n}\n";
    };

    std::set<std::string> provides;
    for (const FacilityIn& f : fac) provides.insert(f.address);
    for (const LinkOut* k : sections) provides.insert(k->address);
    for (const LineIn& l : lines) provides.insert(l.address);
    std::string manifest = notice + std::format("{{\n  \"format\": \"ots-package\",\n  \"formatVersion\": 1,\n  \"id\": \"{}package.{}\",\n  \"version\": \"{}\",\n"
                                                "  \"type\": \"macro\",\n  \"defaultLocale\": \"{}\",\n  \"provides\": [",
                                                prefix, o.package, o.version, o.locale);
    bool first = true;
    for (const std::string& p : provides) manifest += std::format("{}\n    \"{}\"", first ? "" : ",", p), first = false;
    manifest += "\n  ]\n}\n";

    std::string prov = std::format("{{\n  \"source\": {{ \"name\": \"OpenStreetMap\", \"license\": \"ODbL-1.0\", \"attribution\": \"© OpenStreetMap contributors\", "
                                   "\"timestamp\": \"{}\" }},\n  \"entries\": [",
                                   escape(osm.timestamp));
    std::vector<std::pair<std::string, std::string>> entries; // address → line
    for (const FacilityIn& f : fac) {
        std::string from;
        for (const std::string& x : f.sources) from += std::format("{}\"{}\"", from.empty() ? "" : ", ", x);
        entries.push_back({f.address, std::format("\"from\": [{}]", from)});
    }
    for (const LineIn& l : lines) entries.push_back({l.address, std::format("\"from\": [\"{}\"]", escape(l.source))});
    for (const LinkOut* k : sections) {
        std::vector<std::string> s{fac[k->a].source, fac[k->b].source};
        std::ranges::sort(s);
        entries.push_back({k->address, std::format("\"from\": [\"{}\", \"{}\"]", s[0], s[1])});
    }
    std::ranges::sort(entries);
    std::map<std::string, std::string> uuidOf;
    for (const FacilityIn& f : fac) uuidOf[f.address] = f.uuid;
    for (const LineIn& l : lines) uuidOf[l.address] = l.uuid;
    for (const LinkOut* k : sections) uuidOf[k->address] = k->uuid;
    for (std::size_t n = 0; n < entries.size(); ++n)
        prov += std::format("{}\n    {{ \"id\": \"{}\", \"uuid\": \"{}\", {} }}", n ? "," : "", entries[n].first, uuidOf[entries[n].first], entries[n].second);
    prov += "\n  ]\n}\n";

    if (!write("manifest.json", manifest) || !write("macro.json", macro) || !write("lines.json", linesText) || !write("provenance.json", prov) ||
        !write(fs::path("lang") / (o.locale + ".json"), langFile(local)) || (o.locale != "en_us" && !write(fs::path("lang") / "en_us.json", langFile(english))))
        return std::fprintf(stderr, "%s: cannot write\n", o.out.string().c_str()), 1;
    std::printf("%zu facilities (%zu nodes merged; left out: %zu not near the included track, %zu of other railway systems), %zu links (%zu past a station dropped), %zu lines; "
                "%zu names reused, %zu new -> %s\n",
                fac.size(), merged, far, otherSystem, sections.size(), bypasses, lines.size(), reused, made, o.out.string().c_str());
    return 0;
}

int usage() {
    std::fprintf(stderr, "usage: ots_osm_import <osm.json>... --out <dir> --country <cc> --ns <ns> --package <name>\n"
                         "       [--version 0.1.0] [--railways rail,narrow_gauge] [--service] [--snap 200] [--merge 500] [--locale ko_kr] [--reference <line>=<id>]\n"
                         "       [--previous <dir>] [--fresh]\n");
    return 2;
}

} // namespace

int main(int argc, char** argv) {
    Options o;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto value = [&]() -> std::optional<std::string> { return i + 1 < argc ? std::optional<std::string>(argv[++i]) : std::nullopt; };
        if (a == "--service") o.service = true;
        else if (a == "--fresh") o.fresh = true;
        else if (a.starts_with("--")) {
            const auto v = value();
            if (!v) return usage();
            if (a == "--out") o.out = *v;
            else if (a == "--country") o.country = *v;
            else if (a == "--ns") o.ns = *v;
            else if (a == "--package") o.package = *v;
            else if (a == "--version") o.version = *v;
            else if (a == "--locale") o.locale = *v;
            else if (a == "--previous") o.previous = *v;
            else if (a == "--snap") o.snap = std::atof(v->c_str());
            else if (a == "--merge") o.merge = std::atof(v->c_str());
            else if (a == "--reference") {
                const auto eq = v->find('=');
                if (eq == std::string::npos) return usage();
                o.references.emplace_back(v->substr(0, eq), v->substr(eq + 1));
            }
            else if (a == "--railways") {
                o.railways.clear();
                for (const auto& r : split(*v, ',')) o.railways.insert(r);
            } else return usage();
        } else o.inputs.emplace_back(a);
    }
    if (o.inputs.empty() || o.out.empty() || o.package.empty()) return usage();
    if (!content::isIdentifier(o.country) || o.country.size() != 2 || !content::isIdentifier(o.ns) || !content::isIdentifier(o.package))
        return std::fprintf(stderr, "--country (two letters), --ns and --package must be lowercase identifiers\n"), 2;
    if (!(o.snap > 0.0) || o.railways.empty()) return usage();
    return run(o);
}
