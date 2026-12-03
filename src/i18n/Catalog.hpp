#pragma once
// Display names (docs/railway-world-architecture-spec.md §11): Minecraft-style language files,
// lang/<locale>.json in a package, each a flat object from a key to a string. The key is a
// canonical resource address (no position), optionally with a variant: "#official", "#short",
// "#desc", "#hist_<id>" …
//
//   { "kr.national.station.guro": "구로", "kr.national.station.guro#official": "구로역" }
//
// Presentation only: changing the language touches no track data, identity or simulation state.
// Lookup order: the selected locale, the same language's other regions, the packages' default
// locales (in load order), en_us, and last the address's own name field.
#include "content/Address.hpp"
#include "content/PackageSet.hpp"
#include "util/JSON.hpp"

#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace ots::i18n {

// "ko_kr", "en_us": a two-letter language, '_', a two-letter region, lowercase.
[[nodiscard]] bool isLocale(std::string_view s);

class Catalog {
public:
    // Adds a package's language file for `locale` (packages added later replace earlier ones'
    // strings for the same key). Bad keys or values are reported and skipped.
    void add(std::string_view locale, const JSON& file, const std::string& where, std::vector<std::string>& problems);
    // A package's default locale (fallback after the selected language), in load order.
    void addDefaultLocale(std::string_view locale);
    void select(std::string locale) { selected_ = std::move(locale); }
    [[nodiscard]] const std::string& selected() const { return selected_; }

    // The string for a key, by the lookup order above (none: no language has it).
    [[nodiscard]] std::optional<std::string> find(std::string_view key) const;
    // The first of several keys, locale by locale: every key in the selected locale before any
    // in the next fallback.
    [[nodiscard]] std::optional<std::string> find(std::span<const std::string_view> keys) const;
    // The display name of a resource (variant: "" or e.g. "official"); falls back to the
    // variant-less name in the same language before another language, then to the address's
    // name field.
    [[nodiscard]] std::string name(const content::Address& a, std::string_view variant = {}) const;
    [[nodiscard]] std::vector<std::string> locales() const;

private:
    std::map<std::string, std::map<std::string, std::string, std::less<>>, std::less<>> strings_; // locale → key → text
    std::vector<std::string> defaults_;
    std::string selected_ = "ko_kr";
};

// Every package's default locale and lang/<locale>.json, in load order.
void loadCatalog(const content::PackageSet& set, Catalog& catalog, std::vector<std::string>& problems);

} // namespace ots::i18n
