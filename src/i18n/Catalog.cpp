#include "i18n/Catalog.hpp"

#include <algorithm>
#include <array>
#include <format>

namespace ots::i18n {

namespace {
bool lowerAlpha(std::string_view s) { return std::ranges::all_of(s, [](char c) { return c >= 'a' && c <= 'z'; }); }
} // namespace

bool isLocale(std::string_view s) { return s.size() == 5 && s[2] == '_' && lowerAlpha(s.substr(0, 2)) && lowerAlpha(s.substr(3)); }

void Catalog::add(std::string_view locale, const JSON& file, const std::string& where, std::vector<std::string>& problems) {
    if (!isLocale(locale)) {
        problems.push_back(std::format("{}: '{}' is not a locale (like ko_kr)", where, locale));
        return;
    }
    if (!file.isObject()) {
        problems.push_back(std::format("{}: a language file is one object of key → text", where));
        return;
    }
    auto& table = strings_[std::string(locale)];
    for (const auto& [key, value] : file.members()) {
        const std::size_t hash = key.find('#');
        const auto address = content::parseAddress(std::string_view(key).substr(0, hash));
        if (!address || address->offsetMm || address->str() != key.substr(0, hash)) {
            problems.push_back(std::format("{}: key '{}' is not a canonical resource address", where, key));
            continue;
        }
        if (hash != std::string::npos && !content::isIdentifier(std::string_view(key).substr(hash + 1))) {
            problems.push_back(std::format("{}: key '{}': the variant after # is a lowercase identifier", where, key));
            continue;
        }
        if (!value.isString()) {
            problems.push_back(std::format("{}: '{}' is not a string", where, key));
            continue;
        }
        table.insert_or_assign(key, value.string());
    }
}

void Catalog::addDefaultLocale(std::string_view locale) {
    if (isLocale(locale) && std::ranges::find(defaults_, locale) == defaults_.end()) defaults_.emplace_back(locale);
}

std::optional<std::string> Catalog::find(std::string_view key) const { return find(std::span(&key, 1)); }

std::optional<std::string> Catalog::find(std::span<const std::string_view> keys) const {
    // every key in one locale before the next locale
    auto in = [&](std::string_view locale) -> std::optional<std::string> {
        const auto t = strings_.find(locale);
        if (t == strings_.end()) return std::nullopt;
        for (const std::string_view key : keys)
            if (const auto it = t->second.find(key); it != t->second.end()) return it->second;
        return std::nullopt;
    };
    if (auto s = in(selected_)) return s;
    // the same language, other regions (in locale order)
    for (const auto& [locale, table] : strings_)
        if (locale != selected_ && locale.substr(0, 2) == std::string_view(selected_).substr(0, 2))
            if (auto s = in(locale)) return s;
    for (const std::string& d : defaults_)
        if (auto s = in(d)) return s;
    return in("en_us");
}

std::string Catalog::name(const content::Address& a, std::string_view variant) const {
    content::Address key = a;
    key.offsetMm.reset();
    const std::string base = key.str();
    const std::string withVariant = variant.empty() ? std::string() : base + "#" + std::string(variant);
    const std::array<std::string_view, 2> keys{withVariant, base};
    if (auto s = find(variant.empty() ? std::span(keys).subspan(1) : std::span(keys))) return *s;
    return a.detailed() ? a.subname : a.name;
}

std::vector<std::string> Catalog::locales() const {
    std::vector<std::string> out;
    for (const auto& [locale, table] : strings_) out.push_back(locale);
    return out;
}

void loadCatalog(const content::PackageSet& set, Catalog& catalog, std::vector<std::string>& problems) {
    for (const content::LoadedPackage& p : set.packages) {
        catalog.addDefaultLocale(p.manifest.defaultLocale);
        for (const std::string& file : p.files) {
            if (!file.starts_with("lang/") || !file.ends_with(".json") || file.size() != 15) continue;
            const auto j = content::readJSON(*p.source, file);
            if (!j) problems.push_back(j.error());
            else catalog.add(std::string_view(file).substr(5, 5), *j, p.source->describe() + "/" + file, problems);
        }
    }
}

} // namespace ots::i18n
