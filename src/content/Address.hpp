#pragma once
// Resource addresses (docs/railway-world-architecture-spec.md §3):
//
//   <country>.<namespace>.<type>.<name>[:<subtype>.<subname>][@<offset m>]
//
// e.g. kr.national.station.guro, kr.national.station.guro:edge.e001@125.5. Identifiers are
// lowercase ASCII, digits and '_' (1–63 characters, starting with a letter; a subname may start
// with a digit); nothing is converted: upper case, spaces and other characters are refused. An
// address names a resource; display names live in the language files (keyed by the address).
#include "phx/core/Types.hpp"
#include "util/Expected.hpp"

#include <compare>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace ots::content {
using phx::i64;
using phx::u32;

struct Address {
    std::string country, ns, type, name; // the primary (four-field) address
    std::string subtype, subname;        // a detailed object of it (both empty: none)
    std::optional<i64> offsetMm;         // a position on an edge, in millimetres (a value, not an identity)

    [[nodiscard]] bool detailed() const { return !subtype.empty(); }
    // The primary address alone (no detail, no offset).
    [[nodiscard]] Address primary() const { return {country, ns, type, name, {}, {}, std::nullopt}; }
    // Canonical text: the offset without trailing zeros (125.500 → 125.5, 10.000 → 10).
    [[nodiscard]] std::string str() const;
    auto operator<=>(const Address&) const = default;
};

// Parses and checks an address (syntax, length ≤ 255, detail subtype from the closed list).
// The primary type is not checked against the known types here (packages may register more):
// see isCoreType().
Expected<Address> parseAddress(std::string_view text);

// The resource types the engine knows (§3.2), and the closed list of detail subtypes.
[[nodiscard]] bool isCoreType(std::string_view type);
[[nodiscard]] bool isDetailType(std::string_view subtype);
[[nodiscard]] bool isIdentifier(std::string_view s, bool digitFirst = false);

// A query over addresses: every field an identifier or '*' (any), e.g. kr.national.station.*,
// *.*.yard.*, kr.national.station.guro:signal.*. Not an address; no offsets.
struct Selector {
    std::optional<std::string> country, ns, type, name, subtype, subname; // none: '*'
    bool detailed = false;                                                // has a ':' part
    [[nodiscard]] bool matches(const Address& a) const;
};
Expected<Selector> parseSelector(std::string_view text);

// Addresses (without offsets) to values, sorted for lookups and selector range queries. Built
// once, then read: add() everything, then seal() (fails if an address was added twice).
class AddressTable {
public:
    void add(Address a, u32 value);
    Expected<void> seal();
    [[nodiscard]] std::optional<u32> find(const Address& a) const;
    // Values of the matching addresses, in address order. Leading fixed fields narrow the range
    // by binary search; the rest are tested one by one.
    [[nodiscard]] std::vector<u32> select(const Selector& s) const;
    [[nodiscard]] std::size_t size() const { return entries_.size(); }

private:
    std::vector<std::pair<Address, u32>> entries_;
};

} // namespace ots::content
