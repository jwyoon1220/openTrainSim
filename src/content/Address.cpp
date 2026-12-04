#include "content/Address.hpp"

#include <algorithm>
#include <array>
#include <format>

namespace ots::content {

namespace {

constexpr std::size_t kMaxLength = 255, kMaxIdent = 63;
constexpr i64 kMaxOffsetMm = 999'999'999'999; // 999999999.999 m

constexpr std::array kCoreTypes{"network", "line",    "station",      "yard",     "junction", "signal_station", "signal_post", "depot",
                                "terminal", "section", "operator",     "control_area", "scenario", "frame",          "standard",    "package"};
constexpr std::array kDetailTypes{"node", "edge", "port", "switch", "signal", "block", "route", "platform", "stop", "balise", "limit", "track", "sign", "neutral"};

bool lower(char c) { return c >= 'a' && c <= 'z'; }
bool digit(char c) { return c >= '0' && c <= '9'; }

// splits "a.b.c" at dots into exactly N parts (no allocation: addresses are parsed by the million
// when a large cache is read)
template <std::size_t N>
std::optional<std::array<std::string_view, N>> fields(std::string_view s) {
    std::array<std::string_view, N> out;
    std::size_t k = 0;
    for (std::size_t start = 0;; ++k) {
        const std::size_t dot = s.find('.', start);
        if (k == N) return std::nullopt;
        out[k] = s.substr(start, dot == std::string_view::npos ? std::string_view::npos : dot - start);
        if (dot == std::string_view::npos) break;
        start = dot + 1;
    }
    if (k + 1 != N) return std::nullopt;
    return out;
}

Expected<i64> parseOffset(std::string_view s) {
    const std::size_t dot = s.find('.');
    const std::string_view whole = s.substr(0, dot), frac = dot == std::string_view::npos ? std::string_view() : s.substr(dot + 1);
    if (whole.empty() || !std::ranges::all_of(whole, digit) || whole.size() > 9) return Unexpected(std::format("offset '{}': metres, at most 999999999.999", s));
    if (dot != std::string_view::npos && (frac.empty() || frac.size() > 3 || !std::ranges::all_of(frac, digit)))
        return Unexpected(std::format("offset '{}': at most three decimals (millimetres)", s));
    i64 mm = 0;
    for (const char c : whole) mm = mm * 10 + (c - '0');
    mm *= 1000;
    i64 scale = 100;
    for (const char c : frac) mm += (c - '0') * scale, scale /= 10;
    if (mm > kMaxOffsetMm) return Unexpected(std::format("offset '{}' too large", s));
    return mm;
}

} // namespace

bool isCoreType(std::string_view type) { return std::ranges::find(kCoreTypes, type) != kCoreTypes.end(); }
bool isDetailType(std::string_view subtype) { return std::ranges::find(kDetailTypes, subtype) != kDetailTypes.end(); }

bool isIdentifier(std::string_view s, bool digitFirst) {
    if (s.empty() || s.size() > kMaxIdent) return false;
    if (!lower(s[0]) && !(digitFirst && digit(s[0]))) return false;
    return std::ranges::all_of(s, [](char c) { return lower(c) || digit(c) || c == '_'; });
}

std::string Address::str() const {
    std::string s = country + "." + ns + "." + type + "." + name;
    if (detailed()) s += ":" + subtype + "." + subname;
    if (offsetMm) {
        s += std::format("@{}", *offsetMm / 1000);
        if (i64 frac = *offsetMm % 1000; frac != 0) {
            std::string f = std::format("{:03}", frac);
            while (f.back() == '0') f.pop_back();
            s += "." + f;
        }
    }
    return s;
}

Expected<Address> parseAddress(std::string_view text) {
    auto bad = [&](std::string why) { return Unexpected(std::format("address '{}': {}", text, why)); };
    if (text.size() > kMaxLength) return bad("longer than 255 characters");
    Address a;
    std::string_view rest = text;
    if (const std::size_t at = rest.find('@'); at != std::string_view::npos) {
        auto mm = parseOffset(rest.substr(at + 1));
        if (!mm) return bad(mm.error());
        a.offsetMm = *mm;
        rest = rest.substr(0, at);
    }
    std::optional<std::string_view> detail;
    if (const std::size_t colon = rest.find(':'); colon != std::string_view::npos) detail = rest.substr(colon + 1), rest = rest.substr(0, colon);
    const auto f = fields<4>(rest);
    if (!f) return bad("needs four fields <country>.<namespace>.<type>.<name>");
    const std::string_view c = (*f)[0];
    if (c.size() != 2 || !lower(c[0]) || !lower(c[1])) return bad(std::format("country '{}': two lowercase letters (ISO 3166-1, xx, zz)", c));
    for (std::size_t i = 1; i < 4; ++i)
        if (!isIdentifier((*f)[i])) return bad(std::format("'{}': lowercase letters, digits and _, starting with a letter, at most 63", (*f)[i]));
    a.country = c, a.ns = (*f)[1], a.type = (*f)[2], a.name = (*f)[3];
    if (detail) {
        const auto d = fields<2>(*detail);
        if (!d) return bad("the detail needs two fields <subtype>.<subname>");
        if (!isDetailType((*d)[0])) return bad(std::format("unknown detail subtype '{}'", (*d)[0]));
        if (!isIdentifier((*d)[1], true)) return bad(std::format("subname '{}': lowercase letters, digits and _, at most 63", (*d)[1]));
        a.subtype = (*d)[0], a.subname = (*d)[1];
    }
    if (a.offsetMm && a.subtype != "edge") return bad("a position (@) is on an edge (…:edge.<name>@<m>)");
    return a;
}

bool Selector::matches(const Address& a) const {
    auto ok = [](const std::optional<std::string>& want, const std::string& have) { return !want || *want == have; };
    if (!ok(country, a.country) || !ok(ns, a.ns) || !ok(type, a.type) || !ok(name, a.name)) return false;
    if (detailed != a.detailed()) return false;
    return !detailed || (ok(subtype, a.subtype) && ok(subname, a.subname));
}

Expected<Selector> parseSelector(std::string_view text) {
    auto bad = [&](std::string why) { return Unexpected(std::format("selector '{}': {}", text, why)); };
    if (text.find('@') != std::string_view::npos) return bad("no positions in a selector");
    Selector s;
    std::string_view head = text, detail;
    if (const std::size_t colon = text.find(':'); colon != std::string_view::npos) head = text.substr(0, colon), detail = text.substr(colon + 1), s.detailed = true;
    auto field = [&](std::string_view v, bool digitFirst, std::optional<std::string>& out) -> bool {
        if (v == "*") return true;
        if (!isIdentifier(v, digitFirst)) return false;
        out = std::string(v);
        return true;
    };
    const auto f = fields<4>(head);
    if (!f) return bad("needs four fields, each a name or *");
    if ((*f)[0] != "*") {
        if ((*f)[0].size() != 2 || !lower((*f)[0][0]) || !lower((*f)[0][1])) return bad("country: two lowercase letters or *");
        s.country = std::string((*f)[0]);
    }
    if (!field((*f)[1], false, s.ns) || !field((*f)[2], false, s.type) || !field((*f)[3], false, s.name)) return bad("fields: lowercase identifiers or *");
    if (s.detailed) {
        const auto d = fields<2>(detail);
        if (!d || !field((*d)[0], false, s.subtype) || !field((*d)[1], true, s.subname)) return bad("detail: <subtype>.<subname>, each a name or *");
        if (s.subtype && !isDetailType(*s.subtype)) return bad(std::format("unknown detail subtype '{}'", *s.subtype));
    }
    return s;
}

void AddressTable::add(Address a, u32 value) {
    a.offsetMm.reset();
    entries_.emplace_back(std::move(a), value);
}

Expected<void> AddressTable::seal() {
    std::ranges::stable_sort(entries_, {}, &std::pair<Address, u32>::first);
    std::string dup;
    std::size_t count = 0;
    for (std::size_t i = 1; i < entries_.size(); ++i)
        if (entries_[i].first == entries_[i - 1].first && ++count <= 10) dup += "\n  " + entries_[i].first.str();
    if (count) return Unexpected(std::format("{} address(es) defined twice:{}", count, dup));
    return {};
}

std::optional<u32> AddressTable::find(const Address& key) const {
    Address a = key;
    a.offsetMm.reset();
    const auto it = std::ranges::lower_bound(entries_, a, {}, &std::pair<Address, u32>::first);
    if (it == entries_.end() || it->first != a) return std::nullopt;
    return it->second;
}

std::vector<u32> AddressTable::select(const Selector& s) const {
    // narrow by the leading fixed fields (country, then namespace, type, name: the sort order)
    auto first = entries_.begin(), last = entries_.end();
    auto narrow = [&](const std::optional<std::string>& want, auto field) {
        if (!want) return false;
        first = std::lower_bound(first, last, *want, [&](const auto& e, const std::string& w) { return field(e.first) < w; });
        last = std::upper_bound(first, last, *want, [&](const std::string& w, const auto& e) { return w < field(e.first); });
        return true;
    };
    narrow(s.country, [](const Address& a) -> const std::string& { return a.country; }) &&
        narrow(s.ns, [](const Address& a) -> const std::string& { return a.ns; }) &&
        narrow(s.type, [](const Address& a) -> const std::string& { return a.type; }) &&
        narrow(s.name, [](const Address& a) -> const std::string& { return a.name; });
    std::vector<u32> out;
    for (auto it = first; it != last; ++it)
        if (s.matches(it->first)) out.push_back(it->second);
    return out;
}

} // namespace ots::content
