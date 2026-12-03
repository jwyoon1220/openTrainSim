#include "content/Package.hpp"

#include <algorithm>
#include <charconv>
#include <format>
#include <set>

namespace ots::content {

namespace {

constexpr std::array kPackageTypes{"world", "macro", "infrastructure", "signaling", "terrain", "scenery", "localization", "rolling_stock", "scenario"};

bool isLocale(std::string_view s) { // ko_kr, en_us: language _ region, lowercase
    return s.size() == 5 && s[2] == '_' && std::ranges::all_of(s.substr(0, 2), [](char c) { return c >= 'a' && c <= 'z'; }) &&
           std::ranges::all_of(s.substr(3), [](char c) { return c >= 'a' && c <= 'z'; });
}

} // namespace

Expected<Version> parseVersion(std::string_view text) {
    Version v{};
    std::size_t at = 0;
    for (int i = 0; i < 3; ++i) {
        const char* b = text.data() + at;
        const char* e = text.data() + text.size();
        const auto [p, ec] = std::from_chars(b, e, v[std::size_t(i)]);
        if (ec != std::errc() || p == b || v[std::size_t(i)] < 0 || (p - b > 1 && *b == '0')) return Unexpected(std::format("version '{}': major.minor.patch", text));
        at = std::size_t(p - text.data());
        if (i < 2) {
            if (at >= text.size() || text[at] != '.') return Unexpected(std::format("version '{}': major.minor.patch", text));
            ++at;
        }
    }
    if (at != text.size()) return Unexpected(std::format("version '{}': major.minor.patch", text));
    return v;
}

bool VersionRange::contains(const Version& v) const {
    return std::ranges::all_of(terms, [&](const auto& t) {
        switch (t.first) {
        case Op::Eq: return v == t.second;
        case Op::Ge: return v >= t.second;
        case Op::Lt: return v < t.second;
        }
        return false;
    });
}

Expected<VersionRange> parseVersionRange(std::string_view text) {
    VersionRange r;
    std::size_t at = 0;
    while (at < text.size()) {
        if (text[at] == ' ') {
            ++at;
            continue;
        }
        const std::size_t end = std::min(text.find(' ', at), text.size());
        std::string_view term = text.substr(at, end - at);
        at = end;
        VersionRange::Op op;
        if (term.starts_with(">=")) op = VersionRange::Op::Ge, term.remove_prefix(2);
        else if (term.starts_with('<')) op = VersionRange::Op::Lt, term.remove_prefix(1);
        else if (term.starts_with('=')) op = VersionRange::Op::Eq, term.remove_prefix(1);
        else return Unexpected(std::format("version range '{}': terms are =x.y.z, >=x.y.z, <x.y.z", text));
        auto v = parseVersion(term);
        if (!v) return Unexpected(v.error());
        r.terms.emplace_back(op, *v);
    }
    if (r.terms.empty()) return Unexpected(std::format("version range '{}' is empty", text));
    return r;
}

Expected<Manifest> parseManifest(const JSON& j) {
    if (!j.isObject()) return Unexpected(std::string("manifest: not an object"));
    if (j.str("format") != "ots-package") return Unexpected(std::string("manifest: \"format\" must be \"ots-package\""));
    if (j.num("formatVersion", 0.0) != 1.0) return Unexpected(std::format("manifest: formatVersion {} (this build reads 1)", j.num("formatVersion", 0.0)));
    Manifest m;
    auto id = parseAddress(j.str("id"));
    if (!id) return Unexpected("manifest: id: " + id.error());
    if (id->type != "package" || id->detailed()) return Unexpected(std::format("manifest: id '{}' is not a package address (<country>.<namespace>.package.<name>)", id->str()));
    m.id = *id;
    const std::string where = "manifest " + m.id.str() + ": ";
    auto ver = parseVersion(j.str("version"));
    if (!ver) return Unexpected(where + ver.error());
    m.version = *ver;
    m.type = j.str("type");
    if (std::ranges::find(kPackageTypes, m.type) == kPackageTypes.end()) return Unexpected(std::format("{}unknown type '{}'", where, m.type));
    m.defaultLocale = j.str("defaultLocale");
    if (!m.defaultLocale.empty() && !isLocale(m.defaultLocale)) return Unexpected(std::format("{}defaultLocale '{}': like ko_kr", where, m.defaultLocale));
    auto primary = [&](const JSON& v, std::string_view what) -> Expected<Address> {
        auto a = parseAddress(v.string());
        if (!a) return Unexpected(std::format("{}{}: {}", where, what, a.error()));
        if (a->detailed() || a->offsetMm) return Unexpected(std::format("{}{} '{}': a resource, not a detailed object", where, what, a->str()));
        return a;
    };
    for (const JSON& p : j["provides"].items()) {
        auto a = primary(p, "provides");
        if (!a) return Unexpected(a.error());
        m.provides.push_back(*a);
    }
    for (const auto& [key, list] : {std::pair{"extends", &m.extends}, std::pair{"implements", &m.implements}}) {
        for (const JSON& e : j[key].items()) {
            auto a = primary(e["resource"], key);
            if (!a) return Unexpected(a.error());
            Manifest::Components c{*a, {}};
            for (const JSON& x : e["components"].items())
                if (!isIdentifier(x.string())) return Unexpected(std::format("{}{}: component '{}'", where, key, x.string()));
                else c.components.push_back(x.string());
            if (c.components.empty()) return Unexpected(std::format("{}{} '{}': no components", where, key, a->str()));
            list->push_back(std::move(c));
        }
    }
    for (const JSON& r : j["requires"].items()) {
        auto a = parseAddress(r.str("id"));
        if (!a || a->type != "package" || a->detailed()) return Unexpected(std::format("{}requires '{}': not a package address", where, r.str("id")));
        auto range = r.has("version") ? parseVersionRange(r.str("version")) : Expected<VersionRange>(VersionRange{{{VersionRange::Op::Ge, Version{0, 0, 0}}}});
        if (!range) return Unexpected(where + range.error());
        m.requires_.push_back({*a, *range});
    }
    for (const auto& [k, v] : j["schema"].members()) {
        if (!isIdentifier(k) || !v.isNumber() || v.number() < 1 || v.number() != double(int(v.number())))
            return Unexpected(std::format("{}schema '{}': a component name and a version number", where, k));
        m.schema[k] = int(v.number());
    }
    return m;
}

Resolution resolvePackages(const std::vector<Manifest>& ms) {
    Resolution out;
    const std::size_t n = ms.size();
    std::vector<bool> bad(n, false);
    // one package per id, one provider per resource
    std::map<Address, std::vector<std::size_t>> byId, byResource;
    for (std::size_t i = 0; i < n; ++i) {
        byId[ms[i].id].push_back(i);
        for (const Address& r : ms[i].provides) byResource[r].push_back(i);
    }
    for (const auto& [id, list] : byId)
        if (list.size() > 1) {
            out.problems.push_back(std::format("package {} is there {} times: none of them loaded", id.str(), list.size()));
            for (const std::size_t i : list) bad[i] = true;
        }
    for (const auto& [res, list] : byResource)
        if (list.size() > 1) {
            std::string who;
            for (const std::size_t i : list) who += " " + ms[i].id.str(), bad[i] = true;
            out.problems.push_back(std::format("{} is provided by more than one package:{} (none loaded; another package may only extend or implement it)", res.str(), who));
        }
    // requirements: present (once) and in range
    std::vector<std::vector<std::size_t>> needs(n);
    for (std::size_t i = 0; i < n; ++i)
        for (const Manifest::Requirement& r : ms[i].requires_) {
            const auto it = byId.find(r.id);
            if (it == byId.end()) {
                out.problems.push_back(std::format("{} requires {}, which is missing", ms[i].id.str(), r.id.str()));
                bad[i] = true;
                continue;
            }
            const std::size_t j = it->second.front();
            if (!r.range.contains(ms[j].version)) {
                out.problems.push_back(std::format("{} requires {} in another version than {}.{}.{}", ms[i].id.str(), r.id.str(), ms[j].version[0], ms[j].version[1], ms[j].version[2]));
                bad[i] = true;
            }
            needs[i].push_back(j);
        }
    // whoever depends on a package left out is left out too
    for (bool changed = true; changed;) {
        changed = false;
        for (std::size_t i = 0; i < n; ++i)
            if (!bad[i])
                for (const std::size_t j : needs[i])
                    if (bad[j]) {
                        out.problems.push_back(std::format("{} left out: it requires {}, which is left out", ms[i].id.str(), ms[j].id.str()));
                        bad[i] = changed = true;
                        break;
                    }
    }
    // Kahn's algorithm, the ready package with the smallest address first
    std::vector<std::size_t> waiting(n, 0);
    std::vector<std::vector<std::size_t>> dependents(n);
    for (std::size_t i = 0; i < n; ++i)
        if (!bad[i])
            for (const std::size_t j : needs[i]) ++waiting[i], dependents[j].push_back(i);
    std::set<std::pair<Address, std::size_t>> ready;
    for (std::size_t i = 0; i < n; ++i)
        if (!bad[i] && waiting[i] == 0) ready.insert({ms[i].id, i});
    while (!ready.empty()) {
        const std::size_t i = ready.begin()->second;
        ready.erase(ready.begin());
        out.order.push_back(i);
        for (const std::size_t d : dependents[i])
            if (--waiting[d] == 0) ready.insert({ms[d].id, d});
    }
    std::string cycle;
    for (std::size_t i = 0; i < n; ++i)
        if (!bad[i] && waiting[i] > 0) cycle += " " + ms[i].id.str();
    if (!cycle.empty()) out.problems.push_back("left out: these packages require each other in a cycle (or depend on one):" + cycle);
    return out;
}

} // namespace ots::content
