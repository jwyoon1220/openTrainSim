#include "content/Macro.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <map>
#include <set>

namespace ots::content {

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr std::array kExistence{"existing", "under_construction", "planned", "closed", "demolished", "fictional"};
constexpr std::array kVerification{"unverified", "community_checked", "surveyed"};
constexpr std::array kKinds{"main", "branch", "connector"};

// "kr.national.station.guro" as a primary resource address, optionally of one type
std::optional<Address> resource(const JSON& v, std::string_view what, const std::string& where, Report& r, std::string_view type = {}) {
    auto a = parseAddress(v.string());
    if (!a) {
        r.errors.push_back(std::format("{}: {}: {}", where, what, a.error()));
        return std::nullopt;
    }
    if (a->detailed() || a->offsetMm) {
        r.errors.push_back(std::format("{}: {} '{}': a resource, not a detailed object", where, what, a->str()));
        return std::nullopt;
    }
    if (!type.empty() && a->type != type) {
        r.errors.push_back(std::format("{}: {} '{}': must be a {}", where, what, a->str(), type));
        return std::nullopt;
    }
    return *a;
}

std::string uuidOf(const JSON& item, const std::string& id, const std::string& where, Report& r) {
    const std::string u = item.str("uuid");
    if (u.empty()) r.errors.push_back(std::format("{}: {}: no uuid (the authoring tool writes one when the resource is made)", where, id));
    else if (!isUuid(u)) r.errors.push_back(std::format("{}: {}: uuid '{}' is not 8-4-4-4-12 lowercase hex", where, id, u));
    return u;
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

} // namespace

bool isUuid(std::string_view s) {
    if (s.size() != 36) return false;
    for (std::size_t i = 0; i < 36; ++i) {
        const bool dash = i == 8 || i == 13 || i == 18 || i == 23;
        if (dash != (s[i] == '-')) return false;
        if (!dash && !((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f'))) return false;
    }
    return true;
}

std::vector<Address> RailwayLine::connects() const {
    std::vector<Address> out;
    for (const Connection& c : connections)
        if (std::ranges::find(out, c.line) == out.end()) out.push_back(c.line);
    return out;
}

void readMacro(const JSON& j, const std::string& where, MacroNetwork& net, Report& r) {
    for (const JSON& f : j["facilities"].items()) {
        const auto id = resource(f["id"], "facility id", where, r);
        if (!id) continue;
        if (id->type == "line" || id->type == "section" || id->type == "package" || !isCoreType(id->type))
            r.warnings.push_back(std::format("{}: {}: '{}' is not a facility type the engine knows (a generic facility)", where, id->str(), id->type));
        Facility x;
        x.id = *id;
        x.uuid = uuidOf(f, id->str(), where, r);
        const JSON& lla = f["position"]["lla"];
        if (lla.size() < 2 || !lla[0].isNumber() || !lla[1].isNumber()) {
            r.errors.push_back(std::format("{}: {}: position.lla [latitude°, longitude°, height m] missing", where, id->str()));
            continue;
        }
        x.lat = lla[0].number(), x.lon = lla[1].number(), x.height = lla[2].number(0.0);
        if (const std::string frame = f["position"].str("frame"); !frame.empty() && !frame.ends_with("wgs84"))
            r.errors.push_back(std::format("{}: {}: frame '{}': facility positions are WGS84 (latitude, longitude, ellipsoidal height)", where, id->str(), frame));
        x.accuracyM = f.num("accuracyM", 0.0);
        x.existence = f.str("existence", "existing");
        if (std::ranges::find(kExistence, x.existence) == kExistence.end()) r.errors.push_back(std::format("{}: {}: existence '{}'", where, id->str(), x.existence));
        x.verification = f.str("verification", "unverified");
        if (std::ranges::find(kVerification, x.verification) == kVerification.end())
            r.errors.push_back(std::format("{}: {}: verification '{}' (unverified, community_checked or surveyed)", where, id->str(), x.verification));
        net.facilities.push_back(std::move(x));
    }
    for (const JSON& l : j["links"].items()) {
        const auto id = resource(l["id"], "link id", where, r, "section");
        const auto a = resource(l["a"], "link end a", where, r), b = resource(l["b"], "link end b", where, r);
        if (!id || !a || !b) continue;
        MacroLink x{*id, uuidOf(l, id->str(), where, r), *a, *b, std::nullopt, std::nullopt};
        if (l.has("lengthM")) {
            if (!l["lengthM"].isNumber() || l.num("lengthM", 0.0) <= 0.0) r.errors.push_back(std::format("{}: {}: lengthM must be a positive number", where, id->str()));
            else x.lengthM = l.num("lengthM", 0.0);
        }
        if (l.has("detail"))
            if (const auto d = resource(l["detail"], "link detail", where, r)) x.detail = *d;
        x.verification = l.str("verification", "unverified");
        if (std::ranges::find(kVerification, x.verification) == kVerification.end())
            r.errors.push_back(std::format("{}: {}: verification '{}' (unverified, community_checked or surveyed)", where, id->str(), x.verification));
        net.links.push_back(std::move(x));
    }
}

void readLines(const JSON& j, const std::string& where, MacroNetwork& net, Report& r) {
    for (const JSON& l : j["lines"].items()) {
        const auto id = resource(l["id"], "line id", where, r, "line");
        if (!id) continue;
        RailwayLine x;
        x.id = *id;
        x.uuid = uuidOf(l, id->str(), where, r);
        x.kind = l.str("kind");
        if (std::ranges::find(kKinds, x.kind) == kKinds.end()) r.errors.push_back(std::format("{}: {}: kind '{}' (main, branch or connector)", where, id->str(), x.kind));
        if (l.has("parent"))
            if (const auto p = resource(l["parent"], "parent", where, r, "line")) x.parent = *p;
        for (const JSON& f : l["facilities"].items())
            if (const auto a = resource(f, "facility", where, r)) x.facilities.push_back(*a);
        for (const JSON& c : l["connections"].items()) {
            const auto line = resource(c["line"], "connection line", where, r, "line"), fac = resource(c["facility"], "connection facility", where, r);
            if (!line || !fac) continue;
            RailwayLine::Connection k{*line, *fac, std::nullopt};
            if (c.has("port")) {
                const auto p = parseAddress(c.str("port"));
                if (!p || p->subtype != "port") r.errors.push_back(std::format("{}: {}: connection port '{}' is not a port address (…:port.<name>)", where, id->str(), c.str("port")));
                else k.port = *p;
            }
            x.connections.push_back(std::move(k));
        }
        for (const JSON& t : l["traversal"].items()) {
            const auto e = parseAddress(t.string());
            if (!e || e->subtype != "edge" || e->offsetMm) r.errors.push_back(std::format("{}: {}: traversal '{}' is not an edge address", where, id->str(), t.string()));
            else x.traversal.push_back(*e);
        }
        for (const JSON& s : l["service"].items()) x.service.push_back(s.string());
        for (const JSON& ref : l["references"].items()) {
            RailwayLine::Reference k{ref.str("id"), ref.str("unit", "km"), std::nullopt};
            if (!isIdentifier(k.id)) r.errors.push_back(std::format("{}: {}: reference id '{}' is not an identifier", where, id->str(), k.id));
            else if (std::ranges::any_of(x.references, [&](const RailwayLine::Reference& o) { return o.id == k.id; }))
                r.errors.push_back(std::format("{}: {}: reference '{}' twice", where, id->str(), k.id));
            if (k.unit != "m" && k.unit != "km") r.errors.push_back(std::format("{}: {}: reference '{}': unit '{}' (m or km)", where, id->str(), k.id, k.unit));
            if (ref.has("origin"))
                if (const auto o = resource(ref["origin"], "reference origin", where, r)) k.origin = *o;
            x.references.push_back(std::move(k));
        }
        net.lines.push_back(std::move(x));
    }
}

double geodesicDistance(double lat1, double lon1, double lat2, double lon2) {
    // Vincenty (1975), inverse problem on WGS84
    constexpr double a = 6378137.0, f = 1.0 / 298.257223563, b = a * (1.0 - f);
    const double L = (lon2 - lon1) * kPi / 180.0;
    const double U1 = std::atan((1.0 - f) * std::tan(lat1 * kPi / 180.0)), U2 = std::atan((1.0 - f) * std::tan(lat2 * kPi / 180.0));
    const double sinU1 = std::sin(U1), cosU1 = std::cos(U1), sinU2 = std::sin(U2), cosU2 = std::cos(U2);
    double lambda = L, sinSigma = 0.0, cosSigma = 1.0, sigma = 0.0, cos2Alpha = 1.0, cos2SigmaM = 0.0;
    for (int it = 0; it < 200; ++it) {
        const double sinL = std::sin(lambda), cosL = std::cos(lambda);
        sinSigma = std::sqrt((cosU2 * sinL) * (cosU2 * sinL) + (cosU1 * sinU2 - sinU1 * cosU2 * cosL) * (cosU1 * sinU2 - sinU1 * cosU2 * cosL));
        if (sinSigma == 0.0) return 0.0; // the same point
        cosSigma = sinU1 * sinU2 + cosU1 * cosU2 * cosL;
        sigma = std::atan2(sinSigma, cosSigma);
        const double sinAlpha = cosU1 * cosU2 * sinL / sinSigma;
        cos2Alpha = 1.0 - sinAlpha * sinAlpha;
        cos2SigmaM = cos2Alpha != 0.0 ? cosSigma - 2.0 * sinU1 * sinU2 / cos2Alpha : 0.0;
        const double C = f / 16.0 * cos2Alpha * (4.0 + f * (4.0 - 3.0 * cos2Alpha));
        const double prev = lambda;
        lambda = L + (1.0 - C) * f * sinAlpha * (sigma + C * sinSigma * (cos2SigmaM + C * cosSigma * (-1.0 + 2.0 * cos2SigmaM * cos2SigmaM)));
        if (std::abs(lambda - prev) < 1e-12) break;
    }
    const double u2 = cos2Alpha * (a * a - b * b) / (b * b);
    const double A = 1.0 + u2 / 16384.0 * (4096.0 + u2 * (-768.0 + u2 * (320.0 - 175.0 * u2)));
    const double B = u2 / 1024.0 * (256.0 + u2 * (-128.0 + u2 * (74.0 - 47.0 * u2)));
    const double dSigma = B * sinSigma *
                          (cos2SigmaM + B / 4.0 * (cosSigma * (-1.0 + 2.0 * cos2SigmaM * cos2SigmaM) -
                                                   B / 6.0 * cos2SigmaM * (-3.0 + 4.0 * sinSigma * sinSigma) * (-3.0 + 4.0 * cos2SigmaM * cos2SigmaM)));
    return b * A * (sigma - dSigma);
}

void validate(const MacroNetwork& net, Report& r) {
    // every resource defined once (facilities, links and lines share one address space)
    AddressTable all;
    for (u32 i = 0; i < net.facilities.size(); ++i) all.add(net.facilities[i].id, i);
    for (u32 i = 0; i < net.links.size(); ++i) all.add(net.links[i].id, u32(net.facilities.size() + i));
    for (u32 i = 0; i < net.lines.size(); ++i) all.add(net.lines[i].id, u32(net.facilities.size() + net.links.size() + i));
    if (const auto s = all.seal(); !s) r.errors.push_back(s.error());
    std::map<std::string, std::string> uuids;
    auto uuidOnce = [&](const std::string& u, const Address& id) {
        if (u.empty()) return;
        if (const auto [it, fresh] = uuids.emplace(u, id.str()); !fresh && it->second != id.str())
            r.errors.push_back(std::format("uuid {} is given to both {} and {}", u, it->second, id.str()));
    };
    std::map<Address, const Facility*> facility;
    for (const Facility& f : net.facilities) {
        facility.emplace(f.id, &f);
        uuidOnce(f.uuid, f.id);
        if (!(f.lat >= -90.0 && f.lat <= 90.0) || !(f.lon >= -180.0 && f.lon <= 180.0))
            r.errors.push_back(std::format("{}: latitude {} / longitude {} out of range", f.id.str(), f.lat, f.lon));
    }
    std::set<Address> linked;
    for (const MacroLink& l : net.links) {
        uuidOnce(l.uuid, l.id);
        const auto a = facility.find(l.a), b = facility.find(l.b);
        if (a == facility.end()) r.errors.push_back(std::format("{}: end {} is not a facility", l.id.str(), l.a.str()));
        if (b == facility.end()) r.errors.push_back(std::format("{}: end {} is not a facility", l.id.str(), l.b.str()));
        if (l.a == l.b) r.errors.push_back(std::format("{}: both ends are {}", l.id.str(), l.a.str()));
        if (a == facility.end() || b == facility.end() || l.a == l.b) continue;
        linked.insert(l.a), linked.insert(l.b);
        if (!l.lengthM) continue;
        const double d = geodesicDistance(a->second->lat, a->second->lon, b->second->lat, b->second->lon);
        const double tol = 1.0 + a->second->accuracyM + b->second->accuracyM;
        if (*l.lengthM < d - tol)
            r.errors.push_back(std::format("{}: lengthM {:.0f} m is shorter than the distance between its ends ({:.0f} m)", l.id.str(), *l.lengthM, d));
        else if (*l.lengthM > 3.0 * d + tol)
            r.warnings.push_back(std::format("{}: lengthM {:.0f} m is more than three times the distance between its ends ({:.0f} m)", l.id.str(), *l.lengthM, d));
    }
    for (const Facility& f : net.facilities)
        if (!linked.contains(f.id)) r.warnings.push_back(std::format("{}: no link to any other facility", f.id.str()));
    std::map<Address, const RailwayLine*> line;
    for (const RailwayLine& l : net.lines) line.emplace(l.id, &l);
    std::set<std::pair<Address, Address>> linkPairs; // both orders
    for (const MacroLink& m : net.links) linkPairs.emplace(m.a, m.b), linkPairs.emplace(m.b, m.a);
    for (const RailwayLine& l : net.lines) {
        uuidOnce(l.uuid, l.id);
        const std::string id = l.id.str();
        if (l.parent && l.kind != "branch") r.errors.push_back(std::format("{}: only a branch line has a parent", id));
        if (l.kind == "branch" && !l.parent) r.warnings.push_back(std::format("{}: a branch line without a parent", id));
        if (l.parent && !line.contains(*l.parent)) r.errors.push_back(std::format("{}: parent {} is not a line", id, l.parent->str()));
        if (l.parent && *l.parent == l.id) r.errors.push_back(std::format("{}: its own parent", id));
        if (l.kind == "connector" && l.connects().size() < 2) r.errors.push_back(std::format("{}: a connecting line connects at least two lines", id));
        for (const Address& f : l.facilities)
            if (!facility.contains(f)) r.errors.push_back(std::format("{}: facility {} is not defined", id, f.str()));
        for (const RailwayLine::Connection& c : l.connections) {
            if (!line.contains(c.line)) r.errors.push_back(std::format("{}: connects to {}, which is not a line", id, c.line.str()));
            if (c.line == l.id) r.errors.push_back(std::format("{}: connects to itself", id));
            if (std::ranges::find(l.facilities, c.facility) == l.facilities.end())
                r.errors.push_back(std::format("{}: connection facility {} is not one of its facilities", id, c.facility.str()));
            if (const auto other = line.find(c.line); other != line.end() && std::ranges::find(other->second->facilities, c.facility) == other->second->facilities.end())
                r.warnings.push_back(std::format("{}: {} does not list {} among its facilities", id, c.line.str(), c.facility.str()));
            if (c.port && c.port->primary() != c.facility) r.errors.push_back(std::format("{}: port {} is not a port of {}", id, c.port->str(), c.facility.str()));
        }
        // consecutive member facilities should have a link between them (a hint, not topology)
        for (std::size_t k = 0; k + 1 < l.facilities.size(); ++k) {
            const Address &x = l.facilities[k], &y = l.facilities[k + 1];
            if (!linkPairs.contains({x, y})) r.warnings.push_back(std::format("{}: no link between consecutive facilities {} and {}", id, x.str(), y.str()));
        }
        if (!l.traversal.empty()) r.warnings.push_back(std::format("{}: traversal not checked (needs the detailed track)", id));
    }
}

std::string toGeoJSON(const MacroNetwork& net, const std::function<std::string(const Address&)>& name) {
    std::map<Address, const Facility*> facility;
    for (const Facility& f : net.facilities) facility.emplace(f.id, &f);
    std::string out = "{\"type\":\"FeatureCollection\",\"features\":[";
    bool first = true;
    auto feature = [&](const std::string& geometry, const std::string& props) {
        out += std::format("{}{{\"type\":\"Feature\",\"geometry\":{},\"properties\":{{{}}}}}", first ? "" : ",\n", geometry, props);
        first = false;
    };
    auto named = [&](const Address& a) { return name ? std::format(",\"name\":\"{}\"", escape(name(a))) : std::string(); };
    for (const Facility& f : net.facilities)
        feature(std::format("{{\"type\":\"Point\",\"coordinates\":[{:.7f},{:.7f}]}}", f.lon, f.lat),
                std::format("\"id\":\"{}\",\"kind\":\"facility\",\"type\":\"{}\",\"existence\":\"{}\"{}", escape(f.id.str()), escape(f.id.type), escape(f.existence),
                            named(f.id)));
    // the lines that run each pair of consecutive facilities (in line order)
    std::map<std::pair<Address, Address>, std::vector<std::size_t>> linesOf;
    for (std::size_t i = 0; i < net.lines.size(); ++i) {
        const auto& m = net.lines[i].facilities;
        for (std::size_t k = 0; k + 1 < m.size(); ++k) {
            auto& v = linesOf[std::minmax(m[k], m[k + 1])];
            if (v.empty() || v.back() != i) v.push_back(i);
        }
    }
    for (const MacroLink& l : net.links) {
        const auto a = facility.find(l.a), b = facility.find(l.b);
        if (a == facility.end() || b == facility.end()) continue;
        std::string lines;
        if (const auto it = linesOf.find(std::minmax(l.a, l.b)); it != linesOf.end())
            for (const std::size_t i : it->second) lines += std::format("{}\"{}\"", lines.empty() ? "" : ",", escape(net.lines[i].id.str()));
        feature(std::format("{{\"type\":\"LineString\",\"coordinates\":[[{:.7f},{:.7f}],[{:.7f},{:.7f}]]}}", a->second->lon, a->second->lat, b->second->lon, b->second->lat),
                std::format("\"id\":\"{}\",\"kind\":\"link\",\"a\":\"{}\",\"b\":\"{}\",\"lines\":[{}]{}{}", escape(l.id.str()), escape(l.a.str()), escape(l.b.str()), lines,
                            l.lengthM ? std::format(",\"lengthM\":{:.1f}", *l.lengthM) : std::string(), named(l.id)));
    }
    return out + "]}\n";
}

} // namespace ots::content
