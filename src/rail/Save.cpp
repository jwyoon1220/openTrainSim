#include "rail/Save.hpp"

#include "rail/Cache.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <format>
#include <set>

namespace ots::rail {

namespace {

std::string quote(std::string_view s) {
    std::string o = "\"";
    for (const char c : s) {
        if (c == '"' || c == '\\') o += '\\', o += c;
        else if (u8(c) < 0x20) o += std::format("\\u{:04x}", int(c));
        else o += c;
    }
    return o + '"';
}

std::string num(double v) {
    std::string s = std::format("{:.6f}", v);
    while (s.ends_with('0')) s.pop_back();
    if (s.ends_with('.')) s.pop_back();
    return s == "-0" ? "0" : s;
}

Expected<Address> addressOf(const JSON& v, std::string_view what) {
    auto a = content::parseAddress(v.string());
    if (!a) return Unexpected(std::format("{} '{}': {}", what, v.string(), a.error()));
    return a;
}

} // namespace

std::string writeSave(const SaveData& s) {
    std::string o = "{\n  \"format\": \"ots-save\",\n  \"formatVersion\": 1,\n";
    o += std::format("  \"infraHash\": \"{}\",\n  \"world\": {{\n    \"packages\": [", hex64(s.infraHash));
    for (std::size_t i = 0; i < s.packages.size(); ++i)
        o += std::format("{}\n      {{ \"id\": {}, \"version\": \"{}.{}.{}\" }}", i ? "," : "", quote(s.packages[i].first.str()), s.packages[i].second[0],
                         s.packages[i].second[1], s.packages[i].second[2]);
    o += "\n    ],\n    \"select\": {";
    bool first = true;
    for (const auto& [r, p] : s.select) o += std::format("{}\n      {}: {}", first ? "" : ",", quote(r.str()), quote(p.str())), first = false;
    o += "\n    },\n    \"scenarios\": [";
    for (std::size_t i = 0; i < s.scenarios.size(); ++i) o += std::format("{}{}", i ? ", " : "", quote(s.scenarios[i].str()));
    o += "]\n  },\n  \"trains\": [";
    for (std::size_t i = 0; i < s.trains.size(); ++i) {
        const SavedTrain& t = s.trains[i];
        o += std::format("{}\n    {{ \"name\": {}, \"edge\": {}, \"offset\": {}, \"dir\": \"{}\"", i ? "," : "", quote(t.name), quote(t.edge.str()), num(t.offset),
                         t.dir == Direction::Forward ? "forward" : "backward");
        if (t.speed != 0.0) o += std::format(", \"speed\": {}", num(t.speed));
        if (t.heading != 1) o += std::format(", \"heading\": {}", t.heading);
        o += " }";
    }
    o += "\n  ],\n  \"switches\": {";
    first = true;
    for (const auto& [a, st] : s.switches) o += std::format("{}\n    {}: {}", first ? "" : ",", quote(a.str()), st), first = false;
    o += "\n  },\n  \"routes\": [";
    for (std::size_t i = 0; i < s.routes.size(); ++i) o += std::format("{}{}", i ? ", " : "", quote(s.routes[i].str()));
    o += "]";
    if (s.time) o += std::format(",\n  \"time\": {}", num(*s.time));
    if (!s.finished.empty()) {
        o += ",\n  \"finished\": [";
        for (std::size_t i = 0; i < s.finished.size(); ++i) o += std::format("{}{}", i ? ", " : "", quote(s.finished[i]));
        o += "]";
    }
    return o + "\n}\n";
}

Expected<SaveData> readSave(std::string_view text) {
    const auto j = JSON::parse(text);
    if (!j) return Unexpected("save: " + j.error());
    if (j->str("format") != "ots-save" || j->num("formatVersion", 0) != 1) return Unexpected(std::string("save: not an ots-save file of version 1"));
    SaveData s;
    const std::string h = j->str("infraHash");
    char* end = nullptr;
    s.infraHash = std::strtoull(h.c_str(), &end, 16);
    if (h.size() != 16 || end != h.c_str() + h.size()) return Unexpected(std::format("save: infraHash '{}'", h));
    const JSON& w = (*j)["world"];
    for (const JSON& p : w["packages"].items()) {
        auto id = addressOf(p["id"], "package");
        auto v = content::parseVersion(p.str("version"));
        if (!id || !v) return Unexpected(std::format("save: package {}", p.str("id")));
        s.packages.emplace_back(*id, *v);
    }
    for (const auto& [k, v] : w["select"].members()) {
        auto r = content::parseAddress(k);
        auto p = addressOf(v, "select");
        if (!r || !p) return Unexpected(std::format("save: select {}", k));
        s.select[*r] = *p;
    }
    for (const JSON& x : w["scenarios"].items()) {
        auto a = addressOf(x, "scenario");
        if (!a) return Unexpected("save: " + a.error());
        s.scenarios.push_back(*a);
    }
    for (const JSON& t : (*j)["trains"].items()) {
        auto e = addressOf(t["edge"], "train edge");
        if (!e) return Unexpected("save: " + e.error());
        const std::string d = t.str("dir", "forward");
        if (d != "forward" && d != "backward") return Unexpected(std::format("save: train dir '{}'", d));
        const double speed = t.num("speed", 0.0), heading = t.num("heading", 1.0);
        if (!std::isfinite(speed) || (heading != 1.0 && heading != -1.0)) return Unexpected(std::format("save: train {} speed / heading", t.str("name")));
        s.trains.push_back({t.str("name"), *e, t.num("offset", 0.0), d == "forward" ? Direction::Forward : Direction::Backward, speed, int(heading)});
    }
    for (const auto& [k, v] : (*j)["switches"].members()) {
        auto a = content::parseAddress(k);
        if (!a || v.number(-1) < 0 || v.number(-1) > 255) return Unexpected(std::format("save: switch {}", k));
        s.switches[*a] = u8(v.number());
    }
    for (const JSON& r : (*j)["routes"].items()) {
        auto a = addressOf(r, "route");
        if (!a) return Unexpected("save: " + a.error());
        s.routes.push_back(*a);
    }
    if ((*j)["time"].isNumber()) {
        const double t = (*j)["time"].number();
        if (!std::isfinite(t) || t < 0.0 || t >= 86400.0 * 7) return Unexpected(std::string("save: time"));
        s.time = t;
    }
    for (const JSON& n : (*j)["finished"].items()) s.finished.push_back(n.string());
    return s;
}

void Migrations::add(Rule r) {
    const auto [it, added] = byFrom_.try_emplace(r.from, rules.size());
    if (added) rules.push_back(std::move(r));
    else rules[it->second] = std::move(r);
}

const Migrations::Rule* Migrations::find(const Address& a) const {
    const auto it = byFrom_.find(a);
    return it == byFrom_.end() ? nullptr : &rules[it->second];
}

Migrations loadMigrations(const content::PackageSet& set, std::vector<std::string>& problems) {
    Migrations m;
    for (const content::LoadedPackage& p : set.packages) {
        if (!std::ranges::binary_search(p.files, std::string("migrations.json"))) continue;
        const auto j = content::readJSON(*p.source, "migrations.json");
        if (!j) {
            problems.push_back(j.error());
            continue;
        }
        const std::string where = p.source->describe() + "/migrations.json";
        for (const JSON& r : (*j)["migrations"].items()) {
            auto from = addressOf(r["from"], "from");
            if (!from || from->offsetMm) {
                problems.push_back(std::format("{}: {}", where, from ? "from: no offset" : from.error()));
                continue;
            }
            Migrations::Rule rule{*from, std::nullopt, r.num("shift", 0.0), {}};
            if (r.has("to")) {
                auto to = addressOf(r["to"], "to");
                if (!to) {
                    problems.push_back(std::format("{}: {}", where, to.error()));
                    continue;
                }
                rule.to = *to;
            }
            bool ok = true;
            for (const JSON& piece : r["split"].items()) {
                auto to = addressOf(piece["to"], "split to");
                if (!to) problems.push_back(std::format("{}: {}", where, to.error())), ok = false;
                else rule.split.push_back({*to, piece.num("at", 0.0)});
            }
            std::ranges::sort(rule.split, {}, &Migrations::Piece::at);
            if (!rule.to == rule.split.empty()) problems.push_back(std::format("{}: {}: either \"to\" or \"split\"", where, from->str())), ok = false;
            if (ok) m.add(std::move(rule));
        }
    }
    return m;
}

Expected<ResolvedSave> resolveSave(const SaveData& save, const RailSnapshot& world, const Migrations& migrations) {
    ResolvedSave out;
    out.migrated = save.infraHash != world.infraHash;
    std::vector<std::string> problems;
    // a key and an offset through the migrations (a chain of renames, at most a few steps)
    auto mapKey = [&](Address a, double* offset) -> std::optional<Address> {
        for (int step = 0; step < 16; ++step) {
            const Migrations::Rule* r = out.migrated ? migrations.find(a) : nullptr;
            if (!r) return a;
            if (r->to) {
                a = *r->to;
                if (offset) *offset += r->shift;
            } else {
                if (!offset) return std::nullopt;
                const Migrations::Piece* piece = &r->split.front();
                for (const Migrations::Piece& p : r->split)
                    if (p.at <= *offset) piece = &p;
                *offset -= piece->at;
                a = piece->to;
            }
        }
        return std::nullopt;
    };
    for (const SavedTrain& t : save.trains) {
        double off = t.offset;
        const auto key = mapKey(t.edge, &off);
        const auto e = key ? world.findEdge(*key) : std::nullopt;
        if (!e) {
            problems.push_back(std::format("train {}: edge {} is not in this world{}", t.name, t.edge.str(), out.migrated ? " and no migration maps it" : ""));
            continue;
        }
        const double len = world.topology.edge(*e).length;
        if (off < -1e-6 || off > len + 1e-6) {
            problems.push_back(std::format("train {}: offset {:.3f} m is off {} (0–{:.3f} m)", t.name, off, world.edges[e->index()].str(), len));
            continue;
        }
        out.trains.push_back({t.name, {{*e, std::clamp(off, 0.0, len)}, t.dir}});
    }
    for (const auto& [a, st] : save.switches) {
        const auto key = mapKey(a, nullptr);
        const auto sw = key ? world.findSwitch(*key) : std::nullopt;
        if (!sw) problems.push_back(std::format("switch {} is not in this world", a.str()));
        else if (st >= world.topology.switchStates(*sw)) problems.push_back(std::format("switch {}: state {} out of range", a.str(), st));
        else out.switches.emplace_back(*sw, st);
    }
    for (const Address& a : save.routes) {
        const auto key = mapKey(a, nullptr);
        const auto r = key ? world.findRoute(*key) : std::nullopt;
        if (!r) problems.push_back(std::format("route {} is not in this world", a.str()));
        else out.routes.push_back(*r);
    }
    if (!problems.empty()) {
        std::string msg = std::format("save: {} key(s) do not resolve in this world (load refused):", problems.size());
        for (const std::string& p : problems) msg += "\n  " + p;
        return Unexpected(std::move(msg));
    }
    return out;
}

std::vector<std::string> unmigratedKeys(const RailSnapshot& before, const RailSnapshot& after, const Migrations& migrations) {
    std::set<Address> now;
    for (const auto* v : {&after.edges, &after.switches}) now.insert(v->begin(), v->end());
    for (const RouteDef& r : after.routes) now.insert(r.id);
    for (const SignalDef& x : after.signals) now.insert(x.id);
    for (const NamedPort& x : after.ports) now.insert(x.id);
    std::vector<Address> old;
    for (const auto* v : {&before.edges, &before.switches}) old.insert(old.end(), v->begin(), v->end());
    for (const RouteDef& r : before.routes) old.push_back(r.id);
    for (const SignalDef& x : before.signals) old.push_back(x.id);
    for (const NamedPort& x : before.ports) old.push_back(x.id);
    std::vector<std::string> out;
    for (const Address& a : old)
        if (!now.contains(a) && !migrations.find(a)) out.push_back(a.str());
    return out;
}

} // namespace ots::rail
